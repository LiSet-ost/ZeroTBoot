/* ztb_plat_defaults.c —— 平台接口弱默认实现
 *
 * 所有函数均以 ZTB_WEAK 标记，平台若有特殊需求用强符号覆盖即可；
 * 无特殊需求的平台可直接跳过不写，享受带边界检查的默认实现。 */

#include "ztb_config.h"
#include <string.h>
#include <stdarg.h>
#include <stdio.h>

ZTB_WEAK ztb_err_t ztb_plat_ram_write(uint32_t addr, const uint8_t *data, uint32_t len)
{
    uint32_t base, size;
    ztb_plat_ram_layout(&base, &size);
    if (addr < base || (addr - base) > size || len > (size - (addr - base)))
        return ZTB_ERR_PARAM;
    memcpy((void *)(uintptr_t)addr, data, len);
    return ZTB_OK;
}

ZTB_WEAK ztb_err_t ztb_plat_ram_read(uint32_t addr, uint8_t *buf, uint32_t len)
{
    uint32_t base, size;
    ztb_plat_ram_layout(&base, &size);
    if (addr < base || (addr - base) > size || len > (size - (addr - base)))
        return ZTB_ERR_PARAM;
    memcpy(buf, (const void *)(uintptr_t)addr, len);
    return ZTB_OK;
}

ZTB_WEAK void ztb_plat_wdt_start(void)
{
    /* no-op: platform with WDT should enable watchdog before jumping to app */
}

ZTB_WEAK void ztb_plat_wdt_kick(void)
{
    /* no-op: platform without WDT need not implement */
}

ZTB_WEAK void ztb_log(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    vprintf(fmt, args);
    va_end(args);
}

ZTB_WEAK uint32_t ztb_plat_xip_base(void)
{
    return 0U;
}

ZTB_WEAK ztb_boot_shared_t *ztb_plat_boot_shared(void)
{
    return NULL;
}

ZTB_WEAK ztb_err_t ztb_plat_verify_signature(const uint8_t *digest, uint32_t digest_len,
                                             uint32_t fw_base, uint32_t fw_len)
{
    (void)digest;
    (void)digest_len;
    (void)fw_base;
    (void)fw_len;
    /* Fail-closed: 开启 ZTB_ENABLE_SIGN_VERIFY=1 时，平台必须覆盖实现真实非对称验签 */
    return ZTB_ERR_VERIFY;
}
