/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Standard XSAVE layout for x87, SSE and AVX. No other XCR0 components are
// enabled by this host; all native code must use the same instruction target.
struct CpuFpState {
    uint8_t data[832];
} __attribute__((aligned(64)));

// Called on each CPU in long mode with IRQs masked, before registering the CPU
// or using floating point. Returns NULL on success, otherwise a diagnostic.
// This supplies the host control-register setup, not the startup lifecycle.
const char* cpuInit(void);

// Data-cache maintenance block reported by this CPU's CLFLUSH enumeration.
// Returns zero for unavailable/invalid enumeration; no assumed line size.
uint32_t cpuCacheBlockSize(void);

// Set after all CPUs have reported their CLFLUSH size. Zero selects per-CPU CPUID.
void cpuSetCommonCacheBlockSize(uint32_t size);

// Serialize instruction fetch on the calling CPU.
static inline void cpuSynchronizeInstructions(void)
{
    uint32_t eax = 0;
    uint32_t ebx, ecx, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : : "memory");
}

// The caller supplies resident, writable, 64-byte-aligned kernel storage.
// Restore changes architectural x87/SSE/AVX state, including rounding/status.
void cpuSaveFpState(struct CpuFpState* state);
void cpuRestoreFpState(const struct CpuFpState* state);

#ifdef __cplusplus
}
#endif
