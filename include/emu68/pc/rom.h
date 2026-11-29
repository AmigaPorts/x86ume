/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Read-only, big-endian boot data for the native PC ROM payload. The page
// occupies the reserved guest peripheral window, not guest allocatable RAM.
#define PC_ROM_INFO_ADDRESS 0xf2000000u
#define PC_ROM_BOARD_ADDRESS 0xf2800000u
#define PC_ROM_BOARD_SIZE 0x800000u
#define PC_ROM_INFO_MAGIC 0x45363850u
#define PC_ROM_INFO_VERSION 1u
#define PC_ROM_MEMORY_COUNT 510u

struct PcRomMemory {
    uint32_t base;
    uint32_t size;
};

struct PcRomInfo {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t memory_count;
    struct PcRomMemory memory[PC_ROM_MEMORY_COUNT];
};

struct MemoryBlock;
// Banks are ordered and terminated by {0, 0}, after all host reservations.
// Only consume info on success; errors can leave a partially built table.
const char* pcBuildRomInfo(struct PcRomInfo* info, const struct MemoryBlock* banks, uint32_t limit);

// Load a Kickstart image into private backing RAM, with the original ROM
// mirrors. Supply writable low guest RAM without exposing PC firmware memory.
// Absent motherboard data accesses receive the inert platform response.
const char* pcLoadRom(const void* image, uintptr_t size);

#ifdef AMIGA_MEMORY_LAYOUT
// Prepare an explicitly selected Amiga layout after normal executable loading.
// Keep the executable/stack and both device-tree views outside Exec's RAM.
// No Kickstart bytes are loaded and no guest reset is performed here.
const char* pcPrepareAmigaMemory(void* entry, void** device_tree, uintptr_t* ram_top);
#endif

#ifdef __cplusplus
}
#endif
