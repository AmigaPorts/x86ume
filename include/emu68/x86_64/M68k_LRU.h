/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include "config.h"
#include "support.h"

// Every translated unit entry is aligned to 64 bytes.
#define LRU_VERIFY_TAG ((uintptr_t)1)

struct Entry {
    uint32_t m68k;
    uint32_t available; // Replacement mask in the first way of each set.
    uint32_t *arm;
};

extern struct Entry LRU_cache[EMU68_LRU_WAY_COUNT * EMU68_LRU_SET_COUNT];

#define ADDR_2_SET(addr) (((addr) >> 2) % EMU68_LRU_SET_COUNT)
#define LRU_WAY_MASK (UINT32_MAX << (32 - EMU68_LRU_WAY_COUNT))

static inline void touchWay(struct Entry* set, uint32_t mask)
{
    // Only the high way bits are stored, so zero means every way was used.
    uint32_t available = set->available & ~mask;
    set->available = available ? available : (LRU_WAY_MASK & ~mask);
}

static inline uint32_t *findCachedBlock(uint32_t address)
{
    // Select the set in cache bytes so its lookup and mask update share an address.
    const size_t set_bytes = sizeof(LRU_cache[0]) * EMU68_LRU_WAY_COUNT;
    const size_t cache_byte = (address * (set_bytes / 4)) % sizeof(LRU_cache);
    const size_t set_byte = cache_byte - cache_byte % set_bytes;
    struct Entry *e = (void *)((uint8_t *)LRU_cache + set_byte);
    uint32_t mask = 0x80000000;

    for (int i = 0; i < EMU68_LRU_WAY_COUNT; i++, mask >>= 1)
    {
        if (likely(e[i].m68k == address))
        {
            touchWay(e, mask);

            return e[i].arm;
        }
    }

    return NULL;
}
