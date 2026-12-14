/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Original standalone startup reserves the top of the 32-bit guest space
// for peripheral mappings, beginning at f2000000. Include crossing operands;
// those guest addresses must never fall through to unrelated PC physical RAM.
static inline int pcIsPeripheralAccess(uintptr_t address, unsigned size)
{
    return size && address <= UINT32_MAX &&
        (address >= UINT32_C(0xf2000000) || UINT32_C(0xf2000000) - address < size);
}

struct PcFirmwareMemoryRange {
    uint64_t size;
    uint32_t type;
    int described;
};

// Read the retained loader map in /chosen/emu68,multiboot-memory-map. Return
// the prefix of [address, address + size) up to the next descriptor boundary,
// including gaps. Type is the original Multiboot value (unknown values remain
// intact); described distinguishes a gap from an explicit type-zero record.
// Same-type overlaps are accepted, conflicting types at address are rejected.
// Validate the complete blob before returning any result. Zero-size requests,
// address overflow, absent/malformed metadata and null outputs fail. No mapping,
// allocation, cache policy or ownership is implied. The parsed tree must remain
// stable. NULL means success; errors leave the output unchanged.
const char* pcReadFirmwareMemory(uint64_t address, uint64_t size, struct PcFirmwareMemoryRange* result);

// Check the parsed PC memory tree after startup has set its configuration and
// video/camera globals, but before mmuReserveMemory changes them. Includes the
// kernel reservation in the original startup. No allocations or state changes.
// NULL means the original reservation sequence fits; otherwise return a reason.
const char* pcCheckMemory(void);

#ifdef __cplusplus
}
#endif
