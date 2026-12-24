# Changelog

All notable changes to **ZeroTBoot** are documented in this file.
Versioning follows [Semantic Versioning](https://semver.org/).

## [v1.4.1] - 2026-12-24

### Added & Changed
- **Star-topology small-patch sub-slot mode (`ZTB_STAR_DELTA_MODE=1`, `ZTB_DELTA_SLOT_SIZE`)**: 1 large read-only Golden Slot 0 (`ZTB_FW_AREA_SIZE`) + $N-1$ compact patch sub-slots (`ZTB_DELTA_SLOT_SIZE`, saving 44%~60%+ Flash).
  - Upgrade path verifies `Slot 0` 512B ID area (`base_len`/`base_crc`) in microseconds without erasing Flash, writes `.zdiff` raw into the target sub-slot, runs a 128B-buffer dry-run reconstruction to verify `new_crc` / anti-rollback / signature, and commits the 512B ID area (`slot_flags=PATCH`, `patch_len`).
  - Boot path (`ztb_diff_load_to_ram`) reconstructs `Slot 0 + sub-slot patch` directly into target RAM in a single pass with zero redundant reads, verifying the reconstructed digest against the sub-slot ID area.
- **Unified `fw_crc` across all hash modes**: `ZTB_ID_FWCRC_OFFSET` (`0x00C`) always stores the true IEEE CRC32 even when `ZTB_HASH_ALGO=1` (SHA-256), ensuring reliable baseline fingerprint matching.
- **Hardened boundaries**: per-slot capacity checks (`ztb_slot_area_size`) prevent oversized full images from overflowing small patch sub-slots; golden `Slot 0` physical corruption exits cleanly to `ZTB_BOOT_NEED_UPGRADE` without looping.
- **Design doc & tests**: added `docs/star_delta_design.md`, compact heterogeneous layout in `ports/pc_sim/ztb_flash_port.c`, and RAM byte-exact verification in `examples/pc_sim_test.c`.

## [v1.4.0] - 2026-12-24

### Added
- **Constant-baseline streaming delta update (`core/ztb_diff.h`, `core/ztb_diff.c`)**: uses the active slot as read-only baseline, decodes `ZDIF v1` (`COPY` / `DATA` / `ADD`) into the target slot via `ztb_upgrade_*` (~512 B RAM, zero `malloc`, preserves single-commit-point power-loss safety).
- **Offline delta patch generator (`tools/ztb_diff_gen.py`)**: zero-dependency Python tool generating `ZDIF v1` patches with built-in byte-exact round-trip verification.
- **Baseline fingerprint exposure**: added `fw_crc` field to `ztb_slot_status_t` so devices can report `(fw_len, fw_crc)` to OTA hosts for baseline matching.
- **Expanded PC self-tests**: Suite 8 verifying `fw_crc` baseline fingerprint, 13B-fragmented streaming delta update, and mid-delta power-loss safety.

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
