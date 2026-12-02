/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "support.h"
#include "emu68/x86_64/cpu.h"

static uint32_t common_cache_block_size;

void cpuSetCommonCacheBlockSize(uint32_t size)
{
    __atomic_store_n(&common_cache_block_size, size, __ATOMIC_RELAXED);
}

static uintptr_t cacheLineSize(void)
{
    uint32_t common = __atomic_load_n(&common_cache_block_size, __ATOMIC_RELAXED);
    if (common) {
        return common;
    }

    uint32_t eax = 1;
    uint32_t ebx, ecx, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : : "memory");

    uintptr_t line_size = ((ebx >> 8) & 0xff) * 8;
    if (!(edx & (1u << 19)) || !line_size) {
        kprintf("CPU does not support CLFLUSH\n");
        for (;;) {
            cpu_wait();
        }
    }
    return line_size;
}

static void flushCacheRange(uintptr_t addr, uint32_t length)
{
    uintptr_t line_size = cacheLineSize();
    uintptr_t top_addr = addr + length;

    __asm__ volatile("mfence" : : : "memory");
    addr &= ~(line_size - 1);
    while (addr < top_addr) {
        __asm__ volatile("clflush (%0)" : : "r"(addr) : "memory");
        addr += line_size;
    }
    __asm__ volatile("mfence" : : : "memory");
}

static void synchronizeInstructions(void)
{
    uint32_t eax = 0;
    uint32_t ebx, ecx, edx;
    // Serialize instruction fetch after publishing or modifying native code.
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : : "memory");
}

void arm_flush_cache(uintptr_t addr, uint32_t length)
{
    flushCacheRange(addr, length);
}

void arm_flush_dcache_for_jit(uintptr_t addr, uint32_t length)
{
    flushCacheRange(addr, length);
}

void arm_flush_icache_for_jit(uintptr_t addr, uint32_t length)
{
    flushCacheRange(addr, length);
    synchronizeInstructions();
}

void arm_icache_invalidate(uintptr_t addr, uint32_t length)
{
    flushCacheRange(addr, length);
    synchronizeInstructions();
}

void clear_entire_dcache(void)
{
    // The original entry is privileged and preserves the guest register state.
    __asm__ volatile("wbinvd" : : : "memory");
}
