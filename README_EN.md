# ZeroTBoot

[中文](README.md) | **English**

**A Lightweight, Stateless, Power-Loss-Tolerant MCU Bootloader Core (with Universal 3-Wire Physical Power-Loss Testbench)**

> Pure C99 · ~8 KB Flash / 2 KB RAM (default) · Zero RTOS / Zero `malloc` / Zero 3rd-party Dependencies · **8,010 Real Physical Power Cuts with 0 Bricks**

ZeroTBoot is designed for resource-constrained microcontrollers (Cortex-M, RISC-V, aerospace/industrial/medical MCUs). Built around four architectural invariants — **no standalone status flags, whole-block ID area integrity predicate (`id_crc32`), N-slot reverse-rolling coverage, and read-only boot decision** — it eliminates the "mid-flag-write bricking window" by construction, while offering orthogonal compile-time extensions: Direct-XIP, read-only Golden Slot 0, pluggable SHA-256/SM3 & signature verification, anti-rollback, streaming delta update, and star-topology small-patch sub-slots.

**Contents**: [Key Features](#key-features) · [Quick Start](#quick-start) · [Architecture](#architecture) · [Repository Layout](#repository-layout) · [Porting Guide](#porting-guide) · [Compile-Time Configuration](#compile-time-configuration) · [Verification & Testbench](#verification--testbench) · [Version History & Roadmap](#version-history--roadmap)

---

## Key Features

- **Ultra-Lightweight & Zero-Dependency**: Drop `core/` C99 files straight into Keil, IAR, CMake, or Make projects (~8 KB Flash / 2 KB RAM in default configuration).
- **Power-Loss Resilience by Architecture**:
  - **No Standalone Status Flags**: Eliminates global `active/pending/swap` metadata regions whose partial writes cause unprovable validity states on brown-out.
  - **Whole-Block Binary Validity Predicate (`id_crc32`)**: Upgrade follows `Erase target FW + EC → Stream FW → Erase ID → Write full 512B ID (metadata + id_crc32)`. Validity is decided strictly by whole-block CRC32 regardless of byte write order; any truncated write leaves the slot invalid while the previous active slot remains untouched.
  - **N-Slot Reverse-Rolling Coverage**: Upgrades always target invalid or oldest valid slots and **never overwrite the active slot** (`N >= 2`; `N >= 3` provides `N - 1` rollback depth).
- **Runtime Crash Self-Healing**: Warm-reset-retained SRAM shared region (`ztb_boot_shared_t`) + pre-jump watchdog counts consecutive unconfirmed boots; exceeding `ZTB_BOOT_MAX_ATTEMPTS` (default `3`) persistently invalidates the faulty slot and rolls back automatically.
- **Configurable Stateless Wear Counting (EC Area)**: Exploits NOR Flash `1 → 0` one-way programming (1 bit per erase, zero erase window); rejects upgrades when `<= 1` healthy slot remains. Disable with `ZTB_ENABLE_EC=0` for ECC internal Flash.
- **Cross-Medium Flash Alignment Engine**: Built-in `erase_max → erase_min` planning, NOR page-wrap splitting, unaligned RMW clipping, and `ZTB_INVALIDATE_BY_ERASE=1` for ECC internal Flash.
- **Orthogonal Production Extensions (All Default OFF = Zero Overhead)**:
  - **Direct-XIP (`ZTB_BOOT_MODE_XIP=1`)**: In-place Flash verification & execution for small-SRAM MCUs.
  - **Read-Only Golden Slot 0 (`ZTB_GOLDEN_SLOT0=1`)**: One-time factory provisioning into Slot 0, permanently locked read-only thereafter (`N >= 3`).
  - **Pluggable Integrity & Security (`ZTB_HASH_ALGO`, `ZTB_ENABLE_SIGN_VERIFY`, `ZTB_ENABLE_ANTI_ROLLBACK`)**: CRC32 (default), built-in zero-dependency FIPS 180-4 SHA-256, or custom platform callbacks (SM3 / HW crypto); fail-closed signature hook; monotonic `security_ver` anti-rollback (never interferes with fault-recovery rollback).
  - **Streaming Delta Update (`core/ztb_diff.c`, ~512 B RAM, zero `malloc`)**:
    - `v1.4.0`: Rolling-latest-slot baseline (maximum bandwidth savings).
    - `v1.4.1`: **Star-topology small-patch sub-slots (`ZTB_STAR_DELTA_MODE=1`)** — 1 large Golden Slot 0 (`ZTB_FW_AREA_SIZE`) + `N - 1` compact patch sub-slots (`ZTB_DELTA_SLOT_SIZE`), saving **44%~60%+ Flash**, single-patch broadcast OTA, dry-run pre-commit verification, and single-pass boot-time RAM reconstruction (see [docs/star_delta_design.md](docs/star_delta_design.md)).
- **Universal 3-Wire Physical Power-Loss Testbench (`testbench/`)**: Platform-independent self-synchronized phase-anchoring controller capable of exhaustive physical power-cut scanning on any embedded bootloader using only 3 wires (`Power`, `Ready`, `Phase`).

---

## Quick Start

### 1. PC Zero-Hardware Simulation Self-Test (8 Test Suites)

```bash
# Default configuration (RAM + CRC32 + EC + 87 mid-op power cuts + delta)
make clean test

# Full Direct-XIP + SHA-256 + Sign-Verify + Anti-Rollback + Golden Slot 0
CFLAGS="-std=c99 -Wall -Wextra -Werror -O2 -DZTB_BOOT_MODE_XIP=1 -DZTB_HASH_ALGO=1 -DZTB_ENABLE_SIGN_VERIFY=1 -DZTB_ENABLE_ANTI_ROLLBACK=1 -DZTB_GOLDEN_SLOT0=1" make clean test

# Star-Topology Small-Patch Sub-Slots + SHA-256 + Sign + Anti-Rollback
CFLAGS="-std=c99 -Wall -Wextra -Werror -O2 -DZTB_STAR_DELTA_MODE=1 -DZTB_GOLDEN_SLOT0=1 -DZTB_HASH_ALGO=1 -DZTB_ENABLE_SIGN_VERIFY=1 -DZTB_ENABLE_ANTI_ROLLBACK=1" make clean test
```

### 2. Packaging & Delta Patch Generation (Zero-Dependency Python 3)

```bash
# Wrap raw .bin with 32B ZIMG v1 header
python tools/ztb_pack.py app_v0.bin app_v0_ztb.bin --load-addr 0x20001000 --security-ver 1
python tools/ztb_pack.py app_v1.bin app_v1_ztb.bin --load-addr 0x20001000 --security-ver 2

# Generate ZDIF v1 streaming delta patch with built-in byte-exact round-trip self-verification
python tools/ztb_diff_gen.py app_v0_ztb.bin app_v1_ztb.bin v0_to_v1.zdiff
```

---

## Architecture

![ZeroTBoot Firmware Load & Upgrade Flowchart](docs/ztb_flowchart.jpg)

1. **Read-Only Boot Decision (`ztb_boot_run`)**: Scans all slots, checks warm-reset SRAM liveness counter, selects valid slot with highest `seq`, loads & verifies in a single pass (RAM copy, Direct-XIP, or star-patch RAM reconstruction), arms watchdog, and jumps. Any static/dynamic failure persistently invalidates the bad slot and rolls back automatically.
2. **Power-Loss-Safe Upgrade (`ztb_upgrade_*` / `ztb_diff_*`)**: Always writes to an invalid or oldest valid slot (`target != active`), increments EC on erase, verifies integrity/anti-rollback/signature, and commits via the single 512B ID area (`id_crc32`).
3. **Background In-App OTA**: Because `target != active` and `core/` holds zero `.bss` static caches, applications can directly invoke `ztb_upgrade_*` / `ztb_diff_*` while running and soft-reset upon commit.

---

## Repository Layout

```text
ZeroTBoot/
├── core/                         # Platform-independent C99 core
│   ├── ztb_config.h              # Config macros, ZIMG v1 header & HAL contract
│   ├── ztb_boot.c                # Read-only boot decision, loader & invalidation
│   ├── ztb_upgrade.c             # Flash alignment engine, EC counter & streaming upgrade
│   ├── ztb_crc32.c               # Streaming IEEE 802.3 CRC32
│   ├── ztb_hash.h / ztb_sha256.c # Pluggable hash layer & built-in FIPS 180-4 SHA-256
│   ├── ztb_diff.h / ztb_diff.c   # Streaming delta & star small-patch engine (~512B RAM)
│   └── ztb_plat_defaults.c       # Weak default implementations (WDT, log, XIP, sign hook)
├── ports/                        # Reference platform ports (vendor-SDK-free)
│   ├── pc_sim/                   # PC NOR Flash simulator with mid-op power-loss injection
│   ├── stm32/                    # STM32 HAL reference port (Direct-XIP + ECC Flash)
│   ├── bm3138/                   # Cortex-M7 + internal Flash (+ 3-wire power-loss DUT port)
│   └── bm3142/                   # Cortex-M4F + QSPI NOR (+ SysTick reset-injection port)
├── examples/
│   └── pc_sim_test.c             # 8-suite PC self-test (power cuts, rollback, security, delta)
├── testbench/                    # Universal 3-wire physical power-loss testbench controller
├── tools/                        # Zero-dependency Python 3 pack & diff tools
├── docs/                         # Flowchart & star small-patch architecture spec
├── CMakeLists.txt / Makefile
├── README.md / README_EN.md
└── CHANGELOG.md
```

---

## Modular Architecture & Custom Extension Points

ZeroTBoot separates its **immutable power-loss-safe core** from **6 pluggable / replaceable extension points**. The 3 core files (`core/ztb_boot.c`, `core/ztb_upgrade.c`, `core/ztb_crc32.c`) handle slot scanning, boot decision, Flash alignment, EC wear counting, and atomic ID commits, and typically require **zero modification**.

| Extension Point | How to Customize / Replace | Typical Targets |
| :--- | :--- | :--- |
| **1. Storage Media & Layout** | Implement `ztb_plat_flash_*()` and `ztb_slot_layouts[]` | Internal Flash, ECC Flash, QSPI/SPI NOR, FRAM, EEPROM; equal slots or star heterogeneous sub-slots |
| **2. Transport / OTA Channel** | Completely external to `core/`; stream chunks into `ztb_upgrade_*()` / `ztb_diff_*()` | UART, RS485, CAN, BLE, LoRa, 4G/HTTP, Ethernet, or background in-App OTA |
| **3. Firmware Hash / Digest** | Set `ZTB_HASH_ALGO=2` and implement `ztb_plat_hash_init/update/final()` (`core/ztb_hash.h`) | SM3, hardware SHA accelerators, custom digests (`0`=CRC32, `1`=built-in pure C SHA-256) |
| **4. Asymmetric Signature** | Set `ZTB_ENABLE_SIGN_VERIFY=1` and override weak `ztb_plat_verify_signature()` | Ed25519, ECDSA P-256, SM2, Secure Element (fail-closed by default) |
| **5. Delta / Compression Algo** | Replace the 5 functions in `core/ztb_diff.c` (`begin/feed/finish/probe_patch/load_to_ram`) | Swap built-in `ZDIF v1` for `OP_ADD + Zero-RLE`, HDiffPatch, detools, LZSS/Heatshrink (`ztb_boot.c` & `ztb_upgrade.c` are 100% format-agnostic) |
| **6. Board Helper Hooks** | Override `ZTB_WEAK` symbols in `core/ztb_plat_defaults.c` | DMA RAM copy (`ztb_plat_ram_read/write`), watchdog (`wdt_start/kick`), logging (`ztb_log`), XIP base (`xip_base`), warm-reset SRAM (`boot_shared`) |

---

## Porting Guide

Add `core/` source files and implement one `ztb_port_<chip>.c` file (see [ports/stm32/README.md](ports/stm32/README.md), [ports/bm3138/README.md](ports/bm3138/README.md), and [ports/bm3142/README.md](ports/bm3142/README.md)):

- **Required (1 layout table + 8 HAL primitives)**: `ztb_slot_layouts[]`, `ztb_plat_flash_geometry()`, `ztb_plat_flash_erase_block()`, `ztb_plat_flash_write()`, `ztb_plat_flash_read()`, `ztb_plat_ram_layout()`, `ztb_plat_jump_to()`, `ztb_plat_hw_init()`, `ztb_plat_reset()`.
- **Optional Weak Hooks**: `ztb_plat_boot_shared()` (runtime crash self-healing), `ztb_plat_wdt_start/kick()`, `ztb_plat_xip_base()`, `ztb_plat_verify_signature()`, `ztb_log()`.
- **App Health Confirmation**: On healthy startup, clear the warm-reset attempt counter:
  ```c
  ztb_boot_shared_t *sh = ztb_plat_boot_shared();
  if (sh && sh->magic == ZTB_BOOT_SHARED_MAGIC) {
      sh->attempt_cnt = 0;
      sh->boot_status = 2;
  }
  ```

---

## Compile-Time Configuration

| Macro | Default | Description |
| --- | :---: | --- |
| `ZTB_SLOT_COUNT` | `3` | Number of firmware slots (`>= 2`; `>= 3` recommended) |
| `ZTB_ID_AREA_SIZE` | `4KB` | ID area sector size (multiple of `erase_min`) |
| `ZTB_FW_AREA_SIZE` | `64KB` | Full firmware area size (multiple of `erase_min`) |
| `ZTB_BOOT_MAX_ATTEMPTS` | `3` | Max unconfirmed consecutive boots before dynamic rollback |
| `ZTB_BOOT_VERIFY_RAM_COPY` | `1` | Byte-for-byte RAM readback verification after copy (`0` for faster boot) |
| `ZTB_ENABLE_EC` | `1` | Enable stateless NOR EC wear counting (`0` to disable for ECC Flash) |
| `ZTB_EC_AREA_SIZE` | `4KB` | EC area size when `ZTB_ENABLE_EC=1` |
| `ZTB_EC_RESERVE_THRESHOLD` | `5` | Remaining writable bit threshold to retire a worn slot |
| `ZTB_INVALIDATE_BY_ERASE` | `0` | `1` = erase ID sector instead of writing `magic=0` (for ECC Flash) |
| `ZTB_BOOT_MODE_XIP` | `0` | `1` = Direct-XIP in-place execution (requires `ztb_plat_xip_base()`) |
| `ZTB_GOLDEN_SLOT0` | `0` | `1` = lock Slot 0 as read-only factory golden slot (`ZTB_SLOT_COUNT >= 3`) |
| `ZTB_HASH_ALGO` | `0` | `0` = CRC32, `1` = built-in SHA-256, `2` = custom callback (SM3/HW) |
| `ZTB_ENABLE_SIGN_VERIFY` | `0` | `1` = call fail-closed `ztb_plat_verify_signature()` before commit |
| `ZTB_ENABLE_ANTI_ROLLBACK` | `0` | `1` = enforce monotonic `security_ver` at upgrade commit |
| `ZTB_STAR_DELTA_MODE` | `0` | `1` = star small-patch sub-slots (1 large Golden Slot 0 + compact patch slots; RAM mode only) |
| `ZTB_DELTA_SLOT_SIZE` | `16KB` | Compact patch sub-slot capacity when `ZTB_STAR_DELTA_MODE=1` |
| `ZTB_ENABLE_GOLDEN_UPDATE` | `0` | ⚠️ **Use with caution!** `1` = enable privileged `ztb_golden_update_*()` to full-flash `Slot 0` (NOT power-loss-safe during erase/write; DO NOT power off; auto-invalidates old patch sub-slots) |

---

## Verification & Testbench

| Verification Tier | Platform | Scale & Granularity | Result |
| --- | --- | --- | --- |
| PC Mid-Op Power-Loss Sim | Host (`examples/pc_sim_test.c`) | Every Flash erase/write primitive cut + 4-config matrix | **0 bricks**, 100% PASS |
| On-Chip SysTick Reset Sweep | Cortex-M4F + W25Q128JV (`ports/bm3142/`) | **10,534** fixed-step `NVIC_SystemReset()` injections | **0 bricks**, 100% boot/rollback |
| Real Physical Power Cuts | Cortex-M7 (BM3138) + BM3139 3-wire bench | **8,010** real MOSFET power cuts (**10 μs** commit step) | **0 bricks**, 37 consecutive full upgrades post-sweep |

See [testbench/README.md](testbench/README.md) for wiring and controller porting details.

---

## Version History & Roadmap

- **`v1.0.0` ~ `v1.4.1` (Released)**: Core baseline (`v1.0.0`) → Direct-XIP & Golden Slot 0 (`v1.1.0`) → Pluggable SHA-256 / Sign / Anti-Rollback (`v1.2.0`) → STM32 HAL Port (`v1.3.0`) → Rolling-Baseline Delta (`v1.4.0`) → Star-Topology Small-Patch Sub-Slots (`v1.4.1`).
- **`v1.5+`**: Unified `ZIMG`/`ZDIF` auto-dispatch stream API, `hw_id` hardware compatibility lock, `OP_ADD` optimization in `ztb_diff_gen.py`, GD32/RISC-V ports & GitHub Actions CI.
- **`v2.x+`**: Optional Ed25519/SM2/SM4 crypto adapters, hardware OTP anti-rollback hook, resume-on-disconnect OTA, multi-core atomic updates, and MISRA-C compliance pack.

## License

TBD (Apache-2.0 / MIT / Dual-License planned upon public release).
