/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum CpuMemoryVendor { CPU_MEMORY_INTEL = 1, CPU_MEMORY_AMD = 2 };
enum CpuMemoryType {
    CPU_MEMORY_UC = 0,
    CPU_MEMORY_WC = 1,
    CPU_MEMORY_WT = 4,
    CPU_MEMORY_WP = 5,
    CPU_MEMORY_WB = 6
};

struct CpuMemoryTypes {
    enum CpuMemoryVendor vendor;
    unsigned physical_bits;
    uint64_t cr0;
    uint64_t pat;
    uint64_t capability;
    uint64_t default_type;
    uint64_t fixed[11];
    struct { uint64_t base, mask; } variable[255];
    uint64_t amd_syscfg;
    uint64_t amd_top_mem2;
};

struct CpuMemoryRange {
    enum CpuMemoryType type;
    uint64_t size;
};

// Capture this CPU's firmware cache settings without modifying them. Requires
// CPL0 and stable settings on an Intel/AMD host with PAT, MTRRs and enumerated
// physical address width. Returns zero for unsupported hosts or a null output.
// On failure the output is unchanged. The snapshot is local to this CPU.
int cpuReadMemoryTypes(struct CpuMemoryTypes* result);

// Decode a physical address and PAT selector from a stable snapshot. The size
// stops at the next applicable MTRR boundary, not necessarily a type change.
// Requires normal caching (CR0.CD/NW clear). Rejects reserved encodings, malformed
// active ranges and undefined overlaps without modifying the result. This does
// not establish alias safety or validate a large page spanning multiple types.
int cpuResolveMemoryType(const struct CpuMemoryTypes* state, uint64_t address,
    unsigned pat_index, struct CpuMemoryRange* result);

#ifdef __cplusplus
}
#endif
