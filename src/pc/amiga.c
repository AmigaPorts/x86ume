/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.

    PiStorm interrupt handshake and unmapped Z3 read pattern from src/aarch64/vectors.c.
*/
#include "emu68/pc/amiga.h"
#include "emu68/jit_control.h"
#include "support.h"
#include "emu68/pc/io_ports.h"
#include "mmu.h"
#include "M68k.h"

static int active;
static uint16_t interrupt_enable, interrupt_request;
static int native_pending;

extern struct M68KState* __m68k_state;

enum {
    INTENAR = 0xdff01c,
    INTREQR = 0xdff01e,
    INTENA = 0xdff09a,
    INTREQ = 0xdff09c,
    INTERRUPT_MASTER = 0x4000,
    INTERRUPT_EXTER = 0x2000,
    INTERRUPT_PORTS = 0x0008
};

static void publishIPL(struct M68KState* context)
{
    if (!context) {
        return;
    }

    uint16_t pending = interrupt_enable & INTERRUPT_MASTER ? interrupt_enable & interrupt_request : 0;
    unsigned level = 0;

    if (pending & 0x2000) {
        level = 6;
    } else if (pending & 0x1800) {
        level = 5;
    } else if (pending & 0x0780) {
        level = 4;
    } else if (pending & 0x0070) {
        level = 3;
    } else if (pending & INTERRUPT_PORTS) {
        level = 2;
    } else if (pending & 0x0007) {
        level = 1;
    }

    volatile uint8_t* ppc = context->PPC_IPL_FLAG;
    int redirect = ppc && (BE32(context->JIT_CONTROL2) & JC2F_DISOWN_IPL);

    context->INTF.IPL = redirect ? 0 : level;
    if (ppc) {
        *ppc = redirect ? level : 0;
    }
}

void pcRefreshIPL(void)
{
    if (active) {
        publishIPL(__m68k_state);
    }
}

static void updateInterrupts(struct M68KState* context)
{
    if (!context) {
        return;
    }

    // Only the Amiga level changes owner. Native notification stays on 68k.
    publishIPL(context);
    context->INTF.ARM = native_pending &&
        (interrupt_enable & (INTERRUPT_MASTER | INTERRUPT_EXTER)) == (INTERRUPT_MASTER | INTERRUPT_EXTER);
}

int pcAmigaPortsEnabled(void)
{
    const uint16_t mask = INTERRUPT_MASTER | INTERRUPT_PORTS;

    return !active || (interrupt_enable & mask) == mask;
}

int pcReportAmigaInterrupt(struct M68KState* context)
{
    if (!active) {
        return 0;
    }

    native_pending = 1;
    updateInterrupts(context);
    return 1;
}

void pcInitAmigaAbsent(void)
{
    // Like the standalone ARM target, allow native level 6 until the
    // guest explicitly changes the interrupt mask.
    interrupt_enable = INTERRUPT_MASTER | INTERRUPT_EXTER;
    interrupt_request = 0;
    native_pending = 0;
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

        // Preserve the native byte stream expected by the fault decoder,
        // including byte reads and operands spanning both status words.
        for (unsigned i = 0; i < size; ++i) {
            uint64_t byte_address = address + i;
            uint16_t status;

            if ((byte_address & ~UINT64_C(1)) == INTENAR) {
                status = interrupt_enable;
            } else if ((byte_address & ~UINT64_C(1)) == INTREQR) {
                status = interrupt_request | (native_pending ? INTERRUPT_EXTER : 0);
                // Exec checks PORTS before dispatching the level 2 server.
                // Only the PPC server's MOVEC acknowledgement clears this source.
                if (__m68k_state && __m68k_state->INTF.PPC) {
                    status |= INTERRUPT_PORTS;
                }
            } else {
                continue;
            }

            unsigned shift = 8 * (i & 7);
            uint64_t byte = byte_address & 1 ? status & 255 : status >> 8;
            uint64_t* word = i < 8 ? value : second;
            *word = (*word & ~(UINT64_C(255) << shift)) | (byte << shift);
        }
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

int pcWriteAmigaAbsent(uint64_t value, uint64_t second, uint64_t address, unsigned size)
{
    if (!pcIsAmigaAbsentAccess(address, size)) {
        return 0;
    }

    // These are word registers. Split wider transfers into their ordered bus
    // words; other writes retain the absent-device policy. No chip generates
    // requests here: only guest INTREQ writes and native IRQ arrival do so.
    if (size >= 2 && address < INTREQ + 2 && address + size >= INTENA + 2) {
        // The fault decoder supplies the bytes in native order. A word can
        // straddle the two halves of an unaligned 16-byte transfer.
        __uint128_t bytes = ((__uint128_t)second << 64) | value;

        for (uint64_t word_address = INTENA; word_address <= INTREQ; word_address += 2) {
            if (address > word_address || address + size < word_address + 2) {
                continue;
            }

            uint16_t bits = __builtin_bswap16(bytes >> (8 * (word_address - address)));
            if (word_address == INTENA) {
                if (bits & 0x8000) {
                    interrupt_enable |= bits & 0x7fff;
                } else {
                    interrupt_enable &= ~(bits & 0x7fff);
                }
            } else {
                if (bits & 0x8000) {
                    interrupt_request |= bits & 0x3fff;
                } else {
                    interrupt_request &= ~(bits & 0x3fff);

                    if (bits & INTERRUPT_EXTER) {
                        native_pending = 0;
                    }
                }
            }

            updateInterrupts(__m68k_state);
        }
    }

    return 1;
}
