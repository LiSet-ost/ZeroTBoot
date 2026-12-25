# ZeroTBoot

**中文** | [English](README_EN.md)

**无独立状态标志位的轻量级抗异常断电 MCU Bootloader 核心基座（附通用物理断电验证台架）**

> C99 标准 · 约 550~600 行有效代码 · ~8 KB Flash / 2 KB RAM · 零 RTOS / 零动态内存 / 零第三方依赖 · 8,010 次真机物理断电 0 变砖

ZeroTBoot 面向资源受限嵌入式设备（Cortex-M / RISC-V 等），以**“无独立状态标志位、单一提交点（`id_crc32`）、N 槽反向滚动覆盖、启动决策纯只读”**为核心原则，从架构上消除升级写状态位断电变砖窗口，并内置运行期崩溃自愈、可配置无状态磨损计数（EC）及跨介质 Flash 几何对齐引擎。

**目录**：[核心特性](#核心特性) · [快速开始](#快速开始) · [架构与工作原理](#架构与工作原理) · [目录结构](#目录结构) · [移植到新-mcu](#移植到新-mcu) · [编译期配置宏](#编译期配置宏) · [验证与物理断电台架](#验证与物理断电台架) · [当前边界与演进规划](#当前边界与演进规划)

---

## 核心特性

- **极致轻量，零依赖**：核心基座仅 5 个标准 C99 文件，典型占用约 **8 KB Flash / 2 KB RAM**，直接拖入任意 MCU 工程即可编译。
- **架构级抗异常断电**：
  - **无独立状态标志位**：不维护全局 `active/pending/swap` 状态区，消除“写状态位中途断电”导致的系统锁死。
  - **单一提交点**：按 `擦除目标槽固件区 + 更新 EC → 流式写入固件区 → 擦除标识区 → 写入完整标识区（数据 + id_crc32）` 的顺序落盘；标识区靠整块 `id_crc32` 整体判效，任意不完整写入（无论先后顺序）均不通过校验，仅在标识区全部落盘瞬间生效，原最新有效槽全程未触碰、完好无损。
  - **N 槽反向滚动覆盖**：升级永远优先覆写无效槽或最旧有效槽，**永不覆盖当前最新有效槽**；启动决策纯只读，永远加载 `seq` 最大的有效槽（N >= 2 成立，N >= 3 提供 N-1 级多级回退纵深）。
- **运行期崩溃自愈**：借助温复位保持、掉电清零的 SRAM 共享区（`ztb_boot_shared_t`）与跳转前看门狗，记录同一槽位连续未确认启动次数；超限（默认 3 次）自动持久化无效化并回退次新有效槽。
- **无状态磨损计数（EC 区，可配置）**：利用 NOR Flash `1→0` 单向编程特性，擦除即追加清零 1 bit，不引入额外脆弱窗口；可用槽仅剩 1 个时拒绝升级以保留最后可运行版本。可通过 `ZTB_ENABLE_EC=0` 一键关闭。
- **跨介质 Flash 几何对齐引擎**：内置大块优先擦除（`erase_max` → `erase_min`）、NOR 页防回绕拆写、非对齐头尾 RMW 裁剪；提供 `ZTB_INVALIDATE_BY_ERASE=1` 原生适配带 ECC 的片内 Flash。
- **附带通用物理断电测试台架**：`testbench/` 提供平台无关的“自同步相位锚定”物理断电注入控制器，仅需 3 根信号线即可对任意嵌入式 Bootloader 执行全流程自动化真机断电扫描。

---

## 快速开始

### 1. PC 零硬件模拟自测（30 秒验证全部核心特性）

使用 GCC / Clang / MSVC 或 CMake 即可一键运行 6 项自测（空片启动、多轮反向滚动、**逐操作半途断电穷举**、静态位翻转回退、连续 3 次动态崩溃回退、EC 耗尽剩 1 槽拒升级）：

```bash
# 方式 1：Makefile（默认启用 EC 区）
make test

# 关闭 EC 区编译并自测
CFLAGS="-std=c99 -Wall -Wextra -Werror -O2 -DZTB_ENABLE_EC=0" make clean test

# 方式 2：CMake + CTest
cmake -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

### 2. 固件打包（追加 32B `ZIMG v1` 镜像头）

```bash
python tools/ztb_pack.py app.bin app_ztb.bin --load-addr 0x20000000
```

打包后的 `app_ztb.bin` 可通过任意传输通道（UART / CAN / BLE / SPI / 以太网等）流式喂给 `ztb_upgrade_write()`。

---

## 架构与工作原理

### 1. 存储分区模型（每槽三区，物理地址可独立排布）

```text
Slot i (i = 0 .. N-1)
├── ID 区 (id_base, 默认 4KB 物理扇区, 有效 512B)
│   ├── [0x000..0x003] magic      = 0x5A425400 ("ZBT\0")
│   ├── [0x004..0x007] seq        = 单调递增版本号 (1, 2, 3, ...)
│   ├── [0x008..0x00B] fw_len     = 镜像头 + 固件本体总字节数
│   ├── [0x00C..0x00F] fw_crc     = 固件区全量 CRC32 (含镜像头)
│   ├── [0x010..0x013] load_addr  = 固件本体 RAM 加载地址
│   ├── [0x014..0x1FB] reserved   = 保留 (恒 0xFF, 纳入 CRC)
│   └── [0x1FC..0x1FF] id_crc32   = 前 508B 的 CRC32  <-- 唯一原子提交点
│
├── FW 区 (fw_base, 默认 64KB)
│   ├── [0x000..0x01F] ZIMG v1 镜像头 (32B: magic/version/hdr_len/load_addr/flags)
│   └── [0x020..     ] 固件本体 (.bin)
│
└── EC 区 (ec_base, 默认 4KB, ZTB_ENABLE_EC=1 时启用)
    └── 全 0xFF 起步, 每次擦除槽位清零 1 个 bit (4KB 可记录 32,768 次擦除)
```

### 2. 启动决策与升级流程

![ZeroTBoot 固件加载与升级完整流程图](docs/ztb_flowchart.jpg)

**启动决策（纯只读）：**

```text
[上电 / 复位]
    │
    ▼
ztb_boot_decision()  ──(纯只读扫描各槽 ID 区, 选出有效且 seq 最大的槽)
    ├── 无有效槽 ─────────────────────────► 返回 ZTB_BOOT_NEED_UPGRADE (进入升级模式)
    ├── 连续未确认启动 >= MAX_ATTEMPTS ────► 返回 ZTB_BOOT_NEED_INVALIDATE
    │                                         └─ ztb_slot_invalidate() 持久化失效后重选次新槽
    └── 选中最新槽 ─► 边搬运到 RAM 边算 fw_crc (+ 可选逐字节回读校验)
                        ├── 校验失败 ─────► 返回 ZTB_BOOT_NEED_INVALIDATE (回退次新槽)
                        └── 校验通过 ─────► 更新 SRAM 共享区 ─► 启动看门狗 ─► 跳转应用
                                                                                └─ 应用健康自检通过后清零 attempt_cnt
```

**流式升级（反向滚动 + 单一提交点）：**

```text
[收到新固件流]
    │
    ▼
ztb_upgrade_begin(fw_len)
    ├─► 全量查询各槽状态与 EC 剩余寿命
    ├─► 反向滚动选槽：优先无效未耗尽槽 → 否则选 seq 最小旧槽（仅剩 1 可用槽时拒升级）
    └─► 擦除目标槽 FW 区 + 递增目标槽 EC 计数（若启用）
    │
    ▼
ztb_upgrade_write(chunk, len) × N
    └─► 经对齐引擎顺序写入 FW 区，同步增量计算 fw_crc
    │                              ▲
    ▼                              │  <-- 提交点前任意时刻断电：
ztb_upgrade_finish()               │      目标槽无新有效 id_crc32（旧 seq < 当前有效槽），
    ├─► 校验 FW 区 32B ZIMG v1 头  │      原最新有效槽全程未触碰、完好无损
    ├─► 擦除目标槽 ID 区           │
    └─► 写入完整 ID 区（数据 + id_crc32）◄──【唯一原子提交点】整块 CRC 校验，全部落盘瞬间生效
```

---

## 目录结构

```text
ZeroTBoot/
├── core/                       # 平台无关核心基座（拖入任意 MCU 工程即可编译）
│   ├── ztb_config.h            # 配置宏、ZIMG v1 镜像头协议与平台接口契约
│   ├── ztb_boot.c              # 纯只读启动决策、轻校验、边搬边算加载与槽无效化
│   ├── ztb_upgrade.c           # Flash 对齐引擎、EC 磨损计数、反向滚动选槽与流式升级
│   ├── ztb_crc32.c             # IEEE 802.3 CRC32（增量流式接口）
│   ├── ztb_hash.h              # 可插拔摘要抽象层（CRC32 / SHA-256 / 自定义回调）
│   ├── ztb_sha256.c            # 内置零依赖纯 C99 SHA-256（ZTB_HASH_ALGO=1 时编译）
│   ├── ztb_diff.h / ztb_diff.c # 星型固定基线流式差分升级模块（黄金槽 Slot 0 基线 + 多子槽）
│   └── ztb_plat_defaults.c     # 弱符号默认实现（RAM 边界检查 / XIP / 验签 / 看门狗 / 日志）
├── ports/                      # 参考平台移植层
│   ├── pc_sim/                 # PC 模拟 NOR Flash（内置逐操作断电注入与位翻转钩子）
│   ├── stm32/                  # 主流 STM32 HAL 参考移植（Direct-XIP + 片内 ECC Flash）
│   │   ├── ztb_port_stm32.c          # HAL Flash 擦写、XIP 基址与 SCB->VTOR 跳转
│   │   └── README.md                 # STM32 移植说明与编译宏建议
│   ├── bm3138/                 # Cortex-M7 + 片内并行 Flash 参考移植
│   │   ├── ztb_port_bm3138.c         # 正常升级运行端口（UART0 会话）
│   │   ├── ztb_port_bm3138_pltest.c  # 真实物理断电注入测试端口（DUT 侧 3 线打桩）
│   │   └── README.md                 # BM3138 完整移植与断电打桩实战指南
│   └── bm3142/                 # Cortex-M4F + 外置 QSPI NOR Flash 参考移植
│       ├── ztb_port_bm3142.c         # 正常升级运行端口（UART2 会话）
│       ├── ztb_port_bm3142_srtest.c  # 单片 SysTick 固定步长软复位穷举注入测试端口
│       └── README.md                 # BM3142 移植与单片软复位穷举测试指南
├── examples/
│   └── pc_sim_test.c           # PC 端 8 项核心场景自测程序（含断电、防降级、验签与流式差分）
├── testbench/                  # 通用“自同步相位锚定”物理断电注入控制器（平台无关）
│   ├── ztb_pl_ctrl.h           # 3 线接口契约、5 回调 HAL 与分阶段步长配置表
│   ├── ztb_pl_ctrl.c           # 控制器核心状态机（免疫 32 位计时回绕、带脉宽超时保护）
│   └── README.md               # 台架硬件接线与移植说明
├── tools/
│   ├── ztb_pack.py             # 固件打包工具（为原始 .bin 追加 32B ZIMG v1 镜像头，支持 --security-ver）
│   ├── ztb_diff_gen.py         # 离线流式差分补丁生成器（生成并自校验 ZDIF v1 补丁包）
│   └── README.md               # PC 打包与差分工具命令行用法说明
├── docs/
│   ├── ztb_flowchart.jpg       # 固件加载与升级完整流程图
│   └── star_delta_design.md    # v1.4.1 星型小补丁子槽架构设计说明
├── CMakeLists.txt
├── Makefile
├── README.md
├── README_EN.md
└── CHANGELOG.md
```

---

## 模块化架构与可自定义扩展点

ZeroTBoot 采用**“抗断电核心基座 + 6 个可插拔扩展点”**解耦设计。以下 **3 个核心基座文件**负责槽位扫描、启动决策、Flash 对齐、EC 磨损计数与 ID 区原子提交，通常**无需修改**：
- `core/ztb_boot.c`、`core/ztb_upgrade.c`、`core/ztb_crc32.c`

其余 6 个模块均可通过**平台回调、弱符号覆盖、编译宏或替换单文件**自由定制：

| 扩展点 | 自定义 / 替换方式 | 典型替换目标 |
| :--- | :--- | :--- |
| **1. 存储介质与分区布局** | 实现 `ztb_plat_flash_*()` 与 `ztb_slot_layouts[]` | 片内 Flash、ECC Flash、QSPI/SPI NOR、FRAM、EEPROM；等大槽或星型非对称小补丁槽 |
| **2. 通信与升级通道** | 完全外置在 `core/` 之外，流式喂入 `ztb_upgrade_*()` / `ztb_diff_*()` | UART、RS485、CAN、BLE、LoRa、4G/HTTP、以太网，或由 App 在后台直接调用 |
| **3. 固件摘要 / 哈希算法** | 设 `ZTB_HASH_ALGO=2`，实现 `ztb_plat_hash_init/update/final()`（见 `core/ztb_hash.h`） | 国密 SM3、片内硬件 SHA 加速器、自定义校验算法（默认 `0`=CRC32、`1`=内置纯 C SHA-256） |
| **4. 非对称签名验证** | 设 `ZTB_ENABLE_SIGN_VERIFY=1`，覆盖弱符号 `ztb_plat_verify_signature()` | Ed25519、ECDSA P-256、SM2、外部安全芯片（SE）验签（默认 fail-closed 拒绝提交） |
| **5. 差分 / 压缩算法** | 替换 `core/ztb_diff.c` 的 5 个接口（`begin/feed/finish/probe_patch/load_to_ram`） | 替换内置 `ZDIF v1` 为 `OP_ADD + Zero-RLE`、HDiffPatch、detools、LZSS/Heatshrink 等（`ztb_boot.c` 与 `ztb_upgrade.c` 对补丁内部格式 100% 盲视） |
| **6. 板级辅助钩子** | 覆盖 `core/ztb_plat_defaults.c` 中的 `ZTB_WEAK` 弱符号 | RAM 搬运改 DMA（`ztb_plat_ram_read/write`）、看门狗（`wdt_start/kick`）、日志（`ztb_log`）、XIP 基址（`xip_base`）、保留区指针（`boot_shared`） |

---

## 移植到新 MCU

将 `core/` 下的源文件加入工程，并新增一个平台适配文件 `ztb_port_<chip>.c`（完整实战示例见 **[BM3138 移植指南](ports/bm3138/README.md)** 与 **[STM32 HAL XIP 移植参考](ports/stm32/README.md)**）。

### 第一步：实现平台接口

**1. 必须实现（1 张分区表 + 8 个平台原语）：**

| 符号 | 作用 |
| --- | --- |
| `ztb_slot_layouts[ZTB_SLOT_COUNT]` | 定义每个槽位的 `id_base`、`fw_base`、`ec_base` |
| `ztb_plat_flash_geometry()` | 上报 `erase_min/max`、`write_align/limit`、`read_align/limit`、`flash_base/size` |
| `ztb_plat_flash_erase_block()` | 擦除单个对齐块（基座已保证地址与长度严格对齐） |
| `ztb_plat_flash_write()` | 写入严格对齐且不超限长的数据块 |
| `ztb_plat_flash_read()` | 读取严格对齐且不超限长的数据块 |
| `ztb_plat_ram_layout()` | 上报允许加载固件的 RAM 合法地址区间（防越界踩 Bootloader 栈） |
| `ztb_plat_jump_to(load_addr, info)` | 关中断、重设 MSP/VTOR 并跳转到 `load_addr` |
| `ztb_plat_hw_init()` / `ztb_plat_reset()` | 初始化时钟、Flash 与外设 / 升级完成后软复位（若 `main()` 直接调 SDK 原生函数可省略） |

**2. 升级通道收发（Bootloader 侧执行升级时实现）：**

| 符号 | 作用 |
| --- | --- |
| `ztb_plat_recv()` / `ztb_plat_send()` | 升级通道字节收发（UART / CAN / SPI 等；若仅在 App 侧后台 OTA 则无需实现） |

**3. 可选覆盖（`ztb_plat_defaults.c` 已提供弱符号默认实现）：**

| 符号 | 默认行为 | 建议 |
| --- | --- | --- |
| `ztb_plat_boot_shared()` | 返回 `NULL`（关闭动态崩溃计数） | 指向链接脚本 `.noinit` 保留 SRAM 段以启用运行期自愈 |
| `ztb_plat_wdt_start()` / `kick()` | 空操作 | 跳转前开启硬件看门狗，长耗时擦写期间喂狗 |
| `ztb_plat_ram_write()` / `read()` | 边界检查 + `memcpy` | 特殊总线 RAM（如外部 PSRAM）可覆盖 |
| `ztb_log()` | `printf` | 替换为串口日志或空宏以省 Flash |

> **带 ECC 的片内 Flash 适配**：若片内 Flash 禁止二次 `1→0` 覆写（如 STM32H7/G4 等），定义 `-DZTB_INVALIDATE_BY_ERASE=1` 并按需定义 `-DZTB_ENABLE_EC=0` 即可无缝兼容。

### 第二步：Bootloader 入口集成

```c
#include "ztb_config.h"

static bool run_upgrade_session(void)
{
    uint32_t total_fw_len = 0;
    if (!wait_upgrade_header(&total_fw_len)) return false;

    ztb_upgrade_ctx_t ctx;
    if (ztb_upgrade_begin(&ctx, total_fw_len) != ZTB_OK) return false;

    while (has_more_chunks()) {
        if (ztb_upgrade_write(&ctx, chunk_buf, chunk_len) != ZTB_OK) {
            ztb_upgrade_abort(&ctx);
            return false;
        }
    }
    return (ztb_upgrade_finish(&ctx) == ZTB_OK);
}

int main(void)
{
    ztb_plat_hw_init();

    /* 1. 主动升级检测（按键引脚 / 串口短窗口握手 / 应用层置位软复位标志） */
    if (check_upgrade_trigger()) {
        if (run_upgrade_session()) {
            ztb_plat_reset(); /* 提交成功，复位由新槽启动 */
        }
        /* 未收到有效包或升级中止：继续向下启动现有旧槽，不会变砖 */
    }

    /* 2. 正常启动决策：纯只读选槽、加载校验、异常槽无效化与多级回退；成功不返回 */
    ztb_boot_result_t r = ztb_boot_run();

    /* 3. 被动兜底：空片或所有槽均无效时停留在升级模式 */
    if (r == ZTB_BOOT_NEED_UPGRADE) {
        for (;;) {
            if (run_upgrade_session()) ztb_plat_reset();
            ztb_plat_wdt_kick();
        }
    }

    for (;;) ztb_plat_wdt_kick(); /* ZTB_BOOT_ERROR 硬件级兜底 */
}
```

> **后台静默 OTA**：由于升级永不覆盖当前运行槽，也可直接在 **App 侧**调用 `ztb_upgrade_begin/write/finish` 完成后台写槽，提交后软复位即可，Bootloader 侧甚至无需通信栈。

### 第三步：应用侧健康确认

启用 SRAM 共享区时，应用程序完成基础自检后应立即清零尝试计数：

```c
ztb_boot_shared_t *sh = ztb_plat_boot_shared();
if (sh && sh->magic == ZTB_BOOT_SHARED_MAGIC) {
    sh->attempt_cnt = 0;
    sh->boot_status = 2;
}
```

---

## 编译期配置宏

所有配置宏均可通过编译选项 `-D...` 覆盖：

| 宏 | 默认值 | 说明 |
| --- | :---: | --- |
| `ZTB_SLOT_COUNT` | `3` | 固件槽位数量（最低 `2`，推荐 `3`） |
| `ZTB_ID_AREA_SIZE` | `4KB` | 标识区物理扇区大小（须为 `erase_min` 整数倍） |
| `ZTB_FW_AREA_SIZE` | `64KB` | 单槽固件区大小（须为 `erase_min` 整数倍） |
| `ZTB_BOOT_MAX_ATTEMPTS` | `3` | 同一槽位连续未确认异常启动上限，超限自动无效化回退 |
| `ZTB_BOOT_VERIFY_RAM_COPY` | `1` | 加载到 RAM 后是否逐字节回读比对（`0` 省一遍读，启动更快） |
| `ZTB_ENABLE_EC` | `1` | 是否启用无状态擦除计数区（`0` 关闭，省扇区且适配 ECC Flash） |
| `ZTB_EC_AREA_SIZE` | `4KB` | 擦除计数区大小（`ZTB_ENABLE_EC=1` 时有效） |
| `ZTB_EC_RESERVE_THRESHOLD` | `5` | EC 剩余可写 bit 废弃阈值（`ZTB_ENABLE_EC=1` 时有效） |
| `ZTB_INVALIDATE_BY_ERASE` | `0` | 置 `1` 时用擦除标识区替代写 `magic=0`（适配带 ECC 片内 Flash） |
| `ZTB_BOOT_MODE_XIP` | `0` | 置 `1` 启用片内 Flash 原地执行（Direct-XIP，免 RAM 拷贝，配合 `ztb_plat_xip_base()`） |
| `ZTB_GOLDEN_SLOT0` | `0` | 置 `1` 锁定 Slot 0 为只读出厂黄金槽（要求 `ZTB_SLOT_COUNT >= 3`，永不覆写与无效化） |
| `ZTB_HASH_ALGO` | `0` | 固件摘要算法：`0`=CRC32（默认）、`1`=内置纯 C SHA-256、`2`=自定义平台回调（SM3/硬件加密） |
| `ZTB_ENABLE_SIGN_VERIFY` | `0` | 置 `1` 开启提交前非对称验签钩子 `ztb_plat_verify_signature()`（默认 fail-closed） |
| `ZTB_ENABLE_ANTI_ROLLBACK` | `0` | 置 `1` 开启安全版本号 `security_ver` 单调防降级（仅拦截升级入口，不干扰故障回退） |
| `ZTB_STAR_DELTA_MODE` | `0` | 置 `1` 启用星型小补丁子槽模式（1 大黄金槽 + 多小补丁子槽，省 50%+ Flash，启动期单遍拼装进 RAM；需 `ZTB_GOLDEN_SLOT0=1` 且 `ZTB_BOOT_MODE_XIP=0`） |
| `ZTB_DELTA_SLOT_SIZE` | `16KB` | 星型小补丁子槽容量（`ZTB_STAR_DELTA_MODE=1` 时有效，须为 `erase_min` 整数倍） |
| `ZTB_ENABLE_GOLDEN_UPDATE` | `0` | ⚠️ **慎用！** 置 `1` 开启 `ztb_golden_update_*()` 特权全量更新 `Slot 0`（擦写期间无抗断电保护、严禁断电，成功后自动失效旧补丁子槽） |

---

## 验证与物理断电台架

### 1. 硬件实测结果

| 测试类型 | 硬件平台 | 注入规模与粒度 | 结果 |
| --- | --- | --- | --- |
| 软件复位穷举验证 | Cortex-M4 + 外置 W25Q128JV | **10,534 次** 固定步长 SysTick 复位注入 | **0 变砖**，100% 正常启动或自动回退 |
| 真实物理断电验证 | Cortex-M7 (BM3138) + 片内 Flash + BM3139 断电台架 | **8,010 次** 真实物理切电（提交阶段步进低至 **10 μs**） | **0 变砖**，扫描后连续 37 轮完整升级均通过 |

### 2. 三层递进验证体系

ZeroTBoot 配套了从零硬件到真机物理断电的三层验证手段，均遵循“**不改 `core/` 与 `main.c`，仅替换测试端口**”原则：

1. **PC 模拟逐操作穷举**（[examples/pc_sim_test.c](examples/pc_sim_test.c)）：零硬件依赖，`make test` 秒级跑通 6 项核心场景与逐操作半途断电。
2. **单片 SysTick 软复位穷举注入**（[ports/bm3142/ztb_port_bm3142_srtest.c](ports/bm3142/ztb_port_bm3142_srtest.c)）：无需任何外部仪器，定义 `-DZTB_PLAT_BM3142_SRTEST` 替换正常端口即可在单块开发板上自动按固定步长（`ZTB_SRTEST_STEP_1MS=1` 为 1 ms，`0` 为 100 μs）递增触发 `NVIC_SystemReset()`，借助热复位保持 SRAM 记录 `step/phase` 直至跑完完整升级周期。
3. **通用物理断电注入台架**（[testbench/ztb_pl_ctrl.c](testbench/ztb_pl_ctrl.c) + [ports/bm3138/ztb_port_bm3138_pltest.c](ports/bm3138/ztb_port_bm3138_pltest.c)）：
   - **3 线极简交互**：`Power`（MOSFET 供电控制）、`Ready`（被测件就绪握手）、`Phase`（单线脉宽编码阶段跃迁）。
   - **每周期相位重锚定 + 分阶段步长**：擦除阶段大步长快扫（1000 μs）、写固件中步长（100 μs）、提交阶段微秒级精扫（10 μs），消除 Flash 擦写时间漂移导致的相位失步。
   - **零侵入 DUT 打桩参考**：BM3138 编译时用 `ztb_port_bm3138_pltest.c` 替换正常端口即可与外部控制器形成 3 线闭环，不仅可测 ZeroTBoot，也可用于任意嵌入式 Bootloader。

详细接线与移植说明见 [testbench/README.md](testbench/README.md) 与 [ports/bm3138/README.md](ports/bm3138/README.md)。

---

## 当前边界与演进规划

### 当前版本（v1.4.1）能力与适用边界

- **按需裁剪安全等级**：默认 CRC32（~8 KB Flash）满足低成本抗断电场景；开启 `ZTB_HASH_ALGO=1`（SHA-256）+ `ZTB_ENABLE_SIGN_VERIFY=1` + `ZTB_ENABLE_ANTI_ROLLBACK=1` 即可满足联网工控/医疗/车载安全合规。
- **双执行模式与黄金槽**：支持默认的 RAM 搬移执行与 `ZTB_BOOT_MODE_XIP=1` 片内原地执行，并可通过 `ZTB_GOLDEN_SLOT0=1` 锁定出厂黄金槽（空片首次灌装自动落 Slot 0，此后永久只读）。
- **星型固定基线流式差分升级（v1.4.1）**：以黄金槽 `Slot 0`（$V_0$）为唯一只读基线，所有子槽升级（`V0 → V1`、`V0 → V2`…）均基于 `Slot 0` 流式还原（~512 B RAM、零 `malloc`）并写入滚动子槽（`Slot 1..N-1`）；单补丁即可群发/单向广播所有设备（若遇大重构升级，自动改发全量包 `ZIMG` 兜底）。如需按相邻版本极致省流量滚动差分，可检出 `v1.4.0`。

### Roadmap

ZeroTBoot 坚持“**核心基座始终极简、所有高级能力正交且编译期可裁剪**”的演进原则：

- **v1.0 ~ v1.4.1（已完成）**：纯净抗断电基座（v1.0）→ Direct-XIP + 黄金 Slot0 + App 安全调用（v1.1）→ 可插拔摘要/验签钩子/防降级（v1.2）→ STM32 HAL 移植（v1.3）→ 滚动基线流式差分（v1.4.0）→ 星型黄金槽基线差分（v1.4.1）。
- **v1.5+**：统一全量/差分魔数自动分流入口（`ZIMG` / `ZDIF`）、`hw_id` 硬件兼容校验、GitHub Actions 多配置编译矩阵 CI。
- **v2.x**：多核/多镜像原子协同升级、硬件 OTP 熔丝防降级参考钩子、MISRA-C 合规检查与 MC/DC 覆盖率测试包。

---

## License

本项目采用 **[Apache License 2.0](LICENSE)** 开源协议。
