/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.

    Unmapped Z3 read pattern from src/aarch64/vectors.c.
*/
#include "emu68/pc/amiga.h"
#include "emu68/pc/io_ports.h"
#include "mmu.h"

static int active;
void pcInitAmigaAbsent(void)
{
    active = 1;
}

int pcIsAmigaAbsentAccess(uint64_t address, unsigned size)
{
    if (!active || (size != 1 && size != 2 && size != 4 && size != 8 && size != 16)) { return 0; }
    if (address >= 0x1000000 && address <= UINT32_MAX && size - 1 <= UINT32_MAX - address) {
        // Preserve the original PiStorm unmapped-Z3 behavior in this explicit
        // Amiga layout. Existing translations (including inaccessible/RO
        // leaves) and the PC peripheral/diagnostic windows are not empty slots.
        if (pcIsIoPortAccess(address, size) ||
            (address < 0xdeadc000 && address + size > 0xdeadb000)) { return 0; }
        return mmu_virt2phys(address) == UINTPTR_MAX &&
            mmu_virt2phys(address + size - 1) == UINTPTR_MAX;
    }
    // Empty expansion memory, PCMCIA and motherboard apertures in the explicit
    // Amiga layout are neither PC physical memory nor guest allocatable RAM.
    // Keep low RAM and every loader ROM bank outside these intervals. Original
    // memory/card probes must see an absent device, not a native page fault.
    // Never accept an operand crossing into a mapped RAM or ROM bank.
    return (address >= 0x200000 && address < 0xa80000 && size <= 0xa80000 - address) ||
        (address >= 0xb80000 && address < 0xe00000 && size <= 0xe00000 - address) ||
        (address >= 0xe80000 && address < 0xf00000 && size <= 0xf00000 - address);
}

int pcReadAmigaAbsent(uint64_t* value, uint64_t* second, uint64_t address, unsigned size)
{
    if (!value || (size == 16 && !second) || !pcIsAmigaAbsentAccess(address, size)) { return 0; }
    if (address < 0x1000000) {
        *value = size >= 8 ? UINT64_MAX : UINT64_MAX >> (64 - 8 * size);
        if (size == 16) { *second = UINT64_MAX; }
    } else {
        // Identical byte stream and address phase to the original handler.
        // Return native memory bytes; the JIT performs guest endian conversion.
        static const uint64_t pattern[5] = {
            UINT64_C(0xBAD00BAD00BAD00B), UINT64_C(0xAD00BAD00BAD00BA),
            UINT64_C(0x00BAD00BAD00BAD0), UINT64_C(0x0BAD00BAD00BAD00)
        };
        const uint8_t* bytes = (const uint8_t*)&pattern[2] - (15 - (address & 15));
        *value = 0;
        for (unsigned i = 0; i < size && i < 8; ++i) { *value |= (uint64_t)bytes[i] << (8 * i); }
        if (size == 16) {
            *second = 0;
            for (unsigned i = 0; i < 8; ++i) { *second |= (uint64_t)bytes[i + 8] << (8 * i); }
        }
    }
    return 1;
}
