# Changelog

All notable changes to **ZeroTBoot** are documented in this file.
Versioning follows [Semantic Versioning](https://semver.org/).

## [v1.3.0] - 2026-12-24

### Added
- **STM32 HAL reference port (`ports/stm32/`)**: `ztb_port_stm32.c` & `README.md` demonstrating internal ECC Flash (`ZTB_INVALIDATE_BY_ERASE=1`, `ZTB_ENABLE_EC=0`), Direct-XIP (`ZTB_BOOT_MODE_XIP=1`), and `SCB->VTOR` / MSP jump.

## [v1.2.0] - 2026-12-24

### Added
- **Pluggable integrity hash (`ZTB_HASH_ALGO`)**: `0` = CRC32 (default), `1` = built-in zero-dependency FIPS 180-4 SHA-256 (`core/ztb_sha256.c`), `2` = custom platform hash callbacks (SM3 / hardware accelerator).
- **Asymmetric signature verification hook (`ZTB_ENABLE_SIGN_VERIFY=1`)**: fail-closed weak `ztb_plat_verify_signature()` invoked prior to ID area commit.
- **Anti-rollback protection (`ZTB_ENABLE_ANTI_ROLLBACK=1`)**: monotonic `security_ver` check at upgrade commit without interfering with fault-recovery rollback.
- **Packager update**: `tools/ztb_pack.py` adds `--security-ver` option and prints SHA-256 digest.
- **Expanded PC self-tests**: Suite 7 verifying anti-rollback rejection and signature-verification failure handling.

## [v1.1.0] - 2026-12-24

### Added
- **Direct-XIP mode (`ZTB_BOOT_MODE_XIP=1`)**: in-place Flash verification & execution with weak `ztb_plat_xip_base()`, supporting small-SRAM MCUs without RAM copy.
- **Read-only golden recovery slot (`ZTB_GOLDEN_SLOT0=1`)**: locks Slot 0 against upgrade overwrite and invalidation (requires `ZTB_SLOT_COUNT >= 3`).
- **Stateless `geo_get()`**: removed static cache variables in `core/ztb_upgrade.c` (zero `.bss` dependency for safe cross-boundary App invocation).

## [v1.0.0] - 2026-12-24

### Added
- Stateless N-slot reverse-rolling bootloader core (`core/ztb_config.h`, `ztb_boot.c`, `ztb_upgrade.c`, `ztb_crc32.c`, `ztb_plat_defaults.c`).
- Configurable wear counting (`ZTB_ENABLE_EC`, `ZTB_EC_RESERVE_THRESHOLD`) and ECC Flash invalidation (`ZTB_INVALIDATE_BY_ERASE`).
- Reference ports: PC NOR simulator (`ports/pc_sim/`), BM3138 (`ports/bm3138/` + physical power-loss test port), BM3142 (`ports/bm3142/` + SysTick reset-injection test port).
- Platform-independent 3-wire physical power-loss testbench controller (`testbench/ztb_pl_ctrl.c`).
- Firmware image packager (`tools/ztb_pack.py`), CMake/Makefile build files, and PC 6-suite self-test (`examples/pc_sim_test.c`).
