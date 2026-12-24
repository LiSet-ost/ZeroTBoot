/**
 * ZeroTBoot PC 模拟全功能自测程序
 * 覆盖验证：
 *   1) 空片检测 NEED_UPGRADE 与首次烧录
 *   2) 多轮反向滚动升级与 seq 递增选槽
 *   3) 升级全过程逐操作断电注入（穷举每一次擦/写原语半途断电，验证 0 变砖）
 *   4) 静态缺陷检测（固件区位损坏 -> 边搬边算 fw_crc 拦截 -> 即时无效化并回退次新槽）
 *   5) 动态缺陷检测（连续 3 次未健康确认温复位 -> 自动无效化并回退次新槽）
 *   6) EC 磨损废弃阈值与“可用槽仅剩 1 个时拒绝升级”边界保护
 */
#include "ztb_config.h"
#include "ztb_sim.h"
#include <stdio.h>
#include <string.h>
#include <assert.h>

static void wr32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

#if ZTB_ENABLE_SIGN_VERIFY
static int g_sign_allow = 1;
ztb_err_t ztb_plat_verify_signature(const uint8_t *digest, uint32_t digest_len,
                                    uint32_t fw_base, uint32_t fw_len)
{
    (void)digest; (void)digest_len; (void)fw_base; (void)fw_len;
    return g_sign_allow ? ZTB_OK : ZTB_ERR_VERIFY;
}
#endif

/* 构造带 32B ZIMG v1 镜像头的测试固件（含安全版本号） */
static void make_test_image_sv(uint8_t *buf, uint32_t total_len,
                               uint32_t load_addr, uint8_t seed, uint32_t sec_ver)
{
    memset(buf, 0xFF, ZTB_IMAGE_HEADER_SIZE);
    wr32_le(&buf[ZTB_IMAGE_MAGIC_OFFSET],   ZTB_IMAGE_MAGIC);
    wr32_le(&buf[ZTB_IMAGE_VERSION_OFFSET], ZTB_IMAGE_VERSION_VALUE);
    wr32_le(&buf[ZTB_IMAGE_HDRLEN_OFFSET],  ZTB_IMAGE_HEADER_SIZE);
    wr32_le(&buf[ZTB_IMAGE_LOAD_OFFSET],    load_addr);
    wr32_le(&buf[ZTB_IMAGE_FLAGS_OFFSET],   0U);
    wr32_le(&buf[ZTB_IMAGE_SECVER_OFFSET],  sec_ver);
    for (uint32_t i = ZTB_IMAGE_HEADER_SIZE; i < total_len; i++) {
        buf[i] = (uint8_t)((seed + i * 31U) & 0xFFU);
    }
}

static void make_test_image(uint8_t *buf, uint32_t total_len, uint32_t load_addr, uint8_t seed)
{
    make_test_image_sv(buf, total_len, load_addr, seed, 0U);
}

/* 标准外层引导循环：直接调用基座便捷入口 ztb_boot_run() */
static ztb_boot_result_t boot_with_recovery(void)
{
    return ztb_boot_run();
}

/* 模拟应用启动成功后清零尝试计数 */
static void app_confirm_healthy(void)
{
    ztb_boot_shared_t *bs = ztb_plat_boot_shared();
    if (bs) {
        bs->attempt_cnt = 0;
        bs->boot_status = 2;
    }
}

int main(void)
{
    static uint8_t img[4096];
    uint32_t load_addr = 0, seq = 0, fw_len = 0;
    ztb_boot_result_t res;

    printf("========== ZeroTBoot PC Simulation Self-Test ==========\n");

    /* 1. 空片与首次烧录 */
    ztb_sim_init();
    assert(ztb_factory_ec_init() == ZTB_OK);
    assert(boot_with_recovery() == ZTB_BOOT_NEED_UPGRADE);

    make_test_image(img, sizeof(img), 0x20001000U, 0x11U);
    assert(ztb_upgrade_run(img, sizeof(img)) == ZTB_OK);

    ztb_sim_cold_reset();
    res = boot_with_recovery();
    assert(res < ZTB_SLOT_COUNT);
    assert(ztb_sim_get_last_jump(&load_addr, &seq, &fw_len));
    assert(load_addr == 0x20001000U && seq == 1U && fw_len == sizeof(img));
    app_confirm_healthy();
    printf("[PASS] 1. Empty flash & initial boot (seq=%u)\n", (unsigned)seq);

    /* 2. 多轮反向滚动升级 */
    for (uint32_t round = 2; round <= 5; round++) {
        make_test_image(img, sizeof(img), 0x20001000U, (uint8_t)(0x10U + round));
        assert(ztb_upgrade_run(img, sizeof(img)) == ZTB_OK);
        ztb_sim_cold_reset();
        res = boot_with_recovery();
        assert(res < ZTB_SLOT_COUNT);
        assert(ztb_sim_get_last_jump(&load_addr, &seq, &fw_len));
        assert(seq == round);
        app_confirm_healthy();
    }
    printf("[PASS] 2. Reverse-rolling multi-slot upgrades (seq=2..5)\n");

    /* 3. 逐次 Flash 擦/写操作半途断电穷举注入 */
    uint32_t base_seq = seq;
    int injected_count = 0;
    for (int op = 1; op <= 200; op++) {
        make_test_image(img, sizeof(img), 0x20001000U, (uint8_t)(0x50U + op));
        ztb_sim_inject_power_loss_after(op);
        ztb_err_t uerr = ztb_upgrade_run(img, sizeof(img));
        ztb_sim_inject_power_loss_after(0);

        ztb_sim_cold_reset();
        res = boot_with_recovery();
        assert(res < ZTB_SLOT_COUNT);
        assert(ztb_sim_get_last_jump(&load_addr, &seq, &fw_len));
        if (uerr != ZTB_OK) {
            /* 半途断电必须回退到旧有效版本 */
            assert(seq == base_seq);
            injected_count++;
        } else {
            /* 升级完整完成则切到新版本并停止扫描 */
            assert(seq == base_seq + 1U);
            base_seq = seq;
            break;
        }
    }
    assert(injected_count > 10);
    printf("[PASS] 3. Exhaustive mid-op power-loss injection (%d cuts, 0 bricks, final seq=%u)\n",
           injected_count, (unsigned)base_seq);

    /* 4. 静态缺陷检测：破坏当前最新槽的固件区字节 -> fw_crc 拦截并回退次新槽 */
    uint32_t latest_slot = res;
    ztb_sim_corrupt_flash(ztb_slot_layouts[latest_slot].fw_base + 128U, 0x00U);
    ztb_sim_cold_reset();
    res = boot_with_recovery();
    assert(res < ZTB_SLOT_COUNT && res != latest_slot);
    assert(ztb_sim_get_last_jump(&load_addr, &seq, &fw_len));
    assert(seq == base_seq - 1U);
    printf("[PASS] 4. Static firmware corruption -> auto-invalidated & rolled back (seq=%u)\n",
           (unsigned)seq);

    /* 5. 动态缺陷检测：模拟新版本连续 3 次启动后未确认即温复位 -> 自动回退 */
    make_test_image(img, sizeof(img), 0x20001000U, 0xAAU);
    assert(ztb_upgrade_run(img, sizeof(img)) == ZTB_OK);
    ztb_sim_cold_reset();
    uint32_t crash_slot = 0xFFU;
    for (uint32_t attempt = 1; attempt <= ZTB_BOOT_MAX_ATTEMPTS; attempt++) {
        ztb_sim_clear_last_jump();
        res = boot_with_recovery();
        assert(res < ZTB_SLOT_COUNT);
        if (attempt == 1) crash_slot = res;
        assert(res == crash_slot);
        /* 故意不调用 app_confirm_healthy()，模拟启动后崩溃/看门狗温复位 */
    }
    /* 第 ZTB_BOOT_MAX_ATTEMPTS + 1 次启动：触发超限无效化并回退到次新槽 */
    ztb_sim_clear_last_jump();
    res = boot_with_recovery();
    assert(res < ZTB_SLOT_COUNT && res != crash_slot);
    app_confirm_healthy();
    printf("[PASS] 5. Dynamic crash loop (%u attempts) -> auto-invalidated & rolled back to slot %u\n",
           (unsigned)ZTB_BOOT_MAX_ATTEMPTS, (unsigned)res);

#if ZTB_ENABLE_EC
    /* 6. EC 耗尽保护：2 个槽耗尽至 <= 阈值（5），仅剩 1 个可用槽 -> 必须拒绝升级 */
    uint32_t running_slot = res;
    for (uint32_t s = 0; s < ZTB_SLOT_COUNT; s++) {
        if (s != running_slot) {
            ztb_sim_exhaust_ec(s, ZTB_EC_RESERVE_THRESHOLD);
        }
    }
    make_test_image(img, sizeof(img), 0x20001000U, 0xBBU);
    assert(ztb_upgrade_run(img, sizeof(img)) == ZTB_ERR_EC_EXHAUSTED);
    printf("[PASS] 6. EC exhaustion protection (<=1 available slot -> upgrade rejected)\n");
#else
    printf("[SKIP] 6. EC disabled (ZTB_ENABLE_EC=0)\n");
#endif

#if ZTB_GOLDEN_SLOT0
    /* 黄金槽保护验证：连续多轮升级后，Slot 0 的原始出厂固件必须保持 seq=1 且未被覆盖 */
    ztb_sim_init();
    assert(ztb_factory_ec_init() == ZTB_OK);
    for (uint32_t v = 1; v <= 5; v++) {
        make_test_image(img, sizeof(img), 0x20001000U, (uint8_t)(0x50U + v));
        assert(ztb_upgrade_run(img, sizeof(img)) == ZTB_OK);
    }
    {
        ztb_slot_status_t st_g[ZTB_SLOT_COUNT];
        assert(ztb_slots_query(st_g) == ZTB_OK);
        assert(st_g[0].valid && st_g[0].seq == 1U);
    }
    printf("[PASS] 6b. Golden Slot 0 remained untouched after 5 rolling upgrades\n");
#endif

#if ZTB_ENABLE_ANTI_ROLLBACK || ZTB_ENABLE_SIGN_VERIFY
    /* 7. 安全策略测试：防降级 (security_ver) 与验签拒绝 */
    ztb_sim_init();
    assert(ztb_factory_ec_init() == ZTB_OK);
    make_test_image_sv(img, sizeof(img), 0x20001000U, 0x71U, 2U);
    assert(ztb_upgrade_run(img, sizeof(img)) == ZTB_OK);
#if ZTB_ENABLE_ANTI_ROLLBACK
    make_test_image_sv(img, sizeof(img), 0x20001000U, 0x72U, 1U);
    assert(ztb_upgrade_run(img, sizeof(img)) == ZTB_ERR_ROLLBACK);
    make_test_image_sv(img, sizeof(img), 0x20001000U, 0x73U, 3U);
    assert(ztb_upgrade_run(img, sizeof(img)) == ZTB_OK);
#endif
#if ZTB_ENABLE_SIGN_VERIFY
    g_sign_allow = 0;
    make_test_image_sv(img, sizeof(img), 0x20001000U, 0x74U, 4U);
    assert(ztb_upgrade_run(img, sizeof(img)) == ZTB_ERR_VERIFY);
    g_sign_allow = 1;
#endif
    printf("[PASS] 7. Security policy checks (anti-rollback=%d, sign-verify=%d)\n",
           (int)ZTB_ENABLE_ANTI_ROLLBACK, (int)ZTB_ENABLE_SIGN_VERIFY);
#else
    printf("[SKIP] 7. Anti-rollback & sign-verify disabled\n");
#endif

    printf("========== ALL 7 TEST SUITES PASSED (mode=%s, hash=%d, golden0=%d) ==========\n",
           ZTB_BOOT_MODE_XIP ? "XIP" : "RAM", (int)ZTB_HASH_ALGO, (int)ZTB_GOLDEN_SLOT0);
    return 0;
}
