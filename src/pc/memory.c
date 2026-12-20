/*
    Copyright © 2020 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "emu68/pc/memory.h"

#include "config.h"
#include "devicetree.h"
#include "support.h"

uint32_t pcPeripheralBase = 0xf2000000;

static uint64_t memoryValue(const uint8_t* data, unsigned cells)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < 4 * cells; ++i) {
        value = (value << 8) | data[i];
    }
    return value;
}

static uint64_t firmwareValue(const uint8_t* data, unsigned bytes)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < bytes; ++i) { value |= (uint64_t)data[i] << (8 * i); }
    return value;
}

const char* pcReadFirmwareMemory(uint64_t address, uint64_t size, struct PcFirmwareMemoryRange* result)
{
    if (!result || !size || size - 1 > UINT64_MAX - address) { return "Invalid firmware memory request"; }
    of_property_t* property = dt_find_property(dt_find_node("/chosen"), "emu68,multiboot-memory-map");
    if (!property || !property->op_value || !property->op_length) { return "Missing firmware memory map"; }
    const uint8_t* data = property->op_value;
    struct PcFirmwareMemoryRange range = { .size = size };
    for (uint32_t offset = 0; offset < property->op_length;) {
        uint32_t remaining = property->op_length - offset;
        if (remaining < 4) { return "Truncated firmware memory record"; }
        uint32_t record_size = firmwareValue(data + offset, 4);
        if (record_size < 20 || record_size > remaining - 4) { return "Invalid firmware memory record size"; }
        uint64_t base = firmwareValue(data + offset + 4, 8);
        uint64_t length = firmwareValue(data + offset + 12, 8);
        uint32_t type = firmwareValue(data + offset + 20, 4);
        if (length > UINT64_MAX - base) { return "Firmware memory record overflows"; }
        if (length) {
            uint64_t end = base + length;
            if (base > address && base - address < range.size) { range.size = base - address; }
            if (end > address && end - address < range.size) { range.size = end - address; }
            if (base <= address && address < end) {
                if (range.described && range.type != type) { return "Conflicting firmware memory types"; }
                range.type = type;
                range.described = 1;
            }
        }
        offset += record_size + 4;
    }
    *result = range;
    return NULL;
}

const char* pcCheckMemory(void)
{
    of_node_t* memory = dt_find_node("/memory");
    of_property_t* reg = dt_find_property(memory, "reg");
    if (!reg || !reg->op_value || !reg->op_length) {
        return "PC memory tree has no RAM banks";
    }
    unsigned address_cells = dt_get_property_value_u32(memory, "#address-cells", 1, TRUE);
    unsigned size_cells = dt_get_property_value_u32(memory, "#size-cells", 1, TRUE);
    if (address_cells < 1 || address_cells > 2 || size_cells < 1 || size_cells > 2) {
        return "Invalid PC memory cell counts";
    }
    unsigned block_size = 4 * (address_cells + size_cells);
    if (reg->op_length % block_size) {
        return "Truncated PC memory bank";
    }

    of_node_t* emu = dt_find_node("/emu68");
    uint64_t m68k_size = (uint64_t)dt_get_property_value_u32(emu, "m68k-jit-size", 0, FALSE) << 20;
    uint64_t ppc_size = 0;
    if (dt_find_property(emu, "ppc-enable")) {
        ppc_size = (uint64_t)dt_get_property_value_u32(emu, "ppc-jit-size", 0, FALSE) << 20;
    }
    // The original allocator and JIT mappings use 32-bit byte counts. Reject
    // requests that would wrap before checking the selected bank's capacity.
    if (m68k_size > UINT32_MAX || ppc_size > UINT32_MAX) {
        return "PC JIT size exceeds the original 32-bit byte count";
    }

    const uint64_t page_size = UINT64_C(1) << 21;
    const uint64_t kernel_size = (uint64_t)KERNEL_RSRVD_PAGES << 21;
    uint64_t top = 0, top_size = 0;
    unsigned blocks = reg->op_length / block_size;
    const uint8_t* data = reg->op_value;

    for (unsigned block = 0; block < blocks; ++block) {
        const uint8_t* entry = data + block * block_size;
        uint64_t base = memoryValue(entry, address_cells);
        uint64_t size = memoryValue(entry + 4 * address_cells, size_cells);
        if (size > UINT64_MAX - base) {
            return "PC memory bank overflows";
        }
        // Keep the supplied ordering: the original allocator selects the last
        // listed bank, even when an earlier bank has a higher address.
        for (unsigned earlier = 0; earlier < block; ++earlier) {
            const uint8_t* previous = data + earlier * block_size;
            uint64_t previous_base = memoryValue(previous, address_cells);
            uint64_t previous_size = memoryValue(previous + 4 * address_cells, size_cells);
            if (size && previous_size && base < previous_base + previous_size && previous_base < base + size) {
                return "PC memory banks overlap";
            }
        }
        if (block == blocks - 1) {
            uint64_t required = page_size + m68k_size + ppc_size;
            if (size < required) {
                return "Last PC memory bank cannot hold the MMU and JIT pools";
            }
            if ((base + size - page_size) & 4095) {
                return "PC MMU page pool is not 4-KiB aligned";
            }
            size -= required;
        }
        if (base + size > top) {
            top = base + size;
            top_size = size;
        }
    }
    // start.c reserves the kernel from the highest remaining bank, which may
    // differ from the bank used for the JIT pools. Do not search for a substitute.
    if (top_size < kernel_size) {
        return "Highest PC memory bank cannot hold the kernel reservation";
    }
    if ((top - kernel_size) & (page_size - 1)) {
        return "PC kernel relocation address is not 2-MiB aligned";
    }
    return NULL;
}
