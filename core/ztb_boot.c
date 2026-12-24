/**
 * ZeroTBoot 启动决策流程（对 Flash 纯只读，不依赖任何状态标志位）
 * 职责（基座）：槽校验 -> 选槽 -> 加载固件到 RAM（边搬边算 fw_crc + 可选逐段比对）-> 交平台跳转。
 * 失效标记（ztb_slot_invalidate）由调用者在收到 NEED_INVALIDATE 后显式触发，保持启动决策纯只读。
 */
#include "ztb_config.h"
#include "ztb_diff.h"
#include <string.h>

/* 小端读取 u32 */
static uint32_t rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* load_addr 合法性检查：
 *   RAM 模式：固件本体必须落在平台可加载 RAM 范围内；
 *   XIP 模式：若平台声明了非 0 的 xip_base，则 load_addr 须匹配槽位原地入口（或为 0 表示 PIC） */
static bool load_addr_valid(uint32_t fw_base, uint32_t hdr_len, uint32_t load_addr, uint32_t body_len)
{
#if ZTB_BOOT_MODE_XIP
    uint32_t xip_base = ztb_plat_xip_base();
    (void)body_len;
    if (xip_base != 0U && load_addr != 0U) {
        return (load_addr == (xip_base + fw_base + hdr_len));
    }
    return true;
#else
    uint32_t base, size;
    (void)fw_base;
    (void)hdr_len;
    ztb_plat_ram_layout(&base, &size);
    if (load_addr < base) return false;
    if (load_addr - base > size) return false;
    if (body_len > size - (load_addr - base)) return false;
    return true;
#endif
}

/* 从标识区提取固件预期摘要（CRC32 取 0x00C 4B，SHA-256/Custom 取 0x018 完整摘要） */
static void id_get_expected_digest(const uint8_t id[ZTB_ID_TOTAL_LEN], uint8_t out[ZTB_DIGEST_LEN])
{
#if (ZTB_HASH_ALGO == ZTB_HASH_ALGO_CRC32)
    memcpy(out, &id[ZTB_ID_FWCRC_OFFSET], ZTB_DIGEST_LEN);
#else
    memcpy(out, &id[ZTB_ID_FWDIGEST_OFFSET], ZTB_DIGEST_LEN);
#endif
}

/* 兼容解析安全版本号：未写入（0xFFFFFFFF）视作 0 */
static uint32_t decode_secver(uint32_t raw)
{
    return (raw == 0xFFFFFFFFU) ? 0U : raw;
}

/* 单槽校验：
 *   fw_crc_check=false（启动侧轻校验）：只读标识区 512B + 镜像头 32B，不预读固件本体；
 *   fw_crc_check=true （升级侧全量校验）：额外分块校验固件区完整摘要（CRC32 / SHA-256 / Custom）。 */
static ztb_err_t slot_validate_ex(const ztb_slot_layout_t *lt, ztb_slot_status_t *info, bool fw_crc_check)
{
    uint8_t id[ZTB_ID_TOTAL_LEN];
    uint8_t chunk[256];
    uint32_t fw_base, fw_len, hdr_len, stored, calc;
    uint32_t remaining, off;
    ztb_err_t err;

    memset(info, 0, sizeof(*info));

    err = ztb_flash_read_aligned(lt->id_base, id, sizeof(id));
    if (err) return err;
    fw_base = lt->fw_base;

    /* magic 检查：快速跳过全擦除槽与已无效化槽 */
    if (rd32_le(&id[ZTB_ID_MAGIC_OFFSET]) != ZTB_ID_MAGIC_VALUE) {
        info->valid = false;
        return ZTB_OK;
    }

    fw_len = rd32_le(&id[ZTB_ID_FWLEN_OFFSET]);
    if (fw_len < ZTB_IMAGE_HEADER_SIZE || fw_len > ZTB_FW_AREA_SIZE) {
        info->valid = false;
        return ZTB_OK;
    }

    /* 标识区完整性：CRC32([0, 0x1FC)) == id_crc32（唯一提交点） */
    calc   = ztb_crc32(id, ZTB_ID_CRC_SCOPE_LEN);
    stored = rd32_le(&id[ZTB_ID_CRC_OFFSET]);
    if (calc != stored) {
        info->valid = false;
        return ZTB_OK;
    }

    uint32_t raw_flags = rd32_le(&id[ZTB_ID_FLAGS_OFFSET]);
    uint32_t slot_flags = (raw_flags == 0xFFFFFFFFU) ? 0U : raw_flags;
    bool is_patch = ((slot_flags & ZTB_ID_FLAG_DELTA_PATCH) != 0U);
    uint32_t patch_len = is_patch ? rd32_le(&id[ZTB_ID_PATCHLEN_OFFSET]) : 0U;

    /* 固件区完整性（仅全量查询且非补丁槽；补丁槽在提交前干跑及启动拼装时做端到端完整校验） */
    if (fw_crc_check && !is_patch) {
        uint8_t expected[ZTB_DIGEST_LEN], actual[ZTB_DIGEST_LEN];
        ztb_hash_ctx_t hctx;
        id_get_expected_digest(id, expected);
        ztb_hash_init(&hctx);
        remaining = fw_len;
        off = 0;
        while (remaining > 0) {
            uint32_t n = remaining > sizeof(chunk) ? sizeof(chunk) : remaining;
            err = ztb_flash_read_aligned(fw_base + off, chunk, n);
            if (err) return err;
            ztb_hash_update(&hctx, chunk, n);
            off += n;
            remaining -= n;
            ztb_plat_wdt_kick();
        }
        ztb_hash_final(&hctx, actual);
        if (memcmp(actual, expected, ZTB_DIGEST_LEN) != 0) {
            info->valid = false;
            return ZTB_OK;
        }
    }

    if (is_patch) {
        /* 小补丁子槽轻校验：检查补丁长度不超槽容且开头 4B 为 "ZDIF" */
        uint8_t pmagic[4];
        if (patch_len <= ZTB_DIFF_HDR_SIZE || patch_len > ztb_slot_area_size((uint32_t)(lt - ztb_slot_layouts))) {
            info->valid = false;
            return ZTB_OK;
        }
        err = ztb_flash_read_aligned(fw_base, pmagic, 4U);
        if (err) return err;
        if (rd32_le(pmagic) != ZTB_DIFF_MAGIC) {
            info->valid = false;
            return ZTB_OK;
        }
        hdr_len = ZTB_IMAGE_HEADER_SIZE;
    } else {
        /* 完整槽：校验 32B ZIMG v1 镜像头 */
        err = ztb_image_header_check(fw_base, fw_len, NULL, &hdr_len);
        if (err) {
            info->valid = false;
            return ZTB_OK;
        }
    }

    /* load_addr 合法性检查 */
    if (!load_addr_valid(fw_base, hdr_len, rd32_le(&id[ZTB_ID_LOAD_OFFSET]), fw_len - hdr_len)) {
        info->valid = false;
        return ZTB_OK;
    }

    info->valid        = true;
    info->seq          = rd32_le(&id[ZTB_ID_SEQ_OFFSET]);
    info->fw_len       = fw_len;
    info->fw_crc       = rd32_le(&id[ZTB_ID_FWCRC_OFFSET]);
    info->hdr_len      = hdr_len;
    info->load_addr    = rd32_le(&id[ZTB_ID_LOAD_OFFSET]);
    info->security_ver = decode_secver(rd32_le(&id[ZTB_ID_SECVER_OFFSET]));
    info->slot_flags   = slot_flags;
    info->patch_len    = patch_len;
    return ZTB_OK;
}

/* 加载固件到 RAM：边搬边算 fw_crc + 可选逐字节回读比对，最后交平台跳转 */
static ztb_err_t load_and_jump(uint32_t slot_idx, const ztb_slot_status_t *info)
{
    const ztb_slot_layout_t *lt = &ztb_slot_layouts[slot_idx];
    uint8_t id[ZTB_ID_TOTAL_LEN], buf[256];
#if !ZTB_BOOT_MODE_XIP && ZTB_BOOT_VERIFY_RAM_COPY
    uint8_t rb[256];
#endif
    uint32_t body_len, src, dst, exec_addr, remaining, n;
    uint8_t expected[ZTB_DIGEST_LEN], actual[ZTB_DIGEST_LEN];
    ztb_hash_ctx_t hctx;
    ztb_err_t err;

    if (info->hdr_len < ZTB_IMAGE_HEADER_SIZE || info->hdr_len > info->fw_len)
        return ZTB_ERR_PARAM;
    if (info->hdr_len > sizeof(buf))
        return ZTB_ERR_PARAM;

    body_len = info->fw_len - info->hdr_len;
    src      = lt->fw_base + info->hdr_len;
    dst      = info->load_addr;

    if (!load_addr_valid(lt->fw_base, info->hdr_len, info->load_addr, body_len))
        return ZTB_ERR_PARAM;

    /* 0) 读取标识区取固件摘要基准 */
    err = ztb_flash_read_aligned(lt->id_base, id, sizeof(id));
    if (err) return err;
    id_get_expected_digest(id, expected);

    if ((info->slot_flags & ZTB_ID_FLAG_DELTA_PATCH) != 0U) {
        /* 1a) 星型小补丁子槽：单遍流式将 Slot 0 + 子槽补丁拼装进 RAM 并同步算最终摘要（零重复读） */
        err = ztb_diff_load_to_ram(slot_idx, info, actual);
        if (err != ZTB_OK) return err;
        if (memcmp(actual, expected, ZTB_DIGEST_LEN) != 0) {
            ztb_log("[ztb] star-patch slot %u reconstructed digest mismatch\n", (unsigned)slot_idx);
            return ZTB_ERR_CRC;
        }
    } else {
        /* 1b) 完整固件槽：分块校验（RAM 模式边搬边算；XIP 模式原地流式计算，不写 RAM） */
        ztb_hash_init(&hctx);
        err = ztb_flash_read_aligned(lt->fw_base, buf, info->hdr_len);
        if (err) return err;
        ztb_hash_update(&hctx, buf, info->hdr_len);

        remaining = body_len;
        while (remaining > 0) {
            n = remaining > sizeof(buf) ? sizeof(buf) : remaining;
            err = ztb_flash_read_aligned(src, buf, n);
            if (err) return err;
            ztb_hash_update(&hctx, buf, n);
#if !ZTB_BOOT_MODE_XIP
            err = ztb_plat_ram_write(dst, buf, n);
            if (err) return err;
            dst += n;
#else
            (void)dst;
#endif
            src += n;
            remaining -= n;
            ztb_plat_wdt_kick();
        }
        ztb_hash_final(&hctx, actual);
        if (memcmp(actual, expected, ZTB_DIGEST_LEN) != 0) {
            ztb_log("[ztb] slot %u fw digest mismatch\n", (unsigned)slot_idx);
            return ZTB_ERR_CRC;
        }

#if !ZTB_BOOT_MODE_XIP && ZTB_BOOT_VERIFY_RAM_COPY
        /* 2)（可选）RAM 二次逐字节回读比对 */
        src = lt->fw_base + info->hdr_len;
        dst = info->load_addr;
        remaining = body_len;
        while (remaining > 0) {
            n = remaining > sizeof(buf) ? sizeof(buf) : remaining;
            err = ztb_flash_read_aligned(src, buf, n);
            if (err) return err;
            err = ztb_plat_ram_read(dst, rb, n);
            if (err) return err;
            if (memcmp(buf, rb, n) != 0) {
                ztb_log("[ztb] slot %u ram verify mismatch\n", (unsigned)slot_idx);
                return ZTB_ERR_CRC;
            }
            src += n;
            dst += n;
            remaining -= n;
            ztb_plat_wdt_kick();
        }
#endif
    }

#if ZTB_BOOT_MODE_XIP
    exec_addr = (info->load_addr != 0U) ? info->load_addr
                                        : (ztb_plat_xip_base() + lt->fw_base + info->hdr_len);
    ztb_log("[ztb] XIP slot %u -> 0x%08X (%u bytes)\n",
            (unsigned)slot_idx, (unsigned)exec_addr, (unsigned)body_len);
#else
    exec_addr = info->load_addr;
    ztb_log("[ztb] load slot %u -> RAM 0x%08X (%u bytes)\n",
            (unsigned)slot_idx, (unsigned)exec_addr, (unsigned)body_len);
#endif

    /* 3) 写入启动共享区（RAM 保留，温复位保持）：
     *    固件启动完成并健康确认后应立即将 attempt_cnt 清零（或清 magic）。 */
    {
        ztb_boot_shared_t *bs = ztb_plat_boot_shared();
        if (bs) {
            if (bs->magic == ZTB_BOOT_SHARED_MAGIC && bs->boot_slot == (uint8_t)slot_idx) {
                bs->attempt_cnt++;
            } else {
                bs->magic       = ZTB_BOOT_SHARED_MAGIC;
                bs->struct_ver  = 1;
                bs->boot_slot   = (uint8_t)slot_idx;
                bs->attempt_cnt = 1;
                bs->boot_status = 1;
                bs->bl_version  = ZTB_BOOT_VERSION;
            }
        }
    }

    /* 4) 跳转前开启看门狗（覆盖应用初始化看门狗之前的早期崩溃盲区），再交平台跳转 */
    ztb_plat_wdt_start();
    ztb_plat_jump_to(exec_addr, info);
    return ZTB_OK;
}

ztb_err_t ztb_slots_query(ztb_slot_status_t st[ZTB_SLOT_COUNT])
{
    for (uint32_t i = 0; i < ZTB_SLOT_COUNT; i++) {
        ztb_err_t err = slot_validate_ex(&ztb_slot_layouts[i], &st[i], true);
        if (err) return err;
    }
    return ZTB_OK;
}

ztb_err_t ztb_boot_query(ztb_slot_status_t st[ZTB_SLOT_COUNT])
{
    for (uint32_t i = 0; i < ZTB_SLOT_COUNT; i++) {
        ztb_err_t err = slot_validate_ex(&ztb_slot_layouts[i], &st[i], false);
        if (err) return err;
    }
    return ZTB_OK;
}

/* 缺陷槽即时无效化：破坏 id_crc32 整体一致性（或擦除标识区），并清理共享区计数 */
ztb_err_t ztb_slot_invalidate(uint32_t slot)
{
    ztb_err_t err;
    if (slot >= ZTB_SLOT_COUNT)
        return ZTB_ERR_PARAM;
#if ZTB_GOLDEN_SLOT0
    if (slot == 0U)
        return ZTB_ERR_PARAM; /* 黄金出厂槽受只读保护，禁止无效化 */
#endif

#if ZTB_INVALIDATE_BY_ERASE
    err = ztb_flash_erase_range(ztb_slot_layouts[slot].id_base, ZTB_ID_AREA_SIZE);
#else
    {
        const uint8_t zero4[4] = { 0, 0, 0, 0 };
        err = ztb_flash_write_aligned(ztb_slot_layouts[slot].id_base + ZTB_ID_MAGIC_OFFSET,
                                      zero4, sizeof(zero4));
    }
#endif
    if (err != ZTB_OK)
        return err;

    /* 同步重置该槽的温复位尝试计数，防止下次决策重复触发 */
    {
        ztb_boot_shared_t *bs = ztb_plat_boot_shared();
        if (bs && bs->magic == ZTB_BOOT_SHARED_MAGIC && bs->boot_slot == (uint8_t)slot) {
            bs->attempt_cnt = 0;
            bs->boot_status = 0;
        }
    }
    ztb_log("[ztb] slot %u invalidated\n", (unsigned)slot);
    return ZTB_OK;
}

/* 启动决策（纯只读）：选有效槽中 seq 最大者（seq 相等取索引小者） */
ztb_boot_result_t ztb_boot_decision(void)
{
    ztb_slot_status_t slots[ZTB_SLOT_COUNT];
    int chosen = -1;

    ztb_err_t err = ztb_boot_query(slots);
    if (err) return ZTB_BOOT_ERROR;

    /* 温复位尝试计数器检查（仅对仍然有效的槽触发，防外层漏清共享区导致死循环） */
    {
        ztb_boot_shared_t *bs = ztb_plat_boot_shared();
        if (bs && bs->magic == ZTB_BOOT_SHARED_MAGIC) {
            uint8_t prev = bs->boot_slot;
            if (prev < ZTB_SLOT_COUNT && slots[prev].valid &&
                bs->attempt_cnt >= ZTB_BOOT_MAX_ATTEMPTS) {
                ztb_log("[ztb] slot %u retry exhausted (%u/%u)\n",
                        (unsigned)prev, (unsigned)bs->attempt_cnt, (unsigned)ZTB_BOOT_MAX_ATTEMPTS);
                return ZTB_BOOT_MAKE_INVALIDATE(prev);
            }
        }
    }

    for (uint32_t i = 0; i < ZTB_SLOT_COUNT; i++) {
        if (!slots[i].valid) continue;
        if (chosen < 0 ||
            slots[i].seq > slots[chosen].seq ||
            (slots[i].seq == slots[chosen].seq && (int)i < chosen)) {
            chosen = (int)i;
        }
    }

    if (chosen < 0) {
        ztb_log("[ztb] no valid slot, need upgrade\n");
        return ZTB_BOOT_NEED_UPGRADE;
    }

    ztb_log("[ztb] boot slot %d seq=%u\n", chosen, (unsigned)slots[chosen].seq);
    err = load_and_jump((uint32_t)chosen, &slots[chosen]);
    if (err == ZTB_OK)
        return (ztb_boot_result_t)chosen;

    if (err == ZTB_ERR_CRC) {
        ztb_log("[ztb] slot %d crc failed\n", chosen);
        return ZTB_BOOT_MAKE_INVALIDATE((uint32_t)chosen);
    }

    ztb_log("[ztb] load slot %d failed (err %d), boot error\n", chosen, (int)err);
    return ZTB_BOOT_ERROR;
}

/* 便捷启动入口：自动处理缺陷槽即时无效化与多级回退 */
ztb_boot_result_t ztb_boot_run(void)
{
    for (uint32_t tries = 0; tries <= ZTB_SLOT_COUNT; tries++) {
        ztb_boot_result_t r = ztb_boot_decision();
        if (ZTB_BOOT_IS_INVALIDATE(r)) {
            uint8_t bad_slot = ZTB_BOOT_INVALIDATE_SLOT(r);
#if ZTB_GOLDEN_SLOT0
            /* 黄金槽作为最后防线若自身物理损坏，直接进入救砖升级模式，绝不死循环 */
            if (bad_slot == 0U) {
                ztb_log("[ztb] golden slot 0 corrupted -> enter recovery upgrade\n");
                return ZTB_BOOT_NEED_UPGRADE;
            }
#endif
            if (ztb_slot_invalidate(bad_slot) != ZTB_OK)
                return ZTB_BOOT_ERROR;
            continue;
        }
        return r;
    }
    return ZTB_BOOT_ERROR;
}

ztb_err_t ztb_factory_ec_init(void)
{
#if ZTB_ENABLE_EC
    for (uint32_t i = 0; i < ZTB_SLOT_COUNT; i++) {
        ztb_err_t err = ztb_flash_erase_range(ztb_slot_layouts[i].ec_base, ZTB_EC_AREA_SIZE);
        if (err != ZTB_OK)
            return err;
        ztb_log("[ztb] factory EC init slot %u @0x%08X\n",
                (unsigned)i, (unsigned)ztb_slot_layouts[i].ec_base);
    }
#endif
    return ZTB_OK;
}
