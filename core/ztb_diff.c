/**
 * ztb_diff.c - ZeroTBoot 常驻基线流式差分升级实现（纯 C99，零动态内存）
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
    DSTATE_DONE
};

#define ZTB_DIFF_CHUNK (128U)

static uint32_t rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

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

/* 校验补丁头、定位只读基线槽、核对 base_crc 并开启底层升级目标槽 */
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

    /* 1. 查找当前最新有效槽作为只读基线 */
    ztb_slot_status_t st[ZTB_SLOT_COUNT];
    ztb_err_t err = ztb_slots_query(st);
    if (err != ZTB_OK) return err;

    int best = -1;
    for (uint32_t i = 0; i < ZTB_SLOT_COUNT; i++) {
        if (!st[i].valid) continue;
        if (best < 0 || st[i].seq > st[best].seq ||
            (st[i].seq == st[best].seq && (int)i < best)) {
            best = (int)i;
        }
    }
    if (best < 0 || st[best].fw_len != base_len)
        return ZTB_ERR_PARAM;

    /* 2. 校验基线槽实际 CRC32，防止基线不匹配 */
    uint32_t base_fw = ztb_slot_layouts[best].fw_base;
    uint32_t crc = ztb_crc32_init();
    uint8_t tmp[ZTB_DIFF_CHUNK];
    for (uint32_t off = 0; off < base_len; ) {
        uint32_t n = (base_len - off > sizeof(tmp)) ? (uint32_t)sizeof(tmp) : (base_len - off);
        err = ztb_flash_read_aligned(base_fw + off, tmp, n);
        if (err != ZTB_OK) return err;
        crc = ztb_crc32_update(crc, tmp, n);
        off += n;
        ztb_plat_wdt_kick();
    }
    if (ztb_crc32_final(crc) != base_crc)
        return ZTB_ERR_CRC;

    /* 3. 开启底层流式升级（架构保证目标槽 != 基线运行槽） */
    err = ztb_upgrade_begin(&dctx->up, new_len);
    if (err != ZTB_OK) return err;
    if (dctx->up.slot == (uint32_t)best) {
        (void)ztb_upgrade_abort(&dctx->up);
        return ZTB_ERR_STATE;
    }

    dctx->base_slot    = (uint32_t)best;
    dctx->base_fw_base = base_fw;
    dctx->base_len     = base_len;
    dctx->new_len      = new_len;
    dctx->new_crc      = new_crc;
    dctx->out_crc      = ztb_crc32_init();
    dctx->written      = 0U;
    dctx->state        = DSTATE_OP;
    return ZTB_OK;
}

ztb_err_t ztb_diff_begin(ztb_diff_ctx_t *dctx)
{
    if (dctx == NULL) return ZTB_ERR_PARAM;
    memset(dctx, 0, sizeof(*dctx));
    dctx->state    = DSTATE_HDR;
    dctx->buf_pos  = 0U;
    dctx->buf_need = ZTB_DIFF_HDR_SIZE;
    return ZTB_OK;
}

ztb_err_t ztb_diff_feed(ztb_diff_ctx_t *dctx, const uint8_t *patch_chunk, uint32_t len)
{
    if (dctx == NULL || patch_chunk == NULL) return ZTB_ERR_PARAM;
    if (dctx->state == DSTATE_IDLE) return ZTB_ERR_STATE;

    uint32_t pos = 0U;
    while (pos < len) {
        if (dctx->state == DSTATE_HDR || dctx->state == DSTATE_ARGS) {
            uint32_t need = (uint32_t)(dctx->buf_need - dctx->buf_pos);
            uint32_t take = (len - pos < need) ? (len - pos) : need;
            memcpy(&dctx->buf[dctx->buf_pos], &patch_chunk[pos], take);
            dctx->buf_pos = (uint8_t)(dctx->buf_pos + take);
            pos += take;

            if (dctx->buf_pos < dctx->buf_need)
                continue;

            if (dctx->state == DSTATE_HDR) {
                ztb_err_t err = process_header(dctx);
                if (err != ZTB_OK) return err;
            } else {
                if (dctx->cur_op == ZTB_DIFF_OP_COPY) {
                    uint32_t src_off = rd32_le(&dctx->buf[0]);
                    uint32_t cp_len  = rd32_le(&dctx->buf[4]);
                    ztb_err_t err = exec_copy(dctx, src_off, cp_len);
                    if (err != ZTB_OK) return err;
                    dctx->state = DSTATE_OP;
                } else if (dctx->cur_op == ZTB_DIFF_OP_DATA) {
                    dctx->arg_rem = rd32_le(&dctx->buf[0]);
                    dctx->state   = (dctx->arg_rem > 0U) ? DSTATE_DATA : DSTATE_OP;
                } else if (dctx->cur_op == ZTB_DIFF_OP_ADD) {
                    dctx->arg_off = rd32_le(&dctx->buf[0]);
                    dctx->arg_rem = rd32_le(&dctx->buf[4]);
                    if (dctx->arg_off > dctx->base_len || dctx->arg_rem > dctx->base_len - dctx->arg_off)
                        return ZTB_ERR_PARAM;
                    dctx->state = (dctx->arg_rem > 0U) ? DSTATE_ADD : DSTATE_OP;
                } else {
                    return ZTB_ERR_PARAM;
                }
            }
        } else if (dctx->state == DSTATE_OP) {
            uint8_t op = patch_chunk[pos++];
            dctx->cur_op  = op;
            dctx->buf_pos = 0U;
            if (op == ZTB_DIFF_OP_END) {
                dctx->state = DSTATE_DONE;
            } else if (op == ZTB_DIFF_OP_COPY || op == ZTB_DIFF_OP_ADD) {
                dctx->buf_need = 8U;
                dctx->state    = DSTATE_ARGS;
            } else if (op == ZTB_DIFF_OP_DATA) {
                dctx->buf_need = 4U;
                dctx->state    = DSTATE_ARGS;
            } else {
                return ZTB_ERR_PARAM;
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
            for (uint32_t i = 0; i < take; i++) {
                tmp[i] = (uint8_t)(tmp[i] + patch_chunk[pos + i]);
            }
            err = emit_out(dctx, tmp, take);
            if (err != ZTB_OK) return err;
            pos           += take;
            dctx->arg_off += take;
            dctx->arg_rem -= take;
            if (dctx->arg_rem == 0U) dctx->state = DSTATE_OP;
        } else if (dctx->state == DSTATE_DONE) {
            return ZTB_ERR_PARAM; /* OP_END 之后不允许残留数据 */
        } else {
            return ZTB_ERR_STATE;
        }
    }
    return ZTB_OK;
}

ztb_err_t ztb_diff_finish(ztb_diff_ctx_t *dctx)
{
    if (dctx == NULL) return ZTB_ERR_PARAM;
    if (dctx->state != DSTATE_OP && dctx->state != DSTATE_DONE)
        return ZTB_ERR_STATE;
    if (dctx->written != dctx->new_len)
        return ZTB_ERR_STATE;
    if (ztb_crc32_final(dctx->out_crc) != dctx->new_crc)
        return ZTB_ERR_CRC;

    ztb_err_t err = ztb_upgrade_finish(&dctx->up);
    if (err != ZTB_OK) return err;

    dctx->state = DSTATE_IDLE;
    return ZTB_OK;
}

ztb_err_t ztb_diff_abort(ztb_diff_ctx_t *dctx)
{
    if (dctx == NULL) return ZTB_ERR_PARAM;
    (void)ztb_upgrade_abort(&dctx->up);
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
