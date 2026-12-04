/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__

#include "PPC.h"
#include "config.h"
#include "support.h"
#include "tlsf.h"

namespace Emu68::PPC {

extern TLSF jit_ppc;

void InitContext(struct PPCState *ppc)
{
    /* Init PPCState */
    bzero(ppc, sizeof(*ppc));

    /* Init FPR with NAN */
    for (int fp=0; fp < 32; fp++) {
        ppc->FPR_u64[fp] = BE64(0x7fffffffffffffffULL);
    }

    ppc->MSR = BE32(MSR_IP | MSR_RI);

    ppc->JIT_CACHE_TOTAL = BE32(jit_ppc.total_size());
    ppc->JIT_CACHE_FREE = BE32(jit_ppc.free_size());
    ppc->JIT_UNIT_COUNT = 0;
    ppc->JIT_CONTROL = 0;
    ppc->JIT_CONTROL |= BE32((EMU68_M68K_INSN_DEPTH & JCCB_INSN_DEPTH_MASK) << JCCB_INSN_DEPTH);
    ppc->JIT_CONTROL |= BE32((EMU68_BRANCH_INLINE_DISTANCE & JCCB_INLINE_RANGE_MASK) << JCCB_INLINE_RANGE);
    ppc->JIT_CONTROL |= BE32((EMU68_MAX_LOOP_COUNT & JCCB_LOOP_COUNT_MASK) << JCCB_LOOP_COUNT);
    ppc->JIT_CONTROL2 = 0;

    /* Start at reset vector */
    ppc->PC = BE32(0xfff00100);
}

void PrintContext(struct PPCState *ppc)
{
    kprintf("[PPC] PPC Context: ");

    for (int i=0; i < 32; i++) {
        if (i % 4 == 0)
            kprintf("\n[PPC] ");
        kprintf("   r%02d = 0x%08x", i, BE32(ppc->GPR[i]));
    }
    kprintf("\n[PPC]\n[PPC] ");

    kprintf("   PC = 0x%08x     LR = 0x%08x ", BE32(ppc->PC), BE32(ppc->LR));
    kprintf("\n[PPC] ");
    kprintf("   CR = 0x%08x    CTR = 0x%08x   XER = 0x%08x\n", BE32(ppc->CR), BE32(ppc->CTR), BE32(ppc->XER));

    kprintf("[PPC]\n[PPC] ");

    for (int i=0; i < 32; i++) {
        union {
            double d;
            uint64_t u64;
        } u;
        if ((i != 0) && ((i & 1) == 0))
            kprintf("\n[PPC] ");
        u.u64 = BE64(ppc->FPR_u64[i]);
        kprintf("   fr%02d = %08x%08x (%f)", i, (uint32_t)(u.u64 >> 32), (uint32_t)u.u64, u.d);
    }
    kprintf("\n[PPC]\n[PPC]    SRR0 = 0x%08x   SRR1 = 0x%08x   MSR = 0x%08x\n", BE32(ppc->SRR0), BE32(ppc->SRR1), BE32(ppc->MSR));
    kprintf("[PPC]    SPRG = { 0x%08x, 0x%08x, 0x%08x, 0x%08x,\n", BE32(ppc->SPRG[0]), BE32(ppc->SPRG[1]), BE32(ppc->SPRG[2]), BE32(ppc->SPRG[3]));
    kprintf("[PPC]             0x%08x, 0x%08x, 0x%08x, 0x%08x }\n", BE32(ppc->SPRG[4]), BE32(ppc->SPRG[5]), BE32(ppc->SPRG[6]), BE32(ppc->SPRG[7]));
}

} // namespace Emu68::PPC
