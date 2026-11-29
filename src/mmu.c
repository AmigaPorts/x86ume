/*
    Copyright © 2020 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "mmu.h"
#include "support.h"
#include "tlsf.h"
#include "devicetree.h"

struct MemoryBlock *sys_memory;

extern uint32_t vid_memory;
extern uintptr_t vid_base;
extern uintptr_t unicam_base;
extern uintptr_t unicam_size;
extern void* m68k_jit_phys_base;
extern void* ppc_jit_phys_base;

// Reserve the original MMU and JIT pools before building host page tables.
uintptr_t mmuReserveMemory(void)
{
    uintptr_t mmu_ploc = 0;

    of_node_t *e = dt_find_node("/memory");

    if (e)
    {
        of_property_t *p = dt_find_property(e, "reg");
        uint32_t *range = p->op_value;
        int size_cells = dt_get_property_value_u32(e, "#size-cells", 1, TRUE);
        int address_cells = dt_get_property_value_u32(e, "#address-cells", 1, TRUE);
        int block_size = 4 * (size_cells + address_cells);
        int block_count = p->op_length / block_size;

        sys_memory = tlsf_malloc(tlsf, (1 + block_count) * sizeof(struct MemoryBlock));
        for (int block=0; block < block_count; block++)
        {
            int last_block = (block == block_count - 1);
            uintptr_t addr = 0;
            uintptr_t size = 0;
            int update_needed = 0;

            for (int i=0; i < address_cells; i++)
            {
                addr = (addr << 32) | BE32(range[i]);
            }
            for (int i=0; i < size_cells; i++)
            {
                size = (size << 32) | BE32(range[i + address_cells]);
            }

            /* 
                If this is the last block, borrow 2MB from there for initial MMU page pool, then take 
                memory from there for m68k and PPC jit, too.
            */
            if (last_block) {
                of_node_t *e = dt_find_node("/emu68");

                size -= 2*1024*1024;
                update_needed = 1;
                mmu_ploc = addr + size;

                uint32_t m68k_jit_size = dt_get_property_value_u32(e, "m68k-jit-size", 0, FALSE) << 20;
                size -= m68k_jit_size;
                m68k_jit_phys_base = (void *)(addr + size);

                if (dt_find_property(e, "ppc-enable"))
                {
                    uint32_t ppc_jit_size = dt_get_property_value_u32(e, "ppc-jit-size", 0, FALSE) << 20;
                    size -= ppc_jit_size;
                    ppc_jit_phys_base = (void *)(addr + size);
                }
            }

#if defined(__aarch64__)
            // These buffers belong to the Raspberry Pi display/camera hardware.
            // PC framebuffer resources come from firmware or PCI BARs.
            if (vid_memory != 0 && vid_base == 0) {
                if (addr + size <= 0x40000000) {
                    size -= (vid_memory + 2) << 20;
                    vid_base = addr + size + (2 << 20);
                    update_needed = 1;
                }
            }

            if (unicam_size != 0 && unicam_base == 0) {
                if (addr + size <= 0x40000000) {
                    size -= (unicam_size + 0x1fffff) & ~0x1fffff;
                    size -= 2 << 20;
                    unicam_base = addr + size + (2 << 20);
                    update_needed = 1;
                }
            }
#endif

#ifdef PISTORM_ANY_MODEL
            // Adjust base and size of the memory block
            if (addr < 0x01000000) {
                size -= 0x01000000 - addr;
                addr = 0x01000000;

                update_needed = 1;
            }
#endif
            if (update_needed)
            {
                // Put the block back into device tree, this time in updated form
                uint32_t *storage = &range[address_cells];
                uintptr_t tmp = addr;
                for (int i=0; i < address_cells; i++)
                {
                    *--storage = BE32((uint32_t)tmp);
                    tmp >>= 32;
                }

                storage = &range[address_cells + size_cells];
                tmp = size;
                for (int i=0; i < size_cells; i++)
                {
                    *--storage = BE32((uint32_t)tmp);
                    tmp >>= 32;
                }

            }

            sys_memory[block].mb_Base = addr;
            sys_memory[block].mb_Size = size;
            
            range += block_size / 4;
        }

        sys_memory[block_count].mb_Base = 0;
        sys_memory[block_count].mb_Size = 0;
    }

    return mmu_ploc;
}
