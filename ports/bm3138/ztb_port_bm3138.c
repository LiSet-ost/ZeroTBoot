/**
 * BM3138 (CM7) 平台移植层 —— 从 BM3142 适配
 * 
 * 关键差异：
 *   SOFTRST->SOFTREST, SOFTCKEN->CLKEN, M4F_FREQ->CPU_FREQ/BUS_FREQ
 *   QSPI Flash@0x00100000 -> 内部Flash@0x10000000(inflash.c), CM4->CM7
 */
#include "ztb_config.h"
#include "include.h"
#include <string.h>
#if defined(ZTB_PLAT_BM3138)

typedef unsigned int INT32U;
extern void   Flash_erase1KB(INT32U adr);          /* adr=扇区号(0..N)，擦除FLASH_BASE+adr*1KB */
extern void   Flash_Write(INT32U adr, INT32U *ptx); /* adr=字节地址，一次写4个INT32U(16B) */
volatile uint32_t g_sys_tick_ms;

/* ==== 平台参数 ==== */
#define BM3138_ERASE_MIN    (1024U)      /* 内部Flash擦除粒度 1KB, 见 inflash.c Flash_erase1KB */
#define BM3138_ERASE_MAX    (1024U)      /* 无大块擦除，退化为最小粒度 */
#define BM3138_WRITE_ALIGN  (16U)   /* Flash_Write 一次写4个INT32U=16B，硬件原子单元 */
#define BM3138_PAGE_SIZE    (256U)
#define BM3138_FLASH_BASE   (0x10000000UL) /* 内部Flash 数据区基址；升级代码已搬SRAM，仅作被编程载体 */
#define BM3138_FLASH_SIZE   (0x00100000UL)   /* 1M，按实际调整 */
#define BM3138_RAM_BASE     (0x20000000UL)
#define BM3138_RAM_SIZE     (0x00040000UL)   /* 256KB */
#define BM3138_BOOT_SHARED  (0x2003FFC0U)

/* 外设使能位（基于IRQ编号映射到CLKEN1/SOFTREST1位，请按数据手册验证） */
#define BM3138_EN_TIMER0    (1U << 2)
#define BM3138_EN_TIMER1    (1U << 3)
#define BM3138_EN_UART0     (1U << 10)
#define BM3138_EN_UART1     (1U << 11)
#define BM3138_EN_UART2     (1U << 12)
#define BM3138_EN_FLASH     (1U << 1)     /* FFT/Flash */

/* ==== 共享区 ==== */
ztb_boot_shared_t *ztb_plat_boot_shared(void) {
    return (ztb_boot_shared_t *)BM3138_BOOT_SHARED;
}

/* ==== 分区布局表（片内偏移域，0 起；每槽: id 4KB + fw 64KB + ec 4KB = 72KB, 全部1KB对齐） ==== */
const ztb_slot_layout_t ztb_slot_layouts[ZTB_SLOT_COUNT] = {
    { 0x00010000U, 0x00020000U, 0x00011000U },  /* 槽0: ec=0x11000+64KB */
    { 0x00012000U, 0x00030000U, 0x00013000U },  /* 槽1: 紧接槽0 */
    { 0x00014000U, 0x00040000U, 0x00015000U },  /* 槽2: 紧接槽1 */
};

void ztb_plat_ram_layout(uint32_t *base, uint32_t *size) {
    *base = BM3138_RAM_BASE; *size = BM3138_RAM_SIZE;
}

/* ==== Flash 原语 ==== */
ztb_err_t ztb_plat_flash_geometry(ztb_flash_geometry_t *geo) {
    if (!geo) return ZTB_ERR_PARAM;
    geo->erase_min=BM3138_ERASE_MIN; geo->erase_max=BM3138_ERASE_MAX;
    geo->write_align=BM3138_WRITE_ALIGN; geo->write_limit=BM3138_WRITE_ALIGN; /* 固定单元：只接受16B */
    geo->read_align=BM3138_WRITE_ALIGN; geo->read_limit=BM3138_PAGE_SIZE;
    geo->flash_base=0; geo->flash_size=BM3138_FLASH_SIZE;   /* 偏移域：base 恒 0 */
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_erase_block(uint32_t addr, uint32_t size) {
    if ((addr%size)||(size!=BM3138_ERASE_MIN)) return ZTB_ERR_PARAM;
    /* 偏移域：addr 即片内偏移，sector = addr / 1024 */
    Flash_erase1KB((INT32U)(addr / 1024U));
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_write(uint32_t addr, const uint8_t *data, uint32_t len) {
    /* 单次原子原语：只写一个16B单元(Flash_Write一次4×INT32U)。
     * len!=16 直接拒绝（基座经 write_limit=16 保证只传16B，此拒绝仅为防御）。
     * 补齐(RMW/0xFF)是基座 ztb_flash_write_aligned 的职责，平台零容错。 */
    if (len!=BM3138_WRITE_ALIGN) return ZTB_ERR_PARAM;
    if (addr%BM3138_WRITE_ALIGN) return ZTB_ERR_PARAM;
    INT32U buf[4];
    memcpy(buf, data, BM3138_WRITE_ALIGN);   /* 拷贝保证4B对齐，防未对齐访问 */
    Flash_Write((INT32U)(BM3138_FLASH_BASE + addr), buf);   /* XIP：偏移 + 映射基址 */
    ztb_plat_wdt_kick();
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_read(uint32_t addr, uint8_t *buf, uint32_t len) {
    /* 内部Flash内存映射，升级代码已搬SRAM，直接VPint32读数据，无需FlashRead */
    for(uint32_t i=0;i<len;i+=4){
        uint32_t n=(len-i)>=4U?4U:(len-i);
        INT32U v=VPint32((INT32U)(BM3138_FLASH_BASE + addr + i));
        for(uint32_t j=0;j<n;j++) buf[i+j]=(uint8_t)(v>>(j*8));
        ztb_plat_wdt_kick();
    }
    return ZTB_OK;
}

/* ==== UART0 收发 ==== */
#include "include.h"
static void u0tx(uint8_t ch){
    while(((UART0->STATUS>>8)&0x7F)<64);
    UART0->DATA=ch;
}
ztb_err_t ztb_plat_send(const uint8_t *b,uint32_t n){
    for(uint32_t i=0;i<n;i++) u0tx(b[i]); return ZTB_OK;
}
uint32_t ztb_plat_recv(uint8_t *b,uint32_t n,uint32_t tmo){
    uint32_t g=0,t0=g_sys_tick_ms;
    for(;;){
        if(UART0->STATUS&0x7F){b[g++]=(uint8_t)UART0->DATA; if(g>=n)break; continue;}
        if(!tmo)break; if(g_sys_tick_ms-t0>=tmo)break;
    } return g;
}

/* ==== 硬件初始化 ==== */
#include <stdio.h>
#include <stdarg.h>

void SysTemTickInit(uint32_t cpu,uint32_t freq){
    SysTick->CTRL|=1<<2; SysTick->CTRL|=1<<1;
    SysTick->LOAD=cpu/freq; SysTick->CTRL|=1<<0;
}
void uart0_ini(INT32U baud,INT32U setup,INT32U inten){
		PAD16_REUSE = 0x0;
		PAD17_REUSE = 0x0;
	
    UART0->BOUDRATE=(INT32U)(1.0f*FRQ_PLLOUT/UART_FREQ/16/baud+0.5f);
    UART0->SETUP=setup; UART0->INTEN=inten;
}
void uart0_printf(char *p){
    while(*p){while(((UART0->STATUS>>8)&0x7F)<64);UART0->DATA=*p++;}
}
void SysTick_Handler(void){
    static unsigned char c=1;
    if((++c)==10){g_sys_tick_ms++;c=0;}
}
void Read_EmptyUart0Fifo(void){
    volatile unsigned int d;
    for(int i=0;i<64;i++) d=UART0->DATA;
}
extern void Hw_Init(void);
#include "gpio.h"
#include "inflash.h"
void ztb_plat_hw_init(void){
    /* BM3138 时钟: PLL=500MHz, CPU_FREQ/BUS_FREQ 分频 */
    Hw_Init();

    SysTemTickInit((FRQ_PLLOUT/(CPU_FREQ&0xFF)),10000);
    NVIC_EnableIRQ(SysTick_IRQn);
	
		GPIO_SoftReset(1);
		GPIO_Init(2, GPIO_OUTPUT, GPIO_INPFILT0, GPIO_OUTCTRRS, 0, 0);			// uart1->tx   M1
		GPIO_Init(3, GPIO_OUTPUT, GPIO_INPFILT0, GPIO_OUTCTRRS, 0, 0);			// uart1->tx   M1
		Flash_Init();
	
    uart0_ini(256000,0,0);
}

/* ==== 日志 ==== */
#if 0
void ztb_log(const char *fmt,...){
    char buf[128]; va_list ap; va_start(ap,fmt);
    vsnprintf(buf,sizeof(buf),fmt,ap); va_end(ap); uart0_printf(buf);
}
#else
void ztb_log(const char *fmt,...){(void)fmt;}
#endif

/* ==== 跳转（BM3138 固件搬移至SRAM执行，跳转到SRAM固件入口） ==== */
void ztb_plat_jump_to(uint32_t load_addr, const ztb_slot_status_t *info){
    (void)info;
    uint32_t stack_ptr=*(volatile uint32_t*)load_addr;
    uint32_t reset_handler=*(volatile uint32_t*)(load_addr+4);
    __set_MSP(stack_ptr);
    ((void(*)(void))reset_handler)();
    for(;;){}
}

/* ==== 软复位 ==== */
void ztb_plat_reset(void){ NVIC_SystemReset(); }

/* ==============================================================
 * ==== 升级协议层（兼容上位机，UART0通道）                     ====
 * ============================================================ */
#define CMD_LEN       (12U)
#define CMD_P         'P'
#define CMD_A53       'A'
#define CMD_M4        'M'
#define RESP_OK       "GETCMDOK"
#define PACK_PREFIX   "PACK"
#define PACK_SIZE     (256U*12U)
#define RECV_TIMEOUT  (3000U)
#define PACK_RETRY    (3U)

typedef struct { uint8_t ct; uint32_t addr; uint32_t len; } up_cmd_t;

static ztb_err_t cmd_recv(up_cmd_t *c,uint32_t tmo){
    uint8_t f[CMD_LEN]; uint32_t g=0,w=0; const uint32_t s=2;
    if(!c) return ZTB_ERR_PARAM;
    for(;;){uint8_t b;
        if(ztb_plat_recv(&b,1,s)==1&&b==CMD_P)break;
        if((w+=s)>=tmo) return ZTB_ERR_NO_CHANNEL; ztb_plat_wdt_kick();}
    f[0]=CMD_P;
    while(g<CMD_LEN-1){uint32_t n=ztb_plat_recv(&f[1+g],CMD_LEN-1-g,s);
        if(n>0){g+=n;w=0;continue;}
        if((w+=s)>=tmo) return ZTB_ERR_NO_CHANNEL; ztb_plat_wdt_kick();}
    if(f[1]!=CMD_A53&&f[1]!=CMD_M4) return ZTB_ERR_PARAM;
    if(f[10]!='\r'||f[11]!='\n') return ZTB_ERR_PARAM;
    c->ct=f[1]; c->addr=(uint32_t)f[2]<<24|(uint32_t)f[3]<<16|(uint32_t)f[4]<<8|f[5];
    c->len=(uint32_t)f[6]<<24|(uint32_t)f[7]<<16|(uint32_t)f[8]<<8|f[9];
    if(!c->len||c->len>ZTB_FW_AREA_SIZE) return ZTB_ERR_PARAM;
    ztb_plat_send((const uint8_t*)RESP_OK,sizeof(RESP_OK)-1);
    return ZTB_OK;
}

static ztb_err_t pk_send(uint32_t no){
    uint8_t f[8]={PACK_PREFIX[0],PACK_PREFIX[1],PACK_PREFIX[2],PACK_PREFIX[3],
        (uint8_t)(no>>24),(uint8_t)(no>>16),(uint8_t)(no>>8),(uint8_t)no};
    return ztb_plat_send(f,8);
}

/* 纯接收：收齐 elen 字节到调用方 buf，只处理重传/清通道，不碰 Flash。
 * buf 归属会话层，本函数无状态、无 ctx 依赖。 */
static ztb_err_t pk_recv(uint8_t *buf,uint32_t no,uint32_t elen){
    uint32_t retry=0,g=0,w=0,s=10; ztb_err_t e;
retry_pk:
    if((e=pk_send(no))) return e;
    while(g<elen){uint32_t n=ztb_plat_recv(buf+g,elen-g,s);
        if(n>0){g+=n;w=0;continue;}
        if((w+=s)>=RECV_TIMEOUT){
            if(++retry>PACK_RETRY) return ZTB_ERR_NO_CHANNEL;
            ztb_log("[ztb] pk%u timeout,retry %u/%u\n",(unsigned)no,(unsigned)retry,(unsigned)PACK_RETRY);
            {uint8_t b; for(uint32_t i=0;i<512U&&ztb_plat_recv(&b,1,1)==1U;i++){}}
            goto retry_pk;}}
    return ZTB_OK;
}

ztb_err_t ztb_upgrade_session(uint32_t tmo){
    static uint8_t buf[PACK_SIZE];   /* 收包缓冲归属会话层 */
    up_cmd_t c; ztb_upgrade_ctx_t ctx; ztb_err_t e; uint32_t r,no=0;
    if((e=cmd_recv(&c,tmo))) return e;
    Read_EmptyUart0Fifo();
    if((e=ztb_upgrade_begin(&ctx,c.len))) return e;
    for(r=c.len;r>0;){
        uint32_t n=r>PACK_SIZE?PACK_SIZE:r;
        if((e=pk_recv(buf,no,n))){ztb_upgrade_abort(&ctx);return e;}
        /* 整包直传：对齐/拆页由基座 ztb_flash_write_aligned 兜底，port 只管协议 */
        if((e=ztb_upgrade_write(&ctx,buf,n))){ztb_upgrade_abort(&ctx);return e;}
        ztb_plat_wdt_kick();
        no++;r-=n;}
    if((e=ztb_upgrade_finish(&ctx))){ztb_upgrade_abort(&ctx);return e;}
    ztb_plat_send((const uint8_t*)"OK\r\n",4);
    return ZTB_OK;
}

#endif /* ZTB_PLAT_BM3138 */
