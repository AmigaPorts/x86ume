/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/rom.h"

#include "support.h"

static const char* addMemory(struct PcRomInfo* info, uint64_t start, uint64_t end)
{
    if (start >= end) { return NULL; }
    unsigned count = BE32(info->memory_count);
    if (count == PC_ROM_MEMORY_COUNT) { return "Too many ROM memory ranges"; }
    info->memory[count].base = BE32((uint32_t)start);
    info->memory[count].size = BE32((uint32_t)(end - start));
    info->memory_count = BE32(count + 1);
    return NULL;
}

const char* pcBuildRomInfo(struct PcRomInfo* info, const struct MemoryBlock* banks, uint32_t limit)
{
    if (!info || !banks || limit > 0xf2000000 || limit < 0x1000000) {
        return "Invalid ROM memory map";
    }
    bzero(info, sizeof(*info));
    info->magic = BE32(PC_ROM_INFO_MAGIC);
    info->version = BE32(PC_ROM_INFO_VERSION);
    info->size = BE32(sizeof(*info));
    uint64_t previous_end = 0;
    for (; banks->mb_Base || banks->mb_Size; ++banks) {
        uint64_t start = banks->mb_Base, size = banks->mb_Size;
        if (size > UINT64_MAX - start || start < previous_end) {
            return "Unordered or overlapping ROM memory banks";
        }
        previous_end = start + size;
        uint64_t end = previous_end < limit ? previous_end : limit;
        // Low RAM is private backing memory, already registered by Exec.
        // The remainder of the Amiga motherboard/ROM space is not fast RAM.
        if (start < 0x1000000) { start = 0x1000000; }
        if (start >= end) { continue; }
        if ((start | end) & 4095) { return "Unaligned ROM memory bank"; }
        // Keep the original standalone diagnostic-port page out of every
        // guest allocator, including a bank which crosses that address.
        if (start < 0xdeadc000 && end > 0xdeadb000) {
            const char* error = addMemory(info, start, 0xdeadb000);
            if (error) { return error; }
            start = 0xdeadc000;
        }
        const char* error = addMemory(info, start, end);
        if (error) { return error; }
    }
    return NULL;
}
