/**
 * ZeroTBoot 升级存储层（基座纯净部分：只负责将固件安全落到 Flash）
 * 写入顺序：擦固件区 -> 擦除计数递增 -> 写固件区 -> 擦标识区 -> 写标识区前段 -> 最后写 id_crc32
 * 目标选择（N 槽反向滚动）：无效槽优先 -> 有效槽中 seq 最小者 -> seq 相等取索引大者；
 * 且未废弃可用槽仅剩 1 个（或全耗尽）时拒绝升级，严格保证目标槽永不为当前运行槽。
 */
#include "ztb_config.h"
#include <string.h>

extern const ztb_slot_layout_t ztb_slot_layouts[ZTB_SLOT_COUNT];

static void wr32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t rd32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool is_pow2(uint32_t v)
{
    return (v != 0U) && ((v & (v - 1U)) == 0U);
}

ztb_err_t ztb_image_header_parse(uint32_t fw_base, uint32_t fw_len,
                                 uint32_t *load_addr, uint32_t *hdr_len,
                                 uint32_t *security_ver)
{
    uint8_t h[ZTB_IMAGE_HEADER_SIZE];
    uint32_t ver, len, raw_sv;
    ztb_err_t err = ztb_flash_read_aligned(fw_base, h, sizeof(h));
    if (err) return err;

    if (rd32_le(&h[ZTB_IMAGE_MAGIC_OFFSET]) != ZTB_IMAGE_MAGIC)
        return ZTB_ERR_PARAM;
    ver = rd32_le(&h[ZTB_IMAGE_VERSION_OFFSET]);
    if (ver != ZTB_IMAGE_VERSION_VALUE)
        return ZTB_ERR_PARAM;
    len = rd32_le(&h[ZTB_IMAGE_HDRLEN_OFFSET]);
    if (len != ZTB_IMAGE_HEADER_SIZE || len > fw_len)
        return ZTB_ERR_PARAM;

    if (load_addr) *load_addr = rd32_le(&h[ZTB_IMAGE_LOAD_OFFSET]);
    if (hdr_len)   *hdr_len   = len;
    if (security_ver) {
        raw_sv = rd32_le(&h[ZTB_IMAGE_SECVER_OFFSET]);
        *security_ver = (raw_sv == 0xFFFFFFFFU) ? 0U : raw_sv;
    }
    return ZTB_OK;
}

ztb_err_t ztb_image_header_check(uint32_t fw_base, uint32_t fw_len,
                                 uint32_t *load_addr, uint32_t *hdr_len)
{
    return ztb_image_header_parse(fw_base, fw_len, load_addr, hdr_len, NULL);
}

/* ============ 基座 Flash 对齐引擎 ============ */

/* 无静态变量：纯栈上查询与校验 Flash 几何，支持 App 跨区安全调用 */
static ztb_err_t geo_get(ztb_flash_geometry_t *g)
{
    ztb_err_t err = ztb_plat_flash_geometry(g);
    if (err) return err;
    if (g->erase_min == 0 || !is_pow2(g->write_align) ||
        g->erase_max < g->erase_min || (g->erase_max % g->erase_min) != 0 ||
        g->write_align > ZTB_MAX_ALIGN || g->write_align > g->erase_min)
        return ZTB_ERR_PARAM;
    if (g->write_limit != 0 && (g->write_limit % g->write_align) != 0)
        return ZTB_ERR_PARAM;
    if (!is_pow2(g->read_align) || g->read_align > ZTB_MAX_ALIGN)
        return ZTB_ERR_PARAM;
    if (g->read_limit != 0 && (g->read_limit % g->read_align) != 0)
        return ZTB_ERR_PARAM;
    if (g->flash_size == 0)
        return ZTB_ERR_PARAM;
    return ZTB_OK;
}

uint32_t ztb_slot_area_size(uint32_t slot)
{
#if ZTB_STAR_DELTA_MODE
    return (slot == 0U) ? ZTB_FW_AREA_SIZE : ZTB_DELTA_SLOT_SIZE;
#else
    (void)slot;
    return ZTB_FW_AREA_SIZE;
#endif
}

static ztb_err_t layout_check(const ztb_flash_geometry_t *geo)
{
    for (uint32_t i = 0; i < ZTB_SLOT_COUNT; i++) {
        const ztb_slot_layout_t *lt = &ztb_slot_layouts[i];
        if ((lt->id_base % geo->erase_min) || (lt->fw_base % geo->erase_min))
            return ZTB_ERR_PARAM;
#if ZTB_ENABLE_EC
        if (lt->ec_base % geo->erase_min)
            return ZTB_ERR_PARAM;
#endif
    }
    if ((ZTB_ID_AREA_SIZE % geo->erase_min) ||
        (ZTB_FW_AREA_SIZE % geo->erase_min))
        return ZTB_ERR_PARAM;
#if ZTB_STAR_DELTA_MODE
    if (ZTB_DELTA_SLOT_SIZE % geo->erase_min)
        return ZTB_ERR_PARAM;
#endif
#if ZTB_ENABLE_EC
    if (ZTB_EC_AREA_SIZE % geo->erase_min)
        return ZTB_ERR_PARAM;
#endif
    return ZTB_OK;
}

/* 无 32 位回绕的 Flash 物理区间边界校验 */
static bool flash_range_valid(const ztb_flash_geometry_t *geo, uint32_t addr, uint32_t len)
{
    if (addr < geo->flash_base)
        return false;
    uint32_t off = addr - geo->flash_base;
    if (off > geo->flash_size || len > geo->flash_size - off)
        return false;
    return true;
}

ztb_err_t ztb_flash_write_aligned(uint32_t addr, const uint8_t *data, uint32_t len)
{
    ztb_flash_geometry_t geo;
    ztb_err_t err = geo_get(&geo);
    if (err) return err;
    const uint32_t w = geo.write_align;
    const uint32_t wlimit = geo.write_limit;
    const uint32_t fbase = geo.flash_base;
    const uint32_t fsize = geo.flash_size;
    uint8_t tmp[ZTB_MAX_ALIGN];

    if (!flash_range_valid(&geo, addr, len))
        return ZTB_ERR_PARAM;

    /* 头部未对齐 RMW */
    if (addr % w) {
        uint32_t base = addr - (addr % w);
        uint32_t n = w - (addr % w);
        if (n > len) n = len;
        uint32_t avail = (base >= fbase && (base - fbase) <= fsize) ? (fsize - (base - fbase)) : 0U;
        uint32_t rdlen = (w > avail) ? avail : w;
        rdlen &= ~(w - 1U);
        memset(tmp, 0xFF, sizeof(tmp));
        if (rdlen) {
            err = ztb_plat_flash_read(base, tmp, rdlen);
            if (err) return err;
        }
        memcpy(tmp + (addr % w), data, n);
        err = ztb_plat_flash_write(base, tmp, rdlen);
        if (err) return err;
        addr += n; data += n; len -= n;
    }

    /* 主体按 write_limit 分块直写（防 NOR 页回绕） */
    uint32_t body = len - (len % w);
    while (body > 0) {
        uint32_t n = body;
        if (wlimit > 0 && n > wlimit) n = wlimit;
        if (wlimit > 0) {
            uint32_t to_page = wlimit - (addr % wlimit);
            if (n > to_page) n = to_page;
        }
        n &= ~(w - 1U);
        if (n == 0) return ZTB_ERR_PARAM;
        err = ztb_plat_flash_write(addr, data, n);
        if (err) return err;
        addr += n; data += n; len -= n; body -= n;
        ztb_plat_wdt_kick();
    }

    /* 尾部不足 w RMW */
    if (len) {
        uint32_t avail = fsize - (addr - fbase);
        uint32_t rdlen = (w > avail) ? avail : w;
        rdlen &= ~(w - 1U);
        memset(tmp, 0xFF, sizeof(tmp));
        if (rdlen) {
            err = ztb_plat_flash_read(addr, tmp, rdlen);
            if (err) return err;
        }
        memcpy(tmp, data, len);
        err = ztb_plat_flash_write(addr, tmp, rdlen);
        if (err) return err;
    }
    return ZTB_OK;
}

ztb_err_t ztb_flash_read_aligned(uint32_t addr, uint8_t *buf, uint32_t len)
{
    ztb_flash_geometry_t geo;
    ztb_err_t err = geo_get(&geo);
    if (err) return err;
    const uint32_t r = geo.read_align;
    const uint32_t rlimit = geo.read_limit;
    const uint32_t fbase = geo.flash_base;
    const uint32_t fsize = geo.flash_size;
    uint8_t tmp[ZTB_MAX_ALIGN];

    /* 先统一做无回绕物理边界校验，避免快路径绕过越界保护 */
    if (!flash_range_valid(&geo, addr, len))
        return ZTB_ERR_PARAM;

    if (r <= 1U && (rlimit == 0U || len <= rlimit))
        return ztb_plat_flash_read(addr, buf, len);

    /* 头部未对齐读 */
    if (addr % r) {
        uint32_t base = addr - (addr % r);
        uint32_t n = r - (addr % r);
        if (n > len) n = len;
        uint32_t avail = (base >= fbase && (base - fbase) <= fsize) ? (fsize - (base - fbase)) : 0U;
        uint32_t rdlen = (r > avail) ? avail : r;
        rdlen &= ~(r - 1U);
        memset(tmp, 0xFF, sizeof(tmp));
        if (rdlen) {
            err = ztb_plat_flash_read(base, tmp, rdlen);
            if (err) return err;
        }
        memcpy(buf, tmp + (addr % r), n);
        addr += n; buf += n; len -= n;
    }

    /* 主体按 read_limit 分块直读 */
    uint32_t body = len - (len % r);
    while (body > 0) {
        uint32_t n = body;
        if (rlimit > 0 && n > rlimit) n = rlimit;
        n &= ~(r - 1U);
        if (n == 0) return ZTB_ERR_PARAM;
        err = ztb_plat_flash_read(addr, buf, n);
        if (err) return err;
        addr += n; buf += n; len -= n; body -= n;
        ztb_plat_wdt_kick();
    }

    /* 尾部不足 r 读 */
    if (len) {
        uint32_t avail = fsize - (addr - fbase);
        uint32_t rdlen = (r > avail) ? avail : r;
        rdlen &= ~(r - 1U);
        memset(tmp, 0xFF, sizeof(tmp));
        if (rdlen) {
            err = ztb_plat_flash_read(addr, tmp, rdlen);
            if (err) return err;
        }
        memcpy(buf, tmp, len);
    }
    return ZTB_OK;
}

ztb_err_t ztb_flash_erase_range(uint32_t addr, uint32_t len)
{
    ztb_flash_geometry_t geo;
    ztb_err_t err = geo_get(&geo);
    if (err) return err;
    if (!flash_range_valid(&geo, addr, len))
        return ZTB_ERR_PARAM;
    if ((addr % geo.erase_min) || (len % geo.erase_min))
        return ZTB_ERR_PARAM;

    while (len > 0) {
        uint32_t sz = geo.erase_min;
        if (geo.erase_max > geo.erase_min &&
            (addr % geo.erase_max) == 0 && len >= geo.erase_max)
            sz = geo.erase_max;
        err = ztb_plat_flash_erase_block(addr, sz);
        if (err) return err;
        addr += sz; len -= sz;
        ztb_plat_wdt_kick();
    }
    return ZTB_OK;
}

#if ZTB_ENABLE_EC
/* 统计单字节中 bit '1' 的个数 */
static uint32_t popcount8(uint8_t x)
{
    uint32_t c = 0;
    while (x) {
        x &= (uint8_t)(x - 1U);
        c++;
    }
    return c;
}

/* 擦除计数区是否耗尽（剩余可用次数 <= ZTB_EC_RESERVE_THRESHOLD 即判废弃） */
static bool ec_exhausted(uint32_t ec_base)
{
    uint8_t block[512];
    uint32_t rem_bits = 0;

    for (uint32_t off = 0; off < ZTB_EC_AREA_SIZE; ) {
        uint32_t n = (ZTB_EC_AREA_SIZE - off > sizeof(block)) ? (uint32_t)sizeof(block) : (ZTB_EC_AREA_SIZE - off);
        if (ztb_flash_read_aligned(ec_base + off, block, n) != ZTB_OK)
            return true;
        for (uint32_t i = 0; i < n; i++) {
            if (block[i] != 0x00U) {
                rem_bits += popcount8(block[i]);
                if (rem_bits > ZTB_EC_RESERVE_THRESHOLD)
                    return false;
            }
        }
        off += n;
    }
    return true;
}

/* 擦除计数区递增：将首个仍为 1 的比特写 0（NOR 1->0 不可逆，无擦除、无脆弱窗口） */
static ztb_err_t ec_increment(uint32_t ec_base)
{
    uint8_t block[512];
    uint32_t off, i;

    for (off = 0; off < ZTB_EC_AREA_SIZE; ) {
        uint32_t n = (ZTB_EC_AREA_SIZE - off > sizeof(block)) ? (uint32_t)sizeof(block) : (ZTB_EC_AREA_SIZE - off);
        ztb_err_t err = ztb_flash_read_aligned(ec_base + off, block, n);
        if (err) return err;
        for (i = 0; i < n; i++) {
            if (block[i] != 0x00U) {
                uint8_t b = block[i];
                uint8_t bit = 0;
                while ((b & 1U) == 0U) { b >>= 1; bit++; }
                uint8_t newv = (uint8_t)(block[i] & ~(1U << bit));
                err = ztb_flash_write_aligned(ec_base + off + i, &newv, 1);
                if (err) return err;
                ztb_log("[ztb] ec slot@0x%08X -> %u\n", (unsigned)ec_base, (unsigned)(off + i));
                return ZTB_OK;
            }
        }
        off += n;
        ztb_plat_wdt_kick();
    }
    return ZTB_ERR_EC_EXHAUSTED;
}
#else
static bool ec_exhausted(uint32_t ec_base)
{
    (void)ec_base;
    return false;
}

static ztb_err_t ec_increment(uint32_t ec_base)
{
    (void)ec_base;
    return ZTB_OK;
}
#endif /* ZTB_ENABLE_EC */

static ztb_err_t commit_id_ex(uint32_t slot, uint32_t fw_len, uint32_t fw_crc32,
                              const uint8_t digest[ZTB_DIGEST_LEN],
                              uint32_t new_seq, uint32_t load_addr,
                              uint32_t security_ver, uint32_t slot_flags, uint32_t patch_len)
{
    uint32_t id_base = ztb_slot_layouts[slot].id_base;
    uint8_t id[ZTB_ID_TOTAL_LEN];
    ztb_err_t err;

    memset(id, 0xFF, sizeof(id));
    wr32_le(&id[ZTB_ID_MAGIC_OFFSET],  ZTB_ID_MAGIC_VALUE);
    wr32_le(&id[ZTB_ID_SEQ_OFFSET],    new_seq);
    wr32_le(&id[ZTB_ID_FWLEN_OFFSET],  fw_len);
    wr32_le(&id[ZTB_ID_FWCRC_OFFSET],  fw_crc32);
#if (ZTB_HASH_ALGO != ZTB_HASH_ALGO_CRC32)
    memcpy(&id[ZTB_ID_FWDIGEST_OFFSET], digest, ZTB_DIGEST_LEN);
#else
    (void)digest;
#endif
    wr32_le(&id[ZTB_ID_LOAD_OFFSET],     load_addr);
    wr32_le(&id[ZTB_ID_SECVER_OFFSET],   security_ver);
    wr32_le(&id[ZTB_ID_FLAGS_OFFSET],    slot_flags);
    wr32_le(&id[ZTB_ID_PATCHLEN_OFFSET], patch_len);
    wr32_le(&id[ZTB_ID_CRC_OFFSET],      ztb_crc32(id, ZTB_ID_CRC_SCOPE_LEN));

    err = ztb_flash_erase_range(id_base, ZTB_ID_AREA_SIZE);
    if (err) return err;

    /* 写入完整 512B 标识区（整块 id_crc32 判效，全部落盘瞬间生效） */
    err = ztb_flash_write_aligned(id_base, id, 256);
    if (err) return err;
    err = ztb_flash_write_aligned(id_base + 256, id + 256, 256);
    if (err) return err;
    return ZTB_OK;
}

static int pick_target(const ztb_slot_status_t *st);

static int begin_prepare(ztb_upgrade_ctx_t *ctx, uint32_t fw_len, ztb_err_t *err_out)
{
    ztb_slot_status_t st[ZTB_SLOT_COUNT];
    uint32_t n_max = 0;
    uint32_t sec_max = 0;
    int target;
    ztb_err_t err;

    err = ztb_slots_query(st);
    if (err) { *err_out = err; return -1; }

    for (uint32_t i = 0; i < ZTB_SLOT_COUNT; i++) {
        if (st[i].valid) {
            if (st[i].seq > n_max) n_max = st[i].seq;
            if (st[i].security_ver > sec_max) sec_max = st[i].security_ver;
        }
    }

    if (n_max == 0xFFFFFFFFU) {
        *err_out = ZTB_ERR_STATE;
        return -1;
    }

    target = pick_target(st);
    if (target < 0) {
        ztb_log("[ztb] upgrade rejected: available slots <= 1\n");
        *err_out = ZTB_ERR_EC_EXHAUSTED;
        return -1;
    }

    /* 异构槽容量防踩穿校验（如星型小补丁子槽禁止写入超容量的全量固件） */
    uint32_t cap = ztb_slot_area_size((uint32_t)target);
    if (fw_len > cap) {
        ztb_log("[ztb] upgrade rejected: fw_len %u > slot %d cap %u\n",
                (unsigned)fw_len, target, (unsigned)cap);
        *err_out = ZTB_ERR_PARAM;
        return -1;
    }

    err = ztb_flash_erase_range(ztb_slot_layouts[target].fw_base, cap);
    if (err) { *err_out = err; return -1; }

    /* 擦除即计数（失败仅影响寿命观测，不阻断本次升级） */
    (void)ec_increment(ztb_slot_layouts[target].ec_base);

    ztb_log("[ztb] upgrade: target slot %d N=%u len=%u\n",
            target, (unsigned)n_max, (unsigned)fw_len);
    ctx->slot = (uint32_t)target;
    ctx->fw_len = fw_len;
    ctx->fw_off = 0;
    ctx->new_seq = n_max + 1;
    ctx->max_sec_ver = sec_max;
    ctx->fw_crc32 = ztb_crc32_init();
    ztb_hash_init(&ctx->hash);
    ctx->state = 1;
    *err_out = ZTB_OK;
    return target;
}

ztb_err_t ztb_patch_slot_begin(uint32_t *out_slot, uint32_t *out_new_seq, uint32_t *out_max_sec_ver)
{
    ztb_flash_geometry_t geo;
    ztb_slot_status_t st[ZTB_SLOT_COUNT];
    uint32_t n_max = 0, sec_max = 0;
    ztb_err_t err;

    if (!out_slot || !out_new_seq || !out_max_sec_ver)
        return ZTB_ERR_PARAM;

    err = geo_get(&geo);
    if (err) return err;
    err = layout_check(&geo);
    if (err) return err;

    err = ztb_boot_query(st);
    if (err) return err;

    for (uint32_t i = 0; i < ZTB_SLOT_COUNT; i++) {
        if (st[i].valid) {
            if (st[i].seq > n_max) n_max = st[i].seq;
            if (st[i].security_ver > sec_max) sec_max = st[i].security_ver;
        }
    }

    if (n_max == 0xFFFFFFFFU)
        return ZTB_ERR_STATE;

    int target = pick_target(st);
    if (target < 0)
        return ZTB_ERR_EC_EXHAUSTED;
    if (target == 0)
        return ZTB_ERR_STATE;

    uint32_t cap = ztb_slot_area_size((uint32_t)target);
    err = ztb_flash_erase_range(ztb_slot_layouts[target].fw_base, cap);
    if (err) return err;
    (void)ec_increment(ztb_slot_layouts[target].ec_base);

    ztb_log("[ztb] star-patch: target sub-slot %d cap=%u N=%u\n",
            target, (unsigned)cap, (unsigned)n_max);
    *out_slot = (uint32_t)target;
    *out_new_seq = n_max + 1U;
    *out_max_sec_ver = sec_max;
    return ZTB_OK;
}

ztb_err_t ztb_patch_slot_commit(uint32_t slot, uint32_t new_fw_len, uint32_t new_fw_crc32,
                                const uint8_t digest[ZTB_DIGEST_LEN], uint32_t new_seq,
                                uint32_t load_addr, uint32_t security_ver, uint32_t patch_len)
{
    return commit_id_ex(slot, new_fw_len, new_fw_crc32, digest, new_seq,
                        load_addr, security_ver, ZTB_ID_FLAG_DELTA_PATCH, patch_len);
}

ztb_err_t ztb_upgrade_begin(ztb_upgrade_ctx_t *ctx, uint32_t fw_len)
{
    ztb_err_t err;
    ztb_flash_geometry_t geo;

    if (ctx == NULL || fw_len < ZTB_IMAGE_HEADER_SIZE || fw_len > ZTB_FW_AREA_SIZE)
        return ZTB_ERR_PARAM;

    err = geo_get(&geo);
    if (err) return err;
    err = layout_check(&geo);
    if (err) return err;

    if (begin_prepare(ctx, fw_len, &err) < 0)
        return err;
    return ZTB_OK;
}

ztb_err_t ztb_upgrade_write(ztb_upgrade_ctx_t *ctx, const uint8_t *chunk, uint32_t len)
{
    if (ctx == NULL || ctx->state != 1)
        return ZTB_ERR_STATE;
    if (chunk == NULL || len == 0 || len > ctx->fw_len - ctx->fw_off)
        return ZTB_ERR_PARAM;

    ztb_err_t err = ztb_flash_write_aligned(
        ztb_slot_layouts[ctx->slot].fw_base + ctx->fw_off, chunk, len);
    if (err) return err;

    ctx->fw_crc32 = ztb_crc32_update(ctx->fw_crc32, chunk, len);
    ztb_hash_update(&ctx->hash, chunk, len);
    ctx->fw_off += len;
    return ZTB_OK;
}

ztb_err_t ztb_upgrade_finish(ztb_upgrade_ctx_t *ctx)
{
    if (ctx == NULL || ctx->state != 1)
        return ZTB_ERR_STATE;
    if (ctx->fw_off != ctx->fw_len)
        return ZTB_ERR_STATE;

    uint32_t load_addr = 0, sec_ver = 0;
    ztb_err_t err = ztb_image_header_parse(ztb_slot_layouts[ctx->slot].fw_base,
                                           ctx->fw_len, &load_addr, NULL, &sec_ver);
    if (err) return err;

#if ZTB_ENABLE_ANTI_ROLLBACK
    if (sec_ver < ctx->max_sec_ver) {
        ztb_log("[ztb] upgrade rejected: security_ver %u < %u (anti-rollback)\n",
                (unsigned)sec_ver, (unsigned)ctx->max_sec_ver);
        return ZTB_ERR_ROLLBACK;
    }
#endif

    uint8_t digest[ZTB_DIGEST_LEN];
    ztb_hash_final(&ctx->hash, digest);
    uint32_t fw_crc32 = ztb_crc32_final(ctx->fw_crc32);

#if ZTB_ENABLE_SIGN_VERIFY
    err = ztb_plat_verify_signature(digest, ZTB_DIGEST_LEN,
                                    ztb_slot_layouts[ctx->slot].fw_base, ctx->fw_len);
    if (err != ZTB_OK) {
        ztb_log("[ztb] upgrade rejected: signature verify failed (err=%d)\n", (int)err);
        return ZTB_ERR_VERIFY;
    }
#endif

    err = commit_id_ex(ctx->slot, ctx->fw_len, fw_crc32, digest,
                       ctx->new_seq, load_addr, sec_ver, 0U, 0U);
    if (err) return err;

    ctx->state = 2;
    return ZTB_OK;
}

ztb_err_t ztb_upgrade_abort(ztb_upgrade_ctx_t *ctx)
{
    if (ctx == NULL) return ZTB_ERR_PARAM;
    memset(ctx, 0, sizeof(*ctx));
    return ZTB_OK;
}

/* 目标选择（写入侧反向滚动）：
 *   1) 废弃槽（EC 耗尽）不参与选槽；
 *   2) 当非废弃可用槽 <= 1 个时拒绝升级（保证目标槽永不为当前运行槽，除非全槽无效需救砖）；
 *   3) 选槽优先级：无效槽优先 -> 有效槽中 seq 最小者 -> seq 相等取索引大者。 */
static int pick_target(const ztb_slot_status_t *st)
{
    int best = -1;
    uint32_t avail_cnt = 0;
    uint32_t valid_cnt = 0;
    const uint32_t start = ZTB_GOLDEN_SLOT0 ? 1U : 0U;

#if ZTB_GOLDEN_SLOT0
    /* 黄金槽出厂一次性灌装：若 Slot 0 尚为空槽且未耗尽，首次升级优先写入 Slot 0；
     * 一旦 Slot 0 有效落盘，此后永远只读锁定，所有后续升级仅在 Slot 1..N-1 子槽间滚动。 */
    if (!st[0].valid && !ec_exhausted(ztb_slot_layouts[0].ec_base))
        return 0;
#endif

    for (uint32_t i = start; i < ZTB_SLOT_COUNT; i++) {
        if (st[i].valid) valid_cnt++;
        if (ec_exhausted(ztb_slot_layouts[i].ec_base)) continue;
        avail_cnt++;
        if (best < 0) { best = (int)i; continue; }
        bool bst_inv = !st[best].valid, cur_inv = !st[i].valid;
        if (cur_inv && !bst_inv) { best = (int)i; continue; }
        if (cur_inv == bst_inv) {
            if (st[i].valid && st[i].seq < st[best].seq) { best = (int)i; continue; }
            if (st[i].valid && st[i].seq == st[best].seq && (int)i > best) { best = (int)i; continue; }
            if (!st[i].valid && (int)i > best) { best = (int)i; continue; }
        }
    }

    /* 存在有效可写运行槽时，若未废弃可用槽仅剩 1 个则拒绝升级（防覆写唯一运行槽） */
    if (valid_cnt > 0 && avail_cnt <= 1U)
        return -1;
    return best;
}

ztb_err_t ztb_upgrade_run(const uint8_t *img, uint32_t len)
{
    ztb_upgrade_ctx_t ctx;
    ztb_err_t err;

    if (img == NULL)
        return ZTB_ERR_PARAM;

    err = ztb_upgrade_begin(&ctx, len);
    if (err) return err;

    uint32_t remain = len, off = 0;
    while (remain > 0) {
        uint32_t n = remain > 256U ? 256U : remain;
        err = ztb_upgrade_write(&ctx, img + off, n);
        if (err) { ztb_upgrade_abort(&ctx); return err; }
        off += n;
        remain -= n;
    }

    err = ztb_upgrade_finish(&ctx);
    if (err) { ztb_upgrade_abort(&ctx); return err; }
    return ZTB_OK;
}

#if ZTB_GOLDEN_SLOT0 && ZTB_ENABLE_GOLDEN_UPDATE
/* ⚠️ 特权全量更新黄金基线槽 Slot 0（慎用！擦写期间无抗断电保护，严禁断电！） */
ztb_err_t ztb_golden_update_begin(ztb_upgrade_ctx_t *ctx, uint32_t fw_len, uint32_t confirm_magic)
{
    ztb_flash_geometry_t geo;
    ztb_slot_status_t st[ZTB_SLOT_COUNT];
    uint32_t n_max = 0, sec_max = 0;
    ztb_err_t err;

    if (ctx == NULL || confirm_magic != ZTB_GOLDEN_UPDATE_MAGIC)
        return ZTB_ERR_PARAM;
    if (fw_len < ZTB_IMAGE_HEADER_SIZE || fw_len > ZTB_FW_AREA_SIZE)
        return ZTB_ERR_PARAM;

    err = geo_get(&geo);
    if (err) return err;
    err = layout_check(&geo);
    if (err) return err;

    err = ztb_boot_query(st);
    if (err) return err;
    for (uint32_t i = 0; i < ZTB_SLOT_COUNT; i++) {
        if (st[i].valid) {
            if (st[i].seq > n_max) n_max = st[i].seq;
            if (st[i].security_ver > sec_max) sec_max = st[i].security_ver;
        }
    }
    if (n_max == 0xFFFFFFFFU)
        return ZTB_ERR_STATE;

    ztb_log("[ztb] WARNING: updating Golden Slot 0 (len=%u)! DO NOT POWER OFF!\n",
            (unsigned)fw_len);

    err = ztb_flash_erase_range(ztb_slot_layouts[0].fw_base, ZTB_FW_AREA_SIZE);
    if (err) return err;
    (void)ec_increment(ztb_slot_layouts[0].ec_base);

    ctx->slot        = 0U;
    ctx->fw_len      = fw_len;
    ctx->fw_off      = 0U;
    ctx->new_seq     = n_max + 1U;
    ctx->max_sec_ver = sec_max;
    ctx->fw_crc32    = ztb_crc32_init();
    ztb_hash_init(&ctx->hash);
    ctx->state       = 1U;
    return ZTB_OK;
}

ztb_err_t ztb_golden_update_finish(ztb_upgrade_ctx_t *ctx)
{
    if (ctx == NULL || ctx->slot != 0U)
        return ZTB_ERR_STATE;

    ztb_err_t err = ztb_upgrade_finish(ctx);
    if (err != ZTB_OK) return err;

    /* 黄金基线已替换为新版，立即无效化所有依赖旧基线的星型补丁子槽，防止回退错配 */
    ztb_slot_status_t st[ZTB_SLOT_COUNT];
    if (ztb_boot_query(st) == ZTB_OK) {
        for (uint32_t i = 1U; i < ZTB_SLOT_COUNT; i++) {
            if (st[i].valid && ((st[i].slot_flags & ZTB_ID_FLAG_DELTA_PATCH) != 0U)) {
                (void)ztb_slot_invalidate(i);
            }
        }
    }
    ztb_log("[ztb] Golden Slot 0 updated (seq=%u); obsolete patch sub-slots invalidated\n",
            (unsigned)ctx->new_seq);
    return ZTB_OK;
}

ztb_err_t ztb_golden_update_run(const uint8_t *img, uint32_t len, uint32_t confirm_magic)
{
    ztb_upgrade_ctx_t ctx;
    ztb_err_t err;

    if (img == NULL)
        return ZTB_ERR_PARAM;

    err = ztb_golden_update_begin(&ctx, len, confirm_magic);
    if (err) return err;

    uint32_t remain = len, off = 0;
    while (remain > 0) {
        uint32_t n = remain > 256U ? 256U : remain;
        err = ztb_upgrade_write(&ctx, img + off, n);
        if (err) { (void)ztb_upgrade_abort(&ctx); return err; }
        off += n;
        remain -= n;
    }

    err = ztb_golden_update_finish(&ctx);
    if (err) { (void)ztb_upgrade_abort(&ctx); return err; }
    return ZTB_OK;
}
#endif
