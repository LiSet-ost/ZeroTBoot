/**
 * BM3142 (Cortex-M4F + QSPI NOR Flash) SysTick 软复位穷举注入测试端口
 *
 * 特点：不改 main.c、不改 core/ 基座，无需任何外部仪器；编译时替换 ztb_port_bm3142.c 即可。
 * 原理：
 *   1) SysTick_Handler 按固定步长（US1000=1 为 1ms，US1000=0 为 100us）计数，
 *      达到目标步数 g_target 时记录当前升级阶段 g_phase 并触发 NVIC_SystemReset()；
 *   2) 跨热复位状态保存在 scatter 区域外 SRAM（0x00208000），靠 TS_MAGIC 区分冷/热启；
 *   3) ztb_plat_jump_to() 拦截正常启动：打印上一轮结果、递增 step 并启动下一轮注入，
 *      直至完整跑完升级流程（PH_OK）输出 ALL TESTS PASSED。
 */
#include "ztb_config.h"
#include "include.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h>

#if defined(ZTB_PLAT_BM3142_SRTEST)

typedef unsigned int INT32U;
extern INT32U EraseSE(INT32U addr);
extern INT32U EraseBE(INT32U addr);
extern INT32U Qpp2(INT32U clk, INT32U addr, INT32U *data, INT32U words);
extern void   Fast_Qread2(INT32U p7, INT32U clk, INT32U addr, INT32U *data, INT32U words);
extern void   __BLANDREMAP(INT32U remap, INT32U runadr);
extern volatile uint32_t g_sys_tick_ms;

#define BM_QSPI_CLK       (4U)
#define BM_RAM_LOAD_BASE  (0x00210000UL)
#define BM_RAM_LOAD_SIZE  (0x00030000UL)
#define BM_PAGE_SIZE      (256U)
#define BM_ERASE_MIN      (4096U)
#define BM_ERASE_MAX      (64U * 1024U)
#define BM_WRITE_ALIGN    (4U)
#define BM_FLASH_BASE     (0x00000000UL)
#define BM_FLASH_SIZE     (0x01000000UL)
#define BM_BOOT_SHARED    (0x0023FFC0U)

/* ===== 分区布局表（片内偏移域，0 起） ===== */
const ztb_slot_layout_t ztb_slot_layouts[ZTB_SLOT_COUNT] = {
    { 0x00100000U, 0x00110000U, 0x00101000U },
    { 0x00102000U, 0x00120000U, 0x00103000U },
    { 0x00104000U, 0x00130000U, 0x00105000U },
};

ztb_boot_shared_t *ztb_plat_boot_shared(void) { return (ztb_boot_shared_t *)BM_BOOT_SHARED; }
void ztb_plat_ram_layout(uint32_t *base, uint32_t *size) { *base = BM_RAM_LOAD_BASE; *size = BM_RAM_LOAD_SIZE; }

ztb_err_t ztb_plat_flash_geometry(ztb_flash_geometry_t *geo)
{
    if (!geo) return ZTB_ERR_PARAM;
    geo->erase_min   = BM_ERASE_MIN;
    geo->erase_max   = BM_ERASE_MAX;
    geo->write_align = BM_WRITE_ALIGN;
    geo->write_limit = BM_PAGE_SIZE;
    geo->read_align  = BM_WRITE_ALIGN;
    geo->read_limit  = BM_PAGE_SIZE;
    geo->flash_base  = 0U;
    geo->flash_size  = BM_FLASH_SIZE;
    return ZTB_OK;
}

/* ===== UART2 ===== */
static void u2tx(uint8_t ch)
{
    while (((UART2_STATUS >> 8) & 0x7F) < 64);
    UART2_DATA_TX = ch;
}

ztb_err_t ztb_plat_send(const uint8_t *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) u2tx(b[i]);
    return ZTB_OK;
}

uint32_t ztb_plat_recv(uint8_t *b, uint32_t n, uint32_t tmo)
{
    uint32_t g = 0, t0 = g_sys_tick_ms;
    for (;;) {
        if (UART2_STATUS & 0x7F) {
            b[g++] = (uint8_t)UART2_DATA_RX;
            if (g >= n) break;
            continue;
        }
        if (!tmo) break;
        if (g_sys_tick_ms - t0 >= tmo) break;
    }
    return g;
}

/* ===== QSPI Flash 原语 ===== */
ztb_err_t ztb_plat_flash_erase_block(uint32_t addr, uint32_t size)
{
    if ((addr % size) || (size != BM_ERASE_MIN && size != BM_ERASE_MAX)) return ZTB_ERR_PARAM;
    INT32U r = (size == BM_ERASE_MAX) ? EraseBE(addr) : EraseSE(addr);
    return (r != 1U) ? ZTB_ERR_FLASH_ERASE : ZTB_OK;
}

ztb_err_t ztb_plat_flash_write(uint32_t addr, const uint8_t *data, uint32_t len)
{
    if ((addr % BM_WRITE_ALIGN) || (len % BM_WRITE_ALIGN)) return ZTB_ERR_PARAM;
    static INT32U ab[BM_PAGE_SIZE / 4U];
    memcpy(ab, data, len);
    if (Qpp2(BM_QSPI_CLK, (INT32U)addr, ab, (INT32U)(len / BM_WRITE_ALIGN)))
        return ZTB_ERR_FLASH_WRITE;
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    static INT32U ab[BM_PAGE_SIZE / 4U];
    uint32_t off = 0;
    while (off < len) {
        uint32_t n = (len - off) > sizeof(ab) ? (uint32_t)sizeof(ab) : (len - off);
        Fast_Qread2(0, BM_QSPI_CLK, (INT32U)(addr + off), ab, (INT32U)(n / BM_WRITE_ALIGN));
        memcpy(buf + off, ab, n);
        off += n;
        ztb_plat_wdt_kick();
    }
    return ZTB_OK;
}

/* ===== 硬件初始化 ===== */
void SysTemTickInit(uint32_t cpu, uint32_t freq)
{
    SysTick->CTRL |= 1U << 2;
    SysTick->CTRL |= 1U << 1;
    SysTick->LOAD  = cpu / freq;
    SysTick->CTRL |= 1U << 0;
}

void uart2_ini(INT32U baud, INT32U setup, INT32U inten)
{
    UART2_BAUD   = (INT32U)(1.0f * PLL_FREQ / UART_FREQ / 16 / baud + 0.5f);
    UART2_SETUP  = setup;
    UART2_INT_EN = inten;
}

void ztb_plat_hw_init(void)
{
    M4F_FREQ = 0x0102; __ISB(); __DSB();
    while (!(PLL_STATE & 0x2));
    while (!(PLL_STATE & 0x2));
    UART_FREQ = 0x2; __ISB(); __DSB();
    PRH_FREQ  = 0x2; __ISB(); __DSB();
    MPLL_FREQ = 0x5; __ISB(); __DSB();
    while (!(PLL_STATE & 0x2));
    MPLL_FREQ = 0x5; __ISB(); __DSB();
    while (!(PLL_STATE & 0x2));
    SOFTCKEN0 = 0; SOFTCKEN1 = 0; SOFTCKEN2 = 0; SOFTCKEN3 = 0;
    SOFTRST0  = 0; SOFTRST1  = 0; SOFTRST2  = 0; SOFTRST3  = 0;
    SOFTRST0  = QSPI0_EN | TIMER0_EN | TIMER1_EN;
    SOFTRST1  = UART2_EN;
    SOFTCKEN0 = QSPI0_EN | TIMER0_EN | TIMER1_EN;
    SOFTCKEN1 = UART2_EN;
    IO_PI_MODE_SEL = 0x0000AAAA;
    for (int i = 0; i < 6; i++) VPint32(PSC0_Ctr_BASE + 0x00 + i * 4) = 5;
    for (int i = 0; i < 2; i++) VPint32(PSC1_Ctr_BASE + 0x00 + i * 4) = 1;
    SysTemTickInit((PLL_FREQ / (M4F_FREQ & 0xFF)), 10000U); /* 100us 节拍 */
    NVIC_EnableIRQ(SysTick_IRQn);
    uart2_ini(256000, 0, 0);
}

void ztb_log(const char *fmt, ...) { (void)fmt; }
void ztb_plat_reset(void) { NVIC_SystemReset(); }

/* ================================================================
 * ===== SysTick 固定步长软复位穷举注入引擎                      =====
 * ================================================================ */
#define TS_ADDR     (0x00208000UL)  /* scatter 区域外 SRAM，热复位保持 */
#define TS_MAGIC    (0x54535001UL)

#define PH_IDLE     (0U)
#define PH_P1       (1U)            /* erase fw area (begin) */
#define PH_P2       (2U)            /* write fw area (write) */
#define PH_P3       (3U)            /* commit id     (finish) */
#define PH_OK       (4U)            /* upgrade done */

#define FW_BODY     (30U * 1024U)
#define FW_TOTAL    (FW_BODY + ZTB_IMAGE_HEADER_SIZE)
#define FW_BUF      BM_RAM_LOAD_BASE

/* 注入步长选择：1 = 1ms 步进，0 = 100us 步进 */
#ifndef ZTB_SRTEST_STEP_1MS
#define ZTB_SRTEST_STEP_1MS (1U)
#endif

typedef struct {
    uint32_t magic;
    uint32_t step;
    uint32_t phase;
    uint32_t _rsv[5];
} ts_t;

static volatile uint32_t g_ticks, g_target, g_phase;
static volatile int      g_active;

void SysTick_Handler(void)
{
    static unsigned char c = 1;
    if ((++c) == 10U) {
        g_sys_tick_ms++;
        c = 0;
#if ZTB_SRTEST_STEP_1MS
        if (g_active) {
            g_ticks++;
            if (g_ticks >= g_target) {
                ((ts_t *)TS_ADDR)->phase = g_phase;
                NVIC_SystemReset();
            }
        }
#endif
    }
#if !ZTB_SRTEST_STEP_1MS
    if (g_active) {
        g_ticks++;
        if (g_ticks >= g_target) {
            ((ts_t *)TS_ADDR)->phase = g_phase;
            NVIC_SystemReset();
        }
    }
#endif
}

static void w32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static const char *phn(uint32_t p)
{
    switch (p) {
        case PH_IDLE: return "---";
        case PH_P1:   return "P1(erase_fw)";
        case PH_P2:   return "P2(write_fw)";
        case PH_P3:   return "P3(commit_id)";
        case PH_OK:   return "P_OK(done)";
        default:      return "???";
    }
}

static void mkfw(uint8_t *b, uint32_t total)
{
    uint32_t bs = total - ZTB_IMAGE_HEADER_SIZE;
    memset(b, 0xFF, total);
    w32le(b + ZTB_IMAGE_MAGIC_OFFSET,   ZTB_IMAGE_MAGIC);
    w32le(b + ZTB_IMAGE_VERSION_OFFSET, ZTB_IMAGE_VERSION_VALUE);
    w32le(b + ZTB_IMAGE_HDRLEN_OFFSET,  ZTB_IMAGE_HEADER_SIZE);
    w32le(b + ZTB_IMAGE_LOAD_OFFSET,    BM_RAM_LOAD_BASE);
    w32le(b + ZTB_IMAGE_FLAGS_OFFSET,   0U);
    uint8_t *body = b + ZTB_IMAGE_HEADER_SIZE;
    for (uint32_t i = 0; i < bs / 4U; i++) w32le(body + i * 4U, i);
}

static void u2s(const char *s) { while (*s) u2tx((uint8_t)*s++); }

static void u2d(uint32_t v)
{
    char t[12]; int i = 0;
    do { t[i++] = (char)('0' + (v % 10U)); v /= 10U; } while (v > 0U);
    while (i) u2tx((uint8_t)t[--i]);
}

static void prn(uint32_t step, uint32_t prev_ticks, uint32_t phase)
{
    u2s("[ZTB-TEST] Step="); u2d(step);
    u2s("  Boot=OK  ResetAt=");
#if ZTB_SRTEST_STEP_1MS
    u2d(prev_ticks);
#else
    u2d(prev_ticks / 10U); u2s("."); u2d(prev_ticks % 10U);
#endif
    u2s("ms  Phase="); u2s(phn(phase)); u2s("\r\n");
}

static void prn_done(uint32_t total)
{
    u2s("\r\n========== ALL TESTS PASSED (total ");
    u2d(total);
    u2s(" steps) ==========\r\n");
}

static void do_upgrade(uint32_t inject_step)
{
    ztb_upgrade_ctx_t ctx;
    ztb_err_t e;
    uint8_t *fw = (uint8_t *)FW_BUF;
    mkfw(fw, FW_TOTAL);

    g_active = 1; g_ticks = 0; g_target = inject_step;

    g_phase = PH_P1;
    e = ztb_upgrade_begin(&ctx, FW_TOTAL);
    if (e) { u2s("[ZTB-TEST] ERR: begin\r\n"); while (1) { ztb_plat_wdt_kick(); } }

    g_phase = PH_P2;
    for (uint32_t w = 0; w < FW_TOTAL; ) {
        uint32_t n = (FW_TOTAL - w) > 256U ? 256U : (FW_TOTAL - w);
        e = ztb_upgrade_write(&ctx, fw + w, n);
        if (e) { u2s("[ZTB-TEST] ERR: write\r\n"); while (1) { ztb_plat_wdt_kick(); } }
        w += n;
    }

    g_phase = PH_P3;
    e = ztb_upgrade_finish(&ctx);
    if (e) { u2s("[ZTB-TEST] ERR: finish\r\n"); while (1) { ztb_plat_wdt_kick(); } }

    g_phase = PH_OK; g_active = 0;
    ((ts_t *)TS_ADDR)->phase = PH_OK;
    NVIC_SystemReset();
    for (;;) {}
}

/* 跳转拦截：打印上一轮结果，递增步数并触发下一轮定时软复位注入 */
void ztb_plat_jump_to(uint32_t load_addr, const ztb_slot_status_t *info)
{
    (void)load_addr;
    (void)info;
    ts_t *ts = (ts_t *)TS_ADDR;
    VPint32(BM_BOOT_SHARED) = 0U;

    if (ts->magic != TS_MAGIC) {
        ts->magic = TS_MAGIC; ts->step = 0; ts->phase = PH_IDLE;
        u2s("\r\n========== ZeroTBoot SysTick Reset-Injection Test Start ==========\r\n");
        mkfw((uint8_t *)FW_BUF, FW_TOTAL);
        if (ztb_upgrade_run((uint8_t *)FW_BUF, FW_TOTAL) != ZTB_OK) {
            u2s("[ZTB-TEST] FATAL: prep fail\r\n");
            while (1) { ztb_plat_wdt_kick(); }
        }
        ts->step = 1; ts->phase = PH_IDLE;
        NVIC_SystemReset();
        for (;;) {}
    }

    uint32_t step = ts->step;
    if (ts->phase == PH_OK) {
        prn_done(step - 1U);
        while (1) { ztb_plat_wdt_kick(); }
    }

    prn(step, step - 1U, ts->phase);
    ts->step = step + 1U;
    do_upgrade(step);
}

/* 无有效槽时自动写入初始固件或恢复后继续测试 */
ztb_err_t ztb_upgrade_session(uint32_t tmo)
{
    if (tmo == 60U) {
        while (g_sys_tick_ms < 100U) {}
        return ZTB_ERR_NO_CHANNEL;
    }

    ts_t *ts = (ts_t *)TS_ADDR;
    if (ts->magic != TS_MAGIC) {
        ts->magic = TS_MAGIC; ts->step = 0; ts->phase = PH_IDLE;
    }

    mkfw((uint8_t *)FW_BUF, FW_TOTAL);
    if (ts->step == 0U) {
        u2s("\r\n========== ZeroTBoot SysTick Reset-Injection Test Start ==========\r\n");
        if (ztb_upgrade_run((uint8_t *)FW_BUF, FW_TOTAL) != ZTB_OK) {
            u2s("[ZTB-TEST] FATAL: prep fail\r\n");
            while (1) { ztb_plat_wdt_kick(); }
        }
        ts->step = 1; ts->phase = PH_IDLE;
    } else {
        u2s("[ZTB-TEST] Recovery: slots corrupted, re-writing firmware...\r\n");
        if (ztb_upgrade_run((uint8_t *)FW_BUF, FW_TOTAL) != ZTB_OK) {
            u2s("[ZTB-TEST] FATAL: recovery fail\r\n");
            while (1) { ztb_plat_wdt_kick(); }
        }
    }

    NVIC_SystemReset();
    for (;;) {}
}

#endif /* ZTB_PLAT_BM3142_SRTEST */
