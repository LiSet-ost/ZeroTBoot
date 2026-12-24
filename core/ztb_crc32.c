/** CRC32 实现：IEEE 802.3，多项式 0xEDB88320（反射式），初值 0xFFFFFFFF，异或输出 0xFFFFFFFF */
#include "ztb_config.h"

static uint32_t g_crc_table[256];
static uint8_t  g_table_init = 0;

static void crc_table_init(void)
{
    if (g_table_init) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) {
            c = (c & 1U) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        }
        g_crc_table[i] = c;
    }
    g_table_init = 1;
}

uint32_t ztb_crc32(const uint8_t *buf, uint32_t len)
{
    uint32_t crc = ztb_crc32_init();
    crc = ztb_crc32_update(crc, buf, len);
    return ztb_crc32_final(crc);
}

uint32_t ztb_crc32_init(void)
{
    crc_table_init();
    return 0xFFFFFFFFU;
}

uint32_t ztb_crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len)
{
    for (uint32_t i = 0; i < len; i++) {
        crc = (crc >> 8) ^ g_crc_table[(crc ^ buf[i]) & 0xFFU];
    }
    return crc;
}

uint32_t ztb_crc32_final(uint32_t crc)
{
    return crc ^ 0xFFFFFFFFU;
}
