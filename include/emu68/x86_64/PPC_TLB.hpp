/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

namespace Emu68::PPC {

// 750 instruction and data TLBs have separate replacement state. Both use
// EA[14:19] as the set index and compare the remaining virtual page bits.
struct TranslationLookasideBuffer {
    static constexpr unsigned PAGE_SHIFT = 12;
    static constexpr unsigned PAGE_BYTES = 1u << PAGE_SHIFT;
    static constexpr unsigned SETS = 64;

    static unsigned bytesRemaining(uintptr_t address)
    {
        return PAGE_BYTES - (address & (PAGE_BYTES - 1));
    }

    struct Entry {
        uint32_t vsid;
        uint32_t page;
        uint32_t pte;
    };

    struct Set {
        Entry ways[2];
        uint8_t victim;
    };

    // One byte per set lets tlbie invalidate all four ways in one store.
    // Bits 0-1 belong to the DTLB and bits 2-3 to the ITLB.
    uint8_t valid[SETS];
    Set data[SETS];
    Set instruction[SETS];

    static unsigned index(uint32_t address)
    {
        return (address >> PAGE_SHIFT) & (SETS - 1);
    }

    const Entry* lookup(bool fetch, uint32_t vsid, uint32_t address)
    {
        unsigned slot = index(address);
        Set& set = fetch ? instruction[slot] : data[slot];
        unsigned mask = valid[slot] >> (fetch ? 2 : 0);
        uint32_t page = (address >> PAGE_SHIFT) & 0xffff;

        for (unsigned way = 0; way < 2; ++way) {
            const Entry& entry = set.ways[way];
            if ((mask & (1u << way)) && entry.vsid == vsid && entry.page == page) {
                set.victim = way ^ 1;
                return &entry;
            }
        }
        return nullptr;
    }

    void insert(bool fetch, uint32_t vsid, uint32_t address, uint32_t pte)
    {
        unsigned slot = index(address);
        Set& set = fetch ? instruction[slot] : data[slot];
        unsigned shift = fetch ? 2 : 0;
        unsigned way = set.victim;
        uint32_t page = (address >> PAGE_SHIFT) & 0xffff;

        for (unsigned i = 0; i < 2; ++i) {
            const Entry& entry = set.ways[i];
            if (!(valid[slot] & (1u << (shift + i))) || (entry.vsid == vsid && entry.page == page)) {
                way = i;
                break;
            }
        }
        set.ways[way] = {vsid, page, pte};
        set.victim = way ^ 1;
        valid[slot] |= 1u << (shift + way);
    }
};

} // namespace Emu68::PPC
