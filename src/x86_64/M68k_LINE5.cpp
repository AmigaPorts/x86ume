/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include "emu68/x86_64/M68k_TranslatorContext.hpp"

#include "emu68/x86_64/M68k_CC.hpp"
#include "RegisterAllocator.h"
#include "cache.h"

using Emu68::M68k::M68kTranslatorContext;
using namespace Emu68::X86_64;

extern "C" { extern struct M68KState* __m68k_state; }

uint32_t EMIT_DBcc(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uint8_t condition = (opcode >> 8) & 15;
    uintptr_t relative = reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr);
    int16_t displacement = cache_read_16(ICACHE, relative);
    ++ctx->tc_M68kCodePtr;
    if (condition == M_CC_T) {
        EMIT_AdvancePC(ctx, 4);
        return 1;
    }

    Register counter = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
    bool slowdown = BE32(__m68k_state->JIT_CONTROL2) & JC2F_DBF_SLOWDOWN;
    if (slowdown && condition == M_CC_F && displacement == -2 &&
        reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr) < 0x200000) {
        // Retain the original three guest-memory reads for a chip-memory
        // DBF busy loop. No host flags are changed by these loads.
        Register address = static_cast<Register>(RA_AllocARMRegister(ctx));
        Register value = static_cast<Register>(RA_AllocARMRegister(ctx));
        e.mov32(address, uint32_t(0));
        e.load8(value, address);
        e.load8(value, address);
        e.load8(value, address);
        RA_FreeARMRegister(ctx, value);
        RA_FreeARMRegister(ctx, address);
    }

    int8_t pc_offset = 0;
    EMIT_GetOffsetPC(ctx, &pc_offset);
    EMIT_ResetOffsetPC(ctx);
    Fixup condition_exit{};
    if (condition != M_CC_F) {
        condition_exit = e.jump(static_cast<Condition>(EMIT_TestCondition(ctx, condition)));
    }
    // Word SUB retains Dn's upper half. Borrow identifies precisely the
    // 0 -> 0xffff transition, without confusing other negative word results.
    e.arithmeticImmediate(Arithmetic::SUB, Width::WORD, counter, 1);
    auto counter_exit = e.jump(BELOW);
    host_flags = 0;
    int32_t target_offset = pc_offset + 2 + displacement;
    if (target_offset) { e.address(Width::LONG, M68kTranslatorContext::NATIVE_PC,
        Address(M68kTranslatorContext::NATIVE_PC, target_offset)); }
    uint16_t* following = ctx->tc_M68kCodePtr;
    ctx->tc_M68kCodePtr = reinterpret_cast<uint16_t*>(relative + displacement);

    auto saved = tc.save();
    auto start = e.position();
    // Match the original unsigned 12-bit exit immediate for a negative
    // deferred PC as well; the loop target still uses its signed offset.
    unsigned exit_offset = (pc_offset + 4) & 0xfff;
    if (exit_offset) { e.address(Width::LONG, M68kTranslatorContext::NATIVE_PC,
        Address(M68kTranslatorContext::NATIVE_PC, exit_offset)); }
    auto loop = tc.localExit(1, following);
    tc.restore(saved, true);
    tc.pending_exit = {start.offset, e.size(), counter_exit, true, condition_exit, condition != M_CC_F};
    tc.pending_exit.instruction_count = e.instructionCount() - start.instruction_count;
    tc.pending_exit.loop = loop;
    tc.soft_break = slowdown || reinterpret_cast<uintptr_t>(ctx->tc_M68kCodeStart) >
        reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr);
    return 1;
}

uint32_t EMIT_TRAPcc(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint32_t source = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr - 1));
    uint8_t condition = (opcode >> 8) & 15;
    uint8_t ext_words;
    // Only these three opmodes reach this handler through the original table.
    switch (opcode & 7) {
        case 4: ext_words = 0; break;
        case 2: ext_words = 1; break;
        case 3: ext_words = 2; break;
        default: e.invalidate(); return 1;
    }
    ctx->tc_M68kCodePtr += ext_words;
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    EMIT_FlushPC(ctx);
    if (condition == M_CC_T) {
        EMIT_Exception(ctx, VECTOR_TRAPcc, 2, source);
        tc.stop_translation = true;
    } else if (condition != M_CC_F) {
        Condition inverse = static_cast<Condition>(EMIT_TestCondition(ctx, condition) ^ 1);
        auto continuation = e.jump(inverse);
        auto saved = tc.save();
        EMIT_Exception(ctx, VECTOR_TRAPcc, 2, source);
        tc.conditionalExit(1);
        tc.restore(saved, true);
        e.bind(continuation, e.size());
    }
    return 1;
}

uint32_t EMIT_Scc(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t condition = (opcode >> 8) & 15;
    uint8_t ext_words = 0;
    unsigned mode = (opcode >> 3) & 7;
    bool constant = condition == M_CC_T || condition == M_CC_F;
    if (constant && mode >= 2 && mode <= 4) {
        unsigned guest = opcode & 7;
        Register base = tc.gpr.mapGPRForRead(8 + guest);
        int step = guest == 7 ? 2 : 1;
        // Encode the byte in the store and retain the EA helper's pointer
        // width and update order, without allocating a value register.
        e.storeImmediate(Width::BYTE, Address(base, mode == 4 ? -step : 0), condition == M_CC_T ? 0xff : 0);
        if (mode != 2) {
            tc.gpr.setDirtyGPR(8 + guest);
            e.address(Width::QUAD, base, Address(base, mode == 4 ? -step : step));
        }
    } else {
        bool direct = mode == 0;
        uint8_t value = direct ? RA_MapM68kRegisterForWrite(ctx, opcode & 7) : RA_AllocARMRegister(ctx);
        Register dest = static_cast<Register>(value);
        if (constant) {
            // A byte immediate preserves both the high Dn bits and native flags.
            e.mov8(dest, condition == M_CC_T ? 0xff : 0);
        } else {
            Condition native = static_cast<Condition>(EMIT_TestCondition(ctx, condition));
            e.set8(dest, native);
            e.negate(Width::BYTE, dest);
            host_flags = 0;
        }
        if (!direct) { EMIT_StoreToEffectiveAddress(ctx, 1, &value, opcode & 0x3f, &ext_words, 0); }
        RA_FreeARMRegister(ctx, value);
    }
    ctx->tc_M68kCodePtr += ext_words;
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    return 1;
}

static uint32_t emitQuick(struct TranslatorContext* ctx, uint16_t opcode, Arithmetic operation)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t update_mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned data = (opcode >> 9) & 7;
    if (!data) { data = 8; }
    unsigned size = 1u << ((opcode >> 6) & 3);
    Width width = static_cast<Width>(size);
    unsigned mode = (opcode >> 3) & 7;
    uint8_t ext_words = 0;
    if (mode == 1) {
        // Both word and long forms update the whole address without flags.
        Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 8 + (opcode & 7)));
        int offset = operation == Arithmetic::SUB ? -static_cast<int>(data) : static_cast<int>(data);
        e.address(Width::LONG, dest, Address(dest, offset));
        tc.gpr.noteZeroExtended(dest);
    } else if (mode == 0) {
        Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
        Emu68::M68k::FlagUpdate flags(tc, update_mask, update_mask);
        e.arithmeticImmediate(operation, width, dest, data);
        flags.finish();
        if (width == Width::LONG) {
            tc.gpr.noteZeroExtended(dest);
        }
    } else {
        uint8_t native_base = 0xff;
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words,
            mode != 3 && mode != 4, nullptr);
        Register base = static_cast<Register>(native_base);
        unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
        // Preserve the original native pre/post-indexed pointer updates.
        if (mode == 4) { e.address(Width::QUAD, base, Address(base, -static_cast<int>(step))); }
        if (width == Width::BYTE) {
            // A byte needs no endian conversion. Keep its read/modify/write
            // in one native instruction without allocating an operand register.
            Emu68::M68k::FlagUpdate flags(tc, update_mask, update_mask);
            e.arithmeticMemoryImmediate(operation, width, Address(base), data, false);
            flags.finish();
        } else {
            Register value = tc.gpr.allocGPR();
            e.load(width, value, Address(base));
            if (width == Width::LONG) { e.swap32(value); }
            else {
                e.shift(Shift::ROR, Width::WORD, value, 8);
                host_flags = 0;
            }
            Emu68::M68k::FlagUpdate flags(tc, update_mask, update_mask);
            e.arithmeticImmediate(operation, width, value, data);
            flags.finish();
            if (width == Width::LONG) { e.swap32(value); }
            else {
                e.shift(Shift::ROR, Width::WORD, value, 8);
                host_flags &= ~(SR_C | SR_V);
            }
            e.store(width, value, Address(base));
            tc.gpr.freeGPR(value);
        }
        if (mode == 3) { e.address(Width::QUAD, base, Address(base, step)); }
        if (mode == 3 || mode == 4) { tc.gpr.setDirtyGPR(8 + (opcode & 7)); }
        RA_FreeARMRegister(ctx, native_base);
    }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_ADDQ(struct TranslatorContext* ctx, uint16_t opcode)
{
    return emitQuick(ctx, opcode, Arithmetic::ADD);
}

uint32_t EMIT_SUBQ(struct TranslatorContext* ctx, uint16_t opcode)
{
    return emitQuick(ctx, opcode, Arithmetic::SUB);
}
