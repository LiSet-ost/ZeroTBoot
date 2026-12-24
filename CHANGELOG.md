# Changelog

All notable changes to **ZeroTBoot** are documented in this file.
Versioning follows [Semantic Versioning](https://semver.org/).

## [v1.0.0] - 2026-12-24

### Added
- Stateless N-slot reverse-rolling bootloader core (`core/ztb_config.h`, `ztb_boot.c`, `ztb_upgrade.c`, `ztb_crc32.c`, `ztb_plat_defaults.c`).
- Configurable wear counting (`ZTB_ENABLE_EC`, `ZTB_EC_RESERVE_THRESHOLD`) and ECC Flash invalidation (`ZTB_INVALIDATE_BY_ERASE`).
- Reference ports: PC NOR simulator (`ports/pc_sim/`), BM3138 (`ports/bm3138/` + physical power-loss test port), BM3142 (`ports/bm3142/` + SysTick reset-injection test port).
- Platform-independent 3-wire physical power-loss testbench controller (`testbench/ztb_pl_ctrl.c`).
- Firmware image packager (`tools/ztb_pack.py`), CMake/Makefile build files, and PC 6-suite self-test (`examples/pc_sim_test.c`).
