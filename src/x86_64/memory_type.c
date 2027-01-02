/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/x86_64/memory_type.h"
#pragma GCC target("general-regs-only")

// Independently implemented from Intel SDM vol. 3A, 12.5/12.11/12.12 and
// AMD APM vol. 2, 3.2.1/7.7/7.8. See documentation/devicetree-pc.md.
static int validType(uint64_t capability, unsigned type)
{
    return type == CPU_MEMORY_UC || type == CPU_MEMORY_WT || type == CPU_MEMORY_WP ||
        type == CPU_MEMORY_WB || (type == CPU_MEMORY_WC && (capability & (1u << 10)));
}

static unsigned combineTypes(enum CpuMemoryVendor vendor, unsigned mtrr, unsigned pat)
{
    if (pat == CPU_MEMORY_WB) { return mtrr; }
    if (pat == CPU_MEMORY_WC) { return CPU_MEMORY_WC; }
    if (pat == CPU_MEMORY_UC || mtrr == CPU_MEMORY_UC) { return CPU_MEMORY_UC; }
    if (pat == 7) {
        return (mtrr == CPU_MEMORY_WC || (vendor == CPU_MEMORY_INTEL && mtrr == CPU_MEMORY_WP)) ?
            CPU_MEMORY_WC : CPU_MEMORY_UC;
    }
    if (mtrr == CPU_MEMORY_WC) { return CPU_MEMORY_UC; }
    if (vendor == CPU_MEMORY_AMD && mtrr != CPU_MEMORY_WB && mtrr != pat) { return CPU_MEMORY_UC; }
    return pat;
}

int cpuResolveMemoryType(const struct CpuMemoryTypes* state, uint64_t address,
    unsigned pat_index, struct CpuMemoryRange* result)
{
    if (!state || !result || pat_index > 7 || state->physical_bits < 32 || state->physical_bits > 52 ||
        (state->vendor != CPU_MEMORY_INTEL && state->vendor != CPU_MEMORY_AMD) ||
        (state->cr0 & (UINT64_C(3) << 29))) { return 0; }
    uint64_t limit = UINT64_C(1) << state->physical_bits;
    if (address >= limit) { return 0; }
    unsigned pat = (state->pat >> (pat_index * 8)) & 255;
    if (pat != 7 && !validType(state->capability, pat)) { return 0; }
    uint64_t end = limit;
    unsigned type = CPU_MEMORY_UC;
    if (state->default_type & (1u << 11)) {
        type = state->default_type & 255;
        if ((state->default_type & ~UINT64_C(0xcff)) || !validType(state->capability, type)) { return 0; }
        if ((state->capability & (1u << 8)) && (state->default_type & (1u << 10)) && address < 0x100000) {
            unsigned index, shift;
            if (address < 0x80000) { index = 0; shift = 16; }
            else if (address < 0xc0000) { index = 1 + ((address - 0x80000) >> 17); shift = 14; }
            else { index = 3 + ((address - 0xc0000) >> 15); shift = 12; }
            unsigned byte = (address >> shift) & 7;
            type = (state->fixed[index] >> (byte * 8)) & 255;
            // AMD's fixed fields also contain DRAM routing bits, not cache type.
            if (state->vendor == CPU_MEMORY_AMD) { type &= ~0x18u; }
            if (!validType(state->capability, type)) { return 0; }
            end = (address | ((UINT64_C(1) << shift) - 1)) + 1;
        } else {
            if (state->vendor == CPU_MEMORY_AMD && (state->amd_syscfg & (3u << 21)) == (3u << 21)) {
                uint64_t top = state->amd_top_mem2;
                if (top > limit || (top & 0x7fffff)) { return 0; }
                if (top > UINT64_C(0x100000000)) {
                    if (address < UINT64_C(0x100000000)) { end = UINT64_C(0x100000000); }
                    else if (address < top) { type = CPU_MEMORY_WB; end = top; }
                }
            }
            unsigned types = 0;
            uint64_t address_mask = (limit - 1) & ~UINT64_C(4095);
            for (unsigned i = 0; i < (state->capability & 255); ++i) {
                uint64_t base = state->variable[i].base;
                uint64_t mask = state->variable[i].mask;
                if (!(mask & (1u << 11))) { continue; }
                unsigned range_type = base & 255;
                if ((base & ~(address_mask | 255)) || (mask & ~(address_mask | 0x800)) ||
                    !validType(state->capability, range_type)) { return 0; }
                uint64_t size = ((~mask) & address_mask) + 4096;
                base &= address_mask;
                if ((size & (size - 1)) || (base & (size - 1))) { return 0; }
                if (address < base) {
                    if (base < end) { end = base; }
                } else if (address - base < size) {
                    types |= 1u << range_type;
                    if (base + size < end) { end = base + size; }
                }
            }
            // Resolve after collecting every match: UC overrides even a pair
            // that would otherwise be undefined, regardless of register order.
            if (types & (1u << CPU_MEMORY_UC)) { type = CPU_MEMORY_UC; }
            else if (types == ((1u << CPU_MEMORY_WT) | (1u << CPU_MEMORY_WB))) { type = CPU_MEMORY_WT; }
            else if (types) {
                if (types & (types - 1)) { return 0; }
                for (type = 0; !(types & (1u << type)); ++type) {}
            }
        }
    }
    struct CpuMemoryRange range = { combineTypes(state->vendor, type, pat), end - address };
    *result = range;
    return 1;
}
