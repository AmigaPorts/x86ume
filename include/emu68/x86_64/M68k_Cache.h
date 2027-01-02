/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>
#include <emu68/m68k/translation_unit.h>

#ifdef __cplusplus
extern "C" {
#endif

struct M68KState;

// Native storage for the original execution loop's CTX_LAST_PC value.
extern uint32_t m68k_last_pc;
extern uint32_t EPOCH;

#define M68K_JIT_EXEC_ALIAS UINT64_C(0x1000000000)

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
// to retain, using mt_CodeSize bytes starting at mt_HostEntryPoint.
void check_cacr(struct M68KState* state, uint32_t* last_pc);

#ifdef __cplusplus
}
#endif
