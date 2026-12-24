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
#include "ztb_diff.h"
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

/* 构造测试用 ZDIF v1 补丁（保留前后公共段 OP_COPY，中间小段修改用 OP_DATA + OP_ADD） */
static uint32_t build_test_diff_patch(uint8_t *out, const uint8_t *base,
                                      const uint8_t *target, uint32_t len)
{
    uint32_t pos = 0;
    uint32_t bcrc = ztb_crc32(base, len);
    uint32_t ncrc = ztb_crc32(target, len);

    wr32_le(&out[pos], ZTB_DIFF_MAGIC);   pos += 4;
    wr32_le(&out[pos], ZTB_DIFF_VERSION); pos += 4;
    wr32_le(&out[pos], len);              pos += 4;
    wr32_le(&out[pos], bcrc);             pos += 4;
    wr32_le(&out[pos], len);              pos += 4;
    wr32_le(&out[pos], ncrc);             pos += 4;

    /* [0..1024): COPY */
    out[pos++] = ZTB_DIFF_OP_COPY;
    wr32_le(&out[pos], 0U);    pos += 4;
    wr32_le(&out[pos], 1024U); pos += 4;

    /* [1024..1088): DATA (64B 新增) */
    out[pos++] = ZTB_DIFF_OP_DATA;
    wr32_le(&out[pos], 64U);   pos += 4;
    memcpy(&out[pos], &target[1024], 64U); pos += 64U;

    /* [1088..1152): ADD (64B 差值叠加) */
    out[pos++] = ZTB_DIFF_OP_ADD;
    wr32_le(&out[pos], 1088U); pos += 4;
    wr32_le(&out[pos], 64U);   pos += 4;
    for (uint32_t i = 0; i < 64U; i++) {
        out[pos++] = (uint8_t)((target[1088U + i] - base[1088U + i]) & 0xFFU);
    }

    /* [1152..len): COPY */
    out[pos++] = ZTB_DIFF_OP_COPY;
    wr32_le(&out[pos], 1152U);       pos += 4;
    wr32_le(&out[pos], len - 1152U); pos += 4;

    out[pos++] = ZTB_DIFF_OP_END;
    return pos;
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
    /* 6. EC 耗尽保护：除当前运行槽外其余可写槽耗尽至 <= 阈值（5），仅剩 1 个可用槽 -> 必须拒绝升级 */
    uint32_t running_slot = res;
    for (uint32_t s = (ZTB_GOLDEN_SLOT0 ? 1U : 0U); s < ZTB_SLOT_COUNT; s++) {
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
    /* 6b. 黄金槽保护验证：首次灌装自动落盘 Slot 0（seq=1），此后 5 轮滚动升级绝不覆写 Slot 0 */
    ztb_sim_init();
    assert(ztb_factory_ec_init() == ZTB_OK);
    for (uint32_t v = 1; v <= 6; v++) {
        make_test_image(img, sizeof(img), 0x20001000U, (uint8_t)(0x50U + v));
        assert(ztb_upgrade_run(img, sizeof(img)) == ZTB_OK);
    }
    {
        ztb_slot_status_t st_g[ZTB_SLOT_COUNT];
        assert(ztb_slots_query(st_g) == ZTB_OK);
        assert(st_g[0].valid && st_g[0].seq == 1U);
        assert(st_g[1].valid && st_g[2].valid);
    }
    printf("[PASS] 6b. Golden Slot 0 provisioned (seq=1) & untouched after 5 rolling upgrades\n");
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

    /* 8. 星型固定基线流式差分升级（1 黄金槽 Slot 0 + 多子槽滚动：V0->V1 中途断电 + V0->V2 跨子槽） */
    {
        static uint8_t img_v0[4096], img_v1[4096], img_v2[4096], patch1[512], patch2[512];
        ztb_slot_status_t st_d[ZTB_SLOT_COUNT];
        uint32_t v0_seq = 0;
        ztb_sim_init();
        assert(ztb_factory_ec_init() == ZTB_OK);
        make_test_image_sv(img_v0, sizeof(img_v0), 0x20001000U, 0x30U, 1U);
#if ZTB_GOLDEN_SLOT0
        /* 开启黄金槽时，空片首次灌装自动落盘 Slot 0 (seq=1) */
        assert(ztb_upgrade_run(img_v0, sizeof(img_v0)) == ZTB_OK);
        v0_seq = 1U;
#else
        /* 未开启黄金槽时逆序写满 3 槽，使 Slot 0 持有 V0 (seq=3) 作为星型基线 */
        assert(ztb_upgrade_run(img_v0, sizeof(img_v0)) == ZTB_OK);
        assert(ztb_upgrade_run(img_v0, sizeof(img_v0)) == ZTB_OK);
        assert(ztb_upgrade_run(img_v0, sizeof(img_v0)) == ZTB_OK);
        v0_seq = 3U;
#endif
        assert(ztb_boot_query(st_d) == ZTB_OK);
        assert(st_d[0].valid && st_d[0].seq == v0_seq && st_d[0].fw_len == sizeof(img_v0));
#if (ZTB_HASH_ALGO == ZTB_HASH_ALGO_CRC32)
        assert(st_d[0].fw_crc == ztb_crc32(img_v0, sizeof(img_v0)));
#endif

        /* 构造两个新版本 V1、V2，且均以黄金槽 Slot 0 (V0) 为唯一基线生成补丁 */
        memcpy(img_v1, img_v0, sizeof(img_v1));
        memcpy(img_v2, img_v0, sizeof(img_v2));
        for (uint32_t i = 1024U; i < 1152U; i++) {
            img_v1[i] = (uint8_t)(img_v1[i] + 7U);
            img_v2[i] = (uint8_t)(img_v2[i] + 19U);
        }
        uint32_t p1len = build_test_diff_patch(patch1, img_v0, img_v1, sizeof(img_v1));
        uint32_t p2len = build_test_diff_patch(patch2, img_v0, img_v2, sizeof(img_v2));
        assert(p1len < sizeof(img_v1) / 4U && p2len < sizeof(img_v2) / 4U);

        /* 8a. 差分 V0->V1 中途断电：黄金基线槽 Slot 0 完好无损，重启仍启动 V0 */
        ztb_sim_inject_power_loss_after(10);
        assert(ztb_diff_run(patch1, p1len) != ZTB_OK);
        ztb_sim_inject_power_loss_after(0);
        ztb_sim_cold_reset();
        res = boot_with_recovery();
        assert(res == 0U && ztb_sim_get_last_jump(&load_addr, &seq, &fw_len) && seq == v0_seq);

        /* 8b. 13 字节碎片流完成第一次星型差分 V0->V1，落盘子槽 1 */
        ztb_diff_ctx_t dctx;
        assert(ztb_diff_begin(&dctx) == ZTB_OK);
        for (uint32_t off = 0; off < p1len; ) {
            uint32_t step = (p1len - off > 13U) ? 13U : (p1len - off);
            assert(ztb_diff_feed(&dctx, &patch1[off], step) == ZTB_OK);
            off += step;
        }
        assert(ztb_diff_finish(&dctx) == ZTB_OK);
        ztb_sim_cold_reset();
        uint32_t sub1 = boot_with_recovery();
        assert(sub1 != 0U && sub1 < ZTB_SLOT_COUNT);
        assert(ztb_sim_get_last_jump(&load_addr, &seq, &fw_len) && seq == v0_seq + 1U);

        /* 8c. 在运行子槽 V1 的状态下，继续以黄金槽 Slot 0 (V0) 为基线差分升级 V0->V2 到另一子槽 */
        assert(ztb_diff_run(patch2, p2len) == ZTB_OK);
        ztb_sim_cold_reset();
        uint32_t sub2 = boot_with_recovery();
        assert(sub2 != 0U && sub2 != sub1 && sub2 < ZTB_SLOT_COUNT);
        assert(ztb_sim_get_last_jump(&load_addr, &seq, &fw_len) && seq == v0_seq + 2U);

        /* 确认黄金基线槽 Slot 0 全程未变动 */
        assert(ztb_slots_query(st_d) == ZTB_OK);
        assert(st_d[0].valid && st_d[0].seq == v0_seq);

#if ZTB_STAR_DELTA_MODE
        /* 8d. 星型小补丁子槽专项验证：
         *   - 确认子槽存的是小补丁（slot_flags & PATCH, patch_len == p2len）
         *   - 逐字节校验启动期单遍拼装进 RAM 的固件本体 == 真实 img_v2 本体
         *   - 错基线补丁微秒级拒收（返回 ZTB_ERR_CRC）
         *   - 损坏 sub2 补丁字节 -> 自动回退 sub1（RAM 逐字节 == img_v1）
         *   - 损坏黄金槽 Slot 0 -> 安全返回 ZTB_BOOT_NEED_UPGRADE 不死循环 */
        assert((st_d[sub2].slot_flags & ZTB_ID_FLAG_DELTA_PATCH) != 0U);
        assert(st_d[sub2].patch_len == p2len);
        {
            static uint8_t ram_chk[4096];
            uint32_t body_len = sizeof(img_v2) - ZTB_IMAGE_HEADER_SIZE;
            assert(ztb_plat_ram_read(0x20001000U, ram_chk, body_len) == ZTB_OK);
            assert(memcmp(ram_chk, &img_v2[ZTB_IMAGE_HEADER_SIZE], body_len) == 0);

            /* 错基线补丁拒收（篡改 base_crc） */
            patch1[12] ^= 0xFFU;
            assert(ztb_diff_run(patch1, p1len) == ZTB_ERR_CRC);
            patch1[12] ^= 0xFFU;

            /* 损坏 sub2 补丁字节 -> 启动期单遍拼装摘要拦截并自动回退 sub1 (V1) */
            ztb_sim_corrupt_flash(ztb_slot_layouts[sub2].fw_base + 40U, 0x00U);
            ztb_sim_cold_reset();
            res = boot_with_recovery();
            assert(res == sub1);
            assert(ztb_plat_ram_read(0x20001000U, ram_chk, body_len) == ZTB_OK);
            assert(memcmp(ram_chk, &img_v1[ZTB_IMAGE_HEADER_SIZE], body_len) == 0);

#if ZTB_ENABLE_GOLDEN_UPDATE
            /* 特权全量更新黄金槽 Slot 0（须传入显式确认魔数，更新后旧补丁子槽自动无效化） */
            static uint8_t img_v0_new[4096];
            make_test_image_sv(img_v0_new, sizeof(img_v0_new), 0x20001000U, 0x99U, 5U);
            assert(ztb_golden_update_run(img_v0_new, sizeof(img_v0_new), 0x12345678U) == ZTB_ERR_PARAM);
            assert(ztb_golden_update_run(img_v0_new, sizeof(img_v0_new), ZTB_GOLDEN_UPDATE_MAGIC) == ZTB_OK);
            assert(ztb_boot_query(st_d) == ZTB_OK);
            assert(st_d[0].valid && !st_d[1].valid && !st_d[2].valid);
            ztb_sim_cold_reset();
            res = boot_with_recovery();
            assert(res == 0U);
            assert(ztb_plat_ram_read(0x20001000U, ram_chk, body_len) == ZTB_OK);
            assert(memcmp(ram_chk, &img_v0_new[ZTB_IMAGE_HEADER_SIZE], body_len) == 0);
            printf("[PASS] 8e. Privileged Golden Slot 0 full update (magic guarded, old patches invalidated)\n");
#endif

            /* 损坏黄金槽 Slot 0 -> 不死循环，安全进入救砖模式 ZTB_BOOT_NEED_UPGRADE */
            ztb_sim_corrupt_flash(ztb_slot_layouts[0].fw_base + 128U, 0x00U);
            ztb_sim_cold_reset();
            assert(boot_with_recovery() == ZTB_BOOT_NEED_UPGRADE);
        }
        printf("[PASS] 8. Star small-patch (Golden Slot0->V1@slot%u->V2@slot%u, RAM exact-match, rollback & no-hang)\n",
               (unsigned)sub1, (unsigned)sub2);
#else
        printf("[PASS] 8. Star-delta (Golden Slot0->V1@slot%u->V2@slot%u, patch=%uB, mid-cut safe)\n",
               (unsigned)sub1, (unsigned)sub2, (unsigned)p1len);
#endif
    }

    printf("========== ALL 8 TEST SUITES PASSED (mode=%s, star=%d, hash=%d, golden0=%d) ==========\n",
           ZTB_BOOT_MODE_XIP ? "XIP" : "RAM", (int)ZTB_STAR_DELTA_MODE, (int)ZTB_HASH_ALGO, (int)ZTB_GOLDEN_SLOT0);
    return 0;
}
