/**
 * ZeroTBoot 平台接口参考实现（PC 模拟 NOR Flash）
 * 严格遵循 NOR 1->0 单向写入规则与按扇区擦除语义，内置断电故障注入钩子，
 * 可在 PC 端零硬件依赖地完整验证抗断电升级、多级回退、EC 磨损与动态自愈。
 */
#include "ztb_sim.h"
#include <string.h>
#include <stdlib.h>

#define ZTB_SIM_SECTOR_SIZE (1024U)
#define ZTB_SIM_FLASH_START (0x00000000U)
#define ZTB_SIM_FLASH_SIZE  (ZTB_SLOT_COUNT * 256U * 1024U)
#define ZTB_SIM_WRITE_ALIGN (1U)

#define ZTB_SIM_RAM_BASE    (0x20000000U)
#define ZTB_SIM_RAM_SIZE    (256U * 1024U)

static uint8_t           g_sim_flash[ZTB_SIM_FLASH_SIZE];
static uint8_t           g_sim_ram[ZTB_SIM_RAM_SIZE];
static ztb_boot_shared_t g_sim_boot_shared;

static int      g_fault_countdown = 0; /* >0 时倒计数到 0 触发模拟半途断电 */
static bool     g_power_lost      = false; /* 模拟断电锁存：掉电后禁止一切 Flash 操作直至冷复位 */
static bool     g_jumped          = false;
static uint32_t g_jump_load_addr  = 0;
static uint32_t g_jump_seq        = 0;
static uint32_t g_jump_fw_len     = 0;

/* PC 模拟分区布局表 */
#if ZTB_STAR_DELTA_MODE
/* 星型小补丁子槽紧凑布局：
 *   Slot 0 (黄金槽): ID 4K + FW 64K + EC 4K = 72KB
 *   Slot 1 (小补丁): ID 4K + PATCH 16K + EC 4K = 24KB
 *   Slot 2 (小补丁): ID 4K + PATCH 16K + EC 4K = 24KB
 *   总计仅 120KB（相比等大 3 槽 216KB 节省约 44%+ Flash） */
const ztb_slot_layout_t ztb_slot_layouts[ZTB_SLOT_COUNT] = {
    { 0x00000000U, 0x00001000U, 0x00011000U },  /* 槽 0 (64KB 黄金基线槽) */
    { 0x00012000U, 0x00013000U, 0x00017000U },  /* 槽 1 (16KB 小补丁子槽) */
    { 0x00018000U, 0x00019000U, 0x0001D000U },  /* 槽 2 (16KB 小补丁子槽) */
};
#else
/* 等大槽位布局（每槽 248KB 空间：id 4K + fw 240K 预留 + ec 4K） */
const ztb_slot_layout_t ztb_slot_layouts[ZTB_SLOT_COUNT] = {
    { 0x00000000U, 0x00001000U, 0x0003D000U },  /* 槽 0 */
    { 0x0003E000U, 0x0003F000U, 0x0007B000U },  /* 槽 1 */
    { 0x0007C000U, 0x0007D000U, 0x000B9000U },  /* 槽 2 */
};
#endif

void ztb_sim_init(void)
{
    memset(g_sim_flash, 0xFF, sizeof(g_sim_flash));
    memset(g_sim_ram, 0x00, sizeof(g_sim_ram));
    memset(&g_sim_boot_shared, 0x00, sizeof(g_sim_boot_shared));
    g_fault_countdown = 0;
    g_power_lost = false;
    g_jumped = false;
}

void ztb_sim_cold_reset(void)
{
    memset(g_sim_ram, 0x00, sizeof(g_sim_ram));
    memset(&g_sim_boot_shared, 0x00, sizeof(g_sim_boot_shared));
    g_power_lost = false;
    g_jumped = false;
}

void ztb_sim_inject_power_loss_after(int op_countdown)
{
    g_fault_countdown = op_countdown;
}

bool ztb_sim_get_last_jump(uint32_t *load_addr, uint32_t *seq, uint32_t *fw_len)
{
    if (!g_jumped) return false;
    if (load_addr) *load_addr = g_jump_load_addr;
    if (seq)       *seq       = g_jump_seq;
    if (fw_len)    *fw_len    = g_jump_fw_len;
    return true;
}

void ztb_sim_clear_last_jump(void)
{
    g_jumped = false;
}

void ztb_sim_corrupt_flash(uint32_t addr, uint8_t mask_and)
{
    if (addr < ZTB_SIM_FLASH_SIZE) {
        g_sim_flash[addr] &= mask_and;
    }
}

void ztb_sim_exhaust_ec(uint32_t slot, uint32_t rem_bits)
{
    if (slot >= ZTB_SLOT_COUNT) return;
    uint32_t base = ztb_slot_layouts[slot].ec_base;
    memset(&g_sim_flash[base], 0x00, ZTB_EC_AREA_SIZE);
    uint32_t left = rem_bits;
    for (uint32_t i = 0; i < ZTB_EC_AREA_SIZE && left > 0; i++) {
        uint8_t b = 0;
        for (uint8_t bit = 0; bit < 8 && left > 0; bit++) {
            b |= (uint8_t)(1U << bit);
            left--;
        }
        g_sim_flash[base + ZTB_EC_AREA_SIZE - 1U - i] = b;
    }
}

ztb_err_t ztb_plat_flash_geometry(ztb_flash_geometry_t *geo)
{
    if (geo == NULL) return ZTB_ERR_PARAM;
    geo->erase_min   = ZTB_SIM_SECTOR_SIZE;
    geo->erase_max   = ZTB_SIM_SECTOR_SIZE;
    geo->write_align = ZTB_SIM_WRITE_ALIGN;
    geo->write_limit = 256U; /* 模拟 NOR 页写限制，检验基座分页拆块 */
    geo->read_align  = 1U;
    geo->read_limit  = 256U; /* 模拟单次读限长，检验基座分块读 */
    geo->flash_base  = ZTB_SIM_FLASH_START;
    geo->flash_size  = ZTB_SIM_FLASH_SIZE;
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_erase_block(uint32_t addr, uint32_t size)
{
    if (g_power_lost) return ZTB_ERR_FLASH_ERASE;
    if (addr < ZTB_SIM_FLASH_START || size > ZTB_SIM_FLASH_SIZE ||
        addr > ZTB_SIM_FLASH_SIZE - size)
        return ZTB_ERR_PARAM;
    if ((addr % size) || (size != ZTB_SIM_SECTOR_SIZE))
        return ZTB_ERR_PARAM;

    if (g_fault_countdown > 0) {
        g_fault_countdown--;
        if (g_fault_countdown == 0) {
            /* 模拟擦除半途断电：仅擦除前半段并锁存掉电状态 */
            memset(&g_sim_flash[addr], 0xFF, size / 2U);
            g_power_lost = true;
            return ZTB_ERR_FLASH_ERASE;
        }
    }

    memset(&g_sim_flash[addr], 0xFF, size);
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_write(uint32_t addr, const uint8_t *d, uint32_t len)
{
    if (g_power_lost) return ZTB_ERR_FLASH_WRITE;
    if (d == NULL || addr < ZTB_SIM_FLASH_START || len > ZTB_SIM_FLASH_SIZE ||
        addr > ZTB_SIM_FLASH_SIZE - len)
        return ZTB_ERR_PARAM;

    uint8_t *dst = &g_sim_flash[addr];
    uint32_t actual_len = len;
    bool inject_now = false;

    if (g_fault_countdown > 0) {
        g_fault_countdown--;
        if (g_fault_countdown == 0) {
            /* 模拟写入半途断电：只写入一半字节后立刻掉电并锁存 */
            actual_len = len / 2U;
            inject_now = true;
            g_power_lost = true;
        }
    }

    for (uint32_t i = 0; i < actual_len; i++) {
        if ((dst[i] & d[i]) != d[i])
            return ZTB_ERR_FLASH_WRITE;
        dst[i] = (uint8_t)(dst[i] & d[i]);
    }
    return inject_now ? ZTB_ERR_FLASH_WRITE : ZTB_OK;
}

ztb_err_t ztb_plat_flash_read(uint32_t addr, uint8_t *b, uint32_t len)
{
    if (g_power_lost) return ZTB_ERR_FLASH_READ;
    if (b == NULL || addr < ZTB_SIM_FLASH_START || len > ZTB_SIM_FLASH_SIZE ||
        addr > ZTB_SIM_FLASH_SIZE - len)
        return ZTB_ERR_PARAM;
    memcpy(b, &g_sim_flash[addr], len);
    return ZTB_OK;
}

void ztb_plat_ram_layout(uint32_t *base, uint32_t *size)
{
    *base = ZTB_SIM_RAM_BASE;
    *size = ZTB_SIM_RAM_SIZE;
}

ztb_err_t ztb_plat_ram_write(uint32_t addr, const uint8_t *d, uint32_t len)
{
    if (addr < ZTB_SIM_RAM_BASE || (addr - ZTB_SIM_RAM_BASE) > ZTB_SIM_RAM_SIZE ||
        len > ZTB_SIM_RAM_SIZE - (addr - ZTB_SIM_RAM_BASE))
        return ZTB_ERR_PARAM;
    memcpy(&g_sim_ram[addr - ZTB_SIM_RAM_BASE], d, len);
    return ZTB_OK;
}

ztb_err_t ztb_plat_ram_read(uint32_t addr, uint8_t *b, uint32_t len)
{
    if (addr < ZTB_SIM_RAM_BASE || (addr - ZTB_SIM_RAM_BASE) > ZTB_SIM_RAM_SIZE ||
        len > ZTB_SIM_RAM_SIZE - (addr - ZTB_SIM_RAM_BASE))
        return ZTB_ERR_PARAM;
    memcpy(b, &g_sim_ram[addr - ZTB_SIM_RAM_BASE], len);
    return ZTB_OK;
}

ztb_boot_shared_t *ztb_plat_boot_shared(void)
{
    return &g_sim_boot_shared;
}

void ztb_plat_jump_to(uint32_t load_addr, const ztb_slot_status_t *info)
{
    g_jumped         = true;
    g_jump_load_addr = load_addr;
    g_jump_seq       = info ? info->seq : 0;
    g_jump_fw_len    = info ? info->fw_len : 0;
}

uint32_t ztb_plat_recv(uint8_t *b, uint32_t len, uint32_t tmo)
{
    (void)b; (void)len; (void)tmo;
    return 0;
}

ztb_err_t ztb_plat_send(const uint8_t *b, uint32_t len)
{
    (void)b; (void)len;
    return ZTB_OK;
}

void ztb_plat_hw_init(void) { }

void ztb_plat_reset(void) { }
