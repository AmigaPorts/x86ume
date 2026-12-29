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
#include "config.h"
#include "cache.h"

using Emu68::M68k::M68kTranslatorContext;
using namespace Emu68::X86_64;

namespace Emu68::M68k {

static uint32_t multiplyWord(M68kTranslatorContext& tc, uint16_t opcode, bool is_signed)
{
    auto& e = tc.native();
    uint8_t update_mask = M68K_GetSRMask(tc.tc_M68kCodePtr - 1);
    uint8_t native_mask = update_mask & SR_NZ;
    // Preserve the original GetNZ00 writes for compound liveness masks.
    if (__builtin_popcount(update_mask) > 1) {
        if (native_mask != SR_NZ || (update_mask & SR_VC)) {
            update_mask |= native_mask ? SR_NZVC : SR_VC;
        }
    }
    Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(&tc, (opcode >> 9) & 7));
    uint8_t source = 0xff, ext_words = 0;
    bool immediate = (opcode & 0x3f) == 0x3c;
    int32_t factor = 0;
    if (immediate) {
        uint16_t word = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(tc.tc_M68kCodePtr));
        factor = is_signed ? static_cast<int16_t>(word) : word;
        ext_words = 1;
    } else {
        EMIT_LoadFromEffectiveAddress(&tc, is_signed ? 0x82 : 2, &source, opcode & 0x3f,
            &ext_words, !is_signed, nullptr);
    }
    // Dn sources need narrowing before dest changes, including MUL Dn,Dn.
    if (!is_signed && (opcode & 0x38) == 0) {
        Register narrow = tc.gpr.allocGPR();
        e.extend(Width::WORD, Width::LONG, narrow, static_cast<Register>(source), false);
        source = narrow;
    }
    e.extend(Width::WORD, Width::LONG, dest, dest, is_signed);
    if (immediate) { e.multiplyImmediate(Width::LONG, dest, dest, factor); }
    else { e.multiplyLow(Width::LONG, dest, static_cast<Register>(source)); }
    RA_FreeARMRegister(&tc, source);
    FlagUpdate flags(tc, update_mask, native_mask);
    if (native_mask) { e.test(Width::LONG, dest, dest); }
    flags.finish();
    EMIT_AdvancePC(&tc, 2 * (ext_words + 1));
    tc.tc_M68kCodePtr += ext_words;
    return 1;
}

// DIV owns RAX/RDX before mapping its operands. Move a cached control value
// aside instead of forcing a store/reload through the guest context.
static void reserveDivisionRegister(M68kTranslatorContext& tc, Register required)
{
    M68kTranslatorContext::ControlRegister* controls[] = {&tc.cc, &tc.fpcr, &tc.fpsr};
    for (auto* control : controls) {
        if (control->reg == required) {
            Register replacement = tc.gpr.allocGPR();
            tc.native().mov32(replacement, required);
            tc.gpr.freeGPR(required);
            control->reg = replacement;
        }
    }
    tc.gpr.allocGPR(required);
}

static void divideByZero(M68kTranslatorContext& tc, unsigned bytes)
{
    auto saved = tc.save();
    auto& e = tc.native();
    // All instruction operands are dead on this returning path. Keep controls
    // until the exception frame and retaining stores have consumed them.
    tc.endInstruction();
    uint16_t temporaries = tc.gpr.getTemporaryMask();
    temporaries &= ~((1u << tc.cc.reg) | (1u << tc.fpcr.reg) | (1u << tc.fpsr.reg));
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (temporaries & (1u << reg)) { tc.gpr.freeGPR(static_cast<Register>(reg)); }
    }
    EMIT_AdvancePC(&tc, bytes);
    EMIT_FlushPC(&tc);
    EMIT_Exception(&tc, VECTOR_DIVIDE_BY_ZERO, 2, static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(tc.tc_M68kCodePtr - 1)));
    tc.endInstruction();
#if EMU68_INSN_COUNTER
    Register counter = NO_REGISTER, increment = NO_REGISTER;
    if (insn_count) {
        counter = tc.gpr.allocGPR();
        increment = tc.gpr.allocGPR();
    }
#endif
    RA_StoreDirtyFPURegs(&tc);
    RA_StoreDirtyM68kRegs(&tc);
    RA_StoreCC(&tc);
    RA_StoreFPCR(&tc);
    RA_StoreFPSR(&tc);
#if EMU68_INSN_COUNTER
    if (insn_count) {
        e.load64(counter, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, INSN_COUNT));
        e.mov32(increment, insn_count);
        e.arithmetic(Arithmetic::ADD, Width::QUAD, counter, increment);
        e.store64(counter, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, INSN_COUNT));
    }
#endif
    // The original DIV exit counts preceding instructions without the local
    // exit's 12-bit mask, and does not write the pending FPIAR value.
    tc.gpr.finishFixedGPRs();
    e.arithmetic(Arithmetic::XOR, Width::LONG, RAX, RAX);
    e.ret();
    tc.restore(saved, true);
}

static uint32_t divideWord(M68kTranslatorContext& tc, uint16_t opcode, bool is_signed)
{
    auto& e = tc.native();
    uint8_t update_mask = M68K_GetSRMask(tc.tc_M68kCodePtr - 1);
    if ((update_mask & SR_NZ) && __builtin_popcount(update_mask) > 1) { update_mask |= SR_NZ; }
    reserveDivisionRegister(tc, RAX);
    reserveDivisionRegister(tc, RDX);
    Register dest = static_cast<Register>(RA_MapM68kRegister(&tc, (opcode >> 9) & 7));
    uint8_t source = 0xff, ext_words = 0;
    EMIT_LoadFromEffectiveAddress(&tc, is_signed ? 0x82 : 2, &source, opcode & 0x3f,
        &ext_words, !is_signed, nullptr);
    if (!is_signed && (opcode & 0x38) == 0) {
        Register narrow = tc.gpr.allocGPR();
        e.extend(Width::WORD, Width::LONG, narrow, static_cast<Register>(source), false);
        source = narrow;
    }
    Register divisor = static_cast<Register>(source);
    EMIT_FlushPC(&tc);
    RA_GetCC(&tc);
    e.test(Width::WORD, divisor, divisor);
    host_flags = 0;
    Fixup nonzero = e.jump(NOT_EQUAL);
    divideByZero(tc, 2 * (ext_words + 1));
    e.bind(nonzero, e.size());

    if (is_signed) {
        // A signed 32/16 quotient always fits in 64 bits, including INT_MIN/-1.
        e.extend(Width::LONG, Width::QUAD, RAX, dest, true);
        e.extend(Width::LONG, Width::QUAD, divisor, divisor, true);
        e.signExtendDividend(Width::QUAD);
        e.divide(Width::QUAD, divisor, true);
    } else {
        e.mov32(RAX, dest);
        e.xor32(RDX, RDX);
        e.divide(Width::LONG, divisor, false);
    }
    RA_FreeARMRegister(&tc, source);
    Register narrow = tc.gpr.allocGPR();
    e.extend(Width::WORD, Width::LONG, narrow, RAX, is_signed);
    // Pack the successful result before comparing, so CMOV retains the old
    // destination on overflow without a second runtime branch.
    e.shift(Shift::SHL, Width::LONG, RDX, 16);
    e.mov(Width::WORD, RDX, RAX);
    e.arithmetic(Arithmetic::CMP, Width::LONG, narrow, RAX);
    e.conditionalMove(Width::LONG, dest, RDX, EQUAL);
    RA_SetDirtyM68kRegister(&tc, (opcode >> 9) & 7);
    if (update_mask & SR_V) { e.set32(narrow, NOT_EQUAL); }
    tc.gpr.freeGPR(RDX);
    {
        FlagUpdate flags(tc, update_mask, update_mask & SR_NZ);
        if (update_mask & SR_NZ) { e.test(Width::WORD, RAX, RAX); }
        flags.finish();
    }
    if (update_mask & SR_V) {
        e.address(Width::LONG, tc.cc.reg, Address(tc.cc.reg, narrow, 1));
    }
    tc.gpr.freeGPR(narrow);
    tc.gpr.freeGPR(RAX);
    EMIT_AdvancePC(&tc, 2 * (ext_words + 1));
    tc.tc_M68kCodePtr += ext_words;
    return 1;
}

} // namespace Emu68::M68k

uint32_t EMIT_MULS_W(struct TranslatorContext* ctx, uint16_t opcode)
{
    return Emu68::M68k::multiplyWord(M68kTranslatorContext::from(ctx), opcode, true);
}

uint32_t EMIT_MULU_W(struct TranslatorContext* ctx, uint16_t opcode)
{
    return Emu68::M68k::multiplyWord(M68kTranslatorContext::from(ctx), opcode, false);
}

uint32_t EMIT_DIVS_W(struct TranslatorContext* ctx, uint16_t opcode)
{
    return Emu68::M68k::divideWord(M68kTranslatorContext::from(ctx), opcode, true);
}

uint32_t EMIT_DIVU_W(struct TranslatorContext* ctx, uint16_t opcode)
{
    return Emu68::M68k::divideWord(M68kTranslatorContext::from(ctx), opcode, false);
}

uint32_t EMIT_MULS_L(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    bool is_signed = extension & 0x800, result64 = extension & 0x400;
    bool wide = result64 || (!is_signed && (mask & SR_V));
    Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, (extension >> 12) & 7));
    uint8_t source = 0xff, ext_words = 1;
    bool immediate = (opcode & 0x3f) == 0x3c;
    uint32_t constant = 0;
    if (immediate) {
        constant = cache_read_32(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + 1));
        // IMUL64 sign-extends its immediate. A wider unsigned factor with
        // bit 31 set must retain the zero-extended register operand.
        immediate = !wide || is_signed || constant <= INT32_MAX;
    }
    if (immediate) { ext_words = 3; }
    else { EMIT_LoadFromEffectiveAddress(ctx, 4, &source, opcode & 0x3f, &ext_words, 1, nullptr); }
    Register high = NO_REGISTER, factor = static_cast<Register>(source);
    if (result64) { high = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, extension & 7)); }
    if (wide && is_signed) {
        if (!immediate) {
            factor = tc.gpr.allocGPR();
            // Preserve an aliased source before widening the destination.
            e.extend(Width::LONG, Width::QUAD, factor, static_cast<Register>(source), true);
        }
        e.extend(Width::LONG, Width::QUAD, dest, dest, true);
    } else if (wide) {
        // Cached operands may retain upper native address bits after EXG.
        // Widen the guest low words explicitly before a 64-bit product.
        if ((opcode & 0x38) == 0) {
            factor = tc.gpr.allocGPR();
            e.mov32(factor, static_cast<Register>(source));
        }
        e.mov32(dest, dest);
    }
    // A 32-bit product needs only IMUL32 unless unsigned overflow is live.
    if (immediate) {
        e.multiplyImmediate(wide ? Width::QUAD : Width::LONG, dest, dest, static_cast<int32_t>(constant));
    } else { e.multiplyLow(wide ? Width::QUAD : Width::LONG, dest, factor); }
    if (factor != source) { tc.gpr.freeGPR(factor); }
    RA_FreeARMRegister(ctx, source);
    Register overflow = NO_REGISTER;
    if (!result64 && (mask & SR_V)) {
        overflow = tc.gpr.allocGPR();
        if (is_signed) { e.set32(overflow, OVERFLOW); }
        else {
            e.mov64(overflow, dest);
            e.shift(Shift::SHR, Width::QUAD, overflow, 32);
            e.set32(overflow, NOT_EQUAL);
        }
    }
    if (result64 && high != dest) {
        e.mov64(high, dest);
        e.shift(Shift::SHR, Width::QUAD, high, 32);
    }
    uint8_t updated = mask;
    if ((mask & SR_NZ) && __builtin_popcount(mask) > 1 && ((mask & SR_NZ) != SR_NZ || (mask & SR_VC))) {
        updated |= SR_NZVC;
    }
    if (mask & SR_VC) { updated |= SR_VC; }
    {
        Emu68::M68k::FlagUpdate flags(tc, updated, mask & SR_NZ);
        if (mask & SR_NZ) { e.test(result64 ? Width::QUAD : Width::LONG, dest, dest); }
        flags.finish();
    }
    if (overflow != NO_REGISTER) {
        e.address(Width::LONG, tc.cc.reg, Address(tc.cc.reg, overflow, 1));
        tc.gpr.freeGPR(overflow);
    }
    // Full-product NZ has been captured. Keep the cached guest Dn 32-bit.
    if (wide) { e.mov32(dest, dest); }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_DIVUS_L(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    bool is_signed = extension & 0x800, dividend64 = extension & 0x400;
    Emu68::M68k::reserveDivisionRegister(tc, RAX);
    Emu68::M68k::reserveDivisionRegister(tc, RDX);
    Register quotient = static_cast<Register>(RA_MapM68kRegister(ctx, (extension >> 12) & 7));
    Register remainder = static_cast<Register>(RA_MapM68kRegister(ctx, extension & 7));
    uint8_t source = 0xff, ext_words = 1;
    EMIT_LoadFromEffectiveAddress(ctx, 4, &source, opcode & 0x3f, &ext_words, 1, nullptr);
    EMIT_FlushPC(ctx);
    RA_GetCC(ctx);
    e.test(Width::LONG, static_cast<Register>(source), static_cast<Register>(source));
    host_flags = 0;
    Fixup nonzero = e.jump(NOT_EQUAL);
    Emu68::M68k::divideByZero(tc, 2 * (ext_words + 1));
    e.bind(nonzero, e.size());

    Register divisor = static_cast<Register>(source);
    if (is_signed) {
        divisor = tc.gpr.allocGPR();
        e.extend(Width::LONG, Width::QUAD, divisor, static_cast<Register>(source), true);
    } else if (dividend64 && (opcode & 0x38) == 0) {
        divisor = tc.gpr.allocGPR();
        e.mov32(divisor, static_cast<Register>(source));
    }
    if (dividend64) {
        e.mov32(RAX, quotient);
        e.mov32(RDX, remainder);
        e.shift(Shift::SHL, Width::QUAD, RDX, 32);
        e.arithmetic(Arithmetic::OR, Width::QUAD, RAX, RDX);
    } else if (is_signed) { e.extend(Width::LONG, Width::QUAD, RAX, quotient, true); }
    else { e.mov32(RAX, quotient); }

    if (is_signed && dividend64) {
        // Negation supplies the original wrapped INT64_MIN/-1 quotient without
        // a native divide trap. The remainder for every divisor -1 is zero.
        e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, divisor, -1);
        Fixup ordinary = e.jump(NOT_EQUAL);
        e.negate(Width::QUAD, RAX);
        e.xor32(RDX, RDX);
        Fixup done = e.jump();
        e.bind(ordinary, e.size());
        e.signExtendDividend(Width::QUAD);
        e.divide(Width::QUAD, divisor, true);
        e.bind(done, e.size());
    } else if (is_signed) {
        // Keep the full quotient so INT32_MIN / -1 can be detected below.
        e.signExtendDividend(Width::QUAD);
        e.divide(Width::QUAD, divisor, true);
    } else {
        e.xor32(RDX, RDX);
        e.divide(dividend64 ? Width::QUAD : Width::LONG, divisor, false);
    }
    if (divisor != source) { tc.gpr.freeGPR(divisor); }
    RA_FreeARMRegister(ctx, source);
    Register overflow = NO_REGISTER;
    // On signed 32/32 overflow the low quotient already equals the dividend.
    // Only the remainder and overflow flag can expose the difference.
    if (dividend64 || (is_signed && (remainder != quotient || (mask & SR_VC)))) {
        overflow = tc.gpr.allocGPR();
        e.extend(Width::LONG, Width::QUAD, overflow, RAX, is_signed);
        e.arithmetic(Arithmetic::CMP, Width::QUAD, overflow, RAX);
        e.conditionalMove(Width::LONG, quotient, RAX, EQUAL);
        if (remainder != quotient) { e.conditionalMove(Width::LONG, remainder, RDX, EQUAL); }
        if (mask & SR_VC) { e.set32(overflow, NOT_EQUAL); }
    } else {
        e.mov32(quotient, RAX);
        if (remainder != quotient) { e.mov32(remainder, RDX); }
    }
    RA_SetDirtyM68kRegister(ctx, (extension >> 12) & 7);
    RA_SetDirtyM68kRegister(ctx, extension & 7);
    tc.gpr.freeGPR(RAX);
    tc.gpr.freeGPR(RDX);
    {
        // The original long divider writes both V and C if either is live;
        // NZ describes Dq, including its retained value on overflow.
        Emu68::M68k::FlagUpdate flags(tc, mask & SR_VC ? mask | SR_VC : mask, mask & SR_NZ);
        if (mask & SR_NZ) { e.test(Width::LONG, quotient, quotient); }
        flags.finish();
    }
    if (overflow != NO_REGISTER) {
        if (mask & SR_VC) { e.address(Width::LONG, tc.cc.reg, Address(tc.cc.reg, overflow, 1)); }
        tc.gpr.freeGPR(overflow);
    }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}
