/**
 * BM3138 真实物理断电注入测试端口（DUT 侧，配合 testbench/ 外部控制器使用）
 *
 * 特点：不改 main.c、不改 core/ 基座，编译时替换 ztb_port_bm3138.c 即可。
 * 信号约定（与 testbench/ztb_pl_ctrl 默认配置一一对应）：
 *   - GPIO2 (Ready) ：加载校验通过进入 ztb_plat_jump_to() 后拉高；加载失败保持低电平触发控制器超时
 *   - GPIO3 (Phase) ：通过 TIM14 精确输出单线脉宽编码各升级阶段：
 *       200 us -> 擦除阶段 (ztb_upgrade_begin)
 *       250 us -> 写固件区 (ztb_upgrade_write)
 *       300 us -> 写标识区/提交 (ztb_upgrade_finish)
 *       350 us -> 升级完成哨兵
 */
#include "ztb_config.h"
#include "include.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include "inflash.h"
#include "gpio.h"

#if defined(ZTB_PLAT_BM3138_PLTEST)

typedef unsigned int INT32U;
extern void   Flash_erase1KB(INT32U adr);           /* adr=扇区号, 擦除 FLASH_BASE+adr*1KB */
extern void   Flash_Write(INT32U adr, INT32U *ptx); /* adr=字节地址, 一次写 4 个 INT32U (16B) */
extern void   Hw_Init(void);
extern void   GPIO_OUTSET(INT8U gpio_num, GPIO_OUTLH enable);

#define BM_ERASE_MIN    (1024U)
#define BM_ERASE_MAX    (1024U)
#define BM_WRITE_ALIGN  (16U)
#define BM_PAGE_SIZE    (256U)
#define BM_FLASH_BASE   (0x10000000UL)
#define BM_FLASH_SIZE   (0x00100000UL)
#define BM_RAM_BASE     (0x20009000UL)
#define BM_RAM_SIZE     (0x00040000UL)
#define BM_BOOT_SHARED  (0x2003FFC0U)

/* ==== 分区布局表（片内偏移域，0 起；每槽: id 4KB + fw 64KB + ec 4KB） ==== */
const ztb_slot_layout_t ztb_slot_layouts[ZTB_SLOT_COUNT] = {
    { 0x00010000U, 0x00020000U, 0x00011000U },  /* 槽 0 */
    { 0x00012000U, 0x00030000U, 0x00013000U },  /* 槽 1 */
    { 0x00014000U, 0x00040000U, 0x00015000U },  /* 槽 2 */
};

ztb_boot_shared_t *ztb_plat_boot_shared(void) { return (ztb_boot_shared_t *)BM_BOOT_SHARED; }
void ztb_plat_ram_layout(uint32_t *b, uint32_t *s) { *b = BM_RAM_BASE; *s = BM_RAM_SIZE; }

ztb_err_t ztb_plat_flash_geometry(ztb_flash_geometry_t *geo)
{
    if (!geo) return ZTB_ERR_PARAM;
    geo->erase_min   = BM_ERASE_MIN;
    geo->erase_max   = BM_ERASE_MAX;
    geo->write_align = BM_WRITE_ALIGN;
    geo->write_limit = BM_WRITE_ALIGN;  /* 固定单元：每次只接受 16B */
    geo->read_align  = BM_WRITE_ALIGN;
    geo->read_limit  = BM_PAGE_SIZE;
    geo->flash_base  = 0U;              /* 偏移域：base 恒 0 */
    geo->flash_size  = BM_FLASH_SIZE;
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_erase_block(uint32_t addr, uint32_t size)
{
    if ((addr % size) || (size != BM_ERASE_MIN)) return ZTB_ERR_PARAM;
    Flash_erase1KB((INT32U)(addr / 1024U));
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_write(uint32_t addr, const uint8_t *data, uint32_t len)
{
    if (len != BM_WRITE_ALIGN || (addr % BM_WRITE_ALIGN)) return ZTB_ERR_PARAM;
    INT32U buf[4];
    memcpy(buf, data, BM_WRITE_ALIGN);
    Flash_Write((INT32U)(BM_FLASH_BASE + addr), buf);
    ztb_plat_wdt_kick();
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    for (uint32_t i = 0; i < len; i += 4U) {
        uint32_t n = (len - i) >= 4U ? 4U : (len - i);
        INT32U v = VPint32((INT32U)(BM_FLASH_BASE + addr + i));
        for (uint32_t j = 0; j < n; j++) buf[i + j] = (uint8_t)(v >> (j * 8U));
        ztb_plat_wdt_kick();
    }
    return ZTB_OK;
}

/* ==== UART0 调试输出 ==== */
static void u0tx(uint8_t ch) { while (((UART0->STATUS >> 8) & 0x7F) < 64); UART0->DATA = ch; }
static void u2s(const char *s) { while (*s) u0tx((uint8_t)*s++); }

ztb_err_t ztb_plat_send(const uint8_t *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) u0tx(b[i]);
    return ZTB_OK;
}

uint32_t ztb_plat_recv(uint8_t *b, uint32_t n, uint32_t tmo)
{
    (void)b; (void)n; (void)tmo;
    return 0U; /* 断电测试使用内部构造固件，不走串口收包 */
}

void ztb_plat_hw_init(void) { Hw_Init(); }
void ztb_plat_reset(void)   { NVIC_SystemReset(); }
void ztb_log(const char *fmt, ...) { (void)fmt; }

/* ================================================================
 * ==== 物理断电注入测试桩（无 SysTick、无软复位、无 RAM 保留态） ====
 * ================================================================ */
#define FW_BODY     (30U * 1024U)
#define FW_TOTAL    (FW_BODY + ZTB_IMAGE_HEADER_SIZE)
#define FW_BUF      BM_RAM_BASE

static void w32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void mkfw(uint8_t *b, uint32_t total)
{
    uint32_t bs = total - ZTB_IMAGE_HEADER_SIZE;
    memset(b, 0xFF, total);
    w32le(b + ZTB_IMAGE_MAGIC_OFFSET,   ZTB_IMAGE_MAGIC);
    w32le(b + ZTB_IMAGE_VERSION_OFFSET, ZTB_IMAGE_VERSION_VALUE);
    w32le(b + ZTB_IMAGE_HDRLEN_OFFSET,  ZTB_IMAGE_HEADER_SIZE);
    w32le(b + ZTB_IMAGE_LOAD_OFFSET,    BM_RAM_BASE);
    w32le(b + ZTB_IMAGE_FLAGS_OFFSET,   0U);
    uint8_t *body = b + ZTB_IMAGE_HEADER_SIZE;
    for (uint32_t i = 0; i < bs / 4U; i++) w32le(body + i * 4U, i);
}

/* 在 GPIO3 上输出精确微秒高电平脉冲，向外部控制器通报当前升级阶段 */
static void emit_phase_pulse_us(uint16_t us)
{
    uint32_t ticks = (FRQ_PLLOUT / GPIO_FREQ / 1000000U) * (uint32_t)us;
    GPIO_OUTSET(3, GPIO_OUTH);
    TIM14->TIM_TBCTR = 0U;
    while (TIM14->TIM_TBCTR < ticks) {}
    GPIO_OUTSET(3, GPIO_OUTL);
}

/* 执行一次完整升级并在 4 个关键节点输出阶段脉冲 */
static void do_upgrade(void)
{
    ztb_upgrade_ctx_t ctx;
    ztb_err_t e;
    const uint8_t *fw = (const uint8_t *)FW_BUF;

    u2s(".");
    emit_phase_pulse_us(200U); /* P0: 擦除阶段 */
    e = ztb_upgrade_begin(&ctx, FW_TOTAL);
    u2s(".");
    if (e) { u2s("[ZTB-TEST] ERR: begin\r\n"); while (1) { ztb_plat_wdt_kick(); } }

    emit_phase_pulse_us(250U); /* P1: 写入固件区 */
    u2s(".");
    for (uint32_t w = 0; w < FW_TOTAL; ) {
        uint32_t n = (FW_TOTAL - w) > 256U ? 256U : (FW_TOTAL - w);
        e = ztb_upgrade_write(&ctx, fw + w, n);
        if (e) { u2s("[ZTB-TEST] ERR: write\r\n"); while (1) { ztb_plat_wdt_kick(); } }
        w += n;
    }

    u2s(".");
    emit_phase_pulse_us(300U); /* P2: 写入标识区 / 单提交点 */
    u2s(".");
    e = ztb_upgrade_finish(&ctx);

    u2s(".");
    emit_phase_pulse_us(350U); /* P3: 升级完成哨兵 */
    u2s(".\r\n");
    if (e) { u2s("[ZTB-TEST] ERR: finish\r\n"); while (1) { ztb_plat_wdt_kick(); } }
}

/* 空片恢复写入：无有效槽时灌入初始固件 */
static ztb_err_t recovery_write(void)
{
    uint8_t *fw = (uint8_t *)FW_BUF;
    mkfw(fw, FW_TOTAL);
    u2s("[ZTB-TEST] Recovery: slots empty/corrupted, re-writing firmware...\r\n");
    ztb_err_t e = ztb_upgrade_run(fw, FW_TOTAL);
    if (e) { u2s("[ZTB-TEST] FATAL: recovery fail\r\n"); while (1) { ztb_plat_wdt_kick(); } }
    return ZTB_OK;
}

/* 加载成功回调：通知外部控制器 Ready (GPIO2=HIGH)，随即发起升级等待物理断电 */
void ztb_plat_jump_to(uint32_t load_addr, const ztb_slot_status_t *info)
{
    char str[128];
    (void)load_addr;
    VPint32(BM_BOOT_SHARED) = 0U;

    u2s("\r\n========== ZeroTBoot Power-Loss Test (BM3138) ==========\r\n");
    snprintf(str, sizeof(str), "[ZTB-TEST] Boot OK, seq->%lu, preparing 30KB firmware...\r\n",
             (unsigned long)info->seq);
    u2s(str);

    mkfw((uint8_t *)FW_BUF, FW_TOTAL);

    u2s("[ZTB-TEST] Load complete. GPIO2 HIGH.\r\n");
    GPIO_OUTSET(2, GPIO_OUTH);

    do_upgrade();
    u2s("[ZTB-TEST] Upgrade done, waiting external power-off...\r\n");
    while (1) { ztb_plat_wdt_kick(); }
}

/* 无有效槽时自动写入初始固件；已有有效槽时直接返回让启动决策正常加载 */
ztb_err_t ztb_upgrade_session(uint32_t tmo)
{
    (void)tmo;
    ztb_slot_status_t st[ZTB_SLOT_COUNT];
    ztb_err_t e = ztb_boot_query(st);
    if (e) return e;
    for (uint32_t i = 0; i < ZTB_SLOT_COUNT; i++) {
        if (st[i].valid) return ZTB_OK;
    }
    return recovery_write();
}

#endif /* ZTB_PLAT_BM3138_PLTEST */
