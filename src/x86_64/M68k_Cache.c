/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "emu68/x86_64/M68k_Cache.h"

#include "M68k.h"
#include "cache.h"
#include "support.h"
#include "tlsf.h"

extern struct List LRU;
extern struct M68KState* __m68k_state;
uint32_t m68k_last_pc = UINT32_MAX;

// Keep the original check_cacr transition history, cache order and accounting.
// Explicit native arguments replace the AArch64 resident context registers.
__attribute__((noinline)) void check_cacr(struct M68KState* state, uint32_t* last_pc)
{
    static uint32_t old_cacr;
    uint32_t cacr = BE32(state->CACR);
    uint32_t change = old_cacr ^ cacr;
    old_cacr = cacr;

    // The initial CACR can come from boot configuration. Break links on
    // every explicit write, independently of the cache flush history.
    ++state->JIT_EPOCH;

    if ((change & CACR_IE) && (cacr & CACR_IE) == 0) {
        struct Node* n;
        struct Node* keep = NULL;
        uintptr_t ret = (uintptr_t)__builtin_return_address(0);

        while ((n = REMTAIL(&LRU))) {
            struct M68KTranslationUnit* unit = (void*)((char*)n - offsetof(struct M68KTranslationUnit, mt_LRUNode));
            uintptr_t start = (uintptr_t)unit->mt_HostEntryPoint;

            // Retain exactly the unit which disabled the instruction cache.
            // Instruction count cannot describe a variable-length code span.
            if (ret >= start && ret - start < unit->mt_CodeSize) {
                keep = n;
            } else {
                REMOVE(&unit->mt_HashNode);
                tlsf_free(jit_tlsf, unit);
                state->JIT_UNIT_COUNT = BE32(BE32(state->JIT_UNIT_COUNT) - 1);
            }
        }

        state->JIT_CACHE_FREE = BE32(tlsf_get_free_size(jit_tlsf));
        *last_pc = UINT32_MAX;
        LRU_InvalidateAll();
        if (keep != NULL) { ADDTAIL(&LRU, keep); }
    }
}

void invalidate_instruction_cache(void)
{
    cache_invalidate_all(ICACHE);
    m68k_last_pc = UINT32_MAX;
    LRU_InvalidateAll();
    ++EPOCH;
    ++__m68k_state->JIT_EPOCH;
}
