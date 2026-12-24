/**
 * ztb_pl_ctrl.h - 通用嵌入式固件升级“自同步相位锚定”物理断电注入控制器（平台无关核心）
 *
 * 原理：
 *   控制器仅需与被测件（DUT）连接 3 根信号线 + 1 个微秒级时钟：
 *     1) Power  (OUT)：控制被测件物理供电通断（如 MOSFET 开关）
 *     2) Ready  (IN) ：被测件固件加载成功就绪握手信号（高电平有效）
 *     3) Phase  (IN) ：被测件在升级各阶段跃迁沿发出的单线脉宽编码信号
 *
 * 适用范围：
 *   不绑定 ZeroTBoot，也不绑定特定 MCU，可用于测试任意嵌入式 Bootloader 的真实物理断电恢复能力。
 */
#ifndef ZTB_PL_CTRL_H
#define ZTB_PL_CTRL_H

#include <stdint.h>
#include <stdbool.h>

#ifndef ZTB_PL_MAX_PHASES
#define ZTB_PL_MAX_PHASES (8U)
#endif

/* 单个升级阶段的扫描配置 */
typedef struct {
    uint32_t step_us;       /* 本阶段断电注入步长（微秒），结束阶段填 0 */
    uint32_t pulse_min_us;  /* 识别本阶段脉冲的最小脉宽（微秒） */
    uint32_t pulse_max_us;  /* 识别本阶段脉冲的最大脉宽（微秒） */
} ztb_pl_phase_cfg_t;

/* 控制器全局参数 */
typedef struct {
    uint32_t load_timeout_us;   /* 上电后等待就绪握手超时（如 3000000 us） */
    uint32_t phase_timeout_us;  /* 等待阶段跃迁脉冲超时（如 10000000 us） */
    uint32_t cycle_delay_us;    /* 断电后放电与轮间等待时长（如 5000000 us） */
    uint32_t max_retries;       /* 同一断电点连续失败判定变砖上限（0 = 无限重试不终止） */
    uint32_t scan_phase_count;  /* 需要扫描的阶段数（不含最终完成阶段，phases 数组须提供 scan_phase_count + 1 项） */
    ztb_pl_phase_cfg_t phases[ZTB_PL_MAX_PHASES + 1U];
} ztb_pl_config_t;

/* 平台硬件抽象回调（移植到任意控制器 MCU 仅需实现这 5 个函数） */
typedef struct {
    void     (*power_set)(bool on);     /* 控制被测件供电：true=上电，false=断电 */
    bool     (*ready_read)(void);       /* 读取被测件加载就绪引脚电平 */
    bool     (*phase_read)(void);       /* 读取被测件阶段脉宽引脚电平 */
    uint32_t (*time_us)(void);          /* 单调递增微秒计数器（允许 32 位自然回绕） */
    void     (*log)(const char *fmt, ...); /* 可选日志输出回调，NULL 表示静默 */
} ztb_pl_hal_t;

/* 单轮/最终结果码 */
typedef enum {
    ZTB_PL_OK = 0,              /* 全部阶段扫描完成，零变砖 */
    ZTB_PL_ERR_PARAM,           /* 配置或 HAL 参数非法 */
    ZTB_PL_ERR_LOAD_TIMEOUT,    /* 加载就绪超时（疑似变砖，对应原 flag 1001） */
    ZTB_PL_ERR_AIM_PHASE_TMO,   /* 等待目标阶段脉冲超时（对应原 flag 1002） */
    ZTB_PL_ERR_NEXT_PHASE_BAD   /* 阶段跃迁异常/错配（对应原 flag 1003） */
} ztb_pl_err_t;

/* 运行统计信息 */
typedef struct {
    uint32_t total_injections;  /* 累计完成的断电注入次数 */
    uint32_t total_errors;      /* 累计异常次数 */
    uint32_t last_phase;        /* 结束/失败时所处阶段索引 */
    uint32_t last_step_idx;     /* 结束/失败时所处阶段内步序号 */
    uint32_t last_pulse_us;     /* 最近一次捕获到的脉冲宽度（微秒） */
    uint32_t per_phase_counts[ZTB_PL_MAX_PHASES]; /* 各阶段注入点数统计 */
} ztb_pl_stats_t;

/* 执行完整的多阶段自同步相位锚定物理断电扫描 */
ztb_pl_err_t ztb_pl_ctrl_run(const ztb_pl_config_t *cfg,
                             const ztb_pl_hal_t *hal,
                             ztb_pl_stats_t *stats_out);

#endif /* ZTB_PL_CTRL_H */
