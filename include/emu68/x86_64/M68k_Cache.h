/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct M68KState;

// Native storage for the original execution loop's CTX_LAST_PC value.
extern uint32_t m68k_last_pc;
extern uint32_t EPOCH;

#define M68K_JIT_EXEC_ALIAS UINT64_C(0x1000000000)

// Exits return the executable alias of this inline slot, or zero. The slot
// can be unaligned because the native instruction stream is byte-aligned.
struct M68kChainSlot {
    uint64_t entry;
    uint64_t epoch;
    // Guard the destination when the guest PC came from the stack.
    uint32_t pc;
} __attribute__((packed, may_alias));

// Original optional debug_cnt counters, in host byte order. Bit 0 counts
// instruction-dispatch groups (a peephole group counts once); bit 1 counts
// unit entries, including internal returns to the prologue. Both wrap at
// 32 bits, start at boot-time zero, and belong only to the M68k CPU. They are
// independent of the guest INSN_COUNT and survive cache initialization/flush.
extern uint32_t m68k_debug_instructions;
extern uint32_t m68k_debug_blocks;

// Original whole-ICACHE invalidation, last-PC reset and epoch transition.
// Units remain allocated, so the current native epilogue can finish in place.
void invalidate_instruction_cache(void);

// Native counterpart of the original LINE4 CACR runtime. Call directly from
// the translated unit after storing CACR in the big-endian guest context.
// last_pc addresses the execution loop's previous-PC cache. Only an IE falling
// edge flushes the cache and resets it. The return address identifies the unit
// to retain, using mt_CodeSize bytes starting at mt_ARMEntryPoint.
void check_cacr(struct M68KState* state, uint32_t* last_pc);

#ifdef __cplusplus
}
#endif
