/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include "emu68/x86_64/M68k_TranslatorContext.hpp"

#include "RegisterAllocator.h"
#include "cache.h"
#include "config.h"

using Emu68::M68k::M68kTranslatorContext;
using namespace Emu68::X86_64;

extern "C" { extern struct M68KState* __m68k_state; }

uint32_t EMIT_BRA(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    auto* relative = ctx->tc_M68kCodePtr;
    int8_t pc_offset = 2;
    EMIT_GetOffsetPC(ctx, &pc_offset);
    EMIT_ResetOffsetPC(ctx);

    unsigned extension_size = 0;
    int32_t displacement;
    if (!(opcode & 0xff)) {
        extension_size = 2;
        displacement = static_cast<int16_t>(cache_read_16(ICACHE,
            reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr++)));
    } else if ((opcode & 0xff) == 0xff) {
        extension_size = 4;
        displacement = static_cast<int32_t>(cache_read_32(ICACHE,
            reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)));
        ctx->tc_M68kCodePtr += 2;
    } else { displacement = static_cast<int8_t>(opcode); }

    if (opcode & 0x100) {
        Register sp = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 15));
        // Save the sequential return address before replacing PC with the target.
        tc.pushReturnPC(sp, pc_offset + static_cast<int>(extension_size));
    }

    // Guest PC arithmetic wraps at 32 bits, including long displacements.
    int32_t offset = static_cast<uint32_t>(displacement) + static_cast<uint32_t>(pc_offset);
    if (offset) {
        e.address(Width::LONG, M68kTranslatorContext::NATIVE_PC,
            Address(M68kTranslatorContext::NATIVE_PC, offset));
    }

    int32_t inline_range = (BE32(__m68k_state->JIT_CONTROL) >> JCCB_INLINE_RANGE) &
        JCCB_INLINE_RANGE_MASK;
    uintptr_t target = reinterpret_cast<uintptr_t>(relative) + displacement;
    if (reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr) >= 0x00f00000 &&
        displacement >= -inline_range && displacement <= inline_range) {
        if (opcode & 0x100) { M68K_PushReturnAddress(ctx->tc_M68kCodePtr); }
        ctx->tc_M68kCodePtr = reinterpret_cast<uint16_t*>(target);
    } else {
        tc.stop_translation = true;
        tc.stop_target = static_cast<uint32_t>(target);
    }
    return 1;
}

uint32_t EMIT_BSR(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_BRA")));

static uint32_t emitBranch(struct TranslatorContext* ctx, uint16_t opcode, uint8_t flag)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uintptr_t relative = reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr);
    int8_t pc_offset = 2;
    EMIT_GetOffsetPC(ctx, &pc_offset);
    EMIT_ResetOffsetPC(ctx);

    unsigned extension_size = 0;
    int32_t displacement;
    if (!(opcode & 0xff)) {
        extension_size = 2;
        displacement = static_cast<int16_t>(cache_read_16(ICACHE,
            reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr++)));
    } else if ((opcode & 0xff) == 0xff) {
        extension_size = 4;
        displacement = static_cast<int32_t>(cache_read_32(ICACHE,
            reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)));
        ctx->tc_M68kCodePtr += 2;
    } else { displacement = static_cast<int8_t>(opcode); }

    intptr_t target = relative + displacement;
    intptr_t following = reinterpret_cast<intptr_t>(ctx->tc_M68kCodePtr);
    if (flag && following > reinterpret_cast<intptr_t>(tc.result.high)) {
        // A fused backward branch skips the builder's intermediate PC update.
        // Keep its opcode and displacement inside the verified guest range.
        tc.result.high = ctx->tc_M68kCodePtr;
    }
#if EMU68_DEF_BRANCH_AUTO
    bool take_branch = target < following && following - target < EMU68_DEF_BRANCH_AUTO_RANGE;
#else
    bool take_branch = EMU68_DEF_BRANCH_TAKEN;
#endif
    uint8_t condition = ((opcode >> 8) & 15) ^ (take_branch ? 1 : 0);
    Condition native_condition;
    if (flag == SR_C) {
        native_condition = condition == M_CC_CS ? BELOW : ABOVE_EQUAL;
    } else if (flag == SR_Z) {
        native_condition = condition == M_CC_EQ ? EQUAL : NOT_EQUAL;
    } else if (flag == SR_N) {
        native_condition = condition == M_CC_MI ? SIGN : NOT_SIGN;
    } else if (flag == SR_V) {
        native_condition = condition == M_CC_VS ? OVERFLOW : NO_OVERFLOW;
    } else {
        native_condition = static_cast<Condition>(EMIT_TestCondition(ctx, condition));
    }
    auto branch = e.jump(native_condition);
    auto materializeFlag = [&](bool set) {
        e.arithmeticImmediate(set ? Arithmetic::OR : Arithmetic::AND, Width::LONG, tc.cc.reg,
            set ? uint32_t(flag) : ~uint32_t(flag));
        host_flags = 0;
    };
    // Each fused condition pair uses the odd code when the guest flag is set.
    bool exit_flag = condition & 1;
    if (flag) { materializeFlag(!exit_flag); }
    int32_t taken_offset = static_cast<uint32_t>(pc_offset) + static_cast<uint32_t>(displacement);
    int32_t following_offset = pc_offset + static_cast<int>(extension_size);
    int32_t main_offset = take_branch ? taken_offset : following_offset;
    int32_t exit_offset = take_branch ? following_offset : taken_offset;
    if (main_offset) { e.address(Width::LONG, M68kTranslatorContext::NATIVE_PC,
        Address(M68kTranslatorContext::NATIVE_PC, main_offset)); }
    if (take_branch) { ctx->tc_M68kCodePtr = reinterpret_cast<uint16_t*>(target); }

    auto saved = tc.save();
    auto start = e.position();
    if (flag) { materializeFlag(exit_flag); }
    // The side branch skips the main-path PC update. Its offset is relative
    // to the same PC as at the condition, and includes the current instruction.
    if (exit_offset) { e.address(Width::LONG, M68kTranslatorContext::NATIVE_PC,
        Address(M68kTranslatorContext::NATIVE_PC, exit_offset)); }
    auto loop = tc.localExit(flag ? 2 : 1, reinterpret_cast<uint16_t*>(take_branch ? following : target));
    tc.restore(saved, true);
    tc.pending_exit = {start.offset, e.size(), branch, true};
    tc.pending_exit.instruction_count = e.instructionCount() - start.instruction_count;
    tc.pending_exit.loop = loop;
    return 1;
}

uint32_t EMIT_Bcc(struct TranslatorContext* ctx, uint16_t opcode)
{
    return emitBranch(ctx, opcode, 0);
}

uint32_t M68kTranslatorContext::branchOnFlag(uint16_t opcode, unsigned ext_words, uint8_t flag)
{
    EMIT_AdvancePC(this, 2 * (ext_words + 1));
    tc_M68kCodePtr += ext_words + 1;
    return 1 + emitBranch(this, opcode, flag);
}
