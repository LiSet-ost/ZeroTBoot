/**
 * ztb_pl_ctrl.c - 通用“自同步相位锚定”物理断电注入控制器核心实现（平台无关）
 *
 * 相比原始 BM3139 单板代码的关键工程增强：
 *   1) 全程使用无符号差值 (now - t0) 计时，免疫 32 位微秒计数器 71 分钟回绕；
 *   2) 脉宽高电平测量增加超时保护，防止被测件在拉高脉冲期间死机导致控制器卡死；
 *   3) 阶段数量、脉宽窗口、步长表、失败重试上限全部参数化配置，零芯片寄存器依赖。
 */
#include "ztb_pl_ctrl.h"
#include <string.h>

#define PL_LOG(hal, ...) do { if ((hal)->log) (hal)->log(__VA_ARGS__); } while (0)

static void delay_us(const ztb_pl_hal_t *hal, uint32_t us)
{
    uint32_t t0 = hal->time_us();
    while ((uint32_t)(hal->time_us() - t0) < us) {
        /* busy wait for microsecond precision */
    }
}

/* 测量一次高电平脉冲宽度（调用前已检测到高电平），带超时防卡死 */
static bool measure_high_pulse_us(const ztb_pl_hal_t *hal, uint32_t max_wait_us, uint32_t *width_us)
{
    uint32_t t_rise = hal->time_us();
    while (hal->phase_read()) {
        if ((uint32_t)(hal->time_us() - t_rise) > max_wait_us) {
            return false;
        }
    }
    *width_us = (uint32_t)(hal->time_us() - t_rise);
    return true;
}

static bool pulse_matches_phase(const ztb_pl_phase_cfg_t *p, uint32_t width_us)
{
    return (width_us >= p->pulse_min_us) && (width_us <= p->pulse_max_us);
}

ztb_pl_err_t ztb_pl_ctrl_run(const ztb_pl_config_t *cfg,
                             const ztb_pl_hal_t *hal,
                             ztb_pl_stats_t *stats_out)
{
    ztb_pl_stats_t st;
    uint32_t p_now = 0;
    uint32_t count = 0;
    uint32_t consec_err = 0;

    if (!cfg || !hal || !hal->power_set || !hal->ready_read || !hal->phase_read || !hal->time_us)
        return ZTB_PL_ERR_PARAM;
    if (cfg->scan_phase_count == 0 || cfg->scan_phase_count > ZTB_PL_MAX_PHASES)
        return ZTB_PL_ERR_PARAM;

    memset(&st, 0, sizeof(st));

    while (1) {
        uint32_t step_us = cfg->phases[p_now].step_us;
        uint32_t t_cycle_start = hal->time_us();
        uint32_t t0, pulse_us = 0;
        bool next_phase_hit = false;
        ztb_pl_err_t cycle_err = ZTB_PL_OK;

        st.last_phase    = p_now;
        st.last_step_idx = count;

        /* 1. 给被测件上电 */
        hal->power_set(true);

        /* 2. 等待被测件固件加载完成（就绪握手高电平） */
        t0 = hal->time_us();
        while (!hal->ready_read()) {
            if ((uint32_t)(hal->time_us() - t0) >= cfg->load_timeout_us) {
                cycle_err = ZTB_PL_ERR_LOAD_TIMEOUT;
                goto handle_error;
            }
        }

        /* 全部阶段已扫完，且最后一次上电加载通过 -> 测试圆满结束 */
        if (p_now >= cfg->scan_phase_count) {
            PL_LOG(hal, "====test P:%u Count:%u[%u] test is ok====\r\n",
                   (unsigned)p_now, (unsigned)count, (unsigned)step_us);
            PL_LOG(hal, "====test end (total=%u, errors=%u)====\r\n",
                   (unsigned)st.total_injections, (unsigned)st.total_errors);
            if (stats_out) *stats_out = st;
            return ZTB_PL_OK;
        }

        /* 3. 等待目标阶段跃迁脉冲（当次上电重新锚定相位基准） */
        {
            bool aim_found = false;
            t0 = hal->time_us();
            while ((uint32_t)(hal->time_us() - t0) <= cfg->phase_timeout_us) {
                if (hal->phase_read()) {
                    if (!measure_high_pulse_us(hal, cfg->phase_timeout_us, &pulse_us))
                        break;
                    st.last_pulse_us = pulse_us;
                    if (pulse_matches_phase(&cfg->phases[p_now], pulse_us)) {
                        aim_found = true;
                        break;
                    }
                }
            }
            if (!aim_found) {
                cycle_err = ZTB_PL_ERR_AIM_PHASE_TMO;
                goto handle_error;
            }
        }

        /* 4. 锚定后延时 step_us * count 注入断电；若提前收到顺位下一阶段脉冲则立即断电并切阶段 */
        {
            uint32_t delay_target = step_us * count;
            t0 = hal->time_us();
            while ((uint32_t)(hal->time_us() - t0) <= delay_target) {
                if (hal->phase_read()) {
                    if (!measure_high_pulse_us(hal, cfg->phase_timeout_us, &pulse_us)) {
                        cycle_err = ZTB_PL_ERR_NEXT_PHASE_BAD;
                        goto handle_error;
                    }
                    st.last_pulse_us = pulse_us;
                    if (pulse_matches_phase(&cfg->phases[p_now + 1U], pulse_us)) {
                        next_phase_hit = true;
                        break;
                    } else {
                        cycle_err = ZTB_PL_ERR_NEXT_PHASE_BAD;
                        goto handle_error;
                    }
                }
            }
        }

        /* 5. 精准切断供电并记录统计 */
        hal->power_set(false);
        {
            uint32_t elapsed_us = (uint32_t)(hal->time_us() - t_cycle_start);
            st.total_injections++;
            st.per_phase_counts[p_now]++;
            consec_err = 0;

            PL_LOG(hal, "====test P:%u Count:%u[%u] test is ok us:%u====\r\n",
                   (unsigned)p_now, (unsigned)count, (unsigned)step_us, (unsigned)elapsed_us);
        }

        count++;
        delay_us(hal, cfg->cycle_delay_us);

        if (next_phase_hit) {
            p_now++;
            count = 0;
        }
        continue;

    handle_error:
        hal->power_set(false);
        st.total_errors++;
        consec_err++;

        PL_LOG(hal, "====test P:%u Count:%u[%u] test is er (code=%d, pulse=%u us)====\r\n",
               (unsigned)p_now, (unsigned)count, (unsigned)step_us,
               (int)cycle_err, (unsigned)st.last_pulse_us);

        delay_us(hal, cfg->cycle_delay_us);

        if (cfg->max_retries > 0 && consec_err >= cfg->max_retries) {
            if (stats_out) *stats_out = st;
            return cycle_err;
        }
    }
}
