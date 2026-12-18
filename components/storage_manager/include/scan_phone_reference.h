#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* GXRREF01 is a reference to a cloud retained in browser storage. Its
 * identity is supplied by the producer, not a device hash of cloud bytes. */
#define SCAN_PHONE_REF_SIZE 52U

static inline uint32_t scan_ref_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline bool scan_ref_magic(const unsigned char *p, size_t size)
{
    return size >= 8U && memcmp(p, "GXRREF01", 8U) == 0;
}

static inline bool scan_ref_valid(const unsigned char *p, size_t size)
{
    if (size != SCAN_PHONE_REF_SIZE || !scan_ref_magic(p, size)) return false;
    const uint32_t bytes = scan_ref_u32(p + 8);
    if (bytes < 20U || bytes > 8388608U) return false;
    uint32_t crc = UINT32_MAX;
    for (size_t i = 0; i < 48U; ++i) {
        crc ^= p[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1U) ? UINT32_C(0xedb88320) : 0U);
    }
    return ~crc == scan_ref_u32(p + 48);
}
