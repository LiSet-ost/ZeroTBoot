# BM3142 移植参考（Cortex-M4F + 外置 QSPI NOR Flash）

本目录提供 **BM3142**（Cortex-M4F + 外置 QSPI NOR Flash，如 W25Q128JV）的两份零侵入平台端口：

| 文件 | 宏开关 | 用途 |
| --- | --- | --- |
| [ztb_port_bm3142.c](ztb_port_bm3142.c) | `-DZTB_PLAT_BM3142` | 正常量产/升级运行端口（QSPI + UART2 会话 + RAM 重映射跳转） |
| [ztb_port_bm3142_srtest.c](ztb_port_bm3142_srtest.c) | `-DZTB_PLAT_BM3142_SRTEST` | **单片 SysTick 固定步长软复位穷举注入测试端口**（无需任何外部仪器） |

> 两份端口二选一编译，均无需修改 `core/` 基座代码；底层芯片寄存器头文件与 QSPI 驱动由外部芯片 SDK 工程提供。

---

## 1. 硬件几何与内存映射

| 参数 | 配置值 | 说明 |
| --- | --- | --- |
| Flash 介质 | 外置 QSPI NOR（如 W25Q128JV） | 4KB 扇区擦除（`EraseSE`）、64KB 块擦除（`EraseBE`） |
| 写对齐 / 单次上限 | `4 B` / `256 B`（1 页） | 基座自动防页回绕拆写 |
| 应用加载 RAM 区间 | `0x00210000 ~ 0x00240000`（192 KB） | 打包时 `--load-addr 0x00210000` |
| SRAM 热复位共享区 | `0x0023FFC0` | 24B `ztb_boot_shared_t`（scatter 需标记 `UNINIT`） |
| 跳转方式 | `__BLANDREMAP(remap, runadr)` | RAM 重映射并跳转到应用向量表 |

---

## 2. 正常端口集成（`ztb_port_bm3142.c`）

1. 将 `core/` 下源文件与 `ports/bm3142/ztb_port_bm3142.c` 加入 Keil/GCC 工程；
2. 添加编译宏：`-DZTB_PLAT_BM3142`；
3. 按需修改 `ztb_slot_layouts[]` 中 3 槽的 `id_base / fw_base / ec_base`（均须为 4KB 整数倍）；
4. 确认工程已链接底层驱动符号：`EraseSE`、`EraseBE`、`Qpp2`、`Fast_Qread2`、`__BLANDREMAP` 及毫秒计数器 `g_sys_tick_ms`。

---

## 3. 单片 SysTick 软复位穷举测试（`ztb_port_bm3142_srtest.c`）

无需 MOSFET、示波器或外部控电板，单块 BM3142 开发板即可自动完成上万次固定步长复位穷举验证：

- **编译切换**：用 `ztb_port_bm3142_srtest.c` 替换 `ztb_port_bm3142.c`，定义 `-DZTB_PLAT_BM3142_SRTEST`。
- **步长选择**：
  - `-DZTB_SRTEST_STEP_1MS=0`（默认）：**100 μs** 精细步进（单轮约 4,621 次注入）；
  - `-DZTB_SRTEST_STEP_1MS=1`：**1 ms** 快速步进。
- **工作原理**：
  1. 跨热复位测试状态保存在 scatter 之外的保留 SRAM（`0x00208000`），靠魔数区分冷/热启；
  2. 每轮升级开始前启动 SysTick，到达目标步数 `g_target` 时记录当前阶段（`P1 擦除` / `P2 写固件` / `P3 写标识区提交`）并触发 `NVIC_SystemReset()`；
  3. 复位后进入正常启动决策，在 `ztb_plat_jump_to()` 中拦截验证（0 变砖、正确回退或切换新槽），随后自动递增步数进入下一轮，直至全流程跑通打印 `ALL TESTS PASSED`。
