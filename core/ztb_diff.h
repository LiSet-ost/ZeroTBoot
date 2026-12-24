/**
 * ztb_diff.h - ZeroTBoot 星型固定基线流式差分升级模块（正交可选）
 *
 * 设计原理（星型拓扑：1 黄金基线槽 Slot 0 + N-1 滚动子槽）：
 *   - Slot 0 永久存放出厂只读黄金基线固件 V0（建议配合 ZTB_GOLDEN_SLOT0=1 与 ZTB_SLOT_COUNT>=3）；
 *   - 所有子槽升级（V1, V2, V3...）统统以 Slot 0（V0）为唯一只读基线，流式解码 ZDIF v1
 *     补丁指令（COPY / DATA / ADD），实时还原完整新固件并顺序喂入 ztb_upgrade_begin/write/finish；
 *   - 任意设备无论当前运行哪个子槽版本，发版只需生成唯一 1 个补丁包（V0 -> V_new）即可群发/单向广播；
 *   - 提交点仍为目标子槽整块标识区 id_crc32，中途任意时刻断电 100% 保持黄金槽与原运行子槽完好。
 *
 * 资源开销：零动态内存，上下文约 256 B，总 RAM 峰值约 512 B。
 */
#ifndef ZTB_DIFF_H
#define ZTB_DIFF_H

#include "ztb_config.h"

#define ZTB_DIFF_MAGIC       (0x4649445AU) /* "ZDIF" */
#define ZTB_DIFF_VERSION     (1U)
#define ZTB_DIFF_HDR_SIZE    (24U)
#define ZTB_DIFF_BASE_SLOT   (0U)          /* 星型差分固定只读基线槽：黄金槽 Slot 0 */

#define ZTB_DIFF_OP_END      (0x00U)
#define ZTB_DIFF_OP_COPY     (0x01U) /* [1B op][4B src_off][4B len] */
#define ZTB_DIFF_OP_DATA     (0x02U) /* [1B op][4B len][len B raw] */
#define ZTB_DIFF_OP_ADD      (0x03U) /* [1B op][4B src_off][4B len][len B delta] */

typedef struct {
    ztb_upgrade_ctx_t up;           /* 底层流式升级上下文（等大槽模式使用） */
    uint32_t          base_slot;    /* 只读基线槽索引（黄金槽 Slot 0） */
    uint32_t          base_fw_base; /* 基线槽固件区起始偏移 */
    uint32_t          base_len;     /* 基线固件长度 */
    uint32_t          new_len;      /* 目标新固件长度 */
    uint32_t          new_crc;      /* 目标新固件预期 CRC32（来自补丁头） */
    uint32_t          out_crc;      /* 还原过程增量 CRC32 */
    uint32_t          written;      /* 已还原写入字节数 */

    /* 星型小补丁子槽模式（ZTB_STAR_DELTA_MODE=1）专用字段 */
    uint32_t          patch_slot;   /* 目标小补丁子槽索引（1..N-1） */
    uint32_t          patch_seq;    /* 本次升级 seq */
    uint32_t          max_sec_ver;  /* 防降级安全版本水位 */
    uint32_t          patch_written;/* 已原样写入子槽的补丁字节数 */

    /* 流式解码状态机（支持任意分片喂入，最小 1 字节） */
    uint8_t           state;        /* 0=空闲 1=收头 2=收指令/收补丁 3=收参数 4=收DATA 5=收ADD 6=完成 */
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

/* 轻校验小补丁子槽头格式（供 ztb_boot.c 扫描阶段调用，使核心基座对补丁内部格式 100% 盲视）：
 * 返回 ZTB_OK 表示补丁头合法，ZTB_ERR_CRC/ZTB_ERR_PARAM 表示补丁无效，ZTB_ERR_IO 表示存储读写失败。 */
ztb_err_t ztb_diff_probe_patch(uint32_t patch_slot, uint32_t patch_len);

/* 启动期单遍流式拼装进 RAM（供 ztb_boot.c 加载小补丁子槽时调用，零重复读）：
 * 从 Slot 0 基线 + 子槽补丁直接拼装本体至 load_addr，同步输出最终固件摘要。 */
ztb_err_t ztb_diff_load_to_ram(uint32_t patch_slot, const ztb_slot_status_t *info,
                               uint8_t actual_digest[ZTB_DIGEST_LEN]);

#endif /* ZTB_DIFF_H */
