# BM3138（Cortex-M7 + 片内 Flash）移植与物理断电测试指南

本目录提供 BM3138 芯片的两份独立移植文件，**共享同一套 `core/` 基座与 `main.c`，编译时二选一**：

| 文件 | 编译宏 | 用途 |
| --- | --- | --- |
| [ztb_port_bm3138.c](ztb_port_bm3138.c) | `-DZTB_PLAT_BM3138` | 正常产品运行端口（UART0 上位机升级协议 + SRAM 搬运跳转） |
| [ztb_port_bm3138_pltest.c](ztb_port_bm3138_pltest.c) | `-DZTB_PLAT_BM3138_PLTEST` | 真实物理断电注入测试端口（DUT 侧 3 线打桩，配合 `testbench/` 使用） |

> 依赖说明：本目录为胶水适配层，需在 BM3138 原厂 SDK / Keil 工程内编译（依赖原厂 `include.h`、`inflash.c`、`gpio.c` 等底层驱动）。

---

## 一、BM3138 硬件特征与分区映射

- **片内 Flash**：内存映射基址 `0x10000000`（容量 1MB），最小擦除粒度 `1KB`（`Flash_erase1KB`），硬件写入固定 `16B` 原子单元（`Flash_Write` 每次 4×`INT32U`）。
- **SRAM**：`0x20000000` 起 256KB；固件启动时由基座从片内 Flash 搬移至 SRAM 并边搬边算 `fw_crc`，校验通过后跳转执行。
- **启动共享区**：预留 SRAM 末尾 64B（`0x2003FFC0`），温复位保持、冷上电清零。

### 1. 分区表与 Flash 几何上报

```c
/* 每槽: id 4KB + fw 64KB + ec 4KB，使用片内偏移域（从 0 起算），三区无需连续 */
const ztb_slot_layout_t ztb_slot_layouts[ZTB_SLOT_COUNT] = {
    { 0x00010000U, 0x00020000U, 0x00011000U }, /* 槽 0 */
    { 0x00012000U, 0x00030000U, 0x00013000U }, /* 槽 1 */
    { 0x00014000U, 0x00040000U, 0x00015000U }, /* 槽 2 */
};

ztb_err_t ztb_plat_flash_geometry(ztb_flash_geometry_t *geo)
{
    geo->erase_min   = 1024U;        /* Flash_erase1KB 粒度 */
    geo->erase_max   = 1024U;
    geo->write_align = 16U;          /* Flash_Write 硬件固定 16B 单元 */
    geo->write_limit = 16U;          /* 通知基座每次仅下发 16B，RMW 补齐由基座处理 */
    geo->read_align  = 16U;
    geo->read_limit  = 256U;
    geo->flash_base  = 0U;           /* 偏移域：基址恒 0 */
    geo->flash_size  = 0x00100000U;  /* 1MB */
    return ZTB_OK;
}
```

### 2. Flash 三原语、RAM 布局、共享区与跳转

```c
ztb_err_t ztb_plat_flash_erase_block(uint32_t addr, uint32_t size)
{
    if ((addr % size) || (size != 1024U)) return ZTB_ERR_PARAM;
    Flash_erase1KB(addr / 1024U);
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_write(uint32_t addr, const uint8_t *data, uint32_t len)
{
    if (len != 16U || (addr % 16U)) return ZTB_ERR_PARAM;
    uint32_t buf[4];
    memcpy(buf, data, 16U); /* 拷贝保证 4B 对齐 */
    Flash_Write(0x10000000UL + addr, buf);
    ztb_plat_wdt_kick();
    return ZTB_OK;
}

ztb_err_t ztb_plat_flash_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    memcpy(buf, (const void *)(uintptr_t)(0x10000000UL + addr), len);
    return ZTB_OK;
}

void ztb_plat_ram_layout(uint32_t *base, uint32_t *size)
{
    *base = 0x20000000UL;
    *size = 0x00040000UL;
}

ztb_boot_shared_t *ztb_plat_boot_shared(void)
{
    return (ztb_boot_shared_t *)0x2003FFC0UL;
}

void ztb_plat_jump_to(uint32_t load_addr, const ztb_slot_status_t *info)
{
    (void)info;
    uint32_t sp    = *(volatile uint32_t *)load_addr;
    uint32_t entry = *(volatile uint32_t *)(load_addr + 4U);
    __set_MSP(sp);
    ((void (*)(void))entry)();
    for (;;) {}
}
```

### 3. 板级初始化、复位与 UART0 升级会话

- `ztb_plat_hw_init()`：初始化 PLL（`Hw_Init`）、SysTick（维护 `g_sys_tick_ms`）、GPIO、`Flash_Init()` 与 `UART0(256000bps)`。
- `ztb_plat_reset()`：封装 `NVIC_SystemReset()`。
- `ztb_upgrade_session(tmo)`：实现 UART0 命令握手（`P` + 类型 + 地址 + 长度 + `\r\n`）与分包流控（`PACK` + 序号，每包 `3072B`），收到数据后直接调用基座 `ztb_upgrade_begin / write / finish`，协议层完全不感知 Flash 16B 对齐与擦除细节。

---

## 二、BM3138 真实物理断电测试打桩（`ztb_port_bm3138_pltest.c`）

在真机断电验证台架中，**不改动 `core/` 和 `main.c` 的任何代码**，仅在编译时以 [ztb_port_bm3138_pltest.c](ztb_port_bm3138_pltest.c) 替换 [ztb_port_bm3138.c](ztb_port_bm3138.c)（宏 `-DZTB_PLAT_BM3138_PLTEST`）：

1. **就绪握手（`GPIO2 → 控制器 Ready`）**：
   - 上电后若 ZeroTBoot 成功加载有效槽并进入 `ztb_plat_jump_to()`，先清零共享区、在 RAM 生成 30KB 测试固件（`mkfw`），随后拉高 `GPIO2` 通知外部控制器“启动加载通过”。
   - 若因断电导致变砖（无有效槽或校验失败），不会进入 `ztb_plat_jump_to()`，`GPIO2` 保持低电平，外部控制器超时即可精准捕获失败。
2. **阶段脉宽打桩（`GPIO3 → 控制器 Phase`）**：
   - 紧接着调用 `do_upgrade()` 执行完整升级流程，在 4 个关键节点通过 `TIM14` 精确输出高电平脉冲，供外部控制器进行**每周期相位重锚定**与**分阶段步长切电**：
     - `200 μs`：`ztb_upgrade_begin()` 前（擦除阶段）
     - `250 μs`：`ztb_upgrade_write()` 前（写固件区阶段）
     - `300 μs`：`ztb_upgrade_finish()` 前（写标识区 / 单提交点阶段）
     - `350 μs`：`ztb_upgrade_finish()` 后（升级完成结束哨兵）
3. **空片自动灌装**：首次空白 Flash 上电时，`ztb_upgrade_session()` 检测到无有效槽会自动写入初始固件，避免人工干预。

外部控制器侧接线与 HAL 移植详见 [../../testbench/README.md](../../testbench/README.md)。
