/**
 * ztb_diff.h - ZeroTBoot 常驻基线流式差分升级模块（正交可选）
 *
 * 设计原理：
 *   利用 ZeroTBoot“升级目标槽永不为当前运行槽”的架构不变量，将当前最新有效槽
 *   作为只读基线（Read-Only Baseline），流式解码 ZDIF v1 补丁指令（COPY / DATA / ADD），
 *   实时还原新固件并顺序喂入 ztb_upgrade_begin / write / finish。
 *   提交点仍为目标槽整块标识区 id_crc32，中途任意时刻断电 100% 保持抗断电安全性。
 *
 * 资源开销：零动态内存，上下文约 256 B，总 RAM 峰值约 512 B。
 */
#ifndef ZTB_DIFF_H
#define ZTB_DIFF_H

#include "ztb_config.h"

#define ZTB_DIFF_MAGIC       (0x4649445AU) /* "ZDIF" */
#define ZTB_DIFF_VERSION     (1U)
#define ZTB_DIFF_HDR_SIZE    (24U)

#define ZTB_DIFF_OP_END      (0x00U)
#define ZTB_DIFF_OP_COPY     (0x01U) /* [1B op][4B src_off][4B len] */
#define ZTB_DIFF_OP_DATA     (0x02U) /* [1B op][4B len][len B raw] */
#define ZTB_DIFF_OP_ADD      (0x03U) /* [1B op][4B src_off][4B len][len B delta] */

typedef struct {
    ztb_upgrade_ctx_t up;           /* 底层流式升级上下文 */
    uint32_t          base_slot;    /* 只读基线槽索引（当前最新有效槽） */
    uint32_t          base_fw_base; /* 基线槽固件区起始偏移 */
    uint32_t          base_len;     /* 基线固件长度 */
    uint32_t          new_len;      /* 目标新固件长度 */
    uint32_t          new_crc;      /* 目标新固件预期 CRC32 */
    uint32_t          out_crc;      /* 还原过程增量 CRC32 */
    uint32_t          written;      /* 已还原写入字节数 */

    /* 流式解码状态机（支持任意分片喂入，最小 1 字节） */
    uint8_t           state;        /* 0=空闲 1=收头 2=收指令 3=收参数 4=收DATA 5=收ADD 6=完成 */
    uint8_t           cur_op;
    uint8_t           buf[ZTB_DIFF_HDR_SIZE];
    uint8_t           buf_pos;
    uint8_t           buf_need;
    uint32_t          arg_off;      /* COPY / ADD 的基线偏移 */
    uint32_t          arg_rem;      /* DATA / ADD 剩余待接收字节数 */
} ztb_diff_ctx_t;

ztb_err_t ztb_diff_begin(ztb_diff_ctx_t *dctx);
ztb_err_t ztb_diff_feed(ztb_diff_ctx_t *dctx, const uint8_t *patch_chunk, uint32_t len);
ztb_err_t ztb_diff_finish(ztb_diff_ctx_t *dctx);
ztb_err_t ztb_diff_abort(ztb_diff_ctx_t *dctx);

/* 便捷封装：补丁包已完整在内存时的整体差分升级 */
ztb_err_t ztb_diff_run(const uint8_t *patch, uint32_t patch_len);

#endif /* ZTB_DIFF_H */
