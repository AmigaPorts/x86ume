/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#include "emu68/pc/rom.h"
#include "emu68/pc/amiga.h"
#include "emu68/pc/autoconfig.h"
#include "emu68/pc/display.h"
#include "emu68/pc/display_boot.h"
#include "emu68/x86_64/vectors.h"

#include "mmu.h"
#include "boards.h"
#include "cmdline.h"
#include "devicetree.h"
#include "emu68/x86_64/mmu.h"
#include "support.h"
#include "tlsf.h"

#define ROM_BANK_SIZE 524288
#define LOW_RAM_SIZE 2097152

static void mapRom(const uint8_t* bank, uintptr_t address)
{
    mmu_map(mmu_virt2phys((uintptr_t)bank), address, ROM_BANK_SIZE,
        MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
}

// The extension ROM must describe the RAM accessible in the ROM guest map.
// The standalone loader removes the Amiga motherboard interval below 16 MiB;
// its original host memory description cannot be exported unchanged there.
static const char* describeRomMemory(const struct PcRomInfo* info)
{
    of_node_t* memory = dt_find_node("/memory");
    if (!memory || !memory->on_parent) { return "Missing ROM memory description"; }
    of_property_t* reg = dt_find_property(memory, "reg");
    if (!reg) { return "Missing ROM memory ranges"; }
    unsigned ac = dt_get_property_value_u32(memory->on_parent, "#address-cells", 2, 0);
    unsigned sc = dt_get_property_value_u32(memory->on_parent, "#size-cells", 1, 0);
    if ((ac != 1 && ac != 2) || (sc != 1 && sc != 2)) { return "Invalid ROM memory cell counts"; }
    unsigned count = BE32(info->memory_count);
    uint32_t length = count * (ac + sc) * sizeof(uint32_t);
    uint32_t* ranges = tlsf_malloc(tlsf, length ? length : sizeof(uint32_t));
    if (!ranges) { return "Cannot allocate ROM memory description"; }
    uint32_t* out = ranges;
    for (unsigned i = 0; i < count; ++i) {
        if (ac == 2) { *out++ = 0; }
        *out++ = info->memory[i].base;
        if (sc == 2) { *out++ = 0; }
        *out++ = info->memory[i].size;
    }
    reg->op_value = ranges;
    reg->op_length = length;
    return NULL;
}

const char* pcLoadRom(const void* image, uintptr_t size)
{
    if (!image || (size != ROM_BANK_SIZE / 2 && size != ROM_BANK_SIZE &&
        size != 2 * ROM_BANK_SIZE && size != 4 * ROM_BANK_SIZE)) {
        return "Unrecognized executable or Kickstart ROM size";
    }
    const uint8_t* bytes = image;
    uintptr_t reset_offset = size > ROM_BANK_SIZE ? size - ROM_BANK_SIZE : 0;
    int swapped = bytes[reset_offset + 2] == 0xf9 && bytes[reset_offset + 3] == 0x4e;
    if (!swapped && (bytes[reset_offset + 2] != 0x4e || bytes[reset_offset + 3] != 0xf9)) {
        return "Kickstart ROM has no reset jump";
    }
    uint32_t entry = 0;
    for (unsigned i = 4; i < 8; ++i) {
        entry = (entry << 8) | bytes[reset_offset + (i ^ swapped)];
    }
    if ((entry & 1) || entry < 0xf80008 || entry >= 0x1000000) {
        return "Kickstart reset entry is outside its ROM bank";
    }

    struct PcRomInfo* info = tlsf_malloc_aligned(tlsf, sizeof(*info) + 4096, 4096);
    if (!info) { return "Not enough memory for ROM boot information"; }
    const char* error = pcBuildRomInfo(info, sys_memory, limit_2g ? 0x80000000 : 0xf2000000);
    for (unsigned i = 0; !error && i < BE32(info->memory_count); ++i) {
        uintptr_t base = BE32(info->memory[i].base), size = BE32(info->memory[i].size);
        if (mmuAccessibleSize(base, size, 1) != size) {
            error = "ROM fast RAM is not fully mapped writable";
        }
    }
    if (error) { tlsf_free(tlsf, info); return error; }

    // Both read-only boot pages share one allocation, outside guest RAM.
    _Static_assert(sizeof(*info) == 4096, "ROM information page alignment");
    struct PcBootDisplay* boot_display = (void*)((uint8_t*)info + sizeof(*info));
    bzero(boot_display, 4096);
    struct PcDisplayInfo display;
    pcBuildBootDisplay(boot_display, pcGetDisplayInfo(&display) ? &display : NULL);

    uintptr_t rom_size = size < ROM_BANK_SIZE ? ROM_BANK_SIZE : size;
    uint8_t* rom = tlsf_malloc_aligned(tlsf, rom_size, 4096);
    uint8_t* ram = tlsf_malloc_aligned(tlsf, LOW_RAM_SIZE, 4096);
    if (!rom || !ram) {
        if (rom) { tlsf_free(tlsf, rom); }
        if (ram) { tlsf_free(tlsf, ram); }
        tlsf_free(tlsf, info);
        return "Not enough memory for Kickstart ROM and low RAM";
    }
    for (uintptr_t i = 0; i < size; ++i) {
        rom[i] = bytes[i ^ swapped];
    }
    if (size < ROM_BANK_SIZE) {
        memcpy(rom + size, rom, size);
    }
    bzero(ram, LOW_RAM_SIZE);

    error = describeRomMemory(info);
    if (error) {
        tlsf_free(tlsf, info);
        tlsf_free(tlsf, rom);
        tlsf_free(tlsf, ram);
        return error;
    }

    // This address range belongs to the Amiga platform, not PC RAM/MMIO.
    // Absent motherboard data accesses use the inert range handler.
    // Back low RAM with the reserved kernel heap, never the PC's IVT/BIOS/AP
    // startup pages. ROM storage is likewise outside guest allocatable RAM.
    mmu_map(0, 0, 0x1000000, 0, 0);
    mmu_map(mmu_virt2phys((uintptr_t)ram), 0, LOW_RAM_SIZE,
        MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
    mapRom(rom + rom_size - ROM_BANK_SIZE, 0xf80000);
    mapRom(rom, 0xe00000);
    if (size == 2 * ROM_BANK_SIZE) {
        mapRom(rom, 0xf00000);
    } else if (size == 4 * ROM_BANK_SIZE) {
        mapRom(rom + ROM_BANK_SIZE, 0xa80000);
        mapRom(rom + 2 * ROM_BANK_SIZE, 0xb00000);
    }
    mmu_map(mmu_virt2phys((uintptr_t)info), PC_ROM_INFO_ADDRESS, sizeof(*info),
        MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
    mmu_map(mmu_virt2phys((uintptr_t)boot_display), PC_BOOT_DISPLAY_ADDRESS, 4096,
        MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
    for (unsigned i = 0; i < BE32(info->memory_count); ++i) {
        kprintf("[BOOT] ROM fast RAM: %08x + %08x\n", BE32(info->memory[i].base), BE32(info->memory[i].size));
    }
    SYSSetPhysicalFallback(0);
    pcInitAmigaAbsent();
    extern struct ExpansionBoard* __boards_start;
    pcInitAutoConfig(&__boards_start);
    kprintf("[BOOT] Loaded %u KiB Kickstart ROM%s, reset PC %08x\n",
        (unsigned)(size >> 10), swapped ? " (byte-swapped)" : "", entry);
    return NULL;
}

#ifdef AMIGA_MEMORY_LAYOUT
const char* pcPrepareAmigaMemory(void* entry, void** device_tree, uintptr_t* ram_top)
{
    // These are Amiga image destinations, not discovered PC hardware. The
    // guest bootstrap selects which banks to populate from its ROM format.
    static const uint32_t bank_addresses[] = {0xa80000, 0xb00000, 0xe00000, 0xf00000, 0xf80000};
    const unsigned bank_count = sizeof(bank_addresses) / sizeof(bank_addresses[0]);
    if (!device_tree || !ram_top || *ram_top <= 0x1000000 || *ram_top > UINT32_MAX ||
        (uintptr_t)entry < 0x1011000 || (uintptr_t)entry > UINT32_MAX) {
        return "Invalid standalone Amiga bootstrap memory limit";
    }
    unsigned ac = dt_get_property_value_u32(dt_find_node("/"), "#address-cells", 2, 0);
    unsigned sc = dt_get_property_value_u32(dt_find_node("/"), "#size-cells", 1, 0);
    if ((ac != 1 && ac != 2) || (sc != 1 && sc != 2)) { return "Invalid bootstrap memory cells"; }

    struct PcRomInfo info;
    uint32_t limit = *ram_top & ~4095UL;
    // M68K_InitContext puts the standalone ISP below entry - 4096. Reserve
    // 64 KiB beneath that stack top before placing the FDT or exporting RAM.
    uintptr_t stack_limit = (((uintptr_t)entry - 4096) & ~4095UL) - 65536;
    if (limit > stack_limit) { limit = stack_limit; }
    if (limit > (limit_2g ? 0x80000000u : 0xf2000000u)) {
        limit = limit_2g ? 0x80000000u : 0xf2000000u;
    }
    const char* error = pcBuildRomInfo(&info, sys_memory, limit);
    if (error) { return error; }

    // Snapshot the complete runtime tree, including the platform's ACPI/PCI
    // descriptions. Leave room for the bootstrap's low RAM and ROM buffers.
    void* tree = NULL;
    error = emu68BuildRomTree(&tree);
    if (error) { return error; }
    uint64_t capacity = BE32(((struct fdt_header*)tree)->totalsize);
    capacity += (BE32(info.memory_count) + bank_count + 1) * (ac + sc) * sizeof(uint32_t);
    capacity = (capacity + 4095) & ~UINT64_C(4095);
    tlsf_free(tlsf, tree);
    if (capacity >= limit - 0x1000000u) { return "No RAM for the standalone Amiga device tree"; }
    uintptr_t tree_address = limit - capacity;
    if (mmuAccessibleSize(tree_address, capacity, 1) != capacity) {
        return "Standalone Amiga device tree is outside writable RAM";
    }
    error = pcBuildRomInfo(&info, sys_memory, tree_address);
    if (error) { return error; }

    uint8_t* ram = tlsf_malloc_aligned(tlsf, LOW_RAM_SIZE, 4096);
    uint8_t* banks = tlsf_malloc_aligned(tlsf, bank_count * ROM_BANK_SIZE, 4096);
    unsigned count = BE32(info.memory_count);
    uint32_t ranges_size = (count + bank_count + 1) * (ac + sc) * sizeof(uint32_t);
    uint32_t* ranges = tlsf_malloc(tlsf, ranges_size);
    if (!ram || !banks || !ranges) {
        if (ram) { tlsf_free(tlsf, ram); }
        if (banks) { tlsf_free(tlsf, banks); }
        if (ranges) { tlsf_free(tlsf, ranges); }
        return "Cannot allocate the standalone Amiga memory layout";
    }
    bzero(ram, LOW_RAM_SIZE);
    memset(banks, 0xff, bank_count * ROM_BANK_SIZE);

    // Exec registers Chip RAM itself. The module resource receives only fast
    // RAM, trimmed below the loaded HUNK, its stack and the new bootstrap FDT.
    error = describeRomMemory(&info);
    if (error) { goto failure; }

    // The bootstrap needs to know where it may write its input ROM and low
    // memory. Give it an accurate, separate view without adding these buffers
    // to the extension ROM's allocator description.
    uint32_t* out = ranges;
    for (unsigned i = 0; i < count + bank_count + 1; ++i) {
        uint32_t base, size;
        if (!i) { base = 0; size = LOW_RAM_SIZE; }
        else if (i <= bank_count) { base = bank_addresses[i - 1]; size = ROM_BANK_SIZE; }
        else {
            base = BE32(info.memory[i - bank_count - 1].base);
            size = BE32(info.memory[i - bank_count - 1].size);
        }
        if (ac == 2) { *out++ = 0; }
        *out++ = BE32(base);
        if (sc == 2) { *out++ = 0; }
        *out++ = BE32(size);
    }
    of_property_t* reg = dt_find_property(dt_find_node("/memory"), "reg");
    void* saved_ranges = reg->op_value;
    uint32_t saved_size = reg->op_length;
    reg->op_value = ranges;
    reg->op_length = ranges_size;
    error = emu68BuildRomTree(&tree);
    reg->op_value = saved_ranges;
    reg->op_length = saved_size;
    if (error) { goto failure; }
    uint32_t size = BE32(((struct fdt_header*)tree)->totalsize);
    if (size > capacity) {
        tlsf_free(tlsf, tree);
        error = "Standalone Amiga device tree exceeded its reservation";
        goto failure;
    }
    memcpy((void*)tree_address, tree, size);
    tlsf_free(tlsf, tree);
    tlsf_free(tlsf, ranges);

    // Reuse the ROM test's private backing strategy. The holes contain no
    // Amiga hardware. Buffers remain writable for the 68k ROM loader; there is
    // no guest MMU service or native Kickstart loader in this handoff.
    mmu_map(0, 0, 0x1000000, 0, 0);
    mmu_map(mmu_virt2phys((uintptr_t)ram), 0, LOW_RAM_SIZE,
        MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
    for (unsigned i = 0; i < bank_count; ++i) {
        mmu_map(mmu_virt2phys((uintptr_t)(banks + i * ROM_BANK_SIZE)), bank_addresses[i], ROM_BANK_SIZE,
            MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
    }
    SYSSetPhysicalFallback(0);
    pcInitAmigaAbsent();
    extern struct ExpansionBoard* __boards_start;
    pcInitAutoConfig(&__boards_start);
    *device_tree = (void*)tree_address;
    *ram_top = tree_address;
    kprintf("[BOOT] Standalone Amiga memory layout; bootstrap FDT at %08x\n", (uint32_t)tree_address);
    return NULL;

failure:
    tlsf_free(tlsf, ranges);
    tlsf_free(tlsf, banks);
    tlsf_free(tlsf, ram);
    return error;
}
#endif
