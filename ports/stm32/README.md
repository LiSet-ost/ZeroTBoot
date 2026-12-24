# STM32（HAL + 片内 ECC Flash + Direct-XIP）参考移植

[ztb_port_stm32.c](ztb_port_stm32.c) 示范了在主流 STM32（如 STM32G4 / STM32L4 等带 ECC 双字编程片内 Flash 的 Cortex-M4/M7）上集成 ZeroTBoot 的最小实现：

- **Direct-XIP 原地执行**：开启 `-DZTB_BOOT_MODE_XIP=1`，无需将大固件拷贝至 SRAM，直接在片内 Flash 原地流式校验摘要后重设 `SCB->VTOR` 与 `MSP` 跳转。
- **片内 ECC Flash 兼容**：开启 `-DZTB_INVALIDATE_BY_ERASE=1` 与 `-DZTB_ENABLE_EC=0`，彻底避免对同一 64-bit 写单元执行二次 `1→0` 覆写触发 ECC BusFault。
- **推荐编译选项**：
  ```text
  -DZTB_PLAT_STM32
  -DZTB_BOOT_MODE_XIP=1
  -DZTB_INVALIDATE_BY_ERASE=1
  -DZTB_ENABLE_EC=0
  -DZTB_ID_AREA_SIZE=2048
  -DZTB_FW_AREA_SIZE=65536
  ```
- **链接脚本要点**：在 `.ld` / `.sct` 中保留 `.noinit` 段存放 `g_stm32_boot_shared`（温复位不初始化），即可启用运行期连续崩溃自动回退。
