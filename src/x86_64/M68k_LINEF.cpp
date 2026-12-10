/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include "emu68/x86_64/M68k_TranslatorContext.hpp"

#include <cpuid.h>

#include "M68k_FPU.h"
#include "emu68/x86_64/M68k_CC.hpp"
#include "RegisterAllocator.h"
#include "cache.h"
#include "config.h"
#include "cmdline.h"
#include "globals.h"
#include "emu68/x86_64/M68k_Cache.h"
#include "support.h"

extern "C" {
#include "../math/libm.h"
}

using Emu68::M68k::M68kTranslatorContext;
using namespace Emu68::X86_64;

uint32_t EMIT_MOVE16(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    Register reg = static_cast<Register>(RA_MapM68kRegister(ctx, 8 + (opcode & 7)));
    Register aligned_reg = static_cast<Register>(RA_AllocARMRegister(ctx));
    VectorRegister buffer = tc.fpr.allocFPRegister();
    e.mov32(aligned_reg, reg);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, aligned_reg, ~15u);
    // Alignment changes native flags, while the canonical guest CCR stays valid.
    host_flags = 0;

    if (opcode & 0x20) {
        uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
        unsigned dest_guest = 8 + ((extension >> 12) & 7);
        Register dest = static_cast<Register>(RA_MapM68kRegister(ctx, dest_guest));
        Register aligned_dest = aligned_reg;
        if (dest != reg) {
            aligned_dest = static_cast<Register>(RA_AllocARMRegister(ctx));
            e.mov32(aligned_dest, dest);
            e.arithmeticImmediate(Arithmetic::AND, Width::LONG, aligned_dest, ~15u);
        }
        e.loadVector(buffer, aligned_reg);
        e.address(Width::LONG, reg, Address(reg, 16));
        e.storeVector(buffer, aligned_dest);
        // As in the original handler, a shared An is incremented only once.
        if (dest != reg) {
            e.address(Width::LONG, dest, Address(dest, 16));
            RA_FreeARMRegister(ctx, aligned_dest);
        }
        RA_SetDirtyM68kRegister(ctx, dest_guest);
        RA_SetDirtyM68kRegister(ctx, 8 + (opcode & 7));
        ++ctx->tc_M68kCodePtr;
        EMIT_AdvancePC(ctx, 4);
    } else {
        uint32_t address = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
        address = (address << 16) | cache_read_16(ICACHE,
            reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + 1));
        Register aligned_mem = static_cast<Register>(RA_AllocARMRegister(ctx));
        e.mov32(aligned_mem, address & ~15u);
        e.loadVector(buffer, opcode & 8 ? aligned_mem : aligned_reg);
        e.storeVector(buffer, opcode & 8 ? aligned_reg : aligned_mem);
        if (!(opcode & 0x10)) {
            e.address(Width::LONG, reg, Address(reg, 16));
            RA_SetDirtyM68kRegister(ctx, 8 + (opcode & 7));
        }
        RA_FreeARMRegister(ctx, aligned_mem);
        ctx->tc_M68kCodePtr += 2;
        EMIT_AdvancePC(ctx, 6);
    }
    tc.fpr.freeFPRegister(buffer);
    RA_FreeARMRegister(ctx, aligned_reg);
    return 1;
}

uint32_t EMIT_FScc(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    static int shown = 0;
    if (!shown) {
        kprintf("FScc\n");
        shown = 1;
    }
    uint8_t predicate = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)) & 15;
    uint8_t ext_words = 1;
    bool direct = (opcode & 0x38) == 0;
    uint8_t value = direct ? RA_MapM68kRegisterForWrite(ctx, opcode & 7) : RA_AllocARMRegister(ctx);
    Register dest = static_cast<Register>(value);
    // The original FScc ignores the signaling bits and does not change FPSR.
    // Materialize the byte before computing the EA, which may change host flags.
    if (predicate == F_CC_F || predicate == F_CC_T) {
        e.mov8(dest, predicate == F_CC_T ? 0xff : 0);
    } else {
        Condition native = static_cast<Condition>(EMIT_TestFPUCondition(ctx, predicate));
        e.set8(dest, native);
        e.negate(Width::BYTE, dest);
        host_flags = 0;
    }
    if (!direct) { EMIT_StoreToEffectiveAddress(ctx, 1, &value, opcode & 0x3f, &ext_words, 0); }
    RA_FreeARMRegister(ctx, value);
    ctx->tc_M68kCodePtr += ext_words;
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    return 1;
}

uint32_t EMIT_FSAVE(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    static int shown = 0;
    if (!shown) {
        kprintf("FSAVE\n");
        shown = 1;
    }
    uint8_t value = RA_AllocARMRegister(ctx);
    uint8_t ext_words = 0;
    e.mov32(static_cast<Register>(value), 0x41000000);
    EMIT_StoreToEffectiveAddress(ctx, 4, &value, opcode & 0x3f, &ext_words, 0);
    RA_FreeARMRegister(ctx, value);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_FRESTORE(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    static int shown = 0;
    if (!shown) {
        kprintf("FRESTORE\n");
        shown = 1;
    }
    uint8_t value = 0xff, ext_words = 0;
    EMIT_LoadFromEffectiveAddress(ctx, 4, &value, opcode & 0x3f, &ext_words, 0, nullptr);
    Register header = static_cast<Register>(value);
    bool postincrement = (opcode & 0x38) == 0x18;
    Register base = postincrement ? static_cast<Register>(RA_MapM68kRegister(ctx, 8 + (opcode & 7))) : NO_REGISTER;
    e.testImmediate(Width::LONG, header, 0xff000000);
    host_flags = 0;
    Fixup restored;
    if (postincrement) {
        auto null_frame = e.jump(EQUAL);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, header, 0x00ff0000);
        e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, header, 0x00180000);
        auto short_frame = e.jump(NOT_EQUAL);
        e.address(Width::LONG, base, Address(base, 24));
        e.bind(short_frame, e.size());
        restored = e.jump();
        e.bind(null_frame, e.size());
    } else { restored = e.jump(NOT_EQUAL); }

    // NULL resets every FP register to the original NaN bit pattern. Existing
    // mappings stay valid on both paths; cold registers are written in place.
    unsigned cached = 0;
    for (unsigned guest = 0; guest < 8; ++guest) {
        if (tc.fpr.tryGetFPR(guest) != NO_VECTOR_REGISTER) { cached |= 1u << guest; }
    }
    e.mov64(header, cached ? UINT64_C(0x7fffffffffffffff) : UINT64_C(0xffffffffffffff7f));
    for (unsigned guest = 0; guest < 8; ++guest) {
        VectorRegister reg = tc.fpr.tryGetFPR(guest);
        if (reg != NO_VECTOR_REGISTER) {
            e.integerToVector(Width::QUAD, reg, header);
            RA_SetDirtyFPURegister(ctx, guest);
        }
    }
    if (cached && cached != 0xff) { e.swap64(header); }
    for (unsigned guest = 0; guest < 8; ++guest) {
        if (tc.fpr.tryGetFPR(guest) == NO_VECTOR_REGISTER) {
            e.store64(header, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, FP) + 8 * guest);
        }
    }
    e.mov32(header, 0);
    if (tc.fpcr.reg != NO_REGISTER) { e.mov32(static_cast<Register>(RA_ModifyFPCR(ctx)), header); }
    else { e.store16(header, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, FPCR)); }
    if (tc.fpsr.reg != NO_REGISTER) { e.mov32(static_cast<Register>(RA_ModifyFPSR(ctx)), header); }
    else { e.store32(header, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, FPSR)); }
    e.store32(header, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, FPIAR));
    // Retain the original deferred FPIAR bookkeeping: a pending value, if any,
    // is still installed by the block exit after this runtime reset.

    // Subsequent guest arithmetic must round to nearest after NULL restore.
    // Preserve every other MXCSR bit; only this reset path needs stack storage.
    e.address(Width::QUAD, RSP, Address(RSP, -8));
    e.storeMxcsr(RSP);
    e.load32(header, RSP);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, header, ~0x6000u);
    e.store32(header, RSP);
    e.loadMxcsr(RSP);
    e.address(Width::QUAD, RSP, Address(RSP, 8));
    e.bind(restored, e.size());
    RA_FreeARMRegister(ctx, value);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    EMIT_FlushPC(ctx);
    return 1;
}

uint32_t EMIT_FDBcc(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    static int shown = 0;
    if (!shown) {
        kprintf("FDBcc\n");
        shown = 1;
    }
    uint8_t predicate = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr++)) & 15;
    if (predicate == F_CC_T) {
        // Retain the original FDBT path: advance four bytes and leave the
        // displacement word unconsumed, without accessing it or the counter.
        EMIT_AdvancePC(ctx, 4);
        return 1;
    }
    uintptr_t relative = reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr);
    int16_t displacement = cache_read_16(ICACHE, relative);
    ++ctx->tc_M68kCodePtr;
    Register counter = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
    int8_t pc_offset = 0;
    EMIT_GetOffsetPC(ctx, &pc_offset);
    EMIT_ResetOffsetPC(ctx);
    Fixup condition_exit{};
    if (predicate != F_CC_F) {
        Condition condition = static_cast<Condition>(EMIT_TestFPUCondition(ctx, predicate));
        size_t branch_start = e.size();
        condition_exit = e.jump(condition);
        if (predicate == F_CC_UEQ) {
            // The original helper leaves UEQ's fixup type unset. Its taken
            // branch loops on itself, before changing the counter or PC.
            e.bind(condition_exit, branch_start);
        }
    }
    // The low word decrements only for a false predicate; native borrow marks
    // precisely the exhausted 0 -> 0xffff case while preserving Dn's high word.
    e.arithmeticImmediate(Arithmetic::SUB, Width::WORD, counter, 1);
    auto counter_exit = e.jump(BELOW);
    host_flags = 0;
    int32_t target_offset = pc_offset + 4 + displacement;
    if (target_offset) { e.address(Width::LONG, M68kTranslatorContext::NATIVE_PC,
        Address(M68kTranslatorContext::NATIVE_PC, target_offset)); }
    uint16_t* following = ctx->tc_M68kCodePtr;
    ctx->tc_M68kCodePtr = reinterpret_cast<uint16_t*>(relative + displacement);

    auto saved = tc.save();
    auto start = e.position();
    // The original exit uses a 12-bit unsigned ADD immediate even when the
    // deferred PC is negative. Preserve that guest-visible PC increment.
    unsigned exit_offset = (pc_offset + 6) & 0xfff;
    if (exit_offset) { e.address(Width::LONG, M68kTranslatorContext::NATIVE_PC,
        Address(M68kTranslatorContext::NATIVE_PC, exit_offset)); }
    auto loop = tc.localExit(1, following);
    tc.restore(saved, true);
    tc.pending_exit = {start.offset, e.size(), counter_exit, true, condition_exit,
        predicate != F_CC_F && predicate != F_CC_UEQ};
    tc.pending_exit.instruction_count = e.instructionCount() - start.instruction_count;
    tc.pending_exit.loop = loop;
    tc.soft_break = reinterpret_cast<uintptr_t>(ctx->tc_M68kCodeStart) >
        reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr);
    return 1;
}

uint32_t EMIT_FBcc(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    if (opcode == 0xf280) {
        static int shown = 0;
        if (!shown) {
            kprintf("FNOP\n");
            shown = 1;
        }
        // The original dispatcher fetches this extension, even for FNOP.
        cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr++));
        EMIT_AdvancePC(ctx, 4);
        EMIT_FlushPC(ctx);
        return 1;
    }
    static int shown = 0;
    if (!shown) {
        kprintf("FBcc\n");
        shown = 1;
    }
    uint8_t predicate = opcode & 15;
    bool constant = predicate == F_CC_F || predicate == F_CC_T;
    Condition condition = EQUAL;
    if (!constant) { condition = static_cast<Condition>(EMIT_TestFPUCondition(ctx, predicate)); }
    int8_t pc_offset = 2;
    EMIT_GetOffsetPC(ctx, &pc_offset);
    EMIT_ResetOffsetPC(ctx);
    uintptr_t relative = reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr);
    uint16_t high = cache_read_16(ICACHE, relative);
    ++ctx->tc_M68kCodePtr;
    unsigned extension_size = opcode & 0x40 ? 4 : 2;
    int32_t displacement = static_cast<int16_t>(high);
    if (extension_size == 4) {
        uint16_t low = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr++));
        displacement = (uint32_t(high) << 16) | low;
    }
#if EMU68_DEF_BRANCH_AUTO
    // Unlike integer Bcc, the original floating branch has no range limit.
    bool take_branch = displacement < 0;
#else
    bool take_branch = EMU68_DEF_BRANCH_TAKEN;
#endif
    // Outside the exact FNOP opcode, both constant predicates emit AL/NV in
    // the original, including after inversion. Both always take the side exit.
    Fixup branch = constant ? e.jump() : e.jump(static_cast<Condition>(condition ^ take_branch));
    int32_t taken_offset = static_cast<uint32_t>(pc_offset) + static_cast<uint32_t>(displacement);
    int32_t following_offset = pc_offset + static_cast<int>(extension_size);
    int32_t main_offset = take_branch ? taken_offset : following_offset;
    int32_t exit_offset = take_branch ? following_offset : taken_offset;
    if (main_offset) { e.address(Width::LONG, M68kTranslatorContext::NATIVE_PC,
        Address(M68kTranslatorContext::NATIVE_PC, main_offset)); }
    uint16_t* other_pc = reinterpret_cast<uint16_t*>(relative + displacement);
    if (take_branch) {
        uint16_t* following = ctx->tc_M68kCodePtr;
        ctx->tc_M68kCodePtr = other_pc;
        other_pc = following;
    }

    auto saved = tc.save();
    auto start = e.position();
    if (exit_offset) { e.address(Width::LONG, M68kTranslatorContext::NATIVE_PC,
        Address(M68kTranslatorContext::NATIVE_PC, exit_offset)); }
    auto loop = tc.localExit(1, other_pc);
    tc.restore(saved, true);
    tc.pending_exit = {start.offset, e.size(), branch, true};
    tc.pending_exit.instruction_count = e.instructionCount() - start.instruction_count;
    tc.pending_exit.loop = loop;
    return 1;
}

static void setFPCRRounding(M68kTranslatorContext& tc, Register fpcr, Register scratch)
{
    auto& e = tc.native();
    Register round = tc.gpr.allocGPR();
    // FPCR modes nearest, toward zero, down and up map to MXCSR bits 14:13.
    static constexpr uint32_t rounding[] = {0, 0x6000, 0x2000, 0x4000};
    e.address(Width::QUAD, RSP, Address(RSP, -8));
    e.storeMxcsr(RSP);
    e.mov32(round, fpcr);
    e.shift(Shift::SHR, Width::LONG, round, 4);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, round, 3);
    e.mov64(scratch, reinterpret_cast<uintptr_t>(rounding));
    e.load(Width::LONG, round, Address(scratch, round, 2));
    e.load32(scratch, RSP);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, scratch, ~0x6000u);
    e.arithmetic(Arithmetic::OR, Width::LONG, scratch, round);
    e.store32(scratch, RSP);
    e.loadMxcsr(RSP);
    e.address(Width::QUAD, RSP, Address(RSP, 8));
    tc.gpr.freeGPR(round);
    host_flags = 0;
}

uint32_t EMIT_FMOVEControl(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    bool from_control = extension & 0x2000;
    static int shown_from = 0, shown_to = 0;
    int& shown = from_control ? shown_from : shown_to;
    if (!shown) {
        kprintf(from_control ? "FMOVE from SPECIAL\n" : "FMOVE to SPECIAL\n");
        shown = 1;
    }
    unsigned mode = (opcode >> 3) & 7;
    unsigned mask = (extension >> 10) & 7;
    uint8_t ext_words = 1;
    uint8_t value = 0xff;
    if (mode < 2) {
        if (from_control) { value = RA_MapM68kRegisterForWrite(ctx, (opcode & 7) + 8 * mode); }
        else { EMIT_LoadFromEffectiveAddress(ctx, 4, &value, opcode & 0x3f, &ext_words, 1, nullptr); }
        Register native = static_cast<Register>(value);
        // The original direct-register paths accept only one selected control:
        // FPCR/FPSR with Dn, or FPIAR with An. Other masks leave state unchanged.
        if (!mode && (mask == 4 || mask == 2)) {
            Register control = static_cast<Register>(mask == 4 ?
                (from_control ? RA_GetFPCR(ctx) : RA_ModifyFPCR(ctx)) :
                (from_control ? RA_GetFPSR(ctx) : RA_ModifyFPSR(ctx)));
            e.mov32(from_control ? native : control, from_control ? control : native);
            if (!from_control && mask == 4) {
                Register scratch = tc.gpr.allocGPR();
                setFPCRRounding(tc, control, scratch);
                tc.gpr.freeGPR(scratch);
            }
        } else if (mode == 1 && mask == 1) {
            if (from_control) {
                if (val_FPIAR != UINT32_MAX) { e.mov32(native, val_FPIAR); }
                else {
                    e.load32(native, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, FPIAR));
                    e.swap32(native);
                }
            } else {
                Register temporary = tc.gpr.allocGPR();
                e.mov32(temporary, native);
                e.swap32(temporary);
                e.store32(temporary, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, FPIAR));
                tc.gpr.freeGPR(temporary);
                val_FPIAR = UINT32_MAX;
            }
        }
    } else {
        bool update = mode == 3 || mode == 4;
        EMIT_LoadFromEffectiveAddress(ctx, 0, &value, opcode & 0x3f, &ext_words, !update, nullptr);
        Register base = static_cast<Register>(value);
        unsigned count = __builtin_popcount(mask);
        if (update) { RA_SetDirtyM68kRegister(ctx, 8 + (opcode & 7)); }
        if (!from_control && (opcode & 0x3f) == 60) { ext_words += 2 * count; }
        if (mode == 4 && count) { e.address(Width::LONG, base, Address(base, -4 * static_cast<int>(count))); }
        Register temporary = (from_control ? mask != 0 : (mask & 5) != 0) ? tc.gpr.allocGPR() : NO_REGISTER;
        unsigned offset = 0;
        for (unsigned selected = 4; selected; selected >>= 1) {
            if (!(mask & selected)) { continue; }
            if (from_control) {
                if (selected == 1) {
                    if (val_FPIAR != UINT32_MAX) { e.mov32(temporary, val_FPIAR); e.swap32(temporary); }
                    else { e.load32(temporary, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, FPIAR)); }
                } else {
                    Register control = static_cast<Register>(selected == 4 ? RA_GetFPCR(ctx) : RA_GetFPSR(ctx));
                    e.mov32(temporary, control);
                    e.swap32(temporary);
                }
                e.store32(temporary, base, offset);
            } else {
                if (selected == 1) {
                    e.load32(temporary, base, offset);
                    e.store32(temporary, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, FPIAR));
                    val_FPIAR = UINT32_MAX;
                } else {
                    Register control = static_cast<Register>(selected == 4 ? RA_ModifyFPCR(ctx) : RA_ModifyFPSR(ctx));
                    e.load32(control, base, offset);
                    e.swap32(control);
                    if (selected == 4) { setFPCRRounding(tc, control, temporary); }
                }
            }
            offset += 4;
        }
        if (temporary != NO_REGISTER) { tc.gpr.freeGPR(temporary); }
        if (mode == 3 && count) { e.address(Width::LONG, base, Address(base, 4 * count)); }
    }
    RA_FreeARMRegister(ctx, value);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

// Native form of src/math/96bit.c's stored-format conversion. Preserve its
// truncation and wrapped exponent policy, including noncanonical inputs.
static void loadExtended(M68kTranslatorContext& tc, VectorRegister dest, Register base,
    int32_t offset, Register value, Register exponent, Register mantissa)
{
    auto& e = tc.native();
    e.load16(exponent, base, offset);
    e.shift(Shift::ROR, Width::WORD, exponent, 8);
    e.load64(mantissa, base, offset + 4);
    e.swap64(mantissa);
    e.mov32(value, exponent);
    e.shift(Shift::SHL, Width::QUAD, value, 48);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, exponent, 0x7fff);
    auto nonzero_exponent = e.jump(NOT_EQUAL);
    e.test(Width::QUAD, mantissa, mantissa);
    auto zero = e.jump(EQUAL);
    e.bind(nonzero_exponent, e.size());
    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, exponent, 0x7fff);
    auto special = e.jump(EQUAL);

    e.shift(Shift::SHR, Width::QUAD, value, 63);
    e.shift(Shift::SHL, Width::QUAD, value, 63);
    e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, exponent, 0x3c00);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, exponent, 0x7ff);
    e.shift(Shift::SHL, Width::QUAD, exponent, 52);
    e.arithmetic(Arithmetic::OR, Width::QUAD, value, exponent);
    e.shift(Shift::SHL, Width::QUAD, mantissa, 1);
    e.shift(Shift::SHR, Width::QUAD, mantissa, 12);
    e.arithmetic(Arithmetic::OR, Width::QUAD, value, mantissa);
    auto ordinary = e.jump();

    e.bind(special, e.size());
    e.shift(Shift::SHL, Width::QUAD, mantissa, 1);
    auto infinity = e.jump(EQUAL);
    e.mov64(mantissa, UINT64_C(0x0000ffffffffffff));
    e.arithmetic(Arithmetic::OR, Width::QUAD, value, mantissa);
    auto nan = e.jump();
    e.bind(infinity, e.size());
    e.shift(Shift::SHR, Width::QUAD, value, 52);
    e.shift(Shift::SHL, Width::QUAD, value, 52);
    e.bind(zero, e.size());
    e.bind(ordinary, e.size());
    e.bind(nan, e.size());
    e.integerToVector(Width::QUAD, dest, value);
    host_flags = 0;
}

static void storeExtended(M68kTranslatorContext& tc, VectorRegister source, Register base,
    int32_t offset, Register value, Register exponent, Register mantissa)
{
    auto& e = tc.native();
    e.vectorToInteger(Width::QUAD, value, source);
    e.mov64(exponent, value);
    e.shift(Shift::SHL, Width::QUAD, exponent, 1);
    auto zero = e.jump(EQUAL);
    // The sign has already shifted out. The top eleven bits are the exponent.
    e.shift(Shift::SHR, Width::QUAD, exponent, 53);
    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, exponent, 0x7ff);
    auto special = e.jump(EQUAL);

    e.arithmeticImmediate(Arithmetic::ADD, Width::LONG, exponent, 0x3c00);
    // Shift the converted exponent into place and rotate in the source sign.
    e.shift(Shift::SHL, Width::LONG, exponent, 17);
    e.bit(Bit::TEST, Width::QUAD, value, uint8_t(63));
    e.shift(Shift::RCR, Width::LONG, exponent, 1);
    e.swap32(exponent);
    e.store32(exponent, base, offset);
    // Align the 52 fraction bits beneath the explicit integer bit.
    e.shift(Shift::SHL, Width::QUAD, value, 11);
    e.bit(Bit::SET, Width::QUAD, value, uint8_t(63));
    e.swap64(value);
    e.store64(value, base, offset + 4);
    auto ordinary = e.jump();

    e.bind(special, e.size());
    e.mov64(mantissa, value);
    e.shift(Shift::SHL, Width::QUAD, mantissa, 12);
    auto infinity = e.jump(EQUAL);
    // NaN's stored exponent is 0x7fff with the source sign at bit 7
    // of the native word written to big-endian guest memory.
    e.shift(Shift::SHR, Width::QUAD, value, 63);
    e.shift(Shift::SHL, Width::LONG, value, 7);
    e.arithmeticImmediate(Arithmetic::OR, Width::LONG, value, 0xff7f);
    e.store32(value, base, offset);
    e.mov64(mantissa, UINT64_MAX);
    e.store64(mantissa, base, offset + 4);
    auto nan = e.jump();

    e.bind(infinity, e.size());
    e.mov64(mantissa, UINT64_C(0x000f000000000000));
    e.arithmetic(Arithmetic::OR, Width::QUAD, value, mantissa);
    e.bind(zero, e.size());
    // Zero/infinity use the original eight-byte value and four-byte zero.
    e.swap64(value);
    e.store64(value, base, offset);
    e.mov32(mantissa, 0);
    e.store32(mantissa, base, offset + 8);
    e.bind(ordinary, e.size());
    e.bind(nan, e.size());
    host_flags = 0;
}

uint32_t EMIT_FMOVEM(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    static int shown = 0;
    if (!shown) {
        kprintf("FMOVEM\n");
        shown = 1;
    }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    bool to_memory = extension & 0x2000;
    unsigned mode = (opcode >> 3) & 7;
    uint8_t ext_words = 1, native_base = 0xff;
    EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words,
        mode != 3 && mode != 4, nullptr);
    Register base = static_cast<Register>(native_base);
    if ((to_memory && mode == 3) || (!to_memory && mode == 4)) {
        kprintf(to_memory ? "[JIT] Unsupported FMOVEM operation (REG to MEM postindex)\n" :
            "[JIT] Unsupported FMOVEM operation (REG to MEM preindex)\n");
    } else {
        unsigned mask = extension & 255;
        unsigned count = __builtin_popcount(mask);
        if (to_memory && mode == 4) {
            if (count) { e.address(Width::LONG, base, Address(base, -12 * static_cast<int>(count))); }
            RA_SetDirtyM68kRegister(ctx, 8 + (opcode & 7));
        }
        if (count) {
            Register value = tc.gpr.allocGPR();
            Register exponent = tc.gpr.allocGPR();
            Register mantissa = tc.gpr.allocGPR();
            Register address = count > 1 ? tc.gpr.allocGPR() : NO_REGISTER;
            unsigned offset = 0;
            // Preserve the original literal low-byte list even when the
            // extension's dynamic-list bit is set. Only predecrement reverses it.
            for (unsigned guest = 0; guest < 8; ++guest) {
                unsigned bit = to_memory && mode == 4 ? 1u << guest : 0x80u >> guest;
                if (!(mask & bit)) { continue; }
                // The original computes each slot with a 32-bit ADD before
                // its helper accesses the 12-byte object with native pointers.
                Register slot = base;
                if (offset) {
                    e.address(Width::LONG, address, Address(base, offset));
                    slot = address;
                }
                if (to_memory) {
                    VectorRegister source = tc.fpr.mapFPRForRead(guest);
                    storeExtended(tc, source, slot, 0, value, exponent, mantissa);
                } else {
                    VectorRegister dest = tc.fpr.mapFPRForWrite(guest);
                    loadExtended(tc, dest, slot, 0, value, exponent, mantissa);
                }
                offset += 12;
            }
            if (address != NO_REGISTER) { tc.gpr.freeGPR(address); }
            tc.gpr.freeGPR(mantissa);
            tc.gpr.freeGPR(exponent);
            tc.gpr.freeGPR(value);
        }
        if (!to_memory && mode == 3) {
            if (count) { e.address(Width::LONG, base, Address(base, 12 * count)); }
            RA_SetDirtyM68kRegister(ctx, 8 + (opcode & 7));
        }
    }
    RA_FreeARMRegister(ctx, native_base);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

// FMOVE integer destinations first round to a signed 64-bit value, then
// saturate to the destination width. Invalid/out-of-range 64-bit inputs give
// the negative limit. CVTSD2SI supplies that same value directly; no host FP
// status is transferred to FPSR by the original store handler.
static void storeInteger(M68kTranslatorContext& tc, VectorRegister source, Register value,
    Register limit, unsigned bits)
{
    auto& e = tc.native();
    e.scalarToInteger(Precision::DOUBLE, Width::QUAD, value, source, false);
    e.mov64(limit, UINT64_MAX << (bits - 1));
    e.arithmetic(Arithmetic::CMP, Width::QUAD, value, limit);
    e.conditionalMove(Width::QUAD, value, limit, LESS);
    e.mov32(limit, (1u << (bits - 1)) - 1);
    e.arithmetic(Arithmetic::CMP, Width::QUAD, value, limit);
    // A LONG CMOV clears the upper half even when the condition is false,
    // retaining the allocator's zero-extended guest-register representation.
    e.conditionalMove(Width::LONG, value, limit, GREATER);
    host_flags = 0;
}

static void storePacked(M68kTranslatorContext& tc, VectorRegister source, Register base,
    int32_t offset, uint16_t extension)
{
    auto& e = tc.native();
    bool dynamic = ((extension >> 10) & 7) == 7;
    Register factor = dynamic ? tc.gpr.mapGPRForRead((extension >> 4) & 7) : NO_REGISTER;
    constexpr uint16_t CALLER_SAVED = (1u << RAX) | (1u << RCX) | (1u << RDX) |
        (1u << RSI) | (1u << RDI) | (1u << R8) | (1u << R9) | (1u << R10) | (1u << R11);
    uint16_t integers = tc.gpr.getTempAllocMask() & CALLER_SAVED;
    uint16_t vectors = tc.fpr.getTempAllocMask();
    // Preserve live operands and mappings across the original C helper. One
    // slot holds the destination; the remaining slots preserve vector values.
    // JIT entry RSP is 8 modulo 16, so this frame also aligns the SysV call.
    unsigned frame_size = 8 + 16 * __builtin_popcount(vectors);
    e.saveRegisterFrame(integers);
    e.address(Width::QUAD, RSP, Address(RSP, -static_cast<int>(frame_size)));
    unsigned slot = 8;
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (!(vectors & (1u << reg))) { continue; }
        e.storeVector(static_cast<VectorRegister>(reg), RSP, slot);
        slot += 16;
    }
    // Store the pointer before assigning argument registers, which may alias it.
    e.store64(base, RSP);
    if (dynamic) { e.mov32(RDI, factor); }
    else { e.mov32(RDI, extension & 0x7f); }
    if (source != XMM0) { e.moveScalarZero(Precision::DOUBLE, XMM0, source); }
    e.mov64(RAX, reinterpret_cast<uintptr_t>(DoubleToPacked));
    e.call(RAX);
    e.load64(RCX, RSP);
    // packed_t returns in RAX/RDX with its memory byte order already correct.
    e.store64(RAX, RCX, offset);
    e.store32(RDX, RCX, offset + 8);
    slot = 8;
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (!(vectors & (1u << reg))) { continue; }
        e.loadVector(static_cast<VectorRegister>(reg), RSP, slot);
        slot += 16;
    }
    e.address(Width::QUAD, RSP, Address(RSP, frame_size));
    e.restoreRegisterFrame(integers);
    // These registers can be changed even when they have no live allocation.
    tc.changed_mask |= CALLER_SAVED;
    host_flags = 0;
}

void FPU_StoreData(struct TranslatorContext* ctx, uint8_t reg, uint16_t opcode,
    uint16_t opcode2, uint8_t* ext_count)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    VectorRegister source = static_cast<VectorRegister>(reg);
    unsigned size = (opcode2 >> 10) & 7;
    unsigned mode = (opcode >> 3) & 7;
    static constexpr unsigned DATA_SIZE[] = {4, 4, 12, 12, 2, 8, 1, 12};
    unsigned bytes = DATA_SIZE[size];
    if (mode == 0 && size != 0 && size != 1 && size != 4 && size != 6) {
        kprintf("[JIT] LineF: wrong argument size %d for Dn access\n", size);
        return;
    }

    uint8_t native_base = 0xff;
    int32_t offset = 0;
    Register base = NO_REGISTER, address = NO_REGISTER;
    if (mode) {
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, ext_count,
            mode != 3 && mode != 4, &offset);
        base = static_cast<Register>(native_base);
        unsigned step = bytes == 1 && (opcode & 7) == 7 ? 2 : bytes;
        if (mode == 4) {
            e.address(bytes == 12 ? Width::LONG : Width::QUAD, base, Address(base, -static_cast<int>(step)));
        }
        // The original uses native signed/scaled memory offsets when encodable,
        // otherwise a 32-bit address calculation. Extended always passes a
        // 32-bit pointer to Save96; packed retains a signed offset when small.
        bool direct = bytes == 12 ? size != 2 && offset >= -255 && offset <= 251 :
            (offset >= -255 && offset <= 255) ||
            (offset >= 0 && offset < (bytes == 1 ? 4096 : 4095 * static_cast<int>(bytes)) &&
                !(offset & (bytes - 1)));
        if (!direct) {
            address = tc.gpr.allocGPR();
            e.address(Width::LONG, address, Address(base, offset));
            offset = 0;
        }
    }
    Register dest = address == NO_REGISTER ? base : address;
    if (size == 3 || size == 7) {
        storePacked(tc, source, dest, offset, opcode2);
    } else {
        Register value = mode == 0 && bytes == 4 ? tc.gpr.mapGPRForWrite(opcode & 7) : tc.gpr.allocGPR();
        if (size == 2) {
            Register exponent = tc.gpr.allocGPR();
            Register mantissa = tc.gpr.allocGPR();
            storeExtended(tc, source, dest, 0, value, exponent, mantissa);
            tc.gpr.freeGPR(mantissa);
            tc.gpr.freeGPR(exponent);
        } else {
            if (size == 1) {
                VectorRegister converted = tc.fpr.allocFPRegister();
                e.convertScalar(Precision::DOUBLE, Precision::SINGLE, converted, source, source);
                e.vectorToInteger(Width::LONG, value, converted);
                tc.fpr.freeFPRegister(converted);
            } else if (size == 5) {
                e.vectorToInteger(Width::QUAD, value, source);
            } else {
                Register limit = tc.gpr.allocGPR();
                storeInteger(tc, source, value, limit, 8 * bytes);
                tc.gpr.freeGPR(limit);
            }
            if (mode) {
                if (bytes == 8) { e.swap64(value); }
                else if (bytes == 4) { e.swap32(value); }
                else if (bytes == 2) { e.shift(Shift::ROR, Width::WORD, value, 8); host_flags = 0; }
                e.store(static_cast<Width>(bytes), value, Address(dest, offset));
            } else if (bytes < 4) {
                Register data = tc.gpr.mapGPRForReadAndWrite(opcode & 7);
                e.mov(static_cast<Width>(bytes), data, value);
            }
        }
        RA_FreeARMRegister(ctx, value);
    }
    if (address != NO_REGISTER) { tc.gpr.freeGPR(address); }
    if (mode == 3) {
        unsigned step = bytes == 1 && (opcode & 7) == 7 ? 2 : bytes;
        e.address(bytes == 12 ? Width::LONG : Width::QUAD, base, Address(base, step));
    }
    if (mode == 3 || mode == 4) { tc.gpr.setDirtyGPR(8 + (opcode & 7)); }
    RA_FreeARMRegister(ctx, native_base);
}

uint32_t EMIT_FMOVEtoMEM(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    if (tc.pending_exit.present) { tc.native().invalidate(); return 1; }
    static int shown = 0;
    if (!shown) {
        kprintf("FMOVE to MEM\n");
        shown = 1;
    }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    uint8_t ext_words = 1;
    uint8_t source = RA_MapFPURegister(ctx, (extension >> 7) & 7);
    FPU_StoreData(ctx, source, opcode, extension, &ext_words);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

static void loadPacked(M68kTranslatorContext& tc, VectorRegister dest, Register base, int32_t offset)
{
    auto& e = tc.native();
    constexpr uint16_t CALLER_SAVED = (1u << RAX) | (1u << RCX) | (1u << RDX) |
        (1u << RSI) | (1u << RDI) | (1u << R8) | (1u << R9) | (1u << R10) | (1u << R11);
    uint16_t integers = tc.gpr.getTempAllocMask() & CALLER_SAVED;
    uint16_t vectors = tc.fpr.getTempAllocMask() & ~(1u << dest);
    unsigned frame_size = 8 + 16 * __builtin_popcount(vectors);
    e.saveRegisterFrame(integers);
    e.address(Width::QUAD, RSP, Address(RSP, -static_cast<int>(frame_size)));
    unsigned slot = 8;
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (!(vectors & (1u << reg))) { continue; }
        e.storeVector(static_cast<VectorRegister>(reg), RSP, slot);
        slot += 16;
    }
    // Capture the base before assigning arguments which may alias it. Keep
    // the original two eight-byte reads, including the packed operand's tail.
    e.mov64(RAX, base);
    e.load64(RDI, RAX, offset);
    e.load64(RSI, RAX, offset + 8);
    e.mov64(RAX, reinterpret_cast<uintptr_t>(PackedToDouble));
    e.call(RAX);
    if (dest != XMM0) { e.moveScalarZero(Precision::DOUBLE, dest, XMM0); }
    slot = 8;
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (!(vectors & (1u << reg))) { continue; }
        e.loadVector(static_cast<VectorRegister>(reg), RSP, slot);
        slot += 16;
    }
    e.address(Width::QUAD, RSP, Address(RSP, frame_size));
    e.restoreRegisterFrame(integers);
    tc.changed_mask |= CALLER_SAVED;
    host_flags = 0;
}

// The two exponent groups, four low exponent values and four fraction bits
// encode the same finite immediates as AArch64 FMOV. Keep their binary64
// encodings in read-only memory for x86 instructions with a memory operand.
struct EmbeddedFPValues {
    uint64_t values[256];

    constexpr EmbeddedFPValues() : values{}
    {
        for (unsigned index = 0; index < 256; ++index) {
            uint64_t sign = uint64_t(index & 128) << 56;
            uint64_t exponent_group = index & 64 ? UINT64_C(0x3fc0000000000000) :
                UINT64_C(0x4000000000000000);
            values[index] = sign | exponent_group | (uint64_t(index & 63) << 48);
        }
    }
};

static constexpr EmbeddedFPValues embedded_fp_values;

static const uint64_t* embeddedFPImmediate(unsigned size, uint64_t bits)
{
    if (size == 1) {
        uint64_t exponent_group = bits & 0x7e000000;
        if ((bits & 0x7ffff) || (exponent_group != 0x40000000 && exponent_group != 0x3e000000)) {
            return nullptr;
        }

        bits = ((bits & 0x80000000) << 32) | (((bits >> 23) & 255) + 896) << 52 |
            (bits & 0x7fffff) << 29;
    } else {
        uint64_t exponent_group = bits & UINT64_C(0x7fc0000000000000);
        if ((bits & UINT64_C(0x0000ffffffffffff)) ||
            (exponent_group != UINT64_C(0x4000000000000000) &&
             exponent_group != UINT64_C(0x3fc0000000000000))) {
            return nullptr;
        }
    }

    unsigned index = ((bits >> 56) & 128) | ((bits >> 48) & 127);
    return &embedded_fp_values.values[index];
}

static const uint64_t* embeddedFPSource(TranslatorContext& ctx, uint16_t opcode, uint16_t extension,
    uint8_t& ext_words)
{
    unsigned size = (extension >> 10) & 7;
    if ((opcode & 63) != 60 || !(extension & 0x4000) || (size != 1 && size != 5)) {
        return nullptr;
    }

    uintptr_t at = reinterpret_cast<uintptr_t>(ctx.tc_M68kCodePtr + 1);
    uint64_t bits = size == 1 ? cache_read_32(ICACHE, at) : cache_read_64(ICACHE, at);
    const uint64_t* embedded = embeddedFPImmediate(size, bits);
    if (embedded) { ext_words += size == 1 ? 2 : 4; }
    return embedded;
}

void FPU_FetchData(struct TranslatorContext* ctx, uint8_t* reg, uint16_t opcode,
    uint16_t opcode2, uint8_t* ext_count, uint8_t single)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    (void)single;
    if (!(opcode2 & 0x4000)) {
        *reg = RA_MapFPURegister(ctx, (opcode2 >> 10) & 7);
        return;
    }
    if (*reg == 0xff) { *reg = RA_AllocFPURegister(ctx); }
    VectorRegister dest = static_cast<VectorRegister>(*reg);
    unsigned ea = opcode & 63, mode = ea >> 3, size = (opcode2 >> 10) & 7;
    static constexpr unsigned DATA_SIZE[] = {4, 4, 12, 12, 2, 8, 1, 12};
    unsigned bytes = DATA_SIZE[size];
    if (!mode) {
        if (size != 0 && size != 1 && size != 4 && size != 6) {
            kprintf("[JIT] LineF: wrong argument size %d for Dn access at %08x\n", size, ctx->tc_M68kCodePtr - 1);
            return;
        }
        uint8_t value = 0xff;
        EMIT_LoadFromEffectiveAddress(ctx, bytes | (bytes < 4 ? 0x80 : 0), &value, ea, ext_count, 1, nullptr);
        if (size == 1) {
            e.integerToVector(Width::LONG, dest, static_cast<Register>(value));
            e.convertScalar(Precision::SINGLE, Precision::DOUBLE, dest, dest, dest);
        } else { e.integerToScalar(Precision::DOUBLE, Width::LONG, dest, dest, static_cast<Register>(value)); }
        RA_FreeARMRegister(ctx, value);
        return;
    }
    if (ea == 60 && (size == 0 || size == 4 || size == 6)) {
        uintptr_t at = reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + 1);
        int32_t value = size == 0 ? int32_t(cache_read_32(ICACHE, at)) :
            size == 4 ? int16_t(cache_read_16(ICACHE, at)) : int8_t(cache_read_16(ICACHE, at));
        if (!value) { e.logicalVector(VectorLogical::XOR, dest, dest, dest); }
        else {
            Register input = tc.gpr.allocGPR();
            e.mov32(input, static_cast<uint32_t>(value));
            e.integerToScalar(Precision::DOUBLE, Width::LONG, dest, dest, input);
            tc.gpr.freeGPR(input);
        }
        *ext_count += size == 0 ? 2 : 1;
        return;
    }
    if (ea == 60 && (size == 1 || size == 5)) {
        uintptr_t at = reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + 1);
        uint64_t bits = size == 1 ? cache_read_32(ICACHE, at) : cache_read_64(ICACHE, at);
        const uint64_t* embedded = embeddedFPImmediate(size, bits);
        Register value = tc.gpr.allocGPR();
        if (embedded) {
            // Other floating immediates must still read guest memory.
            e.mov64(value, *embedded);
        } else {
            int8_t offset = 4;
            EMIT_GetOffsetPC(ctx, &offset);
            e.load(static_cast<Width>(bytes), value, Address(M68kTranslatorContext::NATIVE_PC, offset));
            if (size == 1) { e.swap32(value); } else { e.swap64(value); }
        }
        e.integerToVector(embedded || size == 5 ? Width::QUAD : Width::LONG, dest, value);
        if (!embedded && size == 1) { e.convertScalar(Precision::SINGLE, Precision::DOUBLE, dest, dest, dest); }
        tc.gpr.freeGPR(value);
        *ext_count += bytes / 2;
        return;
    }

    uint8_t native_base = 0xff;
    int32_t offset = 0;
    EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, ea, ext_count,
        ea != 60 && mode != 3 && mode != 4, ea == 60 || mode == 3 || mode == 4 ? nullptr : &offset);
    Register base = static_cast<Register>(native_base);
    // The original has no load or address update for the dynamic packed source
    // format. Retain its destination and extension consumption in that case.
    if (size != 7) {
        unsigned step = bytes == 1 && (ea & 7) == 7 ? 2 : bytes;
        if (mode == 4) { e.address(bytes == 12 ? Width::LONG : Width::QUAD, base, Address(base, -int(step))); }
        bool direct = bytes == 12 ? size == 3 && offset >= -255 && offset <= 251 :
            (offset >= -255 && offset <= 255) ||
            (offset >= 0 && offset < (bytes == 1 ? 4096 : 4095 * int(bytes)) && !(offset & (bytes - 1)));
        Register address = NO_REGISTER;
        if (!direct) {
            address = tc.gpr.allocGPR();
            e.address(Width::LONG, address, Address(base, offset));
            offset = 0;
        }
        Register source = address == NO_REGISTER ? base : address;
        if (size == 3) { loadPacked(tc, dest, source, offset); }
        else {
            Register value = tc.gpr.allocGPR();
            if (size == 2) {
                Register exponent = tc.gpr.allocGPR();
                Register mantissa = tc.gpr.allocGPR();
                loadExtended(tc, dest, source, 0, value, exponent, mantissa);
                tc.gpr.freeGPR(mantissa);
                tc.gpr.freeGPR(exponent);
            } else {
                if (bytes == 1) { e.loadSigned(Width::BYTE, Width::LONG, value, Address(source, offset)); }
                else { e.load(static_cast<Width>(bytes), value, Address(source, offset)); }
                if (bytes == 8) { e.swap64(value); }
                else if (bytes == 4) { e.swap32(value); }
                else if (bytes == 2) {
                    e.shift(Shift::ROR, Width::WORD, value, 8);
                    e.extend(Width::WORD, Width::LONG, value, value, true);
                    host_flags &= ~(SR_C | SR_V | FP_FLAGS);
                }
                if (size == 1 || size == 5) {
                    e.integerToVector(static_cast<Width>(bytes), dest, value);
                    if (size == 1) { e.convertScalar(Precision::SINGLE, Precision::DOUBLE, dest, dest, dest); }
                } else { e.integerToScalar(Precision::DOUBLE, Width::LONG, dest, dest, value); }
            }
            tc.gpr.freeGPR(value);
        }
        if (address != NO_REGISTER) { tc.gpr.freeGPR(address); }
        if (mode == 3) { e.address(bytes == 12 ? Width::LONG : Width::QUAD, base, Address(base, step)); }
        if (ea == 60) { *ext_count += 6; }
    }
    if (mode == 3 || mode == 4) { tc.gpr.setDirtyGPR(8 + (ea & 7)); }
    RA_FreeARMRegister(ctx, native_base);
}

uint32_t EMIT_FMOVEtoREG(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    static int shown = 0;
    if (!shown) { kprintf("FMOVE to REG\n"); shown = 1; }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    uint8_t ext_words = 1;
    VectorRegister dest;
    VectorRegister source;
    bool round_to_single = (extension & 0x44) == 0x40;

    if (!(extension & 0x4000)) {
        source = static_cast<VectorRegister>(RA_MapFPURegister(ctx, (extension >> 10) & 7));
        dest = tc.fpr.mapFPRForWrite((extension >> 7) & 7);
    } else {
        unsigned size = (extension >> 10) & 7;
        bool unchanged = size == 7 || ((opcode & 0x38) == 0 && size != 0 && size != 1 && size != 4 && size != 6);
        uint8_t reg = unchanged ? RA_MapFPURegisterForWrite(ctx, (extension >> 7) & 7) :
            static_cast<uint8_t>(tc.fpr.mapFPRForWrite((extension >> 7) & 7));
        FPU_FetchData(ctx, &reg, opcode, extension, &ext_words, 0);
        source = dest = static_cast<VectorRegister>(reg);

        // A single-precision operand is already exact after FPU_FetchData widens it.
        if (size == 1) {
            round_to_single = false;
        }
    }

    if (round_to_single) {
        e.convertScalar(Precision::DOUBLE, Precision::SINGLE, dest, source, source);
        e.convertScalar(Precision::SINGLE, Precision::DOUBLE, dest, dest, dest);
    } else if (dest != source) {
        // Only the low double belongs to the guest FP register.
        e.moveVector(dest, source);
    }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    if (FPSR_Update_Needed(ctx->tc_M68kCodePtr, 0)) {
        uint8_t fpsr = RA_ModifyFPSR(ctx);
        VectorRegister zero = tc.fpr.allocFPRegister();
        e.logicalVector(VectorLogical::XOR, zero, zero, zero);
        e.compareScalar(Precision::DOUBLE, dest, zero, true);
        EMIT_GetFPUFlags(ctx, fpsr);
        tc.fpr.freeFPRegister(zero);
    }
    return 1;
}

static uint32_t emitFPUUnary(struct TranslatorContext* ctx, uint16_t opcode, unsigned operation)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    uint8_t ext_words = 1, fp_source = 0xff;
    if (operation == 0x38) {
        if (const uint64_t* embedded = embeddedFPSource(*ctx, opcode, extension, ext_words)) {
            EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
            ctx->tc_M68kCodePtr += ext_words;
            if (FPSR_Update_Needed(ctx->tc_M68kCodePtr, 0)) {
                uint8_t fpsr = RA_ModifyFPSR(ctx);
                VectorRegister dest = static_cast<VectorRegister>(RA_MapFPURegister(ctx, (extension >> 7) & 7));
                Register address = tc.gpr.allocGPR();
                e.mov64(address, reinterpret_cast<uintptr_t>(embedded));
                e.compareScalar(Precision::DOUBLE, dest, address, true);
                tc.gpr.freeGPR(address);
                EMIT_GetFPUFlags(ctx, fpsr);
            }
            return 1;
        }
    }
    if (operation == 0x18) { val_FPIAR = reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr - 1); }
    FPU_FetchData(ctx, &fp_source, opcode, extension, &ext_words, 0);
    VectorRegister source = static_cast<VectorRegister>(fp_source);
    VectorRegister dest = source;
    if (operation == 0x01 || operation == 0x03) {
        dest = tc.fpr.mapFPRForWrite((extension >> 7) & 7);
        // The original frint64x/frint64z helpers encode FRINTI/FRINTZ.
        e.roundScalar(Precision::DOUBLE, dest, source, source, operation == 0x03);
    } else if (operation != 0x38 && operation != 0x3a) {
        dest = tc.fpr.mapFPRForWrite((extension >> 7) & 7);
        Register value = tc.gpr.allocGPR();
        e.vectorToInteger(Width::QUAD, value, source);
        switch (operation) {
            case 0x18: e.bit(Bit::RESET, Width::QUAD, value, uint8_t(63)); break;
            case 0x1a: e.bit(Bit::COMPLEMENT, Width::QUAD, value, uint8_t(63)); break;
            case 0x1e:
                e.shift(Shift::SHR, Width::QUAD, value, 52);
                e.arithmeticImmediate(Arithmetic::AND, Width::LONG, value, 0x7ff);
                e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, value, 0x3ff);
                break;
            case 0x1f:
                // Rotate the exponent into an immediate-sized field while
                // preserving the sign and mantissa, including special inputs.
                e.shift(Shift::ROR, Width::QUAD, value, 52);
                e.arithmeticImmediate(Arithmetic::AND, Width::QUAD, value, ~0x7ffu);
                e.arithmeticImmediate(Arithmetic::OR, Width::QUAD, value, 0x3ff);
                e.shift(Shift::ROL, Width::QUAD, value, 52);
                break;
        }
        if (operation == 0x1e) { e.integerToScalar(Precision::DOUBLE, Width::LONG, dest, dest, value); }
        else { e.integerToVector(Width::QUAD, dest, value); }
        tc.gpr.freeGPR(value);
        host_flags = 0;
    }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    if (FPSR_Update_Needed(ctx->tc_M68kCodePtr, 0)) {
        uint8_t fpsr = RA_ModifyFPSR(ctx);
        if (operation == 0x38) {
            dest = static_cast<VectorRegister>(RA_MapFPURegister(ctx, (extension >> 7) & 7));
            e.compareScalar(Precision::DOUBLE, dest, source, true);
        } else {
            VectorRegister zero = tc.fpr.allocFPRegister();
            e.logicalVector(VectorLogical::XOR, zero, zero, zero);
            e.compareScalar(Precision::DOUBLE, dest, zero, true);
            tc.fpr.freeFPRegister(zero);
        }
        EMIT_GetFPUFlags(ctx, fpsr);
    }
    RA_FreeFPURegister(ctx, fp_source);
    return 1;
}

uint32_t EMIT_FABS(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FABS\n"); shown = 1; }
    return emitFPUUnary(ctx, opcode, 0x18);
}

uint32_t EMIT_FNEG(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FNEG\n"); shown = 1; }
    return emitFPUUnary(ctx, opcode, 0x1a);
}

uint32_t EMIT_FGETEXP(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FGETEXP\n"); shown = 1; }
    return emitFPUUnary(ctx, opcode, 0x1e);
}

uint32_t EMIT_FGETMAN(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FGETMAN\n"); shown = 1; }
    return emitFPUUnary(ctx, opcode, 0x1f);
}

uint32_t EMIT_FCMP(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FCMP\n"); shown = 1; }
    return emitFPUUnary(ctx, opcode, 0x38);
}

uint32_t EMIT_FTST(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FTST\n"); shown = 1; }
    return emitFPUUnary(ctx, opcode, 0x3a);
}

uint32_t EMIT_FINT(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FINT\n"); shown = 1; }
    return emitFPUUnary(ctx, opcode, 0x01);
}

uint32_t EMIT_FINTRZ(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FINTRZ\n"); shown = 1; }
    return emitFPUUnary(ctx, opcode, 0x03);
}

static uint32_t emitFPUArithmetic(struct TranslatorContext* ctx, uint16_t opcode, Scalar operation, bool single)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    uint8_t ext_words = 1, fp_source = 0xff;
    const uint64_t* embedded = operation == Scalar::SQRT ? nullptr :
        embeddedFPSource(*ctx, opcode, extension, ext_words);
    if (!embedded) { FPU_FetchData(ctx, &fp_source, opcode, extension, &ext_words, 0); }
    VectorRegister source = static_cast<VectorRegister>(fp_source);
    VectorRegister dest = operation == Scalar::SQRT ? tc.fpr.mapFPRForWrite((extension >> 7) & 7) :
        static_cast<VectorRegister>(RA_MapFPURegisterForWrite(ctx, (extension >> 7) & 7));
    // Precision modifiers on the ordinary operations are ignored by the
    // original handlers. Only FSGLMUL/FSGLDIV narrow the double result.
    if (embedded) {
        Register address = tc.gpr.allocGPR();
        e.mov64(address, reinterpret_cast<uintptr_t>(embedded));
        e.scalar(operation, Precision::DOUBLE, dest, dest, address);
        tc.gpr.freeGPR(address);
    } else {
        e.scalar(operation, Precision::DOUBLE, dest, operation == Scalar::SQRT ? source : dest, source);
    }
    if (single) {
        e.convertScalar(Precision::DOUBLE, Precision::SINGLE, dest, dest, dest);
        e.convertScalar(Precision::SINGLE, Precision::DOUBLE, dest, dest, dest);
    }
    RA_FreeFPURegister(ctx, fp_source);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    if (FPSR_Update_Needed(ctx->tc_M68kCodePtr, 0)) {
        uint8_t fpsr = RA_ModifyFPSR(ctx);
        VectorRegister zero = tc.fpr.allocFPRegister();
        e.logicalVector(VectorLogical::XOR, zero, zero, zero);
        e.compareScalar(Precision::DOUBLE, dest, zero, true);
        EMIT_GetFPUFlags(ctx, fpsr);
        tc.fpr.freeFPRegister(zero);
    }
    return 1;
}

uint32_t EMIT_FADD(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FADD\n"); shown = 1; }
    return emitFPUArithmetic(ctx, opcode, Scalar::ADD, false);
}

uint32_t EMIT_FSUB(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FSUB\n"); shown = 1; }
    return emitFPUArithmetic(ctx, opcode, Scalar::SUBTRACT, false);
}

uint32_t EMIT_FMUL(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FMUL\n"); shown = 1; }
    return emitFPUArithmetic(ctx, opcode, Scalar::MULTIPLY, false);
}

uint32_t EMIT_FDIV(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FDIV\n"); shown = 1; }
    return emitFPUArithmetic(ctx, opcode, Scalar::DIVIDE, false);
}

uint32_t EMIT_FSGLMUL(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FSGLMUL\n"); shown = 1; }
    return emitFPUArithmetic(ctx, opcode, Scalar::MULTIPLY, true);
}

uint32_t EMIT_FSGLDIV(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FSGLDIV\n"); shown = 1; }
    return emitFPUArithmetic(ctx, opcode, Scalar::DIVIDE, true);
}

uint32_t EMIT_FSQRT(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FSQRT\n"); shown = 1; }
    return emitFPUArithmetic(ctx, opcode, Scalar::SQRT, false);
}

struct FPUCallFrame {
    uint16_t integers;
    uint16_t vectors;
    unsigned size;
};

static constexpr uint16_t FPU_CALLER_SAVED = (1u << RAX) | (1u << RCX) | (1u << RDX) |
    (1u << RSI) | (1u << RDI) | (1u << R8) | (1u << R9) | (1u << R10) | (1u << R11);

static FPUCallFrame saveFPUCallFrame(M68kTranslatorContext& tc, uint16_t vector_outputs,
    uint16_t integer_outputs = 0)
{
    auto& e = tc.native();
    uint16_t integers = tc.gpr.getTempAllocMask() & FPU_CALLER_SAVED & ~integer_outputs;
    uint16_t vectors = tc.fpr.getTempAllocMask() & ~vector_outputs;
    unsigned frame_size = 8 + 16 * __builtin_popcount(vectors);
    e.saveRegisterFrame(integers);
    e.address(Width::QUAD, RSP, Address(RSP, -static_cast<int>(frame_size)));
    unsigned slot = 8;
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (!(vectors & (1u << reg))) { continue; }
        e.storeVector(static_cast<VectorRegister>(reg), RSP, slot);
        slot += 16;
    }
    return {integers, vectors, frame_size};
}

static void restoreFPUCallFrame(M68kTranslatorContext& tc, FPUCallFrame frame)
{
    auto& e = tc.native();
    unsigned slot = 8;
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (!(frame.vectors & (1u << reg))) { continue; }
        e.loadVector(static_cast<VectorRegister>(reg), RSP, slot);
        slot += 16;
    }
    e.address(Width::QUAD, RSP, Address(RSP, frame.size));
    e.restoreRegisterFrame(frame.integers);
    tc.changed_mask |= FPU_CALLER_SAVED;
    host_flags = 0;
}

static uint32_t emitFPUMath(struct TranslatorContext* ctx, uint16_t opcode, double (*function)(double))
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    uint8_t ext_words = 1, fp_source = 0xff;
    FPU_FetchData(ctx, &fp_source, opcode, extension, &ext_words, 0);
    VectorRegister source = static_cast<VectorRegister>(fp_source);
    VectorRegister dest = tc.fpr.mapFPRForWrite((extension >> 7) & 7);
    FPUCallFrame frame = saveFPUCallFrame(tc, 1u << dest);
    // The original handlers call the same math functions. Save live XMM0
    // before assigning its argument, and consume the result before restoring it.
    if (source != XMM0) { e.moveScalarZero(Precision::DOUBLE, XMM0, source); }
    e.mov64(RAX, reinterpret_cast<uintptr_t>(function));
    e.call(RAX);
    if (dest != XMM0) { e.moveScalarZero(Precision::DOUBLE, dest, XMM0); }
    restoreFPUCallFrame(tc, frame);
    RA_FreeFPURegister(ctx, fp_source);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    if (FPSR_Update_Needed(ctx->tc_M68kCodePtr, 0)) {
        uint8_t fpsr = RA_ModifyFPSR(ctx);
        VectorRegister zero = tc.fpr.allocFPRegister();
        e.logicalVector(VectorLogical::XOR, zero, zero, zero);
        e.compareScalar(Precision::DOUBLE, dest, zero, true);
        EMIT_GetFPUFlags(ctx, fpsr);
        tc.fpr.freeFPRegister(zero);
    }
    return 1;
}

uint32_t EMIT_FLOGN(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FLOGN\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, log);
}

uint32_t EMIT_FLOGNP1(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FLOGNP1\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, log1p);
}

uint32_t EMIT_FLOG10(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FLOG10\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, log10);
}

uint32_t EMIT_FLOG2(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FLOG2\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, log2);
}

uint32_t EMIT_FETOX(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FETOX\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, exp);
}

uint32_t EMIT_FETOXM1(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FETOXM1\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, expm1);
}

uint32_t EMIT_FSINH(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FSINH\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, sinh);
}

uint32_t EMIT_FCOSH(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FCOSH\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, cosh);
}

uint32_t EMIT_FATAN(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FATAN\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, atan);
}

uint32_t EMIT_FATANH(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FATANH\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, atanh);
}

uint32_t EMIT_FACOS(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FACOS\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, acos);
}

uint32_t EMIT_FASIN(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FASIN\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, asin);
}

uint32_t EMIT_FTAN(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FATAN\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, tan);
}

uint32_t EMIT_FTANH(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FTANH\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, tanh);
}

uint32_t EMIT_FTENTOX(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FTENTOX\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, exp10);
}

uint32_t EMIT_FTWOTOX(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FTWOTOX\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, exp2);
}

uint32_t EMIT_FSIN(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FSIN\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, sin);
}

uint32_t EMIT_FCOS(struct TranslatorContext* ctx, uint16_t opcode)
{
    static int shown = 0;
    if (!shown) { kprintf("FCOS\n"); shown = 1; }
    return emitFPUMath(ctx, opcode, cos);
}

uint32_t EMIT_FSINCOS(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    static int shown = 0;
    if (!shown) { kprintf("FSINCOS\n"); shown = 1; }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    uint8_t ext_words = 1, fp_source = 0xff;
    FPU_FetchData(ctx, &fp_source, opcode, extension, &ext_words, 0);
    VectorRegister source = static_cast<VectorRegister>(fp_source);
    VectorRegister sine = tc.fpr.mapFPRForWrite((extension >> 7) & 7);
    VectorRegister cosine = tc.fpr.mapFPRForWrite(extension & 7);
    FPUCallFrame frame = saveFPUCallFrame(tc, (1u << sine) | (1u << cosine));
    if (source != XMM0) { e.moveScalarZero(Precision::DOUBLE, XMM0, source); }
    e.mov64(RAX, reinterpret_cast<uintptr_t>(sincos));
    e.call(RAX);
    // SysV returns the two doubles in XMM0/XMM1. As in the original,
    // a shared destination retains sine. Resolve native register aliases
    // without allocating another vector or spilling the returned values.
    if (sine == cosine) {
        if (sine != XMM0) { e.moveScalarZero(Precision::DOUBLE, sine, XMM0); }
    } else if (cosine != XMM0) {
        if (cosine != XMM1) { e.moveScalarZero(Precision::DOUBLE, cosine, XMM1); }
        if (sine != XMM0) { e.moveScalarZero(Precision::DOUBLE, sine, XMM0); }
    } else if (sine != XMM1) {
        e.moveScalarZero(Precision::DOUBLE, sine, XMM0);
        e.moveScalarZero(Precision::DOUBLE, cosine, XMM1);
    } else {
        e.vectorToInteger(Width::QUAD, RAX, XMM0);
        e.moveScalarZero(Precision::DOUBLE, cosine, XMM1);
        e.integerToVector(Width::QUAD, sine, RAX);
    }
    restoreFPUCallFrame(tc, frame);
    RA_FreeFPURegister(ctx, fp_source);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    if (FPSR_Update_Needed(ctx->tc_M68kCodePtr, 0)) {
        uint8_t fpsr = RA_ModifyFPSR(ctx);
        VectorRegister zero = tc.fpr.allocFPRegister();
        e.logicalVector(VectorLogical::XOR, zero, zero, zero);
        e.compareScalar(Precision::DOUBLE, sine, zero, true);
        EMIT_GetFPUFlags(ctx, fpsr);
        tc.fpr.freeFPRegister(zero);
    }
    return 1;
}

uint32_t EMIT_FREM(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    static int shown = 0;
    if (!shown) { kprintf("FREM\n"); shown = 1; }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    uint8_t ext_words = 1, fp_source = 0xff;
    FPU_FetchData(ctx, &fp_source, opcode, extension, &ext_words, 0);
    VectorRegister source = static_cast<VectorRegister>(fp_source);
    VectorRegister dest = static_cast<VectorRegister>(RA_MapFPURegisterForWrite(ctx, (extension >> 7) & 7));
    Register quotient = tc.gpr.allocGPR();
    FPUCallFrame frame = saveFPUCallFrame(tc, 1u << dest, 1u << quotient);
    // remquo(dest, source): neither argument assignment may lose the other.
    if (source == XMM0 && dest == XMM1) {
        e.vectorToInteger(Width::QUAD, RAX, source);
        e.moveScalarZero(Precision::DOUBLE, XMM0, dest);
        e.integerToVector(Width::QUAD, XMM1, RAX);
    } else if (source == XMM0) {
        e.moveScalarZero(Precision::DOUBLE, XMM1, source);
        if (dest != XMM0) { e.moveScalarZero(Precision::DOUBLE, XMM0, dest); }
    } else {
        if (dest != XMM0) { e.moveScalarZero(Precision::DOUBLE, XMM0, dest); }
        if (source != XMM1) { e.moveScalarZero(Precision::DOUBLE, XMM1, source); }
    }
    e.mov64(RAX, reinterpret_cast<uintptr_t>(remquo));
    e.call(RAX);
    // The repository's mixed struct result uses XMM0/RAX under SysV.
    // Retain the original low quotient byte, including its negative encoding.
    if (dest != XMM0) { e.moveScalarZero(Precision::DOUBLE, dest, XMM0); }
    e.extend(Width::BYTE, Width::LONG, quotient, RAX, false);
    restoreFPUCallFrame(tc, frame);
    Register fpsr = static_cast<Register>(RA_ModifyFPSR(ctx));
    e.shift(Shift::SHL, Width::LONG, quotient, 16);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, fpsr, ~0x00ff0000u);
    e.arithmetic(Arithmetic::OR, Width::LONG, fpsr, quotient);
    tc.gpr.freeGPR(quotient);
    RA_FreeFPURegister(ctx, fp_source);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    if (FPSR_Update_Needed(ctx->tc_M68kCodePtr, 0)) {
        VectorRegister zero = tc.fpr.allocFPRegister();
        e.logicalVector(VectorLogical::XOR, zero, zero, zero);
        e.compareScalar(Precision::DOUBLE, dest, zero, true);
        EMIT_GetFPUFlags(ctx, fpsr);
        tc.fpr.freeFPRegister(zero);
    }
    return 1;
}

uint32_t EMIT_FMOVECR(struct TranslatorContext* ctx, uint16_t opcode)
{
    (void)opcode;
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    static int shown = 0;
    if (!shown) { kprintf("FMOVECR\n"); shown = 1; }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    unsigned offset = extension & 0x7f;
    VectorRegister dest = tc.fpr.mapFPRForWrite((extension >> 7) & 7);
    if (offset == 0x0f) {
        e.logicalVector(VectorLogical::XOR, dest, dest, dest);
    } else {
        Register value = tc.gpr.allocGPR();
        if (offset == 0x32) {
            e.mov64(value, UINT64_C(0x3ff0000000000000));
            e.integerToVector(Width::QUAD, dest, value);
        } else {
            e.mov64(value, reinterpret_cast<uintptr_t>(FPU_GetConstants() + offset));
            e.loadScalar(Precision::DOUBLE, dest, value);
        }
        tc.gpr.freeGPR(value);
    }
    EMIT_AdvancePC(ctx, 4);
    ++ctx->tc_M68kCodePtr;
    if (FPSR_Update_Needed(ctx->tc_M68kCodePtr, 0)) {
        Register fpsr = static_cast<Register>(RA_ModifyFPSR(ctx));
        // The original uses selector ranges, including reserved zero entries.
        if (offset <= 0x0f || offset >= 0x30) {
            e.arithmeticImmediate(Arithmetic::AND, Width::LONG, fpsr, ~0x0f000000u);
            if (offset == 0x0f) { e.arithmeticImmediate(Arithmetic::OR, Width::LONG, fpsr, FPSR_Z); }
            host_flags = 0;
        } else {
            VectorRegister zero = tc.fpr.allocFPRegister();
            e.logicalVector(VectorLogical::XOR, zero, zero, zero);
            e.compareScalar(Precision::DOUBLE, dest, zero, true);
            EMIT_GetFPUFlags(ctx, fpsr);
            tc.fpr.freeFPRegister(zero);
        }
    }
    return 1;
}

uint32_t EMIT_FSCALE(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    static int shown = 0;
    if (!shown) { kprintf("FSCALE\n"); shown = 1; }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    unsigned format = (extension >> 10) & 7;
    uint8_t ext_words = 1, int_source = 0xff, fp_source = 0xff;
    if (format == 0 || format == 4 || format == 6) {
        fp_source = RA_AllocFPURegister(ctx);
        // These selectors use the integer EA path even when R/M is clear.
        EMIT_LoadFromEffectiveAddress(ctx, format == 0 ? 4 : format == 4 ? 0x82 : 0x81,
            &int_source, opcode & 63, &ext_words, 0, nullptr);
    } else {
        int_source = RA_AllocARMRegister(ctx);
        FPU_FetchData(ctx, &fp_source, opcode, extension, &ext_words, 0);
        Register value = static_cast<Register>(int_source);
        VectorRegister source = static_cast<VectorRegister>(fp_source);
        Register limit_bits = tc.gpr.allocGPR();
        VectorRegister limit = tc.fpr.allocFPRegister();
        e.scalarToInteger(Precision::DOUBLE, Width::LONG, value, source, true);
        e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, value, 0x80000000u);
        Fixup ordinary = e.jump(NOT_EQUAL);
        // Only positive overflow changes the eleven exponent bits below.
        // Negative overflow and NaN already give the required low zero bits.
        e.mov64(limit_bits, UINT64_C(0x41e0000000000000));
        e.integerToVector(Width::QUAD, limit, limit_bits);
        e.compareScalar(Precision::DOUBLE, source, limit, true);
        e.mov32(limit_bits, 0x7fffffffu);
        e.conditionalMove(Width::LONG, value, limit_bits, ABOVE_EQUAL);
        tc.fpr.freeFPRegister(limit);
        tc.gpr.freeGPR(limit_bits);
        e.bind(ordinary, e.size());
    }
    VectorRegister dest = static_cast<VectorRegister>(RA_MapFPURegisterForWrite(ctx, (extension >> 7) & 7));
    Register value = static_cast<Register>(int_source);
    VectorRegister source = static_cast<VectorRegister>(fp_source);
    e.arithmeticImmediate(Arithmetic::ADD, Width::LONG, value, 1023);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, value, 2047);
    e.shift(Shift::SHL, Width::QUAD, value, 52);
    e.integerToVector(Width::QUAD, source, value);
    // Register sources retain the constructed factor, including source==dest.
    if (!(extension & 0x4000) && format != 0 && format != 4 && format != 6) {
        RA_SetDirtyFPURegister(ctx, format);
    }
    e.scalar(Scalar::MULTIPLY, Precision::DOUBLE, dest, dest, source);
    host_flags = 0;
    RA_FreeARMRegister(ctx, int_source);
    RA_FreeFPURegister(ctx, fp_source);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    if (FPSR_Update_Needed(ctx->tc_M68kCodePtr, 0)) {
        uint8_t fpsr = RA_ModifyFPSR(ctx);
        VectorRegister zero = tc.fpr.allocFPRegister();
        e.logicalVector(VectorLogical::XOR, zero, zero, zero);
        e.compareScalar(Precision::DOUBLE, dest, zero, true);
        EMIT_GetFPUFlags(ctx, fpsr);
        tc.fpr.freeFPRegister(zero);
    }
    return 1;
}

void EMIT_FPUNotImplemented(struct TranslatorContext* ctx, uint16_t opcode, uint16_t extension)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    if (tc.pending_exit.present) { tc.native().invalidate(); return; }
    EMIT_FlushPC(ctx);
    EMIT_InjectDebugString(ctx, "[JIT] opcode %04x:%04x at %08x not implemented\n",
        opcode, extension, ctx->tc_M68kCodePtr - 1);
    EMIT_Exception(ctx, VECTOR_LINE_F, 0);
    tc.stop_translation = true;
}

uint32_t EMIT_PFLUSH(struct TranslatorContext* ctx, uint16_t opcode)
{
    (void)opcode;
    auto& tc = M68kTranslatorContext::from(ctx);
    if (tc.pending_exit.present) { tc.native().invalidate(); return 1; }
    tc.native().nop(); // NOP, as in the original PFLUSHA/PTEST path.
    ++ctx->tc_M68kCodePtr;
    EMIT_AdvancePC(ctx, 2);
    return 1;
}

void EMIT_CacheRange(struct TranslatorContext* ctx, uint16_t opcode, uint16_t extension)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();

    Register address = tc.gpr.mapGPRForRead(8 + (opcode & 7));
    Register length = tc.gpr.mapGPRForRead((extension >> 12) & 7);
    Register line = tc.gpr.allocGPR();
    Register end = tc.gpr.allocGPR();
    unsigned line_size = 1u << globals.dcache_mask_bits;

    e.mov32(end, length);
    if (extension & 0x0800) {
        e.test(Width::LONG, end, end);
    } else {
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, end, 0xffff);
    }
    auto empty = e.jump(EQUAL);
    e.mov32(line, address);
    e.arithmetic(Arithmetic::ADD, Width::QUAD, end, line);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, line, -line_size);

    // CLFLUSHOPT permits independent lines to be flushed concurrently. Keep
    // CLFLUSH for unfenced operations, where callers may rely on its ordering.
    const bool synchronize = !(extension & 0x0200);
    uint32_t eax, ebx, ecx, edx;
    const bool optimized = synchronize && __get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) &&
        (ebx & bit_CLFLUSHOPT);
    auto loop = e.size();
    e.flushCacheLine(Address(line), optimized);
    e.arithmeticImmediate(Arithmetic::ADD, Width::QUAD, line, line_size);
    e.arithmetic(Arithmetic::CMP, Width::QUAD, line, end);
    e.bind(e.jump(BELOW), loop);
    if (synchronize) {
        e.memoryFence();
    }
    e.bind(empty, e.size());
    host_flags = 0;
    tc.gpr.freeGPR(end);
    tc.gpr.freeGPR(line);
}

static uint32_t emitCacheOperation(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    EMIT_FlushPC(ctx);
    unsigned scope = opcode & 0x18;
    Register base = NO_REGISTER;
    if ((opcode & 0x40) && scope != 0x18) {
        base = tc.gpr.mapGPRForRead(8 + (opcode & 7));
    }
    if (opcode & 0xc0) {
        auto frame = saveFPUCallFrame(tc, 0);
        if (opcode & 0x40) {
            // The coherent PC host uses writeback/invalidation for both guest
            // operations. Never discard dirty emulator code, stack or state.
            if (scope == 0x18) {
                e.mov64(RAX, reinterpret_cast<uintptr_t>(clear_entire_dcache));
            } else {
                e.mov32(RDI, base);
                if (scope == 0x10) {
                    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, RDI, ~4095u);
                }
                e.mov32(RSI, scope == 0x10 ? 4096 : 1);
                e.mov64(RAX, reinterpret_cast<uintptr_t>(arm_flush_cache));
            }
            e.call(RAX);
        }
        if (opcode & 0x80) {
            // The original invalidates all instruction entries for every scope.
            e.mov64(RAX, reinterpret_cast<uintptr_t>(invalidate_instruction_cache));
            e.call(RAX);
        }
        restoreFPUCallFrame(tc, frame);
    }
    e.address(Width::LONG, M68kTranslatorContext::NATIVE_PC,
        Address(M68kTranslatorContext::NATIVE_PC, 2));
    tc.stop_translation = true;
    return 1;
}

uint32_t EMIT_CINV(struct TranslatorContext* ctx, uint16_t opcode)
{
    return emitCacheOperation(ctx, opcode);
}

uint32_t EMIT_CPUSH(struct TranslatorContext* ctx, uint16_t opcode)
{
    return emitCacheOperation(ctx, opcode);
}

void EMIT_LineFNotImplemented(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    if (tc.pending_exit.present) { tc.native().invalidate(); return; }
    EMIT_FlushPC(ctx);
    if (globals.debug_not_implemented) {
        EMIT_InjectDebugString(ctx, "[JIT] opcode %04x at %08x not implemented\n", opcode, ctx->tc_M68kCodePtr - 1);
        EMIT_InjectRegisterDump(ctx, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr - 8)), 48);
    }
    EMIT_Exception(ctx, VECTOR_LINE_F, 0);
    tc.stop_translation = true;
}
