/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "md5.h"
#include "support.h"
#include "cache.h"
#include "libdeflate.h"

#define CRC_DIRECT_BASE 0x01000000UL

static __attribute__((noinline)) uint32_t calcCRC32Cached(uintptr_t s, uintptr_t e)
{
    uint32_t crc = 0;

    /* Hash the instruction-cache snapshot below 16 MiB in guest byte order. */
    do {
        size_t offset = s & (sizeof(uint128_t) - 1);
        uint128_t line = BE128(cache_read_128(ICACHE, s - offset));
        size_t count = sizeof(line) - offset;
        if (count > e - s) {
            count = e - s;
        }

        crc = libdeflate_crc32(crc, (const uint8_t *)&line + offset, count);
        s += count;
    } while (s < e && s < CRC_DIRECT_BASE);

    if (s < e) {
        crc = libdeflate_crc32(crc, (const void *)s, e - s);
    }

    return ~crc;
}

uint32_t CalcCRC32(void *start, void *end)
{
    uintptr_t s = (uintptr_t)start;
    uintptr_t e = (uintptr_t)end;

    if (e <= s) {
        return UINT32_MAX;
    }
    if (s < CRC_DIRECT_BASE) {
        return calcCRC32Cached(s, e);
    }

    /* Emu68 stores the raw CRC state, before the final complement. */
    return ~libdeflate_crc32(0, start, e - s);
}
