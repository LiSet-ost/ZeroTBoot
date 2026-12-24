/**
 * BM3142 (M4) 平台移植层 —— 硬件驱动 + 升级协议（单文件合一）
 *
 * 将 Keil 工程（pri_test_M4_bootloader）已实现的底层驱动
 * 封装为 ZeroTBoot 的 ztb_plat_* 抽象接口，逻辑层零改动。
 *
 * 本文件包含两部分：
 *   1) 平台 HAL 层：QSPI Flash / UART2 收发 / RAM / 跳转 / 复位 / hw_init / log
 *   2) 协议层：ztb_upgrade_session 升级会话（兼容 Keil 上位机协议）
 *
 * 真机配置：
 *   -DZTB_PLAT_BM3142                 启用本平台（与 PC 模拟 ztb_flash_port.c 二选一）
 *   修改本文件下方 ztb_slot_layouts[] 手写表：每槽 id_base/fw_base/ec_base 按实际 Flash 地址填写
 *   （三区基址必须为 erase_min=4KB 整数倍，基座 begin 时校验，不满足拒绝升级）
 *
 * 依赖的 Keil 文件：address.h（寄存器）、qspiflash.c（QSPI 驱动）。
 * 注意：真机工程中只编译本文件 + 逻辑层，不要编译 ztb_flash_port.c。
 */
#include "ztb_config.h"
#include <string.h>

#if defined(ZTB_PLAT_BM3142)

/* ============ Keil 工程硬件接口（extern 自既有驱动） ============ */
typedef unsigned int INT32U;

extern INT32U EraseSE(INT32U address);                              /* 4KB 扇区擦除 */
extern INT32U EraseBE(INT32U address);                              /* 64KB 块擦除 */
extern INT32U Qpp2(INT32U clk_freq, INT32U address, INT32U *pdata, INT32U wr_num); /* 页写(256B=64字) */
extern void   Fast_Qread2(INT32U p7_0, INT32U clk_freq, INT32U address,
                          INT32U *pdata, INT32U rd_num);            /* 读 */
extern void   __BLANDREMAP(INT32U remap, INT32U runadr);            /* RAM 重映射跳转 */
extern volatile uint32_t g_sys_tick_ms;                             /* 系统毫秒计数器（由 Keil 工程定时器中断递增） */

/* QSPI 时钟（Keil 工程值，按实际调整） */
#ifndef ZTB_BM3142_QSPI_CLK
#define ZTB_BM3142_QSPI_CLK     (4U)
#endif
/* 固件可加载 RAM 范围（Keil 工程：固件运行地址 0x210000，RAM 顶 0x240000）。
 *   RAM_LOAD_BASE = 固件链接地址，也是打包镜像头时写入的 load_addr；
 *   RAM_LOAD_SIZE = 固件本体可用加载空间（基座据此校验 load_addr 合法性）。
 * bootloader 自身占用：RO 0x200000~0x208000，RW 0x234000~0x240000。 */
#ifndef ZTB_BM3142_RAM_LOAD_BASE
#define ZTB_BM3142_RAM_LOAD_BASE    (0x00210000UL)
#endif
#ifndef ZTB_BM3142_RAM_LOAD_SIZE
#define ZTB_BM3142_RAM_LOAD_SIZE    (0x00030000UL)   /* 192KB：0x210000 ~ 0x240000 */
#endif
/* QSPI 页大小 = 一个 Qpp2 事务的最大写入字节数 */
#define ZTB_BM3142_PAGE_SIZE    (256U)
/* Flash 几何（供 ztb_plat_flash_geometry 返回，基座据此自行规划对齐与擦除）：
 * 最小擦除 4KB 扇区 / 最大擦除 64KB 块 / 最小写单位 4B（Qpp2 按字编程） */
#define ZTB_BM3142_ERASE_MIN    (4096U)
#define ZTB_BM3142_ERASE_MAX    (64U * 1024U)
#define ZTB_BM3142_WRITE_ALIGN  (4U)
/* Flash 物理可访问区（供 RMW 边界校验，消除 A1 尾部越界读/写回）。
 * 统一偏移域标准：所有 Flash 原语 addr 为芯片片内偏移（0 起），base 恒 0。
 * 已确认 Keil 驱动 EraseSE/Qpp2/Fast_Qread2 的 address 参数即为片内偏移
 * （0 起，非 XIP 芯片命令地址域），原语直接透传，无需任何换算。
 * 大小按 QSPI Flash 物理容量（≥1MB）给足，远大于布局末尾 0xBA000。
 * 真机若实际容量不同，改此处即可，逻辑层零改动。 */
#ifndef ZTB_BM3142_FLASH_BASE
#define ZTB_BM3142_FLASH_BASE   (0x00000000UL)
#endif
#ifndef ZTB_BM3142_FLASH_SIZE
#define ZTB_BM3142_FLASH_SIZE   (0x00100000UL)   /* 1MB：片内 0 ~ 0x100000 */
#endif

/* ztb_plat_ram_write/read 使用基座弱默认（含 bounds 检查 + memcpy），无需本平台实现。 */

/* 启动共享区：位于 bootloader RW 区末尾，温复位保持。
 * 地址须在链接脚本中预留（不得与栈/堆重叠）。 */
#ifndef ZTB_BM3142_BOOT_SHARED_ADDR
#define ZTB_BM3142_BOOT_SHARED_ADDR (0x0023FFC0U) /* bootloader RW 区末 64B */
#endif

ztb_boot_shared_t *ztb_plat_boot_shared(void)
{
    return (ztb_boot_shared_t *)ZTB_BM3142_BOOT_SHARED_ADDR;
}

/* ============ 真机分区布局表（片内偏移域，0 起） ============
 * 每槽三项：标识区 / 固件区 / 擦除计数区，地址为片内偏移（驱动确认的芯片命令地址域）。
 * 每槽 248KB 连续：id 4K + fw 240K + ec 4K（原 0x100000 起为映射地址假设，已减基址）。
 * 修改分区 = 改这张表 + 调整 ZTB_SLOT_COUNT，逻辑层零改动。 */
const ztb_slot_layout_t ztb_slot_layouts[ZTB_SLOT_COUNT] = {
    { 0x00000000U, 0x00001000U, 0x0003D000U },  /* 槽0 */
    { 0x0003E000U, 0x0003F000U, 0x0007B000U },  /* 槽1 */
    { 0x0007C000U, 0x0007D000U, 0x000B9000U },  /* 槽2 */
};

/* ============ RAM 访问 ============ */
void ztb_plat_ram_layout(uint32_t *base, uint32_t *size)
{
    *base = ZTB_BM3142_RAM_LOAD_BASE;
    *size = ZTB_BM3142_RAM_LOAD_SIZE;
}

/* ============ QSPI Flash 原语与几何（对齐/擦除策略由基座负责） ============ */
ztb_err_t ztb_plat_flash_geometry(ztb_flash_geometry_t *geo)
{
    if (geo == NULL) return ZTB_ERR_PARAM;
    geo->erase_min   = ZTB_BM3142_ERASE_MIN;
    geo->erase_max   = ZTB_BM3142_ERASE_MAX;
    geo->write_align = ZTB_BM3142_WRITE_ALIGN;
    geo->write_limit = ZTB_BM3142_PAGE_SIZE;     /* Qpp2 单次最多 256B（页上限） */
    geo->read_align  = ZTB_BM3142_WRITE_ALIGN;   /* QSPI 读须字对齐 */
    geo->read_limit  = ZTB_BM3142_PAGE_SIZE;     /* 单次最多读 256B */
    geo->flash_base  = ZTB_BM3142_FLASH_BASE;    /* 偏移域恒 0 */
    geo->flash_size  = ZTB_BM3142_FLASH_SIZE;
    return ZTB_OK;
}

/* ============ UART2 收发（Keil 工程寄存器） ============ */
#include "include.h"            /* BM3142 寄存器定义，来自 Keil 工程 */

static void uart2_tx_byte(uint8_t ch)
{
    while (((UART2_STATUS >> 8) & 0x7F) < 64);  /* 等 TX FIFO 可写 */
    UART2_DATA_TX = ch;
}

ztb_err_t ztb_plat_send(const uint8_t *buf, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++)
        uart2_tx_byte(buf[i]);
    return ZTB_OK;
}

/* 轮询接收，超时返回实际收到字节数（0 表示超时/无数据）。
 * 超时基于 g_sys_tick_ms（由 Keil 工程定时器中断递增，单位 ms）。
 * tmo_ms=0 为非阻塞模式。 */
uint32_t ztb_plat_recv(uint8_t *buf, uint32_t len, uint32_t tmo_ms)
{
    uint32_t got = 0;
    uint32_t t0 = g_sys_tick_ms;
    for (;;) {
        if ((UART2_STATUS & 0x7F) != 0) {
            buf[got++] = (uint8_t)(UART2_DATA_RX & 0xFF);
            if (got >= len) break;
            continue;
        }
        if (tmo_ms == 0) break;                    /* 非阻塞：无数据立刻返回 */
        if (g_sys_tick_ms - t0 >= tmo_ms) break;   /* 超时 */
    }
    return got;
}

/* 擦单个擦除块（原语）：size 只允许 erase_min(4KB) 或 erase_max(64KB)，addr 须对齐。
 * 擦哪些块、用哪档粒度由基座 ztb_flash_erase_range() 规划；喂狗也在基座循环里。 */
ztb_err_t ztb_plat_flash_erase_block(uint32_t addr, uint32_t size)
{
    if ((addr % size) != 0U ||
        (size != ZTB_BM3142_ERASE_MIN && size != ZTB_BM3142_ERASE_MAX))
        return ZTB_ERR_PARAM;

    /* addr 为片内偏移，与驱动 EraseSE/EraseBE 的 address 参数同域，直接透传 */
    INT32U r = (size == ZTB_BM3142_ERASE_MAX) ? EraseBE(addr) : EraseSE(addr);
    if (r != 1)
        return ZTB_ERR_FLASH_ERASE;
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_write(uint32_t addr, const uint8_t *data, uint32_t len)
{
    /* 严格对齐原语：基座 ztb_flash_write_aligned 保证 addr/len 均为 write_align 整数倍，
     * 且 len 不超过 write_limit、不跨页边界。addr 为片内偏移，与驱动 Qpp2 同域，直接透传 */
    if ((addr % ZTB_BM3142_WRITE_ALIGN) || (len % ZTB_BM3142_WRITE_ALIGN))
        return ZTB_ERR_PARAM;
    static INT32U align[ZTB_BM3142_PAGE_SIZE / 4];
    memcpy(align, data, len);
    if (Qpp2(ZTB_BM3142_QSPI_CLK, (INT32U)addr, align,
             (INT32U)(len / ZTB_BM3142_WRITE_ALIGN)) != 0)
        return ZTB_ERR_FLASH_WRITE;
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    /* 严格对齐原语：基座 ztb_flash_read_aligned 保证 addr/len 均为 read_align 整数倍，
     * 且 len 不超过 read_limit。addr 为片内偏移，与驱动 Fast_Qread2 同域，直接透传 */
    static INT32U align[ZTB_BM3142_PAGE_SIZE / 4];
    uint32_t off = 0;
    while (off < len) {
        uint32_t n = (len - off) > sizeof(align) ? sizeof(align) : (len - off);
        Fast_Qread2(0, ZTB_BM3142_QSPI_CLK, (INT32U)(addr + off), align,
                    (INT32U)(n / ZTB_BM3142_WRITE_ALIGN));
        memcpy(buf + off, align, n);
        off += n;
        ztb_plat_wdt_kick();
    }
    return ZTB_OK;
}



/* ============ 硬件初始化与日志（本平台实现，main 只调用） ============
 * Keil 工程初始化函数（按实际工程调整，缺失则注释掉对应行）：
 *   M4F_FREQ / SOFTCKEN / uart0_ini —— 主频与调试串口
 *   set_timer0                         —— 毫秒 tick（ztb_plat_recv 超时基准）
 *   QSPI 引脚/时钟初始化                —— EraseSE/Qpp2 调用前必须完成（TODO） */
#include <stdio.h>
#include <stdarg.h>

//初始化SYSTICK系统中断，配置中断触发频率
void SysTemTickInit(uint32_t CPUFRQ, uint32_t taskctxfrq){
	SysTick->CTRL|=1<<2;					//SYSTICK使用内核时钟源,同CPU同频率	 
	SysTick->CTRL|=1<<1;   					//开启SYSTICK中断
	SysTick->LOAD=(CPUFRQ/taskctxfrq); 					//每1/delay_ostickspersec秒中断一次	
	SysTick->CTRL|=1<<0;   					//开启SYSTICK    
}

void uart2_ini(INT32U baud, INT32U setup, INT32U inten){
  UART2_BAUD      = 1.0f*PLL_FREQ/UART_FREQ/16/baud+0.5f;
  UART2_SETUP     = setup;
  UART2_INT_EN    = inten;
}

// 通过uart0发送字符
void uart2_printf(char *p){
	while(*p!='\0'){
		while(((UART2_STATUS>>8)&0x7F)<64);
		UART2_DATA_TX = *p;
		p++;
	}
}

void SysTick_Handler(void){
    static unsigned char i = 1;
    if((++i)==10){
        g_sys_tick_ms++;
        i=0;
    } 															
}

void Read_EmptyUart2Fifo(void){
	volatile unsigned int read_data;
	int i=0;
	for(i=0;i<64;i++)
		read_data = UART2_DATA_RX;
}

void ztb_plat_hw_init(void)
{
	int i=0;
	
  M4F_FREQ  = 0x0102;
	__ISB();
	__DSB();
	while(!(PLL_STATE&0x2));
	while(!(PLL_STATE&0x2));
	UART_FREQ = 0x2;
	__ISB();
	__DSB();
	PRH_FREQ = 0x2;
	__ISB();
	__DSB();
	MPLL_FREQ = 0x5;
	__ISB();
	__DSB();
	while(!(PLL_STATE&0x2));
	MPLL_FREQ = 0x5;
	__ISB();
	__DSB();
	while(!(PLL_STATE&0x2));
	
	// close all prh
	SOFTCKEN0  = 0x0;
	SOFTCKEN1  = 0x0;
	SOFTCKEN2  = 0x0;
	SOFTCKEN3  = 0x0;

	SOFTRST0   = 0x0;
	SOFTRST1   = 0x0;
	SOFTRST2   = 0x0;
	SOFTRST3   = 0x0;
 
  // open UART0/QSPI0/TIMER0/TIMER1
	SOFTRST0  = QSPI0_EN | TIMER0_EN | TIMER1_EN;
	SOFTRST1  = UART2_EN;
	
	SOFTCKEN0 = QSPI0_EN | TIMER0_EN | TIMER1_EN;
	SOFTCKEN1 = UART2_EN;
	
	IO_PI_MODE_SEL = 0x0000AAAA;
	
//VPint32(0x39000000)=0x1;
	 
	for(i=0;i<6;i++){
		VPint32(PSC0_Ctr_BASE+0x00+i*4)=5;
  }

	for(i=0;i<2;i++){
		VPint32(PSC1_Ctr_BASE+0x00+i*4)=1;
  }
	
	SysTemTickInit((PLL_FREQ/(M4F_FREQ&0xFF)),10000/*delay_ostickspersec*/);
	NVIC_EnableIRQ(SysTick_IRQn);
	
	uart2_ini(256000, 0, 0);
	
}

#if 0
void ztb_log(const char *fmt, ...)
{
    char buf[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    uart2_printf(buf);
}
#else

void ztb_log(const char *fmt, ...){
	
}

#endif
/* ============ 跳转到固件 ============
 * 基座已完成 槽校验 + fw_crc 校验（边搬边算）+ Flash→RAM 拷贝 + 可选 RAM 二次校验
 * （宏 ZTB_BOOT_VERIFY_RAM_COPY 控制），此处只执行"怎么跳"：
 * 与 Keil 工程 load_and_cac_firmware 一致 —— RAM 重映射到 0 后由固件启动代码接管。
 * load_addr 由基座从标识区读出后传入，平台不再反查任何布局信息。 */
void ztb_plat_jump_to(uint32_t load_addr, const ztb_slot_status_t *info)
{
    (void)info;
    __BLANDREMAP(1, (INT32U)load_addr);
    for (;;) {}                 /* 不应返回 */
}

/* ============ 软复位 ============
 * 升级完成后由 main 调用，让启动决策重新执行并选中新固件。
 * 直接写 AIRCR（等价 NVIC_SystemReset，不依赖 core_cm4.h 头文件路径）。 */
void ztb_plat_reset(void)
{
			NVIC_SystemReset();
//    volatile uint32_t *aircr = (volatile uint32_t *)0xE000ED0CUL;
//    *aircr = 0x05FA0004UL;   /* VECTKEY=0x05FA, SYSRESETREQ=1 */
//    for (;;) {}              /* 不应返回 */
}

/* ztb_plat_wdt_kick 使用基座弱空默认，无需本平台实现 */

/* ============ 升级协议层（兼容 Keil 上位机，基座零改动） ============ */

/* 协议常量（产品自定义） */
#define ZTB_PROTO_CMD_LEN       (12U)   /* 命令帧长："P"+"A/M"+"ADDR(4B)"+"SIZE(4B)"+"\r\n" */
#define ZTB_PROTO_CMD_P         'P'     /* 命令起始符 */
#define ZTB_PROTO_CMD_A53       'A'     /* 升级 A53 固件 */
#define ZTB_PROTO_CMD_M4        'M'     /* 升级 M4 固件 */
#define ZTB_PROTO_RESP_OK       "GETCMDOK"   /* 命令确认 */
#define ZTB_PROTO_PACK_PREFIX   "PACK"       /* 数据段流控前缀 */
#define ZTB_PROTO_PACK_SIZE     (256U * 12U) /* 每包固件字节数（12×256 = 3072 B） */
#define ZTB_PROTO_RECV_TIMEOUT  (3000U)      /* 单包接收超时 ms */
#define ZTB_PROTO_PACK_RETRY_MAX (3U)        /* 单包接收超时重传上限 */

/* 解析后的一条升级命令 */
typedef struct {
    uint8_t  cmd_type;      /* ZTB_PROTO_CMD_A53 / ZTB_PROTO_CMD_M4 */
    uint32_t addr;          /* 上位机指定目标地址（可忽略，槽由基座内部决策） */
    uint32_t fw_len;        /* 固件总长度 */
} ztb_upgrade_cmd_t;

/* 接收并解析一条升级命令帧。
 * 帧格式（兼容既有上位机）：'P' + 'A'/'M' + 4B 目标地址 + 4B 固件长度 + "\r\n"
 * 先做起始符对齐（丢垃圾字节直到 'P'），再收 12 字节整帧。 */
static ztb_err_t cmd_recv(ztb_upgrade_cmd_t *cmd, uint32_t timeout_ms)
{
    uint8_t f[ZTB_PROTO_CMD_LEN];
    uint32_t got = 0, waited = 0;
    const uint32_t step = 2;   /* 轮询步长，兼顾喂狗 */

    if (cmd == NULL) return ZTB_ERR_PARAM;

    /* 阶段1：对齐到 'P' */
    for (;;) {
        uint8_t b;
        uint32_t n = ztb_plat_recv(&b, 1, step);
        if (n == 1) {
            if (b == ZTB_PROTO_CMD_P) break;
            continue;
        }
        waited += step;
        if (waited >= timeout_ms) return ZTB_ERR_NO_CHANNEL;
        ztb_plat_wdt_kick();
    }

    /* 阶段2：收完整 12 字节帧 */
    f[0] = ZTB_PROTO_CMD_P;
    while (got < ZTB_PROTO_CMD_LEN - 1) {
        uint32_t n = ztb_plat_recv(&f[1 + got], ZTB_PROTO_CMD_LEN - 1 - got, step);
        if (n > 0) { got += n; waited = 0; continue; }
        waited += step;
        if (waited >= timeout_ms) return ZTB_ERR_NO_CHANNEL;
        ztb_plat_wdt_kick();
    }

    /* 解析：命令类型 + 地址(大端) + 长度(大端) + 结尾 \r\n */
    if (f[1] != ZTB_PROTO_CMD_A53 && f[1] != ZTB_PROTO_CMD_M4)
        return ZTB_ERR_PARAM;
    if (f[10] != '\r' || f[11] != '\n')
        return ZTB_ERR_PARAM;

    cmd->cmd_type = f[1];
    cmd->addr     = ((uint32_t)f[2] << 24) | ((uint32_t)f[3] << 16) |
                    ((uint32_t)f[4] << 8)  | (uint32_t)f[5];
    cmd->fw_len   = ((uint32_t)f[6] << 24) | ((uint32_t)f[7] << 16) |
                    ((uint32_t)f[8] << 8)  | (uint32_t)f[9];

    if (cmd->fw_len == 0 || cmd->fw_len > ZTB_FW_AREA_SIZE)
        return ZTB_ERR_PARAM;

    /* 应答命令确认 */
    ztb_plat_send((const uint8_t *)ZTB_PROTO_RESP_OK, sizeof(ZTB_PROTO_RESP_OK) - 1);
    return ZTB_OK;
}

/* 发送数据段流控前缀：上位机依赖该序号确认分帧同步 */
static ztb_err_t pack_send(uint32_t pack_no)
{
    uint8_t f[8];
    f[0] = ZTB_PROTO_PACK_PREFIX[0]; f[1] = ZTB_PROTO_PACK_PREFIX[1];
    f[2] = ZTB_PROTO_PACK_PREFIX[2]; f[3] = ZTB_PROTO_PACK_PREFIX[3];
    f[4] = (uint8_t)(pack_no >> 24);
    f[5] = (uint8_t)(pack_no >> 16);
    f[6] = (uint8_t)(pack_no >> 8);
    f[7] = (uint8_t)(pack_no);
    return ztb_plat_send(f, sizeof(f));
}

/* 纯接收一包固件到调用方 buf（只处理协议，不碰 Flash）。
 * expect_len = 本包应含字节数（最后一块可能不满整包）。
 * 接收超时 → 重发同序号 PACK 请求上位机重传本包；
 * 超过 ZTB_PROTO_PACK_RETRY_MAX 次仍未收齐 → 返回 ZTB_ERR_NO_CHANNEL。
 * buf 归属会话层，本函数无状态、无 ctx 依赖。 */
static ztb_err_t pk_recv(uint8_t *buf, uint32_t pack_no, uint32_t expect_len)
{
    const uint32_t step = 10;
    uint32_t retry = 0;
    ztb_err_t err;
    uint32_t got = 0, waited = 0;
    uint8_t b;
    uint32_t n, i;
retry_pack:
    err = pack_send(pack_no);
    if (err) return err;

    while (got < expect_len) {
        n = ztb_plat_recv(buf + got, expect_len - got, step);
        if (n > 0) { got += n; waited = 0; continue; }
        waited += step;
        if (waited >= ZTB_PROTO_RECV_TIMEOUT) {
            if (++retry > ZTB_PROTO_PACK_RETRY_MAX)
                return ZTB_ERR_NO_CHANNEL;
            ztb_log("[ztb] pack %u recv timeout, request retransmit (%u/%u)\n",
                    (unsigned)pack_no, (unsigned)retry,
                    (unsigned)ZTB_PROTO_PACK_RETRY_MAX);
            /* 清空通道残留字节 */
            for (i = 0; i < 512U && ztb_plat_recv(&b, 1, 1) == 1U; i++) { }
            goto retry_pack;
        }
        ztb_plat_wdt_kick();
    }
    return ZTB_OK;
}

/* 完整升级会话（阻塞）：命令 → begin → 按包接收/存储 → finish → 应答。
 * 目标槽由基座内部决策（无效槽优先 / seq 最小），命令中的地址仅作兼容记录。 */
ztb_err_t ztb_upgrade_session(uint32_t timeout_ms)
{
    static uint8_t buf[ZTB_PROTO_PACK_SIZE];   /* 收包缓冲归属会话层 */
    ztb_upgrade_cmd_t cmd;
    ztb_upgrade_ctx_t ctx;
    ztb_err_t err;
    uint32_t remain, pack_no = 0;

    err = cmd_recv(&cmd, timeout_ms);
    if (err) return err;
		
		// read empty uart2 rxfifo
		Read_EmptyUart2Fifo();
    
		err = ztb_upgrade_begin(&ctx, cmd.fw_len);
    if (err) return err;

    remain = cmd.fw_len;
    while (remain > 0) {
        uint32_t n = remain > ZTB_PROTO_PACK_SIZE ? ZTB_PROTO_PACK_SIZE : remain;
        err = pk_recv(buf, pack_no, n);
        if (err) { ztb_upgrade_abort(&ctx); return err; }
        /* 整包直传：对齐/拆页由基座 ztb_flash_write_aligned 兜底，port 只管协议 */
        err = ztb_upgrade_write(&ctx, buf, n);
        if (err) { ztb_upgrade_abort(&ctx); return err; }
        ztb_plat_wdt_kick();
        pack_no++;
        remain -= n;
    }

    err = ztb_upgrade_finish(&ctx);
    if (err) { ztb_upgrade_abort(&ctx); return err; }

    ztb_plat_send((const uint8_t *)"OK\r\n", 4);
    return ZTB_OK;
}

#endif /* ZTB_PLAT_BM3142 */
