/**
 * ztb_hash.h - ZeroTBoot 可插拔摘要抽象接口
 * 支持编译期宏 ZTB_HASH_ALGO 切换：
 *   ZTB_HASH_ALGO_CRC32  (0, 默认)：IEEE 802.3 CRC32（4 字节，零额外开销）
 *   ZTB_HASH_ALGO_SHA256 (1)：内置纯 C99 FIPS 180-4 SHA-256（32 字节，零第三方依赖）
 *   ZTB_HASH_ALGO_CUSTOM (2)：平台自定义摘要回调（可对接硬件加密外设或国密 SM3）
 */
#ifndef ZTB_HASH_H
#define ZTB_HASH_H

#include <stdint.h>
#include <stddef.h>

#define ZTB_HASH_ALGO_CRC32   (0U)
#define ZTB_HASH_ALGO_SHA256  (1U)
#define ZTB_HASH_ALGO_CUSTOM  (2U)

#ifndef ZTB_HASH_ALGO
#define ZTB_HASH_ALGO         ZTB_HASH_ALGO_CRC32
#endif

#define ZTB_DIGEST_MAX_LEN    (32U)

#if (ZTB_HASH_ALGO == ZTB_HASH_ALGO_CRC32)
#define ZTB_DIGEST_LEN        (4U)
typedef struct {
    uint32_t crc;
} ztb_hash_ctx_t;

#elif (ZTB_HASH_ALGO == ZTB_HASH_ALGO_SHA256)
#define ZTB_DIGEST_LEN        (32U)
typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    uint32_t datalen;
} ztb_hash_ctx_t;

#elif (ZTB_HASH_ALGO == ZTB_HASH_ALGO_CUSTOM)
#ifndef ZTB_CUSTOM_DIGEST_LEN
#define ZTB_CUSTOM_DIGEST_LEN (32U)
#endif
#if (ZTB_CUSTOM_DIGEST_LEN == 0U) || (ZTB_CUSTOM_DIGEST_LEN > ZTB_DIGEST_MAX_LEN)
#error "ZTB_CUSTOM_DIGEST_LEN must be in 1..32"
#endif
#define ZTB_DIGEST_LEN        ZTB_CUSTOM_DIGEST_LEN
typedef struct {
    uint8_t opaque[128];
} ztb_hash_ctx_t;

/* 平台自定义摘要三原语（ZTB_HASH_ALGO == ZTB_HASH_ALGO_CUSTOM 时由平台实现） */
void ztb_plat_hash_init(ztb_hash_ctx_t *ctx);
void ztb_plat_hash_update(ztb_hash_ctx_t *ctx, const uint8_t *data, uint32_t len);
void ztb_plat_hash_final(ztb_hash_ctx_t *ctx, uint8_t out[ZTB_DIGEST_LEN]);

#else
#error "Unsupported ZTB_HASH_ALGO value"
#endif

void ztb_hash_init(ztb_hash_ctx_t *ctx);
void ztb_hash_update(ztb_hash_ctx_t *ctx, const uint8_t *data, uint32_t len);
void ztb_hash_final(ztb_hash_ctx_t *ctx, uint8_t out[ZTB_DIGEST_LEN]);

#endif /* ZTB_HASH_H */
