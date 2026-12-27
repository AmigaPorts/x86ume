/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <boards.h>
#include <mmu.h>
#include <support.h>
#include <HunkLoader.h>
#include <tlsf.h>
#include <devicetree.h>
#include <DuffCopy.h>
#include "globals.h"

__attribute__((aligned(4096)))
#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
#include <pc_emu68rom.h>
#else
#include "./emu68rom.h"
#endif
#ifdef __x86_64__
#include <devicetree.resource.h>
#else
#include "./devicetree.resource.h"
#endif
#ifdef __aarch64__
#include "./unicam.resource.h"
#include "./brcm-sdhc.device.h"
#include "./brcm-emmc.device.h"
#endif
#include "./68040.library.h"
#ifdef __aarch64__
#include "./mailbox.resource.h"
#endif
#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
#include <powerpc.library.h>
#else
#include "./powerpc.library.h"
#endif
#ifdef __aarch64__
#include "./gic400.library.h"
#include "./arm-intc.library.h"
#include "./cma.resource.h"
#elif defined(__x86_64__)
#include "emu68/pc/rom.h"
#include <interrupt.library.h>
#include <apic.intc.h>
#include <pcie.library.h>
#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
#include <draco.resource.h>
#include <dracomouse.resource.h>
#include <graphics.library.h>
#endif
#include <cia.resource.h>
#include <timer.device.h>
#include <battclock.resource.h>
#include <bootstrap_modules_rom.h>
#include <vesa-graphics.card.h>
#include <sata.device.h>
#ifdef PC_ROM_USB
#ifdef PC_ROM_USB_NEPTUNE
#include <neptune.library.h>
#include <hub.usbclass.h>
#include <hubss.usbclass.h>
#include <hid.usbclass.h>
#include <bootkeyboard.usbclass.h>
#include <bootmouse.usbclass.h>
#include <massstorage.usbclass.h>
#else
#include <poseidon.library.h>
#include <hub.class.h>
#include <hubss.class.h>
#include <hid.class.h>
#include <bootkeyboard.class.h>
#include <bootmouse.class.h>
#include <massstorage.class.h>
#endif
#include <usbromstart.h>
#include <xhci.device.h>
#endif
#endif

static struct { 
    void *rom_base;
    uint32_t rom_size;
    uint32_t load_size;
} roms[] = {
    { devicetree_resource, sizeof(devicetree_resource), 0},
#ifdef __aarch64__
    { unicam_resource, sizeof(unicam_resource), 0 },
    { brcm_sdhc_device, sizeof(brcm_sdhc_device), 0 },
    { brcm_emmc_device, sizeof(brcm_emmc_device), 0 },
#endif
    { __68040_library, sizeof(__68040_library), 0 },
#ifdef __aarch64__
    { mailbox_resource, sizeof(mailbox_resource), 0},
#endif
    { powerpc_library, sizeof(powerpc_library), 0 },
#ifdef __aarch64__
    { gic400_library, sizeof(gic400_library), 0 },
    { arm_intc_library, sizeof(arm_intc_library), 0 },
    { cma_resource, sizeof(cma_resource), 0 },
#elif defined(__x86_64__)
    { interrupt_library, sizeof(interrupt_library), 0 },
    { apic_intc, sizeof(apic_intc), 0 },
    { pcie_library, sizeof(pcie_library), 0 },
#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
    { draco_resource, sizeof(draco_resource), 0 },
    { dracomouse_resource, sizeof(dracomouse_resource), 0 },
    { graphics_library, sizeof(graphics_library), 0 },
#endif
    { cia_resource, sizeof(cia_resource), 0 },
    { battclock_resource, sizeof(battclock_resource), 0 },
    { timer_device, sizeof(timer_device), 0 },
    { vesa_graphics_card, sizeof(vesa_graphics_card), 0 },
    { sata_device, sizeof(sata_device), 0 },
    { bootstrap_modules_rom, sizeof(bootstrap_modules_rom), 0 },
#ifdef PC_ROM_USB
#ifdef PC_ROM_USB_NEPTUNE
    { neptune_library, sizeof(neptune_library), 0 },
    { usbromstart, sizeof(usbromstart), 0 },
    { hub_usbclass, sizeof(hub_usbclass), 0 },
    { hubss_usbclass, sizeof(hubss_usbclass), 0 },
    { hid_usbclass, sizeof(hid_usbclass), 0 },
    { bootkeyboard_usbclass, sizeof(bootkeyboard_usbclass), 0 },
    { bootmouse_usbclass, sizeof(bootmouse_usbclass), 0 },
    { massstorage_usbclass, sizeof(massstorage_usbclass), 0 },
#else
    { poseidon_library, sizeof(poseidon_library), 0 },
    { usbromstart, sizeof(usbromstart), 0 },
    { hub_class, sizeof(hub_class), 0 },
    { hubss_class, sizeof(hubss_class), 0 },
    { hid_class, sizeof(hid_class), 0 },
    { bootkeyboard_class, sizeof(bootkeyboard_class), 0 },
    { bootmouse_class, sizeof(bootmouse_class), 0 },
    { massstorage_class, sizeof(massstorage_class), 0 },
#endif
    { xhci_device, sizeof(xhci_device), 0 },
#endif
#endif
    { NULL, 0, 0 }
};

/*
    This is a Z3 ROM board with device tree resource. It provides userspace to read the keys and properties from
    the tree in order to e.g. find the available peripherals. The board is provided with its own m68k ROM with the
    resource inside. No ARM-side code is used in this board.
*/

static struct fdt_header *fdt_base;
static char *strings;
static uint32_t strings_len;
static uint32_t *data;
static uint32_t data_len;
static uint32_t allocated_len;
static const char* rom_error;

static void put_word(uint32_t word)
{
    if (rom_error) { return; }
    if (sizeof(uint32_t) * (data_len + 1) >= allocated_len) {
        void* allocation = tlsf_realloc(tlsf, data, allocated_len + 4096);
        if (!allocation) { rom_error = "Cannot grow ROM device tree"; return; }
        data = allocation;
        allocated_len = allocated_len + 4096;
    }

    data[data_len++] = BE32(word);
}

static void put_bytes(const void* bytes, uint32_t length)
{
    if (rom_error) { return; }
    uint32_t count = (length + 3) / 4;
    if (sizeof(uint32_t) * (data_len + count) >= allocated_len) {
        void* allocation = tlsf_realloc(tlsf, data, sizeof(uint32_t) * (data_len + count) + 4096);
        if (!allocation) { rom_error = "Cannot grow ROM device tree"; return; }
        data = allocation;
        allocated_len = sizeof(uint32_t) * (data_len + count) + 4096;
    }
    
    if (length) {
        memset(&data[data_len], 0, count * sizeof(*data));
        memcpy(&data[data_len], bytes, length);
        data_len += count;
    }
}

static int find_string(const char *str)
{
    uint32_t idx = 0;

    if (strings_len == 0)
        return -1;

    while(idx < strings_len)
    {
        if (strcmp(str, &strings[idx]) == 0)
            break;
        
        idx += strlen(&strings[idx]) + 1;
    }

    if (idx >= strings_len)
        return -1;
    else
        return idx;
}

static int add_string(const char *str)
{
    int idx = -1;

    if (str)
    {
        int str_len = strlen(str) + 1;
        void* allocation = tlsf_realloc(tlsf, strings, str_len + strings_len);
        if (!allocation) { rom_error = "Cannot grow ROM device-tree strings"; return -1; }
        strings = allocation;
        idx = strings_len;
        memcpy(&strings[strings_len], str, str_len);
        strings_len = strings_len + str_len;
    }

    return idx;
}

#if defined(__x86_64__)
static uint64_t readCells(const uint32_t** cells, unsigned count)
{
    uint64_t value = 0;

    while (count--) {
        value = (value << 32) | BE32(*(*cells)++);
    }

    return value;
}

static void writeCells(uint32_t** cells, unsigned count, uint64_t value)
{
    if (count == 2) {
        *(*cells)++ = BE32(value >> 32);
    }

    *(*cells)++ = BE32((uint32_t)value);
}

static void putMemory(of_property_t* property, int name, uint64_t excluded_start, uint64_t excluded_end)
{
    of_node_t* root = dt_find_node("/");
    unsigned addresses = dt_get_property_value_u32(root, "#address-cells", 2, 0);
    unsigned sizes = dt_get_property_value_u32(root, "#size-cells", 1, 0);
    unsigned cells = addresses + sizes;

    if ((addresses != 1 && addresses != 2) || (sizes != 1 && sizes != 2) ||
        property->op_length % (cells * sizeof(uint32_t)) || property->op_length > UINT32_MAX / 2) {
        rom_error = "Invalid ROM memory ranges";
        return;
    }

    uint32_t* ranges = tlsf_malloc(tlsf, property->op_length ? 2 * property->op_length : sizeof(uint32_t));

    if (!ranges) {
        rom_error = "Cannot allocate ROM memory ranges";
        return;
    }

    const uint32_t* source = property->op_value;
    uint32_t* target = ranges;
    unsigned count = property->op_length / (cells * sizeof(uint32_t));

    for (unsigned index = 0; index < count; ++index) {
        uint64_t start = readCells(&source, addresses);
        uint64_t size = readCells(&source, sizes);

        if (size > UINT64_MAX - start) {
            rom_error = "Overflowing ROM memory range";
            break;
        }

        uint64_t end = start + size;

        if (start < excluded_end && excluded_start < end) {
            if (start < excluded_start) {
                writeCells(&target, addresses, start);
                writeCells(&target, sizes, excluded_start - start);
            }

            if (end > excluded_end) {
                writeCells(&target, addresses, excluded_end);
                writeCells(&target, sizes, end - excluded_end);
            }
        } else {
            writeCells(&target, addresses, start);
            writeCells(&target, sizes, size);
        }
    }

    put_word(FDT_PROP);
    put_word((target - ranges) * sizeof(uint32_t));
    put_word(name);
    put_bytes(ranges, (target - ranges) * sizeof(uint32_t));
    tlsf_free(tlsf, ranges);
}
#endif

static void dump_node(of_node_t *node, uint64_t excluded_start, uint64_t excluded_end)
{
    of_property_t *prop;
    of_node_t *child;

    put_word(FDT_BEGIN_NODE);
    put_bytes(node->on_name, strlen(node->on_name) + 1);

    prop = node->on_properties;
    while(prop)
    {
        int idx = find_string(prop->op_name);
        if (idx == -1)
            idx = add_string(prop->op_name);

#if defined(__x86_64__)
        // AutoConfig can overlay guest RAM. Export the remaining RAM, not
        // the ROM alias, without modifying the source tree used on remapping.
        if (excluded_start < excluded_end && node == dt_find_node("/memory") &&
            strcmp(prop->op_name, "reg") == 0) {
            putMemory(prop, idx, excluded_start, excluded_end);
            prop = prop->op_next;
            continue;
        }
#endif
        put_word(FDT_PROP);
        put_word(prop->op_length);
        put_word(idx);
        put_bytes(prop->op_value, prop->op_length);

        prop = prop->op_next;
    }

    child = node->on_children;
    while(child)
    {
        dump_node(child, excluded_start, excluded_end);
        child = child->on_next;
    }

    put_word(FDT_END_NODE);
}

static void build_fdt(uint64_t excluded_start, uint64_t excluded_end)
{
    struct fdt_header *fdt_orig = dt_fdt_base();
    struct fdt_header fdt = {0};

    data = NULL;
    allocated_len = 0;
    data_len = 0;
    strings_len = 0;
    strings = NULL;

    dump_node(dt_find_node("/"), excluded_start, excluded_end);
    put_word(FDT_END);

    fdt.magic = FDT_MAGIC;
    fdt.totalsize = sizeof(struct fdt_header) + 16;
    fdt.version = 17;
    fdt.last_comp_version = 16;
    fdt.size_dt_strings = strings_len;
    fdt.size_dt_struct = data_len * sizeof(uint32_t);

    fdt.totalsize += strings_len + data_len * sizeof(uint32_t);

    if (fdt_base) {
        tlsf_free(tlsf, fdt_base);
        fdt_base = NULL;
    }
    fdt_base = tlsf_malloc_aligned(tlsf, (fdt.totalsize + 4095) & ~4095, 4096);
    if (!fdt_base || rom_error) {
        if (!rom_error) { rom_error = "Cannot allocate ROM device tree"; }
        if (fdt_base) { tlsf_free(tlsf, fdt_base); fdt_base = NULL; }
        tlsf_free(tlsf, data);
        tlsf_free(tlsf, strings);
        return;
    }
    // Clear alignment padding copied with the FDT into the ROM module area.
    bzero(fdt_base, (fdt.totalsize + 4095) & ~4095);
    *fdt_base = fdt;
    fdt_base->off_mem_rsvmap = sizeof(struct fdt_header);

    uint64_t *rsrvd_dest = (uint64_t *)((uintptr_t)fdt_base + sizeof(struct fdt_header));
    *rsrvd_dest++ = 0;
    *rsrvd_dest++ = 0;

    fdt_base->off_dt_struct = (uintptr_t)rsrvd_dest - (uintptr_t)fdt_base;
    memcpy((void*)((uintptr_t)fdt_base + fdt_base->off_dt_struct), data, data_len * sizeof(uint32_t));

    fdt_base->off_dt_strings = fdt_base->off_dt_struct + data_len * sizeof(uint32_t);
    memcpy((void*)((uintptr_t)fdt_base + fdt_base->off_dt_strings), strings, strings_len);

    kprintf("[BOARD] Constructed FDT of size %d, original size was supposed to be %d\n", fdt_base->totalsize, BE32(fdt_orig->totalsize));

    uint32_t* header = (uint32_t*)fdt_base;
    for (unsigned i = 0; i < sizeof(*fdt_base) / sizeof(*header); ++i) {
        header[i] = BE32(header[i]);
    }

    tlsf_free(tlsf, data);
    tlsf_free(tlsf, strings);
}

/*
    This is a Z3 ROM board with SDHC driver. More details can be found in the Emu68-tools repository.
    The board is provided with its own m68k ROM with the driver inside. No ARM-side code is used in this board.
*/

static void *saved_rom_modules = NULL;
static uint32_t saved_rom_alloc_len = 0;

static void map(struct ExpansionBoard *board)
{
    uint32_t total_length = 0;
    void *rom_modules = 0;
    void *virt_base = (void*)((uintptr_t)board->map_base + 0x1000);

    rom_error = NULL;
#ifdef __x86_64__
    build_fdt(board->map_base, (uint64_t)board->map_base + 0x800000);
#else
    build_fdt(0, 0);
#endif
    if (rom_error) { return; }

    kprintf("[BOARD] Mapping ZIII Emu68 ROM board at address %08x\n", board->map_base);

    for (int i=0; roms[i].rom_base; i++)
    {
        if (!globals.ppc_enable && roms[i].rom_base == powerpc_library)
            continue;

        roms[i].load_size = GetHunkFileSize(roms[i].rom_base);

        if (!roms[i].load_size || roms[i].load_size > 0x7ff000 - total_length) {
            rom_error = "Invalid module or full Emu68 ROM board";
            tlsf_free(tlsf, fdt_base);
            fdt_base = NULL;
            return;
        }
        total_length += roms[i].load_size;
    }

    uint32_t fdt_size = BE32(fdt_base->totalsize);
    if (fdt_size > 0x7ff000 - total_length || ((fdt_size + 255) & ~255u) > 0x7ff000 - total_length) {
        rom_error = "Device tree exceeds Emu68 ROM board";
        tlsf_free(tlsf, fdt_base);
        fdt_base = NULL;
        return;
    }
    total_length += (fdt_size + 255) & ~255u;

    total_length = (total_length + 4095) & ~4095;
    const uint32_t module_length = total_length;

#ifdef __x86_64__
    // Keep the entire PC board backed across resets, independent of the scan length.
    total_length = 0x7ff000;
#endif
    if (saved_rom_modules && saved_rom_alloc_len >= total_length) {
        rom_modules = saved_rom_modules;
    } else {
        rom_modules = tlsf_malloc_aligned(tlsf, total_length, 4096);
    }
    if (!rom_modules) {
        rom_error = "Cannot allocate Emu68 ROM modules";
        tlsf_free(tlsf, fdt_base);
        fdt_base = NULL;
        return;
    }
    void* allocation = rom_modules;
#ifdef __x86_64__
    memset(allocation, 0xff, total_length);
#else
    memset(allocation, 0, total_length);
#endif

    // The 68k scanner reads the page-rounded length at board offset 0x1000.
    *(uint32_t*)rom_modules = BE32(module_length);
    rom_modules = (void*)((uintptr_t)rom_modules + 4);
    virt_base = (void*)((uintptr_t)virt_base + 4);

    for (int i=0; roms[i].rom_base; i++)
    {
        if (!globals.ppc_enable && roms[i].rom_base == powerpc_library)
            continue;

        if (!LoadHunkFile(roms[i].rom_base, rom_modules, virt_base)) {
            rom_error = "Cannot relocate Emu68 ROM module";
            if (allocation != saved_rom_modules) {
                tlsf_free(tlsf, allocation);
            }
            tlsf_free(tlsf, fdt_base);
            fdt_base = NULL;
            return;
        }
        kprintf("[BOARD] Loaded module to %08lx...%08lx\n", virt_base, virt_base + roms[i].load_size - 1);

        rom_modules = (void*)((uintptr_t)rom_modules + roms[i].load_size);
        virt_base = (void*)((uintptr_t)virt_base + roms[i].load_size);

        if (i == 0)
        {
            union {
                const uint32_t *u32;
                struct fdt_header *hdr;
            } u;
            u.hdr = fdt_base;
            virt_base = (void*)((uintptr_t)virt_base - 0x18);
            rom_modules = (void*)((uintptr_t)rom_modules - 0x18);
            uint64_t size = (fdt_size + 31) & ~31;
            kprintf("[BOARD]   Copy FDT to %08lx...%08lx\n", virt_base, virt_base + size - 1);

            DuffCopy(rom_modules, u.u32, size / 4);
            rom_modules = (void*)((uintptr_t)rom_modules + size);
            virt_base = (void*)((uintptr_t)virt_base + size);
        }
    }
    tlsf_free(tlsf, fdt_base);
    fdt_base = NULL;

    if (allocation != saved_rom_modules) {
        if (saved_rom_modules) {
            tlsf_free(tlsf, saved_rom_modules);
        }
        saved_rom_modules = allocation;
        saved_rom_alloc_len = total_length;
    }

    mmu_map(mmu_virt2phys((uintptr_t)board->rom_file), board->map_base, board->rom_size, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
    mmu_map(mmu_virt2phys((uintptr_t)allocation), board->map_base + 0x1000, total_length, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
#ifdef __aarch64__
    clear_entire_dcache();
    __asm__ volatile("ic ialluis; dsb sy; isb" ::: "memory");
#endif
}

static struct ExpansionBoard board = {
    emu68rom_bin,
    sizeof(emu68rom_bin),
    0,
    1,
    1,
    map
};

static void * __attribute__((used, section(".boards.z3"))) _board = &board;

#if defined(__x86_64__) && (defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT))
int emu68IsRomAddress(uint64_t address, unsigned size)
{
    return board.map_base && !rom_error && size && address >= board.map_base &&
        address - board.map_base < PC_ROM_BOARD_SIZE && size <= PC_ROM_BOARD_SIZE - (address - board.map_base);
}
#endif
