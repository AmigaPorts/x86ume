/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef EMU68_X86_64_SUPPORT_H
#define EMU68_X86_64_SUPPORT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void dsb(void)
{
    __asm__ volatile ("mfence" ::: "memory");
}

static inline void dmb(void)
{
    __asm__ volatile ("mfence" ::: "memory");
}

static inline void cpu_wait(void)
{
    __asm__ volatile ("hlt");
}

void arm_flush_cache(uintptr_t addr, uint32_t length);
void arm_icache_invalidate(uintptr_t addr, uint32_t length);
void arm_dcache_invalidate(uintptr_t addr, uint32_t length);
void arm_flush_dcache_for_jit(uintptr_t addr, uint32_t length);
void arm_flush_icache_for_jit(uintptr_t addr, uint32_t length);
void clear_entire_dcache();

#ifdef __cplusplus
}
#endif

#endif /* EMU68_X86_64_SUPPORT_H */
