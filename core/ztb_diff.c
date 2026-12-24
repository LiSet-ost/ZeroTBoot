/**
 * ztb_diff.c - ZeroTBoot 星型固定基线流式差分升级实现（纯 C99，零动态内存）
 *
 * 支持两种星型模式（均固定以黄金槽 Slot 0 为唯一只读基线）：
 *   1) ZTB_STAR_DELTA_MODE=1（1 大黄金槽 + N-1 小补丁子槽，省 50%+ Flash）：
 *      - 升级时仅校验 Slot 0 512B 标识区（base_len / base_crc），将 .zdiff 原样写入小补丁子槽；
 *      - 提交前用 128B 栈缓冲干跑核对新固件 CRC/SHA-256、防降级与验签，通过后写 512B 标识区提交；
 *      - 启动时由 ztb_diff_load_to_ram() 单遍流式将 Slot 0 + 子槽补丁拼装进 RAM 并校验摘要。
 *   2) ZTB_STAR_DELTA_MODE=0（等大子槽模式，兼容 Direct-XIP）：
 *      - 升级时边收补丁边基于 Slot 0 还原完整新固件写入子槽。
 */
#include "ztb_diff.h"
#include <string.h>

enum {
    DSTATE_IDLE = 0,
    DSTATE_HDR,
    DSTATE_OP,
    DSTATE_ARGS,
    DSTATE_DATA,
    DSTATE_ADD,
    DSTATE_PATCH_RAW,
    DSTATE_DONE
};

#define ZTB_DIFF_CHUNK (128U)

static uint32_t rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ================= 共享 ZDIF 指令回放引擎（服务于提交前干跑校验 & 启动期单遍 RAM 拼装） ================= */
typedef struct {
    bool           write_ram;
    uint32_t       ram_load_addr;
    uint32_t       expected_len;
    uint32_t       out_off;
    uint32_t       crc32;
    ztb_hash_ctx_t hash;
    uint8_t        zimg_hdr[ZTB_IMAGE_HEADER_SIZE];
} replay_sink_t;

static ztb_err_t sink_emit(replay_sink_t *sk, const uint8_t *data, uint32_t len)
{
    if (len > sk->expected_len - sk->out_off)
        return ZTB_ERR_CRC;

    sk->crc32 = ztb_crc32_update(sk->crc32, data, len);
    ztb_hash_update(&sk->hash, data, len);

    /* 捕获前 32B ZIMG 镜像头；后续本体在启动模式直接写入目标 RAM */
    uint32_t pos = 0;
    if (sk->out_off < ZTB_IMAGE_HEADER_SIZE) {
        uint32_t take = ZTB_IMAGE_HEADER_SIZE - sk->out_off;
        if (take > len) take = len;
        memcpy(&sk->zimg_hdr[sk->out_off], data, take);
        pos = take;
    }
    if (sk->write_ram && pos < len) {
        uint32_t ram_off = (sk->out_off + pos) - ZTB_IMAGE_HEADER_SIZE;
        ztb_err_t err = ztb_plat_ram_write(sk->ram_load_addr + ram_off, &data[pos], len - pos);
        if (err != ZTB_OK) return err;
    }

    sk->out_off += len;
    return ZTB_OK;
}

static ztb_err_t diff_replay_from_flash(uint32_t base_fw, uint32_t base_len,
                                        uint32_t patch_base, uint32_t patch_len,
                                        bool write_ram, uint32_t ram_load_addr,
                                        uint32_t expected_new_len,
                                        uint8_t out_zimg_hdr[ZTB_IMAGE_HEADER_SIZE],
                                        uint32_t *out_crc32,
                                        uint8_t out_digest[ZTB_DIGEST_LEN])
{
    if (patch_len <= ZTB_DIFF_HDR_SIZE)
        return ZTB_ERR_CRC;

    replay_sink_t sk;
    memset(&sk, 0, sizeof(sk));
    sk.write_ram     = write_ram;
    sk.ram_load_addr = ram_load_addr;
    sk.expected_len  = expected_new_len;
    sk.crc32         = ztb_crc32_init();
    ztb_hash_init(&sk.hash);

    uint32_t ppos = ZTB_DIFF_HDR_SIZE;
    bool got_end = false;
    uint8_t tmp[ZTB_DIFF_CHUNK], delta[ZTB_DIFF_CHUNK];

    while (ppos < patch_len) {
        uint8_t op = 0;
        ztb_err_t err = ztb_flash_read_aligned(patch_base + ppos, &op, 1U);
        if (err != ZTB_OK) return err;
        ppos += 1U;

        if (op == ZTB_DIFF_OP_END) {
            got_end = true;
            break;
        } else if (op == ZTB_DIFF_OP_COPY) {
            uint8_t args[8];
            if (patch_len - ppos < 8U) return ZTB_ERR_CRC;
            err = ztb_flash_read_aligned(patch_base + ppos, args, 8U);
            if (err != ZTB_OK) return err;
            ppos += 8U;

            uint32_t src_off = rd32_le(&args[0]);
            uint32_t clen    = rd32_le(&args[4]);
            if (src_off > base_len || clen > base_len - src_off)
                return ZTB_ERR_CRC;

            while (clen > 0U) {
                uint32_t n = (clen > sizeof(tmp)) ? (uint32_t)sizeof(tmp) : clen;
                err = ztb_flash_read_aligned(base_fw + src_off, tmp, n);
                if (err != ZTB_OK) return err;
                err = sink_emit(&sk, tmp, n);
                if (err != ZTB_OK) return err;
                src_off += n;
                clen    -= n;
                ztb_plat_wdt_kick();
            }
        } else if (op == ZTB_DIFF_OP_DATA) {
            uint8_t args[4];
            if (patch_len - ppos < 4U) return ZTB_ERR_CRC;
            err = ztb_flash_read_aligned(patch_base + ppos, args, 4U);
            if (err != ZTB_OK) return err;
            ppos += 4U;

            uint32_t dlen = rd32_le(&args[0]);
            if (dlen > patch_len - ppos) return ZTB_ERR_CRC;

            while (dlen > 0U) {
                uint32_t n = (dlen > sizeof(tmp)) ? (uint32_t)sizeof(tmp) : dlen;
                err = ztb_flash_read_aligned(patch_base + ppos, tmp, n);
                if (err != ZTB_OK) return err;
                err = sink_emit(&sk, tmp, n);
                if (err != ZTB_OK) return err;
                ppos += n;
                dlen -= n;
                ztb_plat_wdt_kick();
            }
        } else if (op == ZTB_DIFF_OP_ADD) {
            uint8_t args[8];
            if (patch_len - ppos < 8U) return ZTB_ERR_CRC;
            err = ztb_flash_read_aligned(patch_base + ppos, args, 8U);
            if (err != ZTB_OK) return err;
            ppos += 8U;

            uint32_t src_off = rd32_le(&args[0]);
            uint32_t alen    = rd32_le(&args[4]);
            if (src_off > base_len || alen > base_len - src_off || alen > patch_len - ppos)
                return ZTB_ERR_CRC;

            while (alen > 0U) {
                uint32_t n = (alen > sizeof(tmp)) ? (uint32_t)sizeof(tmp) : alen;
                err = ztb_flash_read_aligned(base_fw + src_off, tmp, n);
                if (err != ZTB_OK) return err;
                err = ztb_flash_read_aligned(patch_base + ppos, delta, n);
                if (err != ZTB_OK) return err;
                for (uint32_t j = 0; j < n; j++)
                    tmp[j] = (uint8_t)(tmp[j] + delta[j]);
                err = sink_emit(&sk, tmp, n);
                if (err != ZTB_OK) return err;
                src_off += n;
                ppos    += n;
                alen    -= n;
                ztb_plat_wdt_kick();
            }
        } else {
            return ZTB_ERR_CRC;
        }
    }

    if (!got_end || sk.out_off != expected_new_len)
        return ZTB_ERR_CRC;

    if (out_zimg_hdr) memcpy(out_zimg_hdr, sk.zimg_hdr, ZTB_IMAGE_HEADER_SIZE);
    if (out_crc32)    *out_crc32 = ztb_crc32_final(sk.crc32);
    if (out_digest)   ztb_hash_final(&sk.hash, out_digest);
    return ZTB_OK;
}

/* 轻校验小补丁子槽头格式（使 ztb_boot.c 无需感知补丁魔数或头长度，便于整体替换差分/压缩算法） */
ztb_err_t ztb_diff_probe_patch(uint32_t patch_slot, uint32_t patch_len)
{
    if (patch_slot >= ZTB_SLOT_COUNT)
        return ZTB_ERR_PARAM;
    if (patch_len <= ZTB_DIFF_HDR_SIZE || patch_len > ztb_slot_area_size(patch_slot))
        return ZTB_ERR_CRC;

    uint8_t pmagic[4];
    ztb_err_t err = ztb_flash_read_aligned(ztb_slot_layouts[patch_slot].fw_base, pmagic, 4U);
    if (err != ZTB_OK) return err;
    if (rd32_le(pmagic) != ZTB_DIFF_MAGIC)
        return ZTB_ERR_CRC;
    return ZTB_OK;
}

/* 启动期单遍流式拼装进 RAM（零重复读，不先通读 Slot 0） */
ztb_err_t ztb_diff_load_to_ram(uint32_t patch_slot, const ztb_slot_status_t *info,
                               uint8_t actual_digest[ZTB_DIGEST_LEN])
{
    ztb_slot_status_t st[ZTB_SLOT_COUNT];
    ztb_err_t err = ztb_boot_query(st);
    if (err != ZTB_OK) return err;
    if (!st[ZTB_DIFF_BASE_SLOT].valid)
        return ZTB_ERR_CRC;

    uint32_t base_fw  = ztb_slot_layouts[ZTB_DIFF_BASE_SLOT].fw_base;
    uint32_t base_len = st[ZTB_DIFF_BASE_SLOT].fw_len;
    uint32_t patch_fw = ztb_slot_layouts[patch_slot].fw_base;

    return diff_replay_from_flash(base_fw, base_len, patch_fw, info->patch_len,
                                  true, info->load_addr, info->fw_len,
                                  NULL, NULL, actual_digest);
}

#if !ZTB_STAR_DELTA_MODE
/* ================= 等大子槽模式（ZTB_STAR_DELTA_MODE=0）：边收边还原写入子槽 ================= */
static ztb_err_t emit_out(ztb_diff_ctx_t *dctx, const uint8_t *data, uint32_t len)
{
    if (len > dctx->new_len - dctx->written)
        return ZTB_ERR_PARAM;
    ztb_err_t err = ztb_upgrade_write(&dctx->up, data, len);
    if (err != ZTB_OK) return err;
    dctx->out_crc = ztb_crc32_update(dctx->out_crc, data, len);
    dctx->written += len;
    return ZTB_OK;
}

static ztb_err_t exec_copy(ztb_diff_ctx_t *dctx, uint32_t src_off, uint32_t len)
{
    uint8_t tmp[ZTB_DIFF_CHUNK];
    if (src_off > dctx->base_len || len > dctx->base_len - src_off)
        return ZTB_ERR_PARAM;

    while (len > 0U) {
        uint32_t n = (len > sizeof(tmp)) ? (uint32_t)sizeof(tmp) : len;
        ztb_err_t err = ztb_flash_read_aligned(dctx->base_fw_base + src_off, tmp, n);
        if (err != ZTB_OK) return err;
        err = emit_out(dctx, tmp, n);
        if (err != ZTB_OK) return err;
        src_off += n;
        len     -= n;
        ztb_plat_wdt_kick();
    }
    return ZTB_OK;
}
#endif

/* 校验 24B 补丁头、核对黄金槽 Slot 0 标识区基线指纹并准备目标子槽 */
static ztb_err_t process_header(ztb_diff_ctx_t *dctx)
{
    uint32_t magic    = rd32_le(&dctx->buf[0]);
    uint32_t version  = rd32_le(&dctx->buf[4]);
    uint32_t base_len = rd32_le(&dctx->buf[8]);
    uint32_t base_crc = rd32_le(&dctx->buf[12]);
    uint32_t new_len  = rd32_le(&dctx->buf[16]);
    uint32_t new_crc  = rd32_le(&dctx->buf[20]);

    if (magic != ZTB_DIFF_MAGIC || version != ZTB_DIFF_VERSION)
        return ZTB_ERR_PARAM;
    if (base_len < ZTB_IMAGE_HEADER_SIZE || new_len < ZTB_IMAGE_HEADER_SIZE || new_len > ZTB_FW_AREA_SIZE)
        return ZTB_ERR_PARAM;

    /* 1. 仅查黄金槽 Slot 0 的 512B 标识区，微秒级校验基线长度与 CRC32（不擦 Flash） */
    ztb_slot_status_t st[ZTB_SLOT_COUNT];
    ztb_err_t err = ztb_boot_query(st);
    if (err != ZTB_OK) return err;

    const uint32_t base_slot = ZTB_DIFF_BASE_SLOT;
    if (!st[base_slot].valid || st[base_slot].fw_len != base_len)
        return ZTB_ERR_PARAM;
    if (st[base_slot].fw_crc != base_crc)
        return ZTB_ERR_CRC;

    dctx->base_slot    = base_slot;
    dctx->base_fw_base = ztb_slot_layouts[base_slot].fw_base;
    dctx->base_len     = base_len;
    dctx->new_len      = new_len;
    dctx->new_crc      = new_crc;

#if ZTB_STAR_DELTA_MODE
    /* 2. 小补丁子槽模式：选定子槽 1..N-1，擦除 ZTB_DELTA_SLOT_SIZE，写入 24B 补丁头 */
    err = ztb_patch_slot_begin(&dctx->patch_slot, &dctx->patch_seq, &dctx->max_sec_ver);
    if (err != ZTB_OK) return err;

    err = ztb_flash_write_aligned(ztb_slot_layouts[dctx->patch_slot].fw_base,
                                  dctx->buf, ZTB_DIFF_HDR_SIZE);
    if (err != ZTB_OK) return err;
    dctx->patch_written = ZTB_DIFF_HDR_SIZE;
    dctx->state         = DSTATE_PATCH_RAW;
    return ZTB_OK;
#else
    /* 2. 等大子槽模式：开启底层流式升级（目标子槽严禁为 Slot 0） */
    err = ztb_upgrade_begin(&dctx->up, new_len);
    if (err != ZTB_OK) return err;
    if (dctx->up.slot == base_slot) {
        (void)ztb_upgrade_abort(&dctx->up);
        return ZTB_ERR_STATE;
    }
    dctx->out_crc = ztb_crc32_init();
    dctx->written = 0U;
    dctx->state   = DSTATE_OP;
    return ZTB_OK;
#endif
}

ztb_err_t ztb_diff_begin(ztb_diff_ctx_t *dctx)
{
    if (!dctx) return ZTB_ERR_PARAM;
    memset(dctx, 0, sizeof(*dctx));
    dctx->state    = DSTATE_HDR;
    dctx->buf_need = ZTB_DIFF_HDR_SIZE;
    return ZTB_OK;
}

ztb_err_t ztb_diff_feed(ztb_diff_ctx_t *dctx, const uint8_t *patch_chunk, uint32_t len)
{
    if (!dctx || (!patch_chunk && len > 0U))
        return ZTB_ERR_PARAM;
    if (dctx->state == DSTATE_IDLE || dctx->state == DSTATE_DONE)
        return ZTB_ERR_STATE;

    uint32_t pos = 0U;
    while (pos < len) {
        if (dctx->state == DSTATE_HDR) {
            uint32_t need = (uint32_t)(dctx->buf_need - dctx->buf_pos);
            uint32_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(&dctx->buf[dctx->buf_pos], &patch_chunk[pos], take);
            dctx->buf_pos = (uint8_t)(dctx->buf_pos + take);
            pos += take;
            if (dctx->buf_pos == dctx->buf_need) {
                ztb_err_t err = process_header(dctx);
                if (err != ZTB_OK) return err;
            }
        }
#if ZTB_STAR_DELTA_MODE
        else if (dctx->state == DSTATE_PATCH_RAW) {
            uint32_t rem = len - pos;
            uint32_t cap = ztb_slot_area_size(dctx->patch_slot);
            if (rem > cap - dctx->patch_written)
                return ZTB_ERR_PARAM;
            ztb_err_t err = ztb_flash_write_aligned(
                ztb_slot_layouts[dctx->patch_slot].fw_base + dctx->patch_written,
                &patch_chunk[pos], rem);
            if (err != ZTB_OK) return err;
            dctx->patch_written += rem;
            pos += rem;
        }
#else
        else if (dctx->state == DSTATE_OP) {
            uint8_t op = patch_chunk[pos++];
            dctx->cur_op  = op;
            dctx->buf_pos = 0U;
            if (op == ZTB_DIFF_OP_END) {
                dctx->state = DSTATE_DONE;
                break;
            } else if (op == ZTB_DIFF_OP_COPY || op == ZTB_DIFF_OP_ADD) {
                dctx->buf_need = 8U;
                dctx->state    = DSTATE_ARGS;
            } else if (op == ZTB_DIFF_OP_DATA) {
                dctx->buf_need = 4U;
                dctx->state    = DSTATE_ARGS;
            } else {
                return ZTB_ERR_PARAM;
            }
        } else if (dctx->state == DSTATE_ARGS) {
            uint32_t need = (uint32_t)(dctx->buf_need - dctx->buf_pos);
            uint32_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(&dctx->buf[dctx->buf_pos], &patch_chunk[pos], take);
            dctx->buf_pos = (uint8_t)(dctx->buf_pos + take);
            pos += take;
            if (dctx->buf_pos == dctx->buf_need) {
                if (dctx->cur_op == ZTB_DIFF_OP_COPY) {
                    ztb_err_t err = exec_copy(dctx, rd32_le(&dctx->buf[0]), rd32_le(&dctx->buf[4]));
                    if (err != ZTB_OK) return err;
                    dctx->state = DSTATE_OP;
                } else if (dctx->cur_op == ZTB_DIFF_OP_DATA) {
                    dctx->arg_rem = rd32_le(&dctx->buf[0]);
                    dctx->state   = (dctx->arg_rem > 0U) ? DSTATE_DATA : DSTATE_OP;
                } else {
                    dctx->arg_off = rd32_le(&dctx->buf[0]);
                    dctx->arg_rem = rd32_le(&dctx->buf[4]);
                    if (dctx->arg_off > dctx->base_len || dctx->arg_rem > dctx->base_len - dctx->arg_off)
                        return ZTB_ERR_PARAM;
                    dctx->state = (dctx->arg_rem > 0U) ? DSTATE_ADD : DSTATE_OP;
                }
            }
        } else if (dctx->state == DSTATE_DATA) {
            uint32_t take = (len - pos < dctx->arg_rem) ? (len - pos) : dctx->arg_rem;
            ztb_err_t err = emit_out(dctx, &patch_chunk[pos], take);
            if (err != ZTB_OK) return err;
            pos           += take;
            dctx->arg_rem -= take;
            if (dctx->arg_rem == 0U) dctx->state = DSTATE_OP;
        } else if (dctx->state == DSTATE_ADD) {
            uint8_t tmp[ZTB_DIFF_CHUNK];
            uint32_t take = (len - pos < dctx->arg_rem) ? (len - pos) : dctx->arg_rem;
            if (take > sizeof(tmp)) take = (uint32_t)sizeof(tmp);
            ztb_err_t err = ztb_flash_read_aligned(dctx->base_fw_base + dctx->arg_off, tmp, take);
            if (err != ZTB_OK) return err;
            for (uint32_t i = 0; i < take; i++)
                tmp[i] = (uint8_t)(tmp[i] + patch_chunk[pos + i]);
            err = emit_out(dctx, tmp, take);
            if (err != ZTB_OK) return err;
            pos           += take;
            dctx->arg_off += take;
            dctx->arg_rem -= take;
            if (dctx->arg_rem == 0U) dctx->state = DSTATE_OP;
        }
#endif
        else {
            return ZTB_ERR_STATE;
        }
    }
    return ZTB_OK;
}

ztb_err_t ztb_diff_finish(ztb_diff_ctx_t *dctx)
{
    if (!dctx) return ZTB_ERR_PARAM;

#if ZTB_STAR_DELTA_MODE
    if (dctx->state != DSTATE_PATCH_RAW)
        return ZTB_ERR_STATE;

    /* 提交前流式干跑校验（128B 栈缓冲，零 Flash 写入）：
     * 1) 核对实算新固件 CRC32 == 补丁头 new_crc；
     * 2) 解析新固件 ZIMG 头提取 load_addr & security_ver；
     * 3) 执行防降级与非对称验签；
     * 4) 全部通过后写子槽 512B 标识区（单一提交点）。 */
    uint8_t  zimg_hdr[ZTB_IMAGE_HEADER_SIZE];
    uint32_t calc_crc = 0;
    uint8_t  digest[ZTB_DIGEST_LEN];
    uint32_t patch_base = ztb_slot_layouts[dctx->patch_slot].fw_base;

    ztb_err_t err = diff_replay_from_flash(dctx->base_fw_base, dctx->base_len,
                                           patch_base, dctx->patch_written,
                                           false, 0U, dctx->new_len,
                                           zimg_hdr, &calc_crc, digest);
    if (err != ZTB_OK) return err;
    if (calc_crc != dctx->new_crc)
        return ZTB_ERR_CRC;

    /* 校验拼装出的 32B ZIMG v1 镜像头 */
    if (rd32_le(&zimg_hdr[ZTB_IMAGE_MAGIC_OFFSET]) != ZTB_IMAGE_MAGIC ||
        rd32_le(&zimg_hdr[ZTB_IMAGE_VERSION_OFFSET]) != ZTB_IMAGE_VERSION_VALUE ||
        rd32_le(&zimg_hdr[ZTB_IMAGE_HDRLEN_OFFSET]) != ZTB_IMAGE_HEADER_SIZE)
        return ZTB_ERR_PARAM;

    uint32_t load_addr = rd32_le(&zimg_hdr[ZTB_IMAGE_LOAD_OFFSET]);
    uint32_t raw_sv    = rd32_le(&zimg_hdr[ZTB_IMAGE_SECVER_OFFSET]);
    uint32_t sec_ver   = (raw_sv == 0xFFFFFFFFU) ? 0U : raw_sv;

#if ZTB_ENABLE_ANTI_ROLLBACK
    if (sec_ver < dctx->max_sec_ver) {
        ztb_log("[ztb] star-patch rejected: security_ver %u < %u (anti-rollback)\n",
                (unsigned)sec_ver, (unsigned)dctx->max_sec_ver);
        return ZTB_ERR_ROLLBACK;
    }
#endif

#if ZTB_ENABLE_SIGN_VERIFY
    err = ztb_plat_verify_signature(digest, ZTB_DIGEST_LEN, patch_base, dctx->patch_written);
    if (err != ZTB_OK) {
        ztb_log("[ztb] star-patch rejected: signature verify failed (err=%d)\n", (int)err);
        return ZTB_ERR_VERIFY;
    }
#endif

    err = ztb_patch_slot_commit(dctx->patch_slot, dctx->new_len, calc_crc, digest,
                                dctx->patch_seq, load_addr, sec_ver, dctx->patch_written);
    if (err != ZTB_OK) return err;

    dctx->state = DSTATE_DONE;
    return ZTB_OK;
#else
    if (dctx->state != DSTATE_DONE)
        return ZTB_ERR_STATE;
    if (dctx->written != dctx->new_len)
        return ZTB_ERR_PARAM;
    if (ztb_crc32_final(dctx->out_crc) != dctx->new_crc)
        return ZTB_ERR_CRC;

    ztb_err_t err = ztb_upgrade_finish(&dctx->up);
    if (err != ZTB_OK) return err;
    dctx->state = DSTATE_IDLE;
    return ZTB_OK;
#endif
}

ztb_err_t ztb_diff_abort(ztb_diff_ctx_t *dctx)
{
    if (!dctx) return ZTB_ERR_PARAM;
#if !ZTB_STAR_DELTA_MODE
    (void)ztb_upgrade_abort(&dctx->up);
#endif
    memset(dctx, 0, sizeof(*dctx));
    return ZTB_OK;
}

ztb_err_t ztb_diff_run(const uint8_t *patch, uint32_t patch_len)
{
    ztb_diff_ctx_t dctx;
    ztb_err_t err = ztb_diff_begin(&dctx);
    if (err != ZTB_OK) return err;
    err = ztb_diff_feed(&dctx, patch, patch_len);
    if (err != ZTB_OK) { (void)ztb_diff_abort(&dctx); return err; }
    err = ztb_diff_finish(&dctx);
    if (err != ZTB_OK) { (void)ztb_diff_abort(&dctx); return err; }
    return ZTB_OK;
}
