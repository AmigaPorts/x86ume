/*
    Copyright © 2021 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _BOARDS_H
#define _BOARDS_H

#include <stdint.h>

#if defined(__x86_64__) && (defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT))
int emu68IsRomAddress(uint64_t address, unsigned size);
#else
static inline int emu68IsRomAddress(uint64_t address, unsigned size)
{ (void)address; (void)size; return 0; }
#endif

struct ExpansionBoard {
    const void *    rom_file;
    uint32_t        rom_size;
    uint32_t        map_base;
    uint32_t        is_z3;
    uint32_t        enabled;
    void            (*map)(struct ExpansionBoard *);
};

#ifdef __x86_64__
#ifdef AMIGA_MEMORY_LAYOUT
// Native bootstrap snapshot of the same tree exported in the extension ROM.
// On success the caller owns a TLSF allocation; this is not a guest service.
const char* emu68BuildRomTree(void** result);
#endif
#endif

#endif /* _BOARDS_H */
