/**
 * ztb_port_stm32.c - STM32（Cortex-M4/M7 + 片内 ECC Flash + Direct-XIP）参考移植层
 *
 * 示范典型 STM32Cube HAL 集成（以 STM32G4 / STM32L4 64-bit 双字编程片内 ECC Flash 为例）：
 *   推荐编译宏：
 *     -DZTB_PLAT_STM32
 *     -DZTB_BOOT_MODE_XIP=1         (片内原地执行，免 RAM 搬运)
 *     -DZTB_INVALIDATE_BY_ERASE=1   (ECC Flash 禁止二次 1->0 覆写，改用擦除 ID 扇区无效化)
 *     -DZTB_ENABLE_EC=0             (ECC 片内 Flash 关闭按 bit 磨损计数)
 *     -DZTB_ID_AREA_SIZE=2048       (适配 2KB 页粒度)
 *     -DZTB_FW_AREA_SIZE=65536      (每槽 64KB，按芯片总容量调整)
 *
 * 依赖：STM32Cube HAL 头文件（如 stm32g4xx_hal.h / stm32l4xx_hal.h）。
 */
#include "ztb_config.h"
#include <string.h>

#if defined(ZTB_PLAT_STM32)

#include "main.h" /* 引入对应系列 stm32xxxx_hal.h 与外设句柄 */

/* ==== 片内 Flash 硬件参数（按具体 STM32 型号修改） ==== */
#ifndef ZTB_STM32_FLASH_XIP_BASE
#define ZTB_STM32_FLASH_XIP_BASE  (0x08000000UL)
#endif
#ifndef ZTB_STM32_FLASH_SIZE
#define ZTB_STM32_FLASH_SIZE      (0x00080000UL) /* 512 KB */
#endif
#ifndef ZTB_STM32_PAGE_SIZE
#define ZTB_STM32_PAGE_SIZE       (2048U)        /* 2 KB 页擦除粒度（STM32G4/L4） */
#endif
#ifndef ZTB_STM32_WRITE_ALIGN
#define ZTB_STM32_WRITE_ALIGN     (8U)           /* 64-bit DoubleWord 写入对齐 */
#endif

/* 温复位保持 SRAM 共享区（须在链接脚本 .noinit 段预留，防止启动清零） */
#if defined(__GNUC__) || defined(__clang__)
static ztb_boot_shared_t g_stm32_boot_shared __attribute__((section(".noinit")));
#elif defined(__ARMCC_VERSION)
static ztb_boot_shared_t g_stm32_boot_shared __attribute__((section(".bss.NoInit"), zero_init));
#else
static ztb_boot_shared_t g_stm32_boot_shared;
#endif

/* ==== 3 槽分区表（片内偏移域，0 起算；Bootloader 占用 0x00000 ~ 0x08000 共 32KB） ==== */
const ztb_slot_layout_t ztb_slot_layouts[ZTB_SLOT_COUNT] = {
    /* Slot 0: ID @ 0x08000 (2KB), FW @ 0x08800 (64KB), EC 未使用 */
    { 0x00008000U, 0x00008800U, 0x00000000U },
    /* Slot 1: ID @ 0x18800 (2KB), FW @ 0x19000 (64KB) */
    { 0x00018800U, 0x00019000U, 0x00000000U },
    /* Slot 2: ID @ 0x29000 (2KB), FW @ 0x29800 (64KB) */
    { 0x00029000U, 0x00029800U, 0x00000000U },
};

uint32_t ztb_plat_xip_base(void)
{
    return ZTB_STM32_FLASH_XIP_BASE;
}

ztb_boot_shared_t *ztb_plat_boot_shared(void)
{
    return &g_stm32_boot_shared;
}

void ztb_plat_ram_layout(uint32_t *base, uint32_t *size)
{
    /* XIP 模式下不会写入 RAM，此处仍给出合法 SRAM 范围 */
    *base = 0x20000000UL;
    *size = 0x00020000UL; /* 128 KB */
}

ztb_err_t ztb_plat_flash_geometry(ztb_flash_geometry_t *geo)
{
    if (!geo) return ZTB_ERR_PARAM;
    geo->erase_min   = ZTB_STM32_PAGE_SIZE;
    geo->erase_max   = ZTB_STM32_PAGE_SIZE;
    geo->write_align = ZTB_STM32_WRITE_ALIGN;
    geo->write_limit = ZTB_STM32_WRITE_ALIGN; /* 每次精确写 1 个 DoubleWord (8B) */
    geo->read_align  = 1U;
    geo->read_limit  = 256U;
    geo->flash_base  = 0U;                    /* 偏移域：0 起算 */
    geo->flash_size  = ZTB_STM32_FLASH_SIZE;
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_erase_block(uint32_t addr, uint32_t size)
{
    if ((addr % ZTB_STM32_PAGE_SIZE) != 0U || size != ZTB_STM32_PAGE_SIZE)
        return ZTB_ERR_PARAM;

    FLASH_EraseInitTypeDef ei;
    uint32_t page_err = 0U;
    memset(&ei, 0, sizeof(ei));
    ei.TypeErase = FLASH_TYPEERASE_PAGES;
    ei.Page      = addr / ZTB_STM32_PAGE_SIZE;
    ei.NbPages   = 1U;
#if defined(FLASH_BANK_1)
    ei.Banks     = FLASH_BANK_1;
#endif

    HAL_FLASH_Unlock();
    HAL_StatusTypeDef st = HAL_FLASHEx_Erase(&ei, &page_err);
    HAL_FLASH_Lock();

    return (st == HAL_OK && page_err == 0xFFFFFFFFU) ? ZTB_OK : ZTB_ERR_FLASH_ERASE;
}

ztb_err_t ztb_plat_flash_write(uint32_t addr, const uint8_t *data, uint32_t len)
{
    if (!data || len != ZTB_STM32_WRITE_ALIGN || (addr % ZTB_STM32_WRITE_ALIGN) != 0U)
        return ZTB_ERR_PARAM;

    uint64_t dw = 0U;
    memcpy(&dw, data, sizeof(dw));

    HAL_FLASH_Unlock();
    HAL_StatusTypeDef st = HAL_FLASH_Program(
        FLASH_TYPEPROGRAM_DOUBLEWORD,
        (uint32_t)(ZTB_STM32_FLASH_XIP_BASE + addr),
        dw);
    HAL_FLASH_Lock();

    return (st == HAL_OK) ? ZTB_OK : ZTB_ERR_FLASH_WRITE;
}

ztb_err_t ztb_plat_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    if (!buf || addr > ZTB_STM32_FLASH_SIZE || len > ZTB_STM32_FLASH_SIZE - addr)
        return ZTB_ERR_PARAM;
    memcpy(buf, (const void *)(uintptr_t)(ZTB_STM32_FLASH_XIP_BASE + addr), len);
    return ZTB_OK;
}

void ztb_plat_jump_to(uint32_t load_addr, const ztb_slot_status_t *info)
{
    (void)info;
    uint32_t app_sp    = *(volatile uint32_t *)load_addr;
    uint32_t app_entry = *(volatile uint32_t *)(load_addr + 4U);

    __disable_irq();
    SysTick->CTRL = 0U;
    SysTick->LOAD = 0U;
    SysTick->VAL  = 0U;

    /* 重定向中断向量表至目标槽 XIP 入口 */
    SCB->VTOR = load_addr;
    __DSB();
    __ISB();

    __set_MSP(app_sp);
    __enable_irq();
    ((void (*)(void))app_entry)();
    for (;;) {}
}

void ztb_plat_hw_init(void)
{
    HAL_Init();
    /* SystemClock_Config();  由 STM32CubeMX 生成的时钟配置函数 */
}

void ztb_plat_reset(void)
{
    NVIC_SystemReset();
}

#endif /* ZTB_PLAT_STM32 */
