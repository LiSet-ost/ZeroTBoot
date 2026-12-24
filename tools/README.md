# ZeroTBoot PC 打包与差分工具（`tools/`）

本目录包含零第三方依赖的纯 Python 3 工具脚本（仅使用标准库，Python >= 3.8 即可直接运行）：

| 脚本 | 用途 |
| --- | --- |
| [ztb_pack.py](ztb_pack.py) | 为编译生成的原始固件 `.bin` 追加 32B `ZIMG v1` 镜像头，并输出 CRC32 / SHA-256 摘要 |
| [ztb_diff_gen.py](ztb_diff_gen.py) | 离线生成 `ZDIF v1` 流式差分补丁 `.zdiff`，并自动在内存中执行字节级反向还原自校验 |

---

## 1. 固件打包：`ztb_pack.py`

将裸 `.bin` 封装为带 32B `ZIMG v1` 头的标准 ZeroTBoot 升级镜像：

```bash
python tools/ztb_pack.py app_v1.bin app_v1_ztb.bin --load-addr 0x20001000 --security-ver 1
```

**常用参数**：
- `--load-addr <hex>`：固件本体目标加载地址（RAM 运行模式填 RAM 入口地址；Direct-XIP 模式填片内映射基址或 `0`）。
- `--security-ver <int>`：安全版本号（默认 `0`，开启 `ZTB_ENABLE_ANTI_ROLLBACK=1` 时用于单调防降级）。
- `--flags <hex>`：可选扩展标记（如 `0x1` 表示带签名标记）。

---

## 2. 差分补丁生成：`ztb_diff_gen.py`

输入两个已用 `ztb_pack.py` 打包好的 `ZIMG` 镜像，输出 `.zdiff` 补丁包：

```bash
# v1.4.1 星型差分（黄金槽 Slot 0 固定基线 -> 新版固件）
python tools/ztb_diff_gen.py golden_v0_ztb.bin app_v2_ztb.bin v0_to_v2.zdiff

# v1.4.0 滚动差分（旧版固件 -> 新版固件）
python tools/ztb_diff_gen.py app_v1_ztb.bin app_v2_ztb.bin v1_to_v2.zdiff
```

**输出与自校验**：
- 自动打印基线大小、目标大小、补丁体积及压缩比例；
- 自动在内存中按 `ZDIF v1` 协议反向还原并与目标文件逐字节比对，输出 `Self-verify: PASS (100% byte-exact match)`；
- 若大重构导致补丁不小于全量包，脚本会主动提示改发全量镜像 `ZIMG`。
