/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "M68k.h"
#include "support.h"
#include "cmdline.h"
#include "config.h"
#include "devicetree.h"
#include "mmu.h"
#include "tlsf.h"

extern struct M68KState *__m68k_state;
extern uint16_t *framebuffer;
extern uint32_t pitch;
extern uint32_t fb_width;
extern uint32_t fb_height;

void M68K_InitContext(struct M68KState *m68k, void *addr, void *fdt)
{
    bzero(m68k, sizeof(*m68k));
    //bzero((void *)4, 1020);

    extern uint32_t EPOCH;

    EPOCH = 0;

    __m68k_state = m68k;

    //*(uint32_t*)4 = 0;

    for (int fp=0; fp < 8; fp++) {
        m68k->FP[fp].u64 = BE64(0x7fffffffffffffffULL);
    }

#ifdef PISTORM_ANY_MODEL
    (void)fdt;

    m68k->ISP.u32 = *((uint32_t*)addr);
    m68k->PC = *((uint32_t*)addr+1);
    m68k->SR = BE16(SR_S | SR_IPL);
    m68k->FPCR = 0;
    m68k->JIT_CACHE_TOTAL = BE32(tlsf_get_total_size(jit_tlsf));
    m68k->JIT_CACHE_FREE = BE32(tlsf_get_free_size(jit_tlsf));
    m68k->JIT_UNIT_COUNT = 0;
    m68k->JIT_SOFTFLUSH_THRESH = BE32(EMU68_WEAK_CFLUSH_LIMIT);
    m68k->JIT_CONTROL = BE32(EMU68_WEAK_CFLUSH ? JCCF_SOFT : 0);
    m68k->JIT_CONTROL |= BE32((emu68_icnt & JCCB_INSN_DEPTH_MASK) << JCCB_INSN_DEPTH);
    m68k->JIT_CONTROL |= BE32((emu68_irng & JCCB_INLINE_RANGE_MASK) << JCCB_INLINE_RANGE);
    m68k->JIT_CONTROL |= BE32((EMU68_MAX_LOOP_COUNT & JCCB_LOOP_COUNT_MASK) << JCCB_LOOP_COUNT);
    m68k->JIT_CONTROL2 = BE32(chip_slowdown ? JC2F_CHIP_SLOWDOWN : 0);
    m68k->JIT_CONTROL2 |= BE32(dbf_slowdown ? JC2F_DBF_SLOWDOWN : 0);
    m68k->JIT_CONTROL2 |= BE32((emu68_ccrd  << JC2B_CCR_SCAN_DEPTH));
    m68k->JIT_CONTROL2 |= BE32(((cs_dist - 1) << JC2B_CHIP_SLOWDOWN_RATIO));
    m68k->JIT_CONTROL2 |= BE32(blitwait ? JC2F_BLITWAIT : 0);
#else
#ifdef FORCE_ROM_BOOT
    // Standalone ROM loading enters with no executable address.
    if (!addr) {
        const uint32_t *vectors = (const uint32_t *)0xf80000;
        m68k->ISP.u32 = vectors[0];
        m68k->PC = vectors[1];
    } else {
#endif
    m68k->D[0].u32 = BE32((uint32_t)pitch);
    m68k->D[1].u32 = BE32((uint32_t)fb_width);
    m68k->D[2].u32 = BE32((uint32_t)fb_height);
    m68k->A[0].u32 = BE32((uint32_t)(intptr_t)framebuffer);

    m68k->A[6].u32 = BE32((intptr_t)fdt);
    m68k->ISP.u32 = BE32(((intptr_t)addr - 4096)& 0xfffff000);
    m68k->PC = BE32((intptr_t)addr);
    m68k->ISP.u32 = BE32(BE32(m68k->ISP.u32) - 4);
#ifdef FORCE_ROM_BOOT
    }
#endif
    m68k->SR = BE16(SR_S | SR_IPL);
    m68k->FPCR = 0;
    m68k->JIT_CACHE_TOTAL = BE32(tlsf_get_total_size(jit_tlsf));
    m68k->JIT_CACHE_FREE = BE32(tlsf_get_free_size(jit_tlsf));
    m68k->JIT_UNIT_COUNT = 0;
    m68k->JIT_SOFTFLUSH_THRESH = BE32(EMU68_WEAK_CFLUSH_LIMIT);
    m68k->JIT_CONTROL = BE32(EMU68_WEAK_CFLUSH ? JCCF_SOFT : 0);
    m68k->JIT_CONTROL |= BE32((emu68_icnt & JCCB_INSN_DEPTH_MASK) << JCCB_INSN_DEPTH);
    m68k->JIT_CONTROL |= BE32((emu68_irng & JCCB_INLINE_RANGE_MASK) << JCCB_INLINE_RANGE);
    m68k->JIT_CONTROL |= BE32((EMU68_MAX_LOOP_COUNT & JCCB_LOOP_COUNT_MASK) << JCCB_LOOP_COUNT);
    m68k->JIT_CONTROL2 = BE32((emu68_ccrd << JC2B_CCR_SCAN_DEPTH));
#ifdef FORCE_ROM_BOOT
    // A ROM reset does not push a standalone program's return address.
    if (addr) {
#endif
    *(uint32_t *)(intptr_t)(BE32(m68k->ISP.u32)) = 0;
#ifdef FORCE_ROM_BOOT
    }
#endif
#endif
    of_node_t *node = dt_find_node("/chosen");
    if (node)
    {
        of_property_t * prop = dt_find_property(node, "bootargs");
        if (prop)
        {
            if (strstr(prop->op_value, "enable_cache"))
                m68k->CACR = BE32(0x80008000);

#ifdef PISTORM_ANY_MODEL
            if (strstr(prop->op_value, "enable_c0_slow"))
                mmu_map(0xC00000, 0xC00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
            if (strstr(prop->op_value, "enable_c8_slow"))
                mmu_map(0xC80000, 0xC80000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
            if (strstr(prop->op_value, "enable_d0_slow"))
                mmu_map(0xd00000, 0xd00000, 524288, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);

            extern uint32_t swap_df0_with_dfx;
            extern uint32_t move_slow_to_chip;

            if (strstr(prop->op_value, "swap_df0_with_df1"))
                swap_df0_with_dfx = 1;
            if (strstr(prop->op_value, "swap_df0_with_df2"))
                swap_df0_with_dfx = 2;
            if (strstr(prop->op_value, "swap_df0_with_df3"))
                swap_df0_with_dfx = 3;

            if (strstr(prop->op_value, "move_slow_to_chip"))
                move_slow_to_chip = 1;
#endif
        }
    }
}

void M68K_PrintContext(struct M68KState *m68k)
{
    kprintf("[JIT] M68K Context:\n[JIT] ");

    for (int i=0; i < 8; i++) {
        if (i==4)
            kprintf("\n[JIT] ");
        kprintf("    D%d = 0x%08x", i, BE32(m68k->D[i].u32));
    }
    kprintf("\n[JIT] ");

    for (int i=0; i < 8; i++) {
        if (i==4)
            kprintf("\n[JIT] ");
        kprintf("    A%d = 0x%08x", i, BE32(m68k->A[i].u32));
    }
    kprintf("\n[JIT] ");

    kprintf("    PC = 0x%08x    SR = ", BE32((int)m68k->PC));
    uint16_t sr = BE16(m68k->SR);

    kprintf("T%d|", sr >> 14);

    if (sr & SR_S)
        kprintf("S");
    else
        kprintf(".");

    if (sr & SR_M)
        kprintf("M|");
    else
        kprintf(".|");

    kprintf("IPM%d|", (sr >> 8) & 7);

    if (sr & SR_X)
        kprintf("X");
    else
        kprintf(".");

    if (sr & SR_N)
        kprintf("N");
    else
        kprintf(".");

    if (sr & SR_Z)
        kprintf("Z");
    else
        kprintf(".");

    if (sr & SR_V)
        kprintf("V");
    else
        kprintf(".");

    if (sr & SR_C)
        kprintf("C");
    else
        kprintf(".");

    kprintf("\n[JIT]     CACR=0x%08x    VBR= 0x%08x", BE32(m68k->CACR), BE32(m68k->VBR));
    kprintf("\n[JIT]     USP= 0x%08x    MSP= 0x%08x    ISP= 0x%08x\n[JIT] ", BE32(m68k->USP.u32), BE32(m68k->MSP.u32), BE32(m68k->ISP.u32));

    for (int i=0; i < 8; i++) {
        union {
            double d;
            uint64_t u64;
        } u;
        if ((i != 0) && ((i & 1) == 0))
            kprintf("\n[JIT] ");
        u.u64 = BE64(m68k->FP[i].u64);
        kprintf("    FP%d = %08x%08x (%f)", i, (uint32_t)(u.u64 >> 32), (uint32_t)u.u64, u.d);
    }
    kprintf("\n[JIT] ");

    kprintf("    FPSR=0x%08x    FPIAR=0x%08x   FPCR=0x%04x\n", BE32(m68k->FPSR), BE32(m68k->FPIAR), BE16(m68k->FPCR));

    kprintf("[JIT]     INSN_COUNT = 0x%016lx\n", m68k->INSN_COUNT);
    kprintf("[JIT]     JITCTRL = %08x   JITCTRL2 = %08x\n", BE32(m68k->JIT_CONTROL), BE32(m68k->JIT_CONTROL2));
}
