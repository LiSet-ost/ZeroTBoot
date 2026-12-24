# ZeroTBoot v1.4.1 星型小补丁子槽架构设计说明

## 1. 设计动机与拓扑

传统等大 N 槽差分升级（如 `v1.4.0`）仅节省通信带宽，仍需 `N × FW_SIZE` 的 Flash 空间，且滚动基线模式在设备版本碎片化时需要云端维护 $M \times M$ 补丁矩阵。

**v1.4.1 星型小补丁子槽架构（`ZTB_STAR_DELTA_MODE=1`）** 采用 **“1 大黄金基线槽 + $N-1$ 小补丁子槽”** 异构布局：

```text
Flash 异构布局（以 64KB 完整固件 + 16KB 小补丁子槽、N=3 为例）：
┌──────────────────────────────────────────────────────────┐
│ Slot 0（黄金基线槽，永久只读）                             │
│   [ID: 4KB] [FW: ZTB_FW_AREA_SIZE = 64KB (完整 V0)] [EC] │
├──────────────────────────────────────────────────────────┤
│ Slot 1（小补丁子槽 1）                                    │
│   [ID: 4KB] [PATCH: ZTB_DELTA_SLOT_SIZE = 16KB]     [EC] │
├──────────────────────────────────────────────────────────┤
│ Slot 2（小补丁子槽 2）                                    │
│   [ID: 4KB] [PATCH: ZTB_DELTA_SLOT_SIZE = 16KB]     [EC] │
└──────────────────────────────────────────────────────────┘
```

- **同时省流量 + 省 Flash**：相比等大 3 槽（216 KB），紧凑星型 3 槽仅占 120 KB（节省 44%+），槽数越多省幅越大。
- **单补丁群发与单向广播**：无论现场设备当前运行哪个子槽版本，发版只需基于出厂 $V_0$ 生成**唯一 1 个补丁包（`V0 -> V_new`）**。
- **适用约束**：要求 `ZTB_GOLDEN_SLOT0=1`、`ZTB_SLOT_COUNT >= 3` 且仅限 **RAM 运行模式**（`ZTB_BOOT_MODE_XIP=0`）。

---

## 2. 512B 标识区扩展（向后兼容）

在现有 512B 标识区 `0x038..0x1FB` 预留空间新增 2 个字段（均受末尾 `id_crc32` 保护，旧镜像全 `0xFF` 自动视作完整槽）：

| 偏移 | 字段 | 长度 | 语义 |
| :---: | --- | :---: | --- |
| `0x008` | `fw_len` | 4B | **还原后完整新固件总长**（含 32B `ZIMG` 头） |
| `0x00C` | `fw_crc` | 4B | **还原后完整新固件的 IEEE CRC32**（无论 CRC32 或 SHA-256 模式均为真实 CRC32） |
| `0x018` | `fw_digest` | 32B | **还原后完整新固件的扩展摘要**（SHA-256 / SM3 模式使用） |
| `0x038` | `slot_flags` | 4B | `bit0 = 1`（`ZTB_ID_FLAG_DELTA_PATCH`）表示小补丁子槽；`0xFFFFFFFF` 视作 `0` |
| `0x03C` | `patch_len` | 4B | 子槽内实际存储的 `ZDIF v1` 补丁字节数 |

---

## 3. 升级与提交前干跑校验流程

1. **前 24B 补丁头微秒级基线防呆（不擦 Flash）**：
   - 校验 `ZDIF` 魔数/版本、`new_len <= ZTB_FW_AREA_SIZE`；
   - 仅读 `Slot 0` 的 512B 标识区，核对 `st[0].valid && st[0].fw_len == base_len && st[0].fw_crc == base_crc`；不匹配当场拒收，0 Flash 磨损。
2. **原样写入小补丁子槽**：
   - 选定非运行子槽 `s ∈ [1, N-1]`，仅擦除 `ZTB_DELTA_SLOT_SIZE` 并递增 EC；
   - 流式将收到的 `.zdiff` 字节原样写入子槽（若超出子槽容量立刻返回 `ZTB_ERR_PARAM`）。
3. **提交前流式干跑核对（128B 栈缓冲，零 Flash 写入）**：
   - 顺序回放 `Slot 0 + 子槽补丁`，解析拼装开头 32B `ZIMG` 头提取 `load_addr` 与 `security_ver`，同步增量算新固件 CRC32 与配置摘要（SHA-256/SM3）；
   - 核对：`实算 CRC32 == 补丁头 new_crc`、防降级 `security_ver >= sec_max`、非对称验签 `ztb_plat_verify_signature() == ZTB_OK`。
4. **单一提交点落盘**：
   - 全部通过后一次性写入子槽 512B 标识区（整块 `id_crc32` 生效）。

---

## 4. 启动期单遍 RAM 拼装加载流程（零重复读）

上电后 `ztb_boot_run()` 纯只读选出 `seq` 最大有效槽 `s_best`：
- 若为完整槽（如 `Slot 0`）：直接按原路径搬移到 RAM 启动；
- 若为小补丁子槽（`slot_flags & ZTB_ID_FLAG_DELTA_PATCH`）：
  1. **不先通读 `Slot 0` 算 `base_crc`**，只确认 `Slot 0` 标识区有效；
  2. 调用 `ztb_diff_load_to_ram()` 单遍顺序回放 `ZDIF` 指令流：前 32B `ZIMG` 头仅喂摘要计算器，后续固件本体直接写入目标 RAM（`load_addr`）并同步喂给 `ztb_hash_update()`；
  3. 核对 `总还原长度 == fw_len` 且 `实算摘要 == 子槽标识区期望摘要`：
     - 通过 → 写 SRAM 共享区、开看门狗、跳转 RAM；
     - 失败 → 无效化该子槽，自动回退次新子槽重新拼装；全部子槽异常则退回 `Slot 0` 完整黄金固件；
     - 若黄金槽 `Slot 0` 自身物理损坏 → 直接返回 `ZTB_BOOT_NEED_UPGRADE` 进入救砖模式，绝不死循环。

---

## 5. 特权全量更新黄金槽 Slot 0（⚠️ 慎用，严禁断电）

当星型小补丁模式（`ZTB_STAR_DELTA_MODE=1`）确实需要进行无法装入小补丁子槽的大版本重构时，可显式开启编译宏 `ZTB_ENABLE_GOLDEN_UPDATE=1`（默认 `0` 关闭），并通过特权接口 `ztb_golden_update_begin / ztb_upgrade_write / ztb_golden_update_finish`（或 `ztb_golden_update_run`）全量替换 `Slot 0` 基线固件：

- **双重防误触**：必须同时满足编译宏 `ZTB_ENABLE_GOLDEN_UPDATE=1` 且调用时显式传入确认魔数 `ZTB_GOLDEN_UPDATE_MAGIC`（`0x52455052` / `"REPR"`）。
- **⚠️ 断电风险警告**：擦写 `Slot 0` 期间**不具备抗断电保护**（若在擦写 `Slot 0` 半途掉电，所有依赖 `Slot 0` 的补丁子槽也会随之失效，设备将退回 `ZTB_BOOT_NEED_UPGRADE` 救砖升级模式）。**仅限供电绝对可靠的产线或维护窗口慎用，严禁在易断电现场常规 OTA 中调用！**
- **旧补丁自动清理**：`Slot 0` 新基线提交成功后，框架会自动将所有带有 `ZTB_ID_FLAG_DELTA_PATCH` 标志的旧子槽无效化，彻底杜绝后续回退到基于老基线的补丁。

