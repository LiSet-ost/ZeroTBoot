/**
 * ZeroTBoot - 无状态位抗断电固件升级 Bootloader 核心基座
 * 配置文件：分区布局常量、镜像头协议与平台接口声明
 *
 * 架构：N 固件槽位（默认 3，最低 2，可扩展），每槽 = 标识区 + 固件区 + 擦除计数区（EC 区）
 * 核心原则：无独立状态标志位、单一提交点（id_crc32）、反向滚动覆盖、启动决策只读
 */
#ifndef ZTB_CONFIG_H
#define ZTB_CONFIG_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "ztb_hash.h"

/* ================= 编译器弱符号宏（跨 GCC / Clang / ARMCC / ARMCLANG / MSVC） ================= */
#if defined(__GNUC__) || defined(__clang__) || defined(__ARMCC_VERSION)
#define ZTB_WEAK __attribute__((weak))
#elif defined(__CC_ARM)
#define ZTB_WEAK __weak
#else
#define ZTB_WEAK
#endif

/* ================= 分区布局常量（均可通过编译宏覆盖） ================= */
#ifndef ZTB_ID_AREA_SIZE
#define ZTB_ID_AREA_SIZE        (4U * 1024U)        /* 标识区物理大小 4KB（须为 erase_min 整数倍） */
#endif
#define ZTB_ID_AREA_USED        (512U)              /* 标识区有效长度 512B：前 508B 数据 + 末尾 4B id_crc32 */
#ifndef ZTB_FW_AREA_SIZE
#define ZTB_FW_AREA_SIZE        (64U * 1024U)       /* 固件区大小（默认 64KB，须为 erase_min 整数倍） */
#endif
/* 星型小补丁子槽模式（1 大黄金基线槽 Slot 0 + N-1 小补丁子槽，省 50%+ Flash）：
 *   =0（默认）等大槽位模式（子槽存完整固件，支持 RAM 与 Direct-XIP）
 *   =1 星型小补丁子槽模式（Slot 0 存完整黄金固件，Slot 1..N-1 仅存 .zdiff 补丁，启动期单遍拼装进 RAM） */
#ifndef ZTB_STAR_DELTA_MODE
#define ZTB_STAR_DELTA_MODE     (0U)
#endif
#ifndef ZTB_DELTA_SLOT_SIZE
#define ZTB_DELTA_SLOT_SIZE     (16U * 1024U)       /* 小补丁子槽大小（默认 16KB，须为 erase_min 整数倍） */
#endif
/* 是否启用擦除计数区（EC 区）磨损统计与废弃淘汰：
 *   =1（默认）启用 EC 区（利用 NOR 1->0 单向写记录擦除次数，超阈值判废弃）
 *   =0 关闭 EC 区（不占用/不校验 ec_base 扇区，省 Flash 空间，适配无寿命统计需求或带 ECC 片内 Flash） */
#ifndef ZTB_ENABLE_EC
#define ZTB_ENABLE_EC           (1U)
#endif

#ifndef ZTB_EC_AREA_SIZE
#define ZTB_EC_AREA_SIZE        (4U * 1024U)        /* 擦除计数区大小 4KB（可记录 32768 次擦除） */
#endif

/* 擦除计数废弃阈值：剩余可写 bit 数 <= 此值时判定为废弃槽（可加载，不可作为升级目标） */
#ifndef ZTB_EC_RESERVE_THRESHOLD
#define ZTB_EC_RESERVE_THRESHOLD (5U)
#endif

/* 缺陷槽无效化方式：
 *   =0（默认）写 magic=0 破坏 id_crc32 整体一致性（标准 NOR Flash 单向 1->0 写入，省擦除）
 *   =1 擦除整个标识区扇区（适用于禁止二次按 bit 覆写的带 ECC 片内 Flash） */
#ifndef ZTB_INVALIDATE_BY_ERASE
#define ZTB_INVALIDATE_BY_ERASE (0U)
#endif

/* ================= 槽位数量（N >= 2 时支持抗断电升级与回退） ================= */
#ifndef ZTB_SLOT_COUNT
#define ZTB_SLOT_COUNT          (3U)
#endif
#if (ZTB_SLOT_COUNT < 2U)
#error "ZeroTBoot requires ZTB_SLOT_COUNT >= 2"
#endif

/* 只读出厂黄金槽保护（适合航天/深海/无人值守设备）：
 *   =0（默认）所有槽位均参与反向滚动升级
 *   =1 锁定 Slot 0 为只读出厂救援槽，升级选槽永不覆盖、运行期永不无效化 Slot 0 */
#ifndef ZTB_GOLDEN_SLOT0
#define ZTB_GOLDEN_SLOT0        (0U)
#endif
#if ZTB_GOLDEN_SLOT0 && (ZTB_SLOT_COUNT < 3U)
#error "ZTB_GOLDEN_SLOT0=1 requires ZTB_SLOT_COUNT >= 3"
#endif

/* 特权全量更新黄金槽 Slot 0 开关（慎用！默认关闭）：
 *   =0（默认）禁止运行期改写已落盘的黄金槽 Slot 0
 *   =1 启用 ztb_golden_update_*() 特权接口，允许全量替换 Slot 0 基线固件；
 *      ⚠️ 警告：擦写 Slot 0 期间不具备抗断电保护，调用方必须确保供电绝对稳定（严禁断电），
 *      且成功后会自动使所有基于旧基线的星型补丁子槽失效！ */
#ifndef ZTB_ENABLE_GOLDEN_UPDATE
#define ZTB_ENABLE_GOLDEN_UPDATE (0U)
#endif
#define ZTB_GOLDEN_UPDATE_MAGIC  (0x52455052U) /* "REPR" 显式确认魔数，防止误调用 */

/* 启动执行模式：
 *   =0（默认）RAM 加载模式：边搬运至 RAM 边校验，适合外置 NOR 或大 RAM MCU
 *   =1 原地执行模式（Direct-XIP）：不搬移至 RAM，片内 Flash 原地流式校验后跳转 */
#ifndef ZTB_BOOT_MODE_XIP
#define ZTB_BOOT_MODE_XIP       (0U)
#endif
#if ZTB_STAR_DELTA_MODE
#if !ZTB_GOLDEN_SLOT0
#error "ZTB_STAR_DELTA_MODE=1 requires ZTB_GOLDEN_SLOT0=1"
#endif
#if ZTB_BOOT_MODE_XIP
#error "ZTB_STAR_DELTA_MODE=1 requires RAM execution mode (ZTB_BOOT_MODE_XIP=0)"
#endif
#if (ZTB_DELTA_SLOT_SIZE > ZTB_FW_AREA_SIZE)
#error "ZTB_DELTA_SLOT_SIZE must be <= ZTB_FW_AREA_SIZE"
#endif
#endif

/* 安全扩展开关（均默认关闭，保持核心极简与零额外开销）：
 *   ZTB_ENABLE_SIGN_VERIFY  =1：升级提交前调用 ztb_plat_verify_signature() 验签钩子
 *   ZTB_ENABLE_ANTI_ROLLBACK=1：启用安全版本号单调防降级校验（拒绝旧版固件覆盖） */
#ifndef ZTB_ENABLE_SIGN_VERIFY
#define ZTB_ENABLE_SIGN_VERIFY   (0U)
#endif
#ifndef ZTB_ENABLE_ANTI_ROLLBACK
#define ZTB_ENABLE_ANTI_ROLLBACK (0U)
#endif

/* 每槽三个区的基址均在平台文件中通过 ztb_slot_layouts[] 显式配置，三区物理位置
 * 可独立排布、无需连续，逻辑层一律通过 ztb_slot_layouts[i].xxx_base 访问。
 * 固件的 RAM 加载地址存于标识区（ZTB_ID_LOAD_OFFSET），由基座在升级 finish 时从
 * 镜像头解析写入；启动加载时基座校验后将 load_addr 交给 ztb_plat_jump_to()。 */
typedef struct {
    uint32_t id_base;   /* 标识区基址（magic/seq/fw_len/fw_crc/load_addr/id_crc32） */
    uint32_t fw_base;   /* 固件区基址 */
    uint32_t ec_base;   /* 擦除计数区基址（出厂擦除后全 0xFF = 未耗） */
} ztb_slot_layout_t;
extern const ztb_slot_layout_t ztb_slot_layouts[ZTB_SLOT_COUNT];

/* 标识区布局：总长 512B，前 508B(0..507) 为数据，508..511 为前 508B 的 CRC32（内嵌） */
#define ZTB_ID_MAGIC_OFFSET     (0x000U)
#define ZTB_ID_SEQ_OFFSET       (0x004U)
#define ZTB_ID_FWLEN_OFFSET     (0x008U)
#define ZTB_ID_FWCRC_OFFSET     (0x00CU)
#define ZTB_ID_LOAD_OFFSET      (0x010U)            /* 固件 RAM/XIP 加载地址（镜像头解析而来） */
#define ZTB_ID_SECVER_OFFSET    (0x014U)            /* 安全版本号（ZTB_ENABLE_ANTI_ROLLBACK=1 时校验，0xFFFFFFFF 视作 0） */
#define ZTB_ID_FWDIGEST_OFFSET  (0x018U)            /* 扩展固件摘要区（32B，0x018..0x037，SHA-256/SM3 时使用） */
#define ZTB_ID_FLAGS_OFFSET     (0x038U)            /* 槽位属性标志（bit0=1 表示小补丁子槽；0xFFFFFFFF 视作 0） */
#define ZTB_ID_PATCHLEN_OFFSET  (0x03CU)            /* 小补丁子槽内实际存储的 ZDIF 补丁字节数 */
#define ZTB_ID_RESERVED_OFFSET  (0x040U)            /* 0x040..0x1FB 保留，恒 0xFF（均在 CRC 范围内） */
#define ZTB_ID_FLAG_DELTA_PATCH (0x00000001U)       /* slot_flags bit0：该槽存储的是 ZDIF v1 补丁而非完整固件 */
#define ZTB_ID_CRC_OFFSET       (0x1FCU)            /* id_crc32 @508，提交点：512B 分两次 256B 写，CRC 在后半段末尾 */
#define ZTB_ID_CRC_SCOPE_LEN    (0x1FCU)            /* 校验范围 [0,0x1FC) 共 508B（不含 CRC 自身） */
#define ZTB_ID_TOTAL_LEN        (512U)              /* 标识区总长（含内嵌 CRC） */

/* magic 值 */
#define ZTB_ID_MAGIC_VALUE      (0x5A425400U)

/* ================= 固件镜像头（固件区开头 32B 版本化头，基座协议的组成部分） =================
 * 上位机/打包工具在固件 bin 前追加 32B 头，再整体下发升级：
 *   [0]  IMAGE_MAGIC (4B)   镜像魔数 0x5A494D47（"ZIMG"）
 *   [4]  version     (4B)   头格式版本 v1。结构演进靠 version+1，老 bootloader 明确拒绝
 *   [8]  hdr_len     (4B)   头总长 32。本体起点 = fw_base + hdr_len
 *   [12] load_addr   (4B)   固件本体加载目标地址（Cortex-M 向量表基址）
 *   [16] flags       (4B)   能力位域（预留签名/加密标记）
 *   [20] reserved   (12B)   保留，恒 0xFF
 * 固件区内容 = 镜像头 + 固件本体；fw_len = 头 + 本体总字节数；fw_crc 覆盖整段（含头）。 */
#define ZTB_IMAGE_MAGIC          (0x5A494D47U)   /* "ZIMG" */
#define ZTB_IMAGE_VERSION_VALUE  (1U)            /* 当前支持的头格式版本 */
#define ZTB_IMAGE_HEADER_SIZE    (32U)           /* v1 头固定 32B */
#define ZTB_IMAGE_MAGIC_OFFSET   (0x00U)
#define ZTB_IMAGE_VERSION_OFFSET (0x04U)
#define ZTB_IMAGE_HDRLEN_OFFSET  (0x08U)
#define ZTB_IMAGE_LOAD_OFFSET    (0x0CU)         /* 头内 load_addr 偏移 */
#define ZTB_IMAGE_FLAGS_OFFSET   (0x10U)
#define ZTB_IMAGE_SECVER_OFFSET  (0x14U)         /* 安全版本号（4B，老镜像 0xFFFFFFFF 视作 0） */
#define ZTB_IMAGE_FLAG_SIGNED    (0x00000001U)   /* 尾部存在签名 TLV（预留扩展） */

/* ================= 加载策略开关 ================= */
/* 拷贝到 RAM 后是否逐字节回读比对 Flash 源 vs RAM 目标（防搬运损坏）：
 *   =1（默认）加载后逐段 memcmp 回读比对，最可靠；
 *   =0 仅依赖边搬边算的 fw_crc，省一遍固件区读取、启动更快。 */
#ifndef ZTB_BOOT_VERIFY_RAM_COPY
#define ZTB_BOOT_VERIFY_RAM_COPY (1U)
#endif

/* ================= 启动信息共享区（RAM 保留，温复位保持、掉电丢失） ================= */
#define ZTB_BOOT_SHARED_MAGIC  (0x5A424F54U)  /* "ZBOT" */

/* 最大连续异常启动尝试次数（同一槽位），超过后判定动态缺陷并回退次优槽 */
#ifndef ZTB_BOOT_MAX_ATTEMPTS
#define ZTB_BOOT_MAX_ATTEMPTS (3U)
#endif

typedef struct {
    uint32_t magic;           /* ZTB_BOOT_SHARED_MAGIC，冷上电为 0/随机值 */
    uint32_t struct_ver;      /* 结构体版本号，当前 1 */
    uint8_t  boot_slot;       /* 最近一次尝试启动的槽位索引 */
    uint8_t  attempt_cnt;     /* 该槽位连续尝试次数（应用启动健康确认后立即清零） */
    uint8_t  boot_status;     /* 0=未知, 1=加载成功待确认, 2=应用确认成功 */
    uint8_t  reset_reason;    /* 平台填写：0=POR, 1=WDT, 2=NVIC, 3=其他 */
    uint32_t bl_version;      /* bootloader 版本号（供应用诊断/上报） */
    uint32_t reserved[1];     /* 未来扩展，对齐 24 字节 */
} ztb_boot_shared_t;

#define ZTB_BOOT_VERSION_MAJOR (1U)
#define ZTB_BOOT_VERSION_MINOR (4U)
#define ZTB_BOOT_VERSION       ((ZTB_BOOT_VERSION_MAJOR << 16) | ZTB_BOOT_VERSION_MINOR)

/* ================= 决策结果编码 =================
 *   0..N-1    = 选中槽索引（jump 通常不返回，此值仅兜底）
 *   0x80|slot = NEED_INVALIDATE：CRC 失败或启动尝试计数器超限，
 *               调用 ztb_slot_invalidate(slot) 持久化失效后重试决策
 *   0xFE      = NEED_UPGRADE：无有效固件，进入升级模式
 *   0xFF      = BOOT_ERROR：平台错误（Flash 读/写失败等） */
enum {
    ZTB_BOOT_NEED_INVALIDATE_BASE = 0x80,
    ZTB_BOOT_NEED_UPGRADE          = 0xFE,
    ZTB_BOOT_ERROR                 = 0xFF
};
typedef uint8_t ztb_boot_result_t;

#define ZTB_BOOT_MAKE_INVALIDATE(s)  ((ztb_boot_result_t)(ZTB_BOOT_NEED_INVALIDATE_BASE | ((s) & 0x0FU)))
#define ZTB_BOOT_IS_INVALIDATE(r)    ((((r) & 0x80U) != 0U) && ((r) < ZTB_BOOT_NEED_UPGRADE))
#define ZTB_BOOT_INVALIDATE_SLOT(r)  ((uint8_t)((r) & 0x0FU))

typedef enum {
    ZTB_OK = 0,
    ZTB_ERR_PARAM,
    ZTB_ERR_FLASH_ERASE,
    ZTB_ERR_FLASH_WRITE,
    ZTB_ERR_FLASH_READ,
    ZTB_ERR_CRC,
    ZTB_ERR_EC_EXHAUSTED,       /* 可用升级槽不足（全耗尽或仅剩 1 个可用槽） */
    ZTB_ERR_STATE,              /* 流式升级状态机非法调用 */
    ZTB_ERR_NO_CHANNEL,
    ZTB_ERR_VERIFY,             /* 非对称签名验证失败 */
    ZTB_ERR_ROLLBACK            /* 安全版本号低于当前版本（防降级拦截） */
} ztb_err_t;

/* 槽状态 */
typedef struct {
    bool     valid;
    uint32_t seq;
    uint32_t fw_len;      /* 固件区总字节数（含镜像头；补丁槽表示还原后的完整新固件总长） */
    uint32_t fw_crc;      /* 还原后完整固件的 IEEE CRC32（任何摘要模式下均保持为真实 CRC32，供上位机匹配基线） */
    uint32_t hdr_len;     /* 镜像头长度（本体起点 = fw_base + hdr_len） */
    uint32_t load_addr;   /* 固件本体加载目标 RAM/XIP 地址 */
    uint32_t security_ver;/* 安全版本号（防降级） */
    uint32_t slot_flags;  /* 槽位属性标志（ZTB_ID_FLAG_DELTA_PATCH 等） */
    uint32_t patch_len;   /* 补丁槽内实际存储的 ZDIF 补丁字节数（完整槽为 0） */
} ztb_slot_status_t;

/* ================= 平台接口（由端口文件实现） ================= */
typedef struct {
    uint32_t erase_min;       /* 最小擦除粒度（字节） */
    uint32_t erase_max;       /* 最大擦除粒度（字节，>= erase_min 且为整数倍） */
    uint32_t write_align;     /* 写对齐粒度（必须为 2 的幂，<= ZTB_MAX_ALIGN） */
    uint32_t write_limit;     /* 单次写入限制（字节，0 = 无限制，非 0 须为 write_align 整数倍） */
    uint32_t read_align;      /* 读对齐粒度（必须为 2 的幂，默认 1，<= ZTB_MAX_ALIGN） */
    uint32_t read_limit;      /* 单次读限制（字节，0 = 无限制，非 0 须为 read_align 整数倍） */
    uint32_t flash_base;      /* 片内偏移域起始地址（通常为 0） */
    uint32_t flash_size;      /* Flash 物理可访问区总大小 */
} ztb_flash_geometry_t;

ztb_err_t ztb_plat_flash_geometry(ztb_flash_geometry_t *geo);
ztb_err_t ztb_plat_flash_erase_block(uint32_t addr, uint32_t size);
ztb_err_t ztb_plat_flash_write(uint32_t addr, const uint8_t *data, uint32_t len);
ztb_err_t ztb_plat_flash_read(uint32_t addr, uint8_t *buf, uint32_t len);

/* RAM 布局与加载跳转 */
void      ztb_plat_ram_layout(uint32_t *base, uint32_t *size);
uint32_t  ztb_plat_xip_base(void);                                                /* 弱默认返回 0：Direct-XIP 片内映射基址 */
ztb_err_t ztb_plat_ram_write(uint32_t addr, const uint8_t *data, uint32_t len);   /* 弱默认 */
ztb_err_t ztb_plat_ram_read(uint32_t addr, uint8_t *buf, uint32_t len);           /* 弱默认 */
ztb_boot_shared_t *ztb_plat_boot_shared(void);                                    /* 弱默认返回 NULL */
void      ztb_plat_jump_to(uint32_t load_addr, const ztb_slot_status_t *info);

/* 可选平台辅助接口 */
uint32_t  ztb_plat_recv(uint8_t *buf, uint32_t len, uint32_t timeout_ms);
ztb_err_t ztb_plat_send(const uint8_t *buf, uint32_t len);
void      ztb_plat_wdt_start(void);                                               /* 弱默认空操作：跳转前开启看门狗 */
void      ztb_plat_wdt_kick(void);                                                /* 弱默认空操作 */
void      ztb_plat_hw_init(void);
void      ztb_plat_reset(void);
void      ztb_log(const char *fmt, ...);                                          /* 弱默认 printf */
/* 非对称签名验证钩子（ZTB_ENABLE_SIGN_VERIFY=1 时在提交 ID 区前调用，弱默认 fail-closed 返回 ZTB_ERR_VERIFY） */
ztb_err_t ztb_plat_verify_signature(const uint8_t *digest, uint32_t digest_len,
                                    uint32_t fw_base, uint32_t fw_len);

/* ================= 基座内部 Flash 对齐工具（基座实现） ================= */
#define ZTB_MAX_ALIGN (64U)
ztb_err_t ztb_flash_erase_range(uint32_t addr, uint32_t len);
ztb_err_t ztb_flash_write_aligned(uint32_t addr, const uint8_t *data, uint32_t len);
ztb_err_t ztb_flash_read_aligned(uint32_t addr, uint8_t *buf, uint32_t len);

/* ================= 基座逻辑层 API ================= */
/* 槽查询：ztb_slots_query 含固件区全量 CRC（升级侧）；ztb_boot_query 仅轻校验（启动侧） */
ztb_err_t ztb_slots_query(ztb_slot_status_t st[ZTB_SLOT_COUNT]);
ztb_err_t ztb_boot_query(ztb_slot_status_t st[ZTB_SLOT_COUNT]);
/* 出厂初始化：擦除所有槽位的 EC 区（置 0xFF），仅产线首次烧录时调用 */
ztb_err_t ztb_factory_ec_init(void);
/* 缺陷槽即时无效化：收到 ZTB_BOOT_NEED_INVALIDATE 时由外层调用，同步清理共享区计数 */
ztb_err_t ztb_slot_invalidate(uint32_t slot);
/* 校验固件区开头的 32B 版本化镜像头（load_addr/hdr_len/sec_ver 均可为 NULL） */
ztb_err_t ztb_image_header_check(uint32_t fw_base, uint32_t fw_len,
                                 uint32_t *load_addr, uint32_t *hdr_len);
ztb_err_t ztb_image_header_parse(uint32_t fw_base, uint32_t fw_len,
                                 uint32_t *load_addr, uint32_t *hdr_len,
                                 uint32_t *security_ver);
/* 启动决策：返回选中槽索引 / NEED_INVALIDATE / NEED_UPGRADE / BOOT_ERROR（纯只读） */
ztb_boot_result_t ztb_boot_decision(void);
/* 便捷启动入口：自动循环执行决策 + 缺陷槽无效化回退；仅在 NEED_UPGRADE / BOOT_ERROR 时返回 */
ztb_boot_result_t ztb_boot_run(void);

/* 流式升级存储 API：begin -> write x N -> finish / abort */
typedef struct {
    uint32_t       slot;     /* 目标槽索引 */
    uint32_t       fw_len;   /* 固件总长度 */
    uint32_t       fw_off;   /* 已写入固件偏移 */
    uint32_t       new_seq;  /* 本次升级 seq */
    uint32_t       max_sec_ver; /* 当前有效槽中的最高安全版本号（防降级基线） */
    uint32_t       fw_crc32; /* 始终维护的固件 IEEE CRC32（供标识区 0x00C 统一保存） */
    ztb_hash_ctx_t hash;     /* 固件增量摘要上下文（CRC32 / SHA-256 / Custom） */
    uint8_t        state;    /* 0=空闲 1=写固件中 2=完成 */
} ztb_upgrade_ctx_t;

ztb_err_t ztb_upgrade_begin(ztb_upgrade_ctx_t *ctx, uint32_t fw_len);
ztb_err_t ztb_upgrade_write(ztb_upgrade_ctx_t *ctx, const uint8_t *chunk, uint32_t len);
ztb_err_t ztb_upgrade_finish(ztb_upgrade_ctx_t *ctx);
ztb_err_t ztb_upgrade_abort(ztb_upgrade_ctx_t *ctx);
/* 便捷封装：固件已完整在内存时的整体升级 */
ztb_err_t ztb_upgrade_run(const uint8_t *img, uint32_t len);

#if ZTB_GOLDEN_SLOT0 && ZTB_ENABLE_GOLDEN_UPDATE
/* ⚠️ 特权接口（慎用！严禁断电！）：全量更新黄金基线槽 Slot 0。
 * 必须传入 confirm_magic == ZTB_GOLDEN_UPDATE_MAGIC 才允许执行；
 * 擦写 Slot 0 期间无抗断电保护，且提交成功后将自动无效化所有依赖旧基线的星型补丁子槽。 */
ztb_err_t ztb_golden_update_begin(ztb_upgrade_ctx_t *ctx, uint32_t fw_len, uint32_t confirm_magic);
ztb_err_t ztb_golden_update_finish(ztb_upgrade_ctx_t *ctx);
ztb_err_t ztb_golden_update_run(const uint8_t *img, uint32_t len, uint32_t confirm_magic);
#endif

/* 内部辅助：小补丁子槽准备与标识区提交（供 ztb_diff.c 在 ZTB_STAR_DELTA_MODE=1 时复用） */
uint32_t  ztb_slot_area_size(uint32_t slot);
ztb_err_t ztb_patch_slot_begin(uint32_t *out_slot, uint32_t *out_new_seq, uint32_t *out_max_sec_ver);
ztb_err_t ztb_patch_slot_commit(uint32_t slot, uint32_t new_fw_len, uint32_t new_fw_crc32,
                                const uint8_t digest[ZTB_DIGEST_LEN], uint32_t new_seq,
                                uint32_t load_addr, uint32_t security_ver, uint32_t patch_len);

/* CRC32（IEEE 802.3，多项式 0xEDB88320） */
uint32_t ztb_crc32_init(void);
uint32_t ztb_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len);
uint32_t ztb_crc32_final(uint32_t crc);
uint32_t ztb_crc32(const uint8_t *buf, uint32_t len);

#endif /* ZTB_CONFIG_H */
