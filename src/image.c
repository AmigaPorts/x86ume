/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "image.h"

#include "devicetree.h"
#include "ElfLoader.h"
#include "HunkLoader.h"
#include "support.h"
#include "tlsf.h"

#ifndef PISTORM_ANY_MODEL
struct StandaloneModule {
    struct StandaloneModule* next;
    of_node_t* node;
    void* data;
    uint32_t size;
    unsigned address_cells;
};

static struct StandaloneModule* standalone_modules;

const char* preserveStandaloneModules(uintptr_t physical_offset)
{
    of_node_t* chosen = dt_find_node("/chosen");
    if (!chosen) { return NULL; }
    unsigned ac = dt_get_property_value_u32(chosen, "#address-cells", 2, TRUE);
    unsigned sc = dt_get_property_value_u32(chosen, "#size-cells", 1, TRUE);
    for (of_node_t* node = chosen->on_children; node; node = node->on_next) {
        of_property_t* compatible = dt_find_property(node, "compatible");
        int module = 0;
        if (compatible) {
            const char* value = compatible->op_value;
            for (uint32_t i = 0; i < compatible->op_length;) {
                uint32_t start = i;
                while (i < compatible->op_length && value[i]) { ++i; }
                if (i == compatible->op_length) { return "Unterminated boot module compatible"; }
                if (!strcmp(value + start, "multiboot,module")) { module = 1; }
                ++i;
            }
        }
        if (!module) { continue; }
        of_property_t* reg = dt_find_property(node, "reg");
        if ((ac != 1 && ac != 2) || (sc != 1 && sc != 2) || !reg || reg->op_length != 4 * (ac + sc)) {
            return "Invalid boot module range";
        }
        const uint32_t* cells = reg->op_value;
        uint64_t address = 0, size = 0;
        for (unsigned i = 0; i < ac; ++i) { address = (address << 32) | BE32(cells[i]); }
        for (unsigned i = 0; i < sc; ++i) { size = (size << 32) | BE32(cells[ac + i]); }
        if (!size || address > UINT32_MAX || size > UINT32_MAX - address ||
            physical_offset > UINTPTR_MAX - address - size) { return "Boot module is outside the physical window"; }
        struct StandaloneModule* copy = tlsf_malloc(tlsf, sizeof(*copy));
        if (!copy) { return "Cannot preserve boot module description"; }
        copy->data = tlsf_malloc(tlsf, size);
        if (!copy->data) {
            tlsf_free(tlsf, copy);
            return "Cannot preserve boot module contents";
        }
        memcpy(copy->data, (const void*)(physical_offset + address), size);
        copy->node = node;
        copy->size = size;
        copy->address_cells = ac;
        copy->next = standalone_modules;
        standalone_modules = copy;
    }
    return NULL;
}

void* loadStandaloneImage(void* initramfs_loc, uintptr_t initramfs_size, uintptr_t* ram_top, void** device_tree,
    uint32_t* memory_offset)
{
    uintptr_t top_of_ram = *ram_top;
    // Place preserved inputs above the executable and stack, outside the RAM
    // subsequently advertised to the guest allocator. Command lines and bytes
    // remain boot-loader supplied.
    for (struct StandaloneModule* module = standalone_modules; module; module = module->next) {
        if (top_of_ram > UINT32_MAX || module->size > top_of_ram) {
            kprintf("[BOOT] Boot module does not fit guest RAM\n");
            *device_tree = NULL;
            return NULL;
        }
        top_of_ram = (top_of_ram - module->size) & ~(uintptr_t)4095;
    }
    if (standalone_modules) {
        of_node_t* memory = dt_find_node("/memory");
        of_property_t* property = dt_find_property(memory, "reg");
        unsigned ac = dt_get_property_value_u32(memory, "#address-cells", 2, TRUE);
        unsigned sc = dt_get_property_value_u32(memory, "#size-cells", 1, TRUE);
        int available = 0;
        if (property && (ac == 1 || ac == 2) && (sc == 1 || sc == 2)) {
            const uint32_t* ranges = property->op_value;
            for (unsigned b = 0; b + ac + sc <= property->op_length / 4; b += ac + sc) {
                uint64_t base = 0, size = 0;
                for (unsigned i = 0; i < ac; ++i) { base = (base << 32) | BE32(ranges[b + i]); }
                for (unsigned i = 0; i < sc; ++i) { size = (size << 32) | BE32(ranges[b + ac + i]); }
                if (size <= UINT64_MAX - base && base <= top_of_ram && *ram_top <= base + size) { available = 1; }
            }
        }
        if (!available) {
            kprintf("[BOOT] Boot modules are outside available guest RAM\n");
            *device_tree = NULL;
            return NULL;
        }
    }
    // Preflight completed without modifying guest memory or descriptors.
    uintptr_t module_top = *ram_top;
    while (standalone_modules) {
        struct StandaloneModule* module = standalone_modules;
        module_top = (module_top - module->size) & ~(uintptr_t)4095;
        memcpy((void*)module_top, module->data, module->size);
        uint32_t* reg = dt_find_property(module->node, "reg")->op_value;
        if (module->address_cells == 2) { *reg++ = 0; }
        *reg = BE32((uint32_t)module_top);
        // PC-generated names reserve eight hex digits for the module address.
        char* name = module->node->on_name;
        if (strlen(name) == 15 && !strncmp(name, "module@", 7)) {
            for (unsigned i = 0; i < 8; ++i) { name[7 + i] = "0123456789abcdef"[(module_top >> (28 - 4 * i)) & 15]; }
        }
        standalone_modules = module->next;
        tlsf_free(tlsf, module->data);
        tlsf_free(tlsf, module);
    }
    void *image_start, *image_end;
    of_node_t* memory = dt_find_node("/memory");
    of_property_t* reg = dt_find_property(memory, "reg");
    uint32_t size = 0, offset = 0;
    struct fdt_header* built = reg ? dt_flatten(&size, reg, &offset) : NULL;
    if (!built) {
        kprintf("[BOOT] Cannot flatten standalone device tree\n");
        tlsf_free(tlsf, initramfs_loc);
        *device_tree = NULL;
        return NULL;
    }

    // dt_flatten emits an empty reservation map. Keep the PC boot tree's
    // reservations and boot CPU, then append the current structure and strings.
    const struct fdt_header* boot = dt_fdt_base();
    uint32_t structure = BE32(boot->off_dt_struct);
    uint32_t start = BE32(built->off_dt_struct);
    uintptr_t total = (uintptr_t)structure + size - start;
    uintptr_t space = (total + 4095) & ~(uintptr_t)4095;
    if (total > UINT32_MAX || space > top_of_ram) {
        kprintf("[BOOT] Device tree does not fit guest RAM\n");
        tlsf_free(tlsf, built);
        tlsf_free(tlsf, initramfs_loc);
        *device_tree = NULL;
        return NULL;
    }

    top_of_ram -= space;
    struct fdt_header* fdt = (void*)top_of_ram;
    memcpy(fdt, boot, structure);
    memcpy((uint8_t*)fdt + structure, (const uint8_t*)built + start, size - start);
    fdt->totalsize = BE32((uint32_t)total);
    fdt->off_dt_strings = BE32(structure + BE32(built->off_dt_strings) - start);
    fdt->size_dt_struct = built->size_dt_struct;
    fdt->size_dt_strings = built->size_dt_strings;
    *memory_offset = structure + offset - start;
    tlsf_free(tlsf, built);

    image_start = initramfs_loc;
    image_end = (void*)((intptr_t)initramfs_loc + initramfs_size);
    uint32_t magic = BE32(*(uint32_t*)image_start);
    void *ptr = NULL;

    if (magic == 0x3f3)
    {
        kprintf("[BOOT] Loading HUNK executable from %p-%p\n", image_start, image_end);
        int sz = GetHunkFileSize(image_start);
        top_of_ram -= sz;
        top_of_ram &= ~0x1fffff;
        top_of_ram -= 8;

        void *hunks = LoadHunkFile(image_start, (void*)top_of_ram, NULL);
        (void)hunks;
        ptr = (void *)((intptr_t)hunks + 4);
    }
    else if (magic == 0x7f454c46)
    {
        uint32_t rw, ro;
        if (GetElfSize(image_start, &rw, &ro))
        {
            rw = (rw + 4095) & ~4095;
            ro = (ro + 4095) & ~4095;

            top_of_ram -= rw + ro;
            top_of_ram &= ~0x1fffff;

            kprintf("[BOOT] Loading ELF executable from %p-%p to %p\n", image_start, image_end, top_of_ram);
            ptr = LoadELFFile(image_start, (void*)top_of_ram);
        }
    }

    /* Fixup local device tree to exclude memory regions which souldn't be there */
    uint32_t* range = (uint32_t*)((uint8_t*)fdt + *memory_offset);
    int size_cells = dt_get_property_value_u32(memory, "#size-cells", 1, TRUE);
    int address_cells = dt_get_property_value_u32(memory, "#address-cells", 1, TRUE);
    int block_size = (size_cells + address_cells);
    int block_count = reg->op_length / (4 * block_size);

    kprintf("[BOOT] Adjusting memory blocks\n");
    for (int b = 0; b < block_count; b++)
    {
        uintptr_t base = 0;
        uintptr_t size = 0;

        for (int j=0; j < address_cells; j++)
        {
            base = (base << 32) | BE32(range[b * block_size + j]);
        }
        for (int j=0; j < size_cells; j++)
        {
            size = (size << 32) | BE32(range[b * block_size + address_cells + j]);
        }

        kprintf("[BOOT]   %p - %p ", base, base + size - 1);

        if (base + size < top_of_ram)
        {
            kprintf("OK\n");
        }
        else if (base < top_of_ram)
        {
            if (base + size <= top_of_ram)
            {
                kprintf("OK\n");
            }
            else
            {
                size = top_of_ram - base;
                kprintf("Trimming to %p - %p\n", base, base + size - 1);

                for (int j=size_cells-1; j >= 0; j--)
                {
                    range[b * block_size + address_cells + j] = BE32((uint32_t)size);
                    size >>= 32;
                }
            }
        }
        else
        {
            kprintf("Out of range. Removing\n");
            for (int j=0; j < size_cells + address_cells; j++)
            {
                range[b*block_size + j] = 0;
            }
        }
    }

    tlsf_free(tlsf, initramfs_loc);

    *ram_top = top_of_ram;
    *device_tree = fdt;
    return ptr;
}
#endif
