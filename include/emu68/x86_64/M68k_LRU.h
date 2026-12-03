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
    uint32_t *arm;
};

extern struct Entry LRU_cache[EMU68_LRU_WAY_COUNT * EMU68_LRU_SET_COUNT];
extern uint32_t LRU_alloc[EMU68_LRU_SET_COUNT];

#define ADDR_2_SET(addr) (((addr) >> 2) % EMU68_LRU_SET_COUNT)
#define LRU_WAY_MASK (UINT32_MAX << (32 - EMU68_LRU_WAY_COUNT))

static inline void touchWay(uint32_t set, uint32_t mask)
{
    // Only the high way bits are stored, so zero means every way was used.
    uint32_t available = LRU_alloc[set] & ~mask;
    LRU_alloc[set] = available ? available : (LRU_WAY_MASK & ~mask);
}

static inline uint32_t *findCachedBlock(uint32_t address)
{
    const uint32_t set = ADDR_2_SET(address);
    struct Entry *e = &LRU_cache[set * EMU68_LRU_WAY_COUNT];
    uint32_t mask = 0x80000000;

    for (int i = 0; i < EMU68_LRU_WAY_COUNT; i++, mask >>= 1)
    {
        if (likely(e[i].m68k == address))
        {
            __builtin_prefetch(e[i].arm, 0, 3);

            touchWay(set, mask);

            return e[i].arm;
        }
    }

    return NULL;
}
