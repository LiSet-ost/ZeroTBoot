/**
 * ZeroTBoot PC 模拟平台扩展控制接口（供单元测试与断电注入仿真使用）
 */
#ifndef ZTB_SIM_H
#define ZTB_SIM_H

#include "ztb_config.h"

/* 初始化模拟 Flash（全 0xFF）、模拟 RAM 及启动共享区 */
void ztb_sim_init(void);

/* 模拟真实掉电（清空掉电不保持的 SRAM 启动共享区与运行 RAM） */
void ztb_sim_cold_reset(void);

/* 设置断电故障注入：在第 N 次 Flash 擦/写原语调用时注入半途断电（<=0 表示关闭） */
void ztb_sim_inject_power_loss_after(int op_countdown);

/* 获取最近一次成功加载并跳转的固件信息 */
bool ztb_sim_get_last_jump(uint32_t *load_addr, uint32_t *seq, uint32_t *fw_len);

/* 清除最近一次跳转记录 */
void ztb_sim_clear_last_jump(void);

/* 模拟在指定 Flash 偏移处发生单向 1->0 位损坏（用于测试静态缺陷校验回退） */
void ztb_sim_corrupt_flash(uint32_t addr, uint8_t mask_and);

/* 模拟耗尽某槽 EC 区，仅保留 rem_bits 个 bit '1'（用于测试废弃槽与剩 1 槽拒绝升级） */
void ztb_sim_exhaust_ec(uint32_t slot, uint32_t rem_bits);

#endif /* ZTB_SIM_H */
