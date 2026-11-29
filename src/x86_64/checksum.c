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

uint32_t CalcCRC32(void *_start, void *_end)
{
    intptr_t s = (intptr_t)_start;
    intptr_t e = (intptr_t)_end;

    uint32_t crc = 0xffffffff;

    while((e - s) >= 16) {
        uint64_t val1; uint64_t val2;
        if (s > 0x01000000)
        {
            val1 = BE64(*(uint64_t *)s);
            val2 = BE64(*(uint64_t *)(s + 8));
        }
        else
        {
            val1 = cache_read_64(ICACHE, s);
            val2 = cache_read_64(ICACHE, s + 8);
        }
        // ARM CRC32X consumes the least significant byte first. The x86 host
        // stores these numeric values in that order. Keep the raw CRC state.
        uint64_t values[] = { val1, val2 };
        crc = ~libdeflate_crc32(~crc, values, sizeof(values));
        s += 16;
    }
    if ((e - s) >= 8) {
        uint64_t val;
        if (s > 0x01000000)
            val = BE64(*(uint64_t *)s);
        else
            val = cache_read_64(ICACHE, s);
        crc = ~libdeflate_crc32(~crc, &val, sizeof(val));
        s += 8;
    }
    if ((e - s) >= 4) {
        uint32_t val;
        if (s > 0x01000000)
            val = BE32(*(uint32_t *)s);
        else
            val = cache_read_32(ICACHE, s);
        crc = ~libdeflate_crc32(~crc, &val, sizeof(val));
        s += 4;
    }
    if ((e - s) >= 2) {
        uint16_t val;
        if (s > 0x01000000)
            val = BE16(*(uint16_t *)s);
        else
            val = cache_read_16(ICACHE, s);
        crc = ~libdeflate_crc32(~crc, &val, sizeof(val));
        s += 2;
    }
    if (e != s) {
        uint16_t val;
        if (s > 0x01000000)
            val = *(uint8_t *)s;
        else
            val = cache_read_8(ICACHE, s);
        crc = ~libdeflate_crc32(~crc, &val, 1);
    }

    return crc;
}
