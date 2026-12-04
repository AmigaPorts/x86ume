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

static void addCarry(Emitter& e, Register cc, Register carry, uint8_t mask)
{
    if (mask & SR_C) { e.address(Width::LONG, cc, Address(cc, carry, 0)); }
    if (mask & SR_X) {
        e.address(Width::LONG, carry, Address(carry, carry, 0));
        e.address(Width::LONG, cc, Address(cc, carry, 3));
    }
}

// CL is the native variable-count operand. Rotates through X reduce the
// count, so they require a private copy even when the guest is cached in RCX.
static bool loadShiftCount(M68kTranslatorContext& tc, unsigned guest, bool modify = false)
{
    auto& e = tc.native();
    bool reserved = modify || tc.gpr.tryGetGPR(guest) != RCX;
    if (reserved) {
        M68kTranslatorContext::ControlRegister* controls[] = {&tc.cc, &tc.fpcr, &tc.fpsr};
        for (auto* control : controls) {
            if (control->reg == RCX) {
                Register replacement = tc.gpr.allocGPR();
                e.mov32(replacement, RCX); tc.gpr.freeGPR(RCX); control->reg = replacement;
            }
        }
        tc.gpr.allocGPR(RCX);
    }
    Register source = static_cast<Register>(RA_MapM68kRegister(&tc, guest));
    if (source != RCX) { e.mov32(RCX, source); }
    return reserved;
}

static uint32_t arithmeticImmediate(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned size = 1u << ((opcode >> 6) & 3), count = (opcode >> 9) & 7;
    if (!count) { count = 8; }
    Width width = static_cast<Width>(size);
    bool left = opcode & 0x100, full_byte = left && size == 1 && count == 8;
    Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
    uint8_t captured = (mask & (SR_NZ | SR_XC)) | (left && count == 1 ? mask & SR_V : 0);
    if (full_byte && (mask & SR_XC)) { captured &= ~SR_NZ; }
    Emu68::M68k::FlagUpdate flags(tc, mask, captured);
    if (left && count > 1 && (mask & SR_V)) {
        Register overflow = tc.gpr.allocGPR();
        if (full_byte) {
            e.test(Width::BYTE, dest, dest);
            e.set32(overflow, NOT_EQUAL);
        } else {
            // Overflow occurs outside the signed range that survives count
            // doublings. Bias that range to start at zero for one comparison.
            uint32_t bias = 1u << (size * 8 - count - 1);
            e.mov32(overflow, dest);
            e.arithmeticImmediate(Arithmetic::ADD, Width::LONG, overflow, bias);
            if (size < 4) {
                e.arithmeticImmediate(Arithmetic::AND, Width::LONG, overflow, (1u << (size * 8)) - 1);
            }
            e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, overflow, 2 * bias - 1);
            e.set32(overflow, ABOVE);
        }
        e.address(Width::LONG, tc.cc.reg, Address(tc.cc.reg, overflow, 1));
        tc.gpr.freeGPR(overflow);
    }
    if (full_byte && (mask & SR_XC)) {
        e.bit(Bit::TEST, Width::LONG, dest, uint8_t(0));
        e.mov8(dest, 0);
    } else { e.shift(left ? Shift::SHL : Shift::SAR, width, dest, count); }
    flags.finish();
    // As in the original memory forms, a carried bit sets both X and C,
    // even when only one is requested; a zero carry leaves its partner alone.
    if ((mask & SR_XC) && (mask & SR_XC) != SR_XC) {
        Fixup no_carry = e.jump(ABOVE_EQUAL);
        e.arithmeticImmediate(Arithmetic::OR, Width::LONG, tc.cc.reg, SR_XC);
        e.bind(no_carry, e.size()); host_flags = 0;
    }
    if (full_byte && (mask & SR_XC) && (mask & SR_Z)) {
        e.arithmeticImmediate(Arithmetic::OR, Width::LONG, tc.cc.reg, SR_Z);
        host_flags = 0;
    }
    EMIT_AdvancePC(ctx, 2);
    return 1;
}

static uint32_t shiftRegister(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned size = 1u << ((opcode >> 6) & 3);
    Width width = static_cast<Width>(size);
    bool left = opcode & 0x100, variable = opcode & 0x20;
    bool arithmetic = !(opcode & 8);
    Shift operation = left ? Shift::SHL : arithmetic ? Shift::SAR : Shift::SHR;
    uint8_t nz = mask & SR_NZ;
    if (nz && (variable || left) && __builtin_popcount(mask) > 1) { nz = SR_NZ; }
    if (!variable && !left && (nz & SR_Z)) { nz = SR_NZ; }
    if (!variable) {
        unsigned count = (opcode >> 9) & 7;
        if (!count) { count = 8; }
        uint8_t written = nz;
        if (mask & SR_XVC) {
            written |= (mask & SR_X) || (!left && size < 4) ? SR_CCR : SR_VC;
        }
        uint8_t captured = nz | (mask & SR_XC);
        Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
        if (size == 1 && count == 8 && (mask & SR_XC)) {
            // Native byte shifts by the operand width do not specify CF.
            // The result is zero and the outgoing bit is known at translation.
            Emu68::M68k::FlagUpdate flags(tc, written, mask & SR_XC);
            e.bit(Bit::TEST, Width::LONG, dest, static_cast<uint8_t>(left ? 0 : 7));
            e.mov8(dest, 0);
            flags.finish();
            if (nz & SR_Z) {
                e.arithmeticImmediate(Arithmetic::OR, Width::LONG, tc.cc.reg, SR_Z);
                host_flags = 0;
            }
        } else {
            Emu68::M68k::FlagUpdate flags(tc, written, captured);
            e.shift(operation, width, dest, count);
            flags.finish();
        }
    } else {
        // The zero-extended longword stays zero above bit 31 after LSR.
        bool in_place = size == 4 && !left && !arithmetic;
        // SHRX accepts the count where it is already mapped. Its 64-bit form
        // consumes all six guest count bits, but does not produce carry.
        bool use_shrx = in_place && !(mask & SR_XC) && tc.use_bmi2;
        unsigned count_guest = (opcode >> 9) & 7;
        bool reserved = !use_shrx && loadShiftCount(tc, count_guest);
        // A new mapping loads the operand with a zero-extending 32-bit load.
        bool fresh_dest = in_place && tc.gpr.tryGetGPR(opcode & 7) == NO_REGISTER;
        Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
        Register count = use_shrx ? tc.gpr.mapGPRForRead(count_guest) : RCX;
        Register result = in_place ? dest : tc.gpr.allocGPR();
        Register cc = mask ? static_cast<Register>(RA_ModifyCC(ctx)) : NO_REGISTER;
        Register carry = mask & SR_XC ? tc.gpr.allocGPR() : NO_REGISTER;
        if (mask & SR_VC) { e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~uint32_t(SR_VC)); }
        if (carry != NO_REGISTER) { e.mov32(carry, 0); }
        if (!left && arithmetic) { e.extend(width, Width::QUAD, result, dest, true); }
        else if (!left && size < 4) { e.extend(width, Width::LONG, result, dest, false); }
        else if (!fresh_dest) { e.mov32(result, dest); }
        Fixup zero{};
        if (mask & SR_XC) {
            e.testImmediate(Width::LONG, RCX, 63);
            zero = e.jump(EQUAL);
        }
        if (mask & SR_X) { e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~uint32_t(SR_CCR)); }
        // A widened shift consumes exactly the guest's low six count bits and
        // naturally produces zero or sign fill beyond the guest operand width.
        if (use_shrx) {
            e.shiftRightByRegister64(result, result, count);
            tc.gpr.noteZeroExtended(result);
        } else {
            e.shiftCl(operation, Width::QUAD, result);
        }
        if (carry != NO_REGISTER) {
            if (left) { e.bit(Bit::TEST, Width::QUAD, result, static_cast<uint8_t>(8 * size)); }
            e.set8(carry, BELOW);
        }
        if (arithmetic && left && (mask & SR_V)) {
            // Reverse the shift from the signed guest result. Equality with
            // the original operand means its sign never changed. This also
            // covers counts at or beyond the guest width, without a helper.
            Register overflow = tc.gpr.allocGPR();
            e.extend(width, Width::QUAD, overflow, result, true);
            e.shiftCl(Shift::SAR, Width::QUAD, overflow);
            e.arithmetic(Arithmetic::CMP, width, overflow, dest);
            e.set32(overflow, NOT_EQUAL);
            e.address(Width::LONG, cc, Address(cc, overflow, 1));
            tc.gpr.freeGPR(overflow);
        }
        if (!in_place) { e.mov(width, dest, result); }
        if (mask & SR_XC) { e.bind(zero, e.size()); }
        if (nz) {
            Emu68::M68k::FlagUpdate flags(tc, nz, nz);
            e.test(width, dest, dest);
            flags.finish();
        } else { host_flags = 0; }
        if (carry != NO_REGISTER) { addCarry(e, cc, carry, mask & SR_XC); tc.gpr.freeGPR(carry); }
        if (!in_place) { tc.gpr.freeGPR(result); }
        if (reserved) { tc.gpr.freeGPR(RCX); }
    }
    EMIT_AdvancePC(ctx, 2);
    return 1;
}

uint32_t EMIT_LSL_B_imm(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_LSL_W_imm(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_LSL_L_imm(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_LSR_B_imm(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_LSR_W_imm(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_LSR_L_imm(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_LSL_B_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_LSL_W_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_LSL_L_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_LSR_B_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_LSR_W_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_LSR_L_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }

uint32_t EMIT_ASL(struct TranslatorContext* ctx, uint16_t opcode) { return arithmeticImmediate(ctx, opcode); }
uint32_t EMIT_ASR(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ASL")));
uint32_t EMIT_ASL_B_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_ASL_W_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_ASL_L_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_ASR_B_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_ASR_W_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }
uint32_t EMIT_ASR_L_reg(struct TranslatorContext* ctx, uint16_t opcode) { return shiftRegister(ctx, opcode); }

// GetNZ00 sometimes clears additional C/V/N/Z bits for a compound live
// mask. Keep those original guest writes separate from native rotate flags.
static uint8_t rotateFlags(uint8_t mask)
{
    uint8_t written = mask & SR_NZVC;
    if (__builtin_popcount(mask) > 1) {
        if (mask & SR_NZ) {
            if ((mask & SR_NZ) != SR_NZ || (mask & SR_VC)) { written = SR_NZVC; }
        } else if (mask & SR_VC) { written = SR_VC; }
    }
    return written;
}

uint32_t EMIT_ROL(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned size = 1u << ((opcode >> 6) & 3), count = (opcode >> 9) & 7;
    bool variable = opcode & 0x20, left = opcode & 0x100;
    bool reserved = variable && loadShiftCount(tc, count);
    if (!count) { count = 8; }
    Width width = static_cast<Width>(size);
    Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
    Register carry = mask & SR_C ? tc.gpr.allocGPR() : NO_REGISTER;
    if (carry != NO_REGISTER) { e.mov32(carry, 0); }
    Emu68::M68k::FlagUpdate flags(tc, rotateFlags(mask), mask & SR_NZ);
    Fixup zero{};
    if (variable && (mask & SR_C)) {
        e.testImmediate(Width::LONG, RCX, 63); zero = e.jump(EQUAL);
    }
    if (variable) { e.shiftCl(left ? Shift::ROL : Shift::ROR, width, dest); }
    else { e.shift(left ? Shift::ROL : Shift::ROR, width, dest, count); }
    if (carry != NO_REGISTER) {
        // A nonzero guest count can be a whole native rotation, including
        // 32 on a long. The outgoing bit is then still the result's edge.
        if (variable || (size == 1 && count == 8)) {
            e.bit(Bit::TEST, Width::LONG, dest, static_cast<uint8_t>(left ? 0 : size * 8 - 1));
        }
        e.set8(carry, BELOW);
    }
    if (variable && (mask & SR_C)) { e.bind(zero, e.size()); }
    if (mask & SR_NZ) { e.test(width, dest, dest); }
    flags.finish();
    if (carry != NO_REGISTER) { addCarry(e, tc.cc.reg, carry, SR_C); tc.gpr.freeGPR(carry); }
    if (reserved) { tc.gpr.freeGPR(RCX); }
    EMIT_AdvancePC(ctx, 2);
    return 1;
}

uint32_t EMIT_ROXL(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned size = 1u << ((opcode >> 6) & 3), count = (opcode >> 9) & 7;
    bool variable = opcode & 0x20, left = opcode & 0x100;
    bool reserved = variable && loadShiftCount(tc, count, true);
    if (!count) { count = 8; }
    Width width = static_cast<Width>(size);
    Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
    Register cc = static_cast<Register>(RA_ModifyCC(ctx));
    uint8_t written = mask & SR_NZV ? rotateFlags(mask) : 0;
    Emu68::M68k::FlagUpdate flags(tc, written, mask & SR_NZ);
    Fixup zero{};
    bool preserve_c = variable && (mask & SR_X) && !(mask & SR_C);
    if (variable) {
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, RCX, 63);
        // Original count zero leaves X alone, and writes C only if requested.
        // Nonzero multiples of the ring size still copy the final X into C.
        if (preserve_c) { zero = e.jump(EQUAL); }
        Register remainder = tc.gpr.allocGPR();
        if (size == 4) {
            e.address(Width::LONG, remainder, Address(RCX, -33));
            e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, RCX, 33);
            e.conditionalMove(Width::LONG, RCX, remainder, ABOVE_EQUAL);
        } else {
            // For 0..63, floor(n/9) = (n*57)>>9 and floor(n/17) =
            // (n*61)>>10. Reduce the guest count without integer division.
            e.multiplyImmediate(Width::LONG, remainder, RCX, size == 1 ? 57 : 61);
            e.shift(Shift::SHR, Width::LONG, remainder, size == 1 ? 9 : 10);
            if (size == 1) { e.address(Width::LONG, remainder, Address(remainder, remainder, 3)); }
            else { e.multiplyImmediate(Width::LONG, remainder, remainder, 17); }
            e.arithmetic(Arithmetic::SUB, Width::LONG, RCX, remainder);
        }
        tc.gpr.freeGPR(remainder);
    }
    Shift operation = left ? Shift::RCL : Shift::RCR;
    if (variable && size == 4) {
        // Native RCL/RCR on a long masks counts to five bits. The guest's
        // 33-bit ring rotates by 32 using one step in the opposite direction.
        e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, RCX, 32);
        Fixup by_32 = e.jump(EQUAL);
        e.bit(Bit::TEST, Width::LONG, cc, uint8_t(SRB_X));
        e.shiftCl(operation, width, dest);
        Fixup done = e.jump();
        e.bind(by_32, e.size());
        e.bit(Bit::TEST, Width::LONG, cc, uint8_t(SRB_X));
        e.shift(left ? Shift::RCR : Shift::RCL, width, dest, 1);
        e.bind(done, e.size());
    } else {
        e.bit(Bit::TEST, Width::LONG, cc, uint8_t(SRB_X));
        if (variable) { e.shiftCl(operation, width, dest); }
        else { e.shift(operation, width, dest, count); }
    }
    if (mask & SR_XC) {
        Register carry = tc.gpr.allocGPR(); e.set32(carry, BELOW);
        uint8_t changed = SR_C | (mask & SR_X), clear = changed & ~written;
        if (clear) { e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~uint32_t(clear)); }
        addCarry(e, cc, carry, changed); tc.gpr.freeGPR(carry);
    }
    if (preserve_c) { e.bind(zero, e.size()); }
    if (mask & SR_NZ) { e.test(width, dest, dest); }
    flags.finish();
    if (reserved) { tc.gpr.freeGPR(RCX); }
    EMIT_AdvancePC(ctx, 2);
    return 1;
}

uint32_t EMIT_ROR(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ROL")));
uint32_t EMIT_ROL_reg(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ROL")));
uint32_t EMIT_ROR_reg(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ROL")));
uint32_t EMIT_ROXR(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ROXL")));
uint32_t EMIT_ROXL_reg(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ROXL")));
uint32_t EMIT_ROXR_reg(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ROXL")));

static uint32_t memoryShift(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1), ext_words = 0, native_base = 0xff;
    unsigned kind = (opcode >> 9) & 3, mode = (opcode >> 3) & 7;
    bool left = opcode & 0x100;
    // A word rotation commutes with swapping its bytes. When N and C are
    // unused, operate directly on the loaded byte order; Z is unchanged.
    bool swap = kind != 3 || (mask & (SR_N | SR_C));
    EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words, 1, nullptr);
    Register base = static_cast<Register>(native_base), value = tc.gpr.allocGPR();
    if (mode == 4) { e.address(Width::QUAD, base, Address(base, -2)); }
    e.load16(value, base);
    if (swap) { e.shift(Shift::ROR, Width::WORD, value, 8); }
    if (kind < 2) {
        uint8_t native_mask = mask & (SR_NZ | SR_XC);
        if (!kind && left) { native_mask |= mask & SR_V; }
        Emu68::M68k::FlagUpdate flags(tc, mask, native_mask);
        e.shift(left ? Shift::SHL : kind ? Shift::SHR : Shift::SAR, Width::WORD, value, 1);
        flags.finish();
        // The original sets both X and C on a carried bit, but clears only
        // requested bits. Preserve an unrequested partner when carry is zero.
        if ((mask & SR_XC) && (mask & SR_XC) != SR_XC) {
            Fixup no_carry = e.jump(ABOVE_EQUAL);
            e.arithmeticImmediate(Arithmetic::OR, Width::LONG, tc.cc.reg, SR_XC);
            e.bind(no_carry, e.size()); host_flags = 0;
        }
    } else {
        bool extended = kind == 2;
        Register cc = mask || extended ? static_cast<Register>(RA_ModifyCC(ctx)) : NO_REGISTER;
        uint8_t written = mask, nz = mask & SR_NZ;
        if (extended && nz && __builtin_popcount(mask) > 1 && (nz != SR_NZ || (mask & SR_VC))) {
            written |= SR_NZVC;
        }
        if (extended && (mask & SR_XC)) { written |= SR_C; }
        Register old_x = extended && (written & SR_X) ? tc.gpr.allocGPR() : NO_REGISTER;
        if (old_x != NO_REGISTER) { e.mov32(old_x, cc); }
        Register carry = mask & (extended ? SR_XC : SR_C) ? tc.gpr.allocGPR() : NO_REGISTER;
        if (carry != NO_REGISTER) { e.mov32(carry, 0); }
        Emu68::M68k::FlagUpdate flags(tc, written, nz);
        if (extended) { e.bit(Bit::TEST, Width::LONG, old_x != NO_REGISTER ? old_x : cc, uint8_t(SRB_X)); }
        e.shift(extended ? (left ? Shift::RCL : Shift::RCR) : (left ? Shift::ROL : Shift::ROR),
            Width::WORD, value, 1);
        if (carry != NO_REGISTER) { e.set8(carry, BELOW); }
        if (nz) { e.test(Width::WORD, value, value); }
        flags.finish();
        if (carry != NO_REGISTER) {
            addCarry(e, cc, carry, SR_C | (extended ? mask & SR_X : 0));
            tc.gpr.freeGPR(carry);
        }
        if (old_x != NO_REGISTER) { tc.gpr.freeGPR(old_x); }
    }
    if (swap) { e.shift(Shift::ROR, Width::WORD, value, 8); }
    host_flags &= ~SR_VC;
    e.store16(value, base);
    if (mode == 3) { e.address(Width::QUAD, base, Address(base, 2)); }
    if (mode == 3 || mode == 4) { RA_SetDirtyM68kRegister(ctx, 8 + (opcode & 7)); }
    tc.gpr.freeGPR(value); RA_FreeARMRegister(ctx, native_base);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1)); ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_ASL_mem(struct TranslatorContext* ctx, uint16_t opcode) { return memoryShift(ctx, opcode); }
uint32_t EMIT_ASR_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ASL_mem")));
uint32_t EMIT_LSL_mem(struct TranslatorContext* ctx, uint16_t opcode) { return memoryShift(ctx, opcode); }
uint32_t EMIT_LSR_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_LSL_mem")));
uint32_t EMIT_ROXL_mem(struct TranslatorContext* ctx, uint16_t opcode) { return memoryShift(ctx, opcode); }
uint32_t EMIT_ROXR_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ROXL_mem")));
uint32_t EMIT_ROL_mem(struct TranslatorContext* ctx, uint16_t opcode) { return memoryShift(ctx, opcode); }
uint32_t EMIT_ROR_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ROL_mem")));

// Register bitfields wrap within Dn. Keep the field left-aligned for N/Z;
// only extraction results move it to the low bits of the destination.
static uint32_t bitfieldRegister(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t live = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    unsigned operation = (opcode >> 8) & 7, offset = (extension >> 6) & 31, width = extension & 31;
    bool variable_offset = extension & 0x800, variable_width = extension & 0x20;
    bool insert = operation == 7, extract = operation == 1 || operation == 3;
    bool find = operation == 5, change = operation == 2 || operation == 4 || operation == 6;
    bool field_needed = insert || extract || find || (live & SR_NZ);
    bool variable = (variable_offset || variable_width) && (field_needed || change);
    bool width_first = variable_width && (!extract || (live & SR_NZ) || !variable_offset);
    if (!width) { width = 32; }
    if (variable) { loadShiftCount(tc, width_first ? extension & 7 : offset & 7, true); }
    Register operand = field_needed || change ?
        static_cast<Register>(RA_MapM68kRegister(ctx, opcode & 7)) : NO_REGISTER;
    Register off_reg = variable_offset && (field_needed || change) ?
        static_cast<Register>(RA_MapM68kRegister(ctx, offset & 7)) : NO_REGISTER;
    Register width_reg = variable_width && (field_needed || change) ?
        static_cast<Register>(RA_MapM68kRegister(ctx, extension & 7)) : NO_REGISTER;
    unsigned data_guest = (extension >> 12) & 7;
    // Counts which alias the destination must survive until extraction or
    // the final FFO offset addition. Otherwise compute directly in that Dn.
    bool direct_result = (extract || find) &&
        (!variable_offset || data_guest != (offset & 7)) && (!variable_width || data_guest != (extension & 7));
    Register field = direct_result ? tc.gpr.mapGPRForWrite((extension >> 12) & 7) :
        field_needed ? tc.gpr.allocGPR() : NO_REGISTER;
    bool offset_in_cl = variable && !width_first;
    Register field_mask = NO_REGISTER;
    uint32_t high_mask = UINT32_MAX << (32 - width);
    bool alias_find = find && !(extension & 0x820) && !offset && width == 32 &&
        ((extension >> 12) & 7) == (opcode & 7);

    if (variable_width && (field_needed || change)) {
        // (-width)&31 is 32-width, including the encoded zero meaning 32.
        if (width_first) { e.negate(Width::LONG, RCX); }
        if (!extract || (live & SR_NZ)) {
            field_mask = tc.gpr.allocGPR();
            e.mov32(field_mask, UINT32_MAX); e.shiftCl(Shift::SHL, Width::LONG, field_mask);
        }
    }
    Emu68::M68k::FlagUpdate flags(tc, rotateFlags(live), live & SR_NZ);
    if (field_needed) {
        Register source = insert ? static_cast<Register>(RA_MapM68kRegister(ctx, (extension >> 12) & 7)) : operand;
        if (field != source) { e.mov32(field, source); }
        if (insert) {
            if (variable_width) { e.shiftCl(Shift::SHL, Width::LONG, field); }
            else if (width != 32) { e.shift(Shift::SHL, Width::LONG, field, 32 - width); }
        } else {
            if (variable_offset) {
                if (!offset_in_cl) { e.mov32(RCX, off_reg); offset_in_cl = true; }
                e.shiftCl(Shift::ROL, Width::LONG, field);
            } else if (offset) { e.shift(Shift::ROL, Width::LONG, field, offset); }
            if ((!extract && !find) || (live & SR_NZ)) {
                if (variable_width) { e.arithmetic(Arithmetic::AND, Width::LONG, field, field_mask); }
                else if (width != 32) { e.arithmeticImmediate(Arithmetic::AND, Width::LONG, field, high_mask); }
            }
        }
    }
    if (!alias_find) {
        if ((live & SR_NZ) && (insert || (!variable_width && width == 32))) {
            e.test(Width::LONG, field, field);
        }
        flags.finish();
    }
    if (extract) {
        Shift shift = operation == 3 ? Shift::SAR : Shift::SHR;
        if (variable_width) {
            if (offset_in_cl) { e.mov32(RCX, width_reg); e.negate(Width::LONG, RCX); }
            e.shiftCl(shift, Width::LONG, field);
        } else if (width != 32) { e.shift(shift, Width::LONG, field, 32 - width); }
    } else if (find) {
        // Ones outside the field stop the search at its width for a zero
        // field. A full-width zero needs the explicit BSR zero selection.
        if (variable_width) {
            e.complement(Width::LONG, field_mask);
            e.arithmetic(Arithmetic::OR, Width::LONG, field, field_mask);
        } else if (width != 32) { e.arithmeticImmediate(Arithmetic::OR, Width::LONG, field, ~high_mask); }
        Register zero = variable_width || width == 32 ? tc.gpr.allocGPR() : NO_REGISTER;
        if (zero != NO_REGISTER) { e.mov32(zero, 63); }
        e.bitScan(Width::LONG, field, field, true);
        if (zero != NO_REGISTER) {
            e.conditionalMove(Width::LONG, field, zero, EQUAL); tc.gpr.freeGPR(zero);
        }
        e.arithmeticImmediate(Arithmetic::XOR, Width::LONG, field, 31);
        if (variable_offset) { e.arithmetic(Arithmetic::ADD, Width::LONG, field, off_reg); }
        else if (offset) { e.arithmeticImmediate(Arithmetic::ADD, Width::LONG, field, offset); }
        // The original full-width, zero-offset alias tests Dn after CLZ.
        if (alias_find) {
            if (live & SR_NZ) { e.test(Width::LONG, field, field); }
            flags.finish();
        }
    }
    if (extract || find) {
        if (!direct_result) {
            Register dest = tc.gpr.mapGPRForWrite((extension >> 12) & 7);
            e.mov32(dest, field);
        }
    } else if (change || insert) {
        RA_SetDirtyM68kRegister(ctx, opcode & 7);
        if (variable_offset && !offset_in_cl) { e.mov32(RCX, off_reg); }
        if (insert) {
            if (variable_offset) { e.shiftCl(Shift::ROR, Width::LONG, field); }
            else if (offset) { e.shift(Shift::ROR, Width::LONG, field, offset); }
        }
        Arithmetic logic = operation == 2 ? Arithmetic::XOR : operation == 6 ? Arithmetic::OR : Arithmetic::AND;
        if (!variable_width && width == 32 && insert) { e.mov32(operand, field); }
        else if (!variable_width && (!variable_offset || width == 32)) {
            uint32_t mask = (high_mask >> offset) | (high_mask << ((32 - offset) & 31));
            e.arithmeticImmediate(logic, Width::LONG, operand, logic == Arithmetic::AND ? ~mask : mask);
            if (insert) { e.arithmetic(Arithmetic::OR, Width::LONG, operand, field); }
        } else {
            if (field_mask == NO_REGISTER) { field_mask = tc.gpr.allocGPR(); e.mov32(field_mask, high_mask); }
            if (variable_offset) { e.shiftCl(Shift::ROR, Width::LONG, field_mask); }
            else if (offset) { e.shift(Shift::ROR, Width::LONG, field_mask, offset); }
            if (logic == Arithmetic::AND) { e.complement(Width::LONG, field_mask); }
            e.arithmetic(logic, Width::LONG, operand, field_mask);
            if (insert) { e.arithmetic(Arithmetic::OR, Width::LONG, operand, field); }
        }
    }
    // Result shifts, scans and masked writes no longer carry the field's NZ.
    if (extract || find || change || insert || !live) { host_flags = 0; }
    if (field != NO_REGISTER && !direct_result) { tc.gpr.freeGPR(field); }
    if (field_mask != NO_REGISTER) { tc.gpr.freeGPR(field_mask); }
    if (variable) { tc.gpr.freeGPR(RCX); }
    EMIT_AdvancePC(ctx, 4); ctx->tc_M68kCodePtr++;
    return 1;
}

uint32_t EMIT_BFTST_reg(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldRegister(ctx, opcode); }
uint32_t EMIT_BFEXTU_reg(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldRegister(ctx, opcode); }
uint32_t EMIT_BFCHG_reg(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldRegister(ctx, opcode); }
uint32_t EMIT_BFEXTS_reg(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldRegister(ctx, opcode); }
uint32_t EMIT_BFCLR_reg(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldRegister(ctx, opcode); }
uint32_t EMIT_BFFFO_reg(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldRegister(ctx, opcode); }
uint32_t EMIT_BFSET_reg(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldRegister(ctx, opcode); }
uint32_t EMIT_BFINS_reg(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldRegister(ctx, opcode); }

// The original dynamic-width forms access 1/2/4/8 bytes for widths 1,
// 2..8, 9..24 and 25..32. width holds (guest_width - 1) & 31.
static void bitfieldAccess(Emitter& e, Register value, const Address& address, Register width, bool store)
{
    Fixup selected[3], done[3];
    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, width, 0); selected[0] = e.jump(EQUAL);
    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, width, 7); selected[1] = e.jump(BELOW_EQUAL);
    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, width, 23); selected[2] = e.jump(BELOW_EQUAL);
    if (store) { e.store(Width::QUAD, value, address); }
    else { e.load(Width::QUAD, value, address); }
    done[0] = e.jump();
    for (unsigned i = 0; i < 3; ++i) {
        e.bind(selected[i], e.size());
        Width size = static_cast<Width>(1u << i);
        if (store) { e.store(size, value, address); }
        else { e.load(size, value, address); }
        if (i != 2) { done[i + 1] = e.jump(); }
    }
    for (auto fixup : done) { e.bind(fixup, e.size()); }
}

static uint32_t bitfieldMemory(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t live = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1), ext_words = 1, native_base = 0xff;
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    unsigned operation = (opcode >> 8) & 7, offset = (extension >> 6) & 31, width = extension & 31;
    bool variable_offset = extension & 0x800, variable_width = extension & 0x20;
    bool insert = operation == 7, extract = operation == 1 || operation == 3, find = operation == 5;
    bool writing = operation == 2 || operation == 4 || operation == 6 || insert;
    bool variable = variable_offset || variable_width;
    if (!width) { width = 32; }
    bool single = variable_offset && !variable_width && width == 1 && live;
    bool field_needed = insert || extract || find || (live & SR_NZ) || single;
    EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words, 1, nullptr);
    Register base = static_cast<Register>(native_base), off_reg = NO_REGISTER, width_reg = NO_REGISTER;
    // Preserve the resolved native pointer before reserving CL. Evicting a
    // cached An stores its architectural low 32 bits, not a native address.
    if (variable && base == RCX) {
        Register saved = tc.gpr.allocGPR(); e.mov64(saved, base);
        RA_FreeARMRegister(ctx, native_base); base = saved; native_base = saved;
    }
    // EA index operands are consumed. Keep only a directly cached An pinned;
    // computed EAs and a saved RCX address already have temporaries.
    tc.gpr.endInstruction();
    if (RA_IsM68kRegister(base)) { RA_MapM68kRegister(ctx, 8 + (opcode & 7)); }
    if (variable) { loadShiftCount(tc, variable_width ? extension & 7 : offset & 7, true); }
    if (variable_offset) {
        off_reg = static_cast<Register>(RA_MapM68kRegister(ctx, offset & 7));
        Register adjusted = tc.gpr.allocGPR();
        e.mov32(adjusted, off_reg); e.shift(Shift::SAR, Width::LONG, adjusted, 3);
        e.arithmetic(Arithmetic::ADD, Width::LONG, adjusted, base);
        RA_FreeARMRegister(ctx, native_base); base = adjusted;
        // The original offset addition wraps to 32 bits without changing An.
        tc.gpr.endInstruction();
        off_reg = static_cast<Register>(RA_MapM68kRegister(ctx, offset & 7));
    }
    if (variable_width) {
        width_reg = tc.gpr.allocGPR();
        e.address(Width::LONG, width_reg, Address(RCX, -1));
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, width_reg, 31);
    }
    unsigned bit_offset = offset & 7, span = bit_offset + width;
    unsigned bytes = variable_offset ? (width == 1 ? 1 : width <= 8 ? 2 : width <= 24 ? 4 : 8) :
        span <= 8 ? 1 : span <= 16 ? 2 : span <= 32 ? 4 : 8;
    Width size = static_cast<Width>(bytes), field_size = variable_width || bytes == 8 ? Width::QUAD : Width::LONG;
    unsigned bits = field_size == Width::QUAD ? 64 : 32;
    Address address(base, variable_offset ? 0 : offset >> 3);
    Register value = tc.gpr.allocGPR();
    if (variable_width) { bitfieldAccess(e, value, address, width_reg, false); }
    else { e.load(size, value, address); }
    Register field = field_needed ? (writing ? tc.gpr.allocGPR() : value) : NO_REGISTER;
    Register mask = NO_REGISTER;
    uint64_t high_mask = (bits == 64 ? UINT64_MAX : UINT32_MAX) << (bits - width);
    bool width_in_cl = variable_width && (insert || find);
    if (width_in_cl) {
        e.mov32(RCX, width_reg); e.arithmeticImmediate(Arithmetic::XOR, Width::LONG, RCX, 63);
    }
    if (find && variable_width) {
        mask = tc.gpr.allocGPR(); e.mov64(mask, UINT64_MAX); e.shiftCl(Shift::SHL, Width::QUAD, mask);
    }
    Emu68::M68k::FlagUpdate flags(tc, single ? live : rotateFlags(live), single ? 0 : live & SR_NZ);
    if (field_needed) {
        if (insert) {
            Register source = static_cast<Register>(RA_MapM68kRegister(ctx, (extension >> 12) & 7));
            e.mov32(field, source);
            if (variable_width) { e.shiftCl(Shift::SHL, field_size, field); }
            else if (bits != width) { e.shift(Shift::SHL, field_size, field, bits - width); }
            if ((live & SR_NZ) || single) { e.test(field_size, field, field); }
        } else {
            if (field != value) { e.mov(field_size, field, value); }
            if (bits == 64) { e.swap64(field); } else { e.swap32(field); }
            if (variable_offset) {
                e.mov32(RCX, off_reg); e.arithmeticImmediate(Arithmetic::AND, Width::LONG, RCX, 7);
                e.shiftCl(Shift::SHL, field_size, field); width_in_cl = false;
            } else if (bit_offset) { e.shift(Shift::SHL, field_size, field, bit_offset); }
            if (find) {
                if ((live & SR_NZ) || single) {
                    if (variable_width) { e.arithmetic(Arithmetic::AND, field_size, field, mask); }
                    else if (bits == 32) { e.arithmeticImmediate(Arithmetic::AND, field_size, field, high_mask); }
                    else {
                        mask = tc.gpr.allocGPR(); e.mov64(mask, high_mask);
                        e.arithmetic(Arithmetic::AND, field_size, field, mask);
                    }
                }
            } else {
                // Sign extension supplies the field's N as well as Z.
                // Unsigned extraction needs it only when N is actually live.
                Shift shift = operation == 1 && !(live & SR_N) && !single ? Shift::SHR : Shift::SAR;
                if (variable_width) {
                    e.mov32(RCX, width_reg); e.arithmeticImmediate(Arithmetic::XOR, Width::LONG, RCX, 63);
                    e.shiftCl(shift, field_size, field); width_in_cl = true;
                } else if (bits != width) { e.shift(shift, field_size, field, bits - width); }
                else if (live & SR_NZ) { e.test(field_size, field, field); }
            }
        }
    }
    flags.finish();
    if (single) {
        // The original RI width-1 path also sets an unrequested N or Z,
        // leaving its unrequested partner unchanged.
        Register nz = tc.gpr.allocGPR(); e.set32(nz, NOT_EQUAL);
        e.address(Width::LONG, nz, Address(NO_REGISTER, nz, 2, SR_Z));
        e.arithmetic(Arithmetic::OR, Width::LONG, tc.cc.reg, nz); tc.gpr.freeGPR(nz);
    }
    if (extract) {
        if (operation == 1 && ((live & SR_N) || single)) {
            if (variable_width) {
                e.shiftCl(Shift::SHL, field_size, field); e.shiftCl(Shift::SHR, field_size, field);
            } else if (width != 32) {
                e.arithmeticImmediate(Arithmetic::AND, Width::LONG, field, UINT32_MAX >> (32 - width));
            }
        }
        Register dest = tc.gpr.mapGPRForWrite((extension >> 12) & 7); e.mov32(dest, field);
    } else if (find) {
        if (variable_width) {
            e.complement(field_size, mask); e.arithmetic(Arithmetic::OR, field_size, field, mask);
        } else if (bits == 32) {
            if (width != 32) { e.arithmeticImmediate(Arithmetic::OR, field_size, field, ~uint32_t(high_mask)); }
        } else {
            if (mask == NO_REGISTER) { mask = tc.gpr.allocGPR(); }
            e.mov64(mask, ~high_mask); e.arithmetic(Arithmetic::OR, field_size, field, mask);
        }
        Register zero = bits == 32 && width == 32 ? tc.gpr.allocGPR() : NO_REGISTER;
        if (zero != NO_REGISTER) { e.mov32(zero, 63); }
        e.bitScan(field_size, field, field, true);
        if (zero != NO_REGISTER) { e.conditionalMove(Width::LONG, field, zero, EQUAL); tc.gpr.freeGPR(zero); }
        e.arithmeticImmediate(Arithmetic::XOR, Width::LONG, field, bits - 1);
        if (variable_offset) { e.arithmetic(Arithmetic::ADD, Width::LONG, field, off_reg); }
        else if (offset) { e.arithmeticImmediate(Arithmetic::ADD, Width::LONG, field, offset); }
        Register dest = tc.gpr.mapGPRForWrite((extension >> 12) & 7); e.mov32(dest, field);
    } else if (writing) {
        if (field != NO_REGISTER && !insert) { tc.gpr.freeGPR(field); field = NO_REGISTER; }
        Arithmetic logic = operation == 2 ? Arithmetic::XOR : operation == 6 ? Arithmetic::OR : Arithmetic::AND;
        if (!variable) {
            uint64_t native_mask = bits == 64 ? __builtin_bswap64(high_mask >> bit_offset) :
                __builtin_bswap32(uint32_t(high_mask) >> bit_offset);
            if (bits == 32) {
                e.arithmeticImmediate(logic, Width::LONG, value,
                    logic == Arithmetic::AND ? ~uint32_t(native_mask) : uint32_t(native_mask));
            } else {
                mask = tc.gpr.allocGPR(); e.mov64(mask, logic == Arithmetic::AND ? ~native_mask : native_mask);
                e.arithmetic(logic, Width::QUAD, value, mask);
            }
        } else {
            mask = tc.gpr.allocGPR();
            if (variable_width) {
                e.mov64(mask, UINT64_MAX);
                if (!width_in_cl) {
                    e.mov32(RCX, width_reg); e.arithmeticImmediate(Arithmetic::XOR, Width::LONG, RCX, 63);
                }
                e.shiftCl(Shift::SHL, field_size, mask);
            } else if (bits == 64) { e.mov64(mask, high_mask); }
            else { e.mov32(mask, high_mask); }
            if (variable_offset) {
                e.mov32(RCX, off_reg); e.arithmeticImmediate(Arithmetic::AND, Width::LONG, RCX, 7);
                e.shiftCl(Shift::SHR, field_size, mask);
            } else if (bit_offset) { e.shift(Shift::SHR, field_size, mask, bit_offset); }
            if (bits == 64) { e.swap64(mask); } else { e.swap32(mask); }
            if (logic == Arithmetic::AND) { e.complement(field_size, mask); }
            e.arithmetic(logic, field_size, value, mask);
        }
        if (insert) {
            if (variable_offset) { e.shiftCl(Shift::SHR, field_size, field); }
            else if (bit_offset) { e.shift(Shift::SHR, field_size, field, bit_offset); }
            if (bits == 64) { e.swap64(field); } else { e.swap32(field); }
            e.arithmetic(Arithmetic::OR, field_size, value, field);
        }
        if (variable_width) { bitfieldAccess(e, value, address, width_reg, true); }
        else { e.store(size, value, address); }
    }
    host_flags = 0;
    if (field != NO_REGISTER && field != value) { tc.gpr.freeGPR(field); }
    if (mask != NO_REGISTER) { tc.gpr.freeGPR(mask); }
    tc.gpr.freeGPR(value); RA_FreeARMRegister(ctx, base);
    if (width_reg != NO_REGISTER) { tc.gpr.freeGPR(width_reg); }
    if (variable) { tc.gpr.freeGPR(RCX); }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1)); ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_BFTST(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldMemory(ctx, opcode); }
uint32_t EMIT_BFEXTU(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldMemory(ctx, opcode); }
uint32_t EMIT_BFCHG(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldMemory(ctx, opcode); }
uint32_t EMIT_BFEXTS(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldMemory(ctx, opcode); }
uint32_t EMIT_BFCLR(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldMemory(ctx, opcode); }
uint32_t EMIT_BFFFO(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldMemory(ctx, opcode); }
uint32_t EMIT_BFSET(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldMemory(ctx, opcode); }
uint32_t EMIT_BFINS(struct TranslatorContext* ctx, uint16_t opcode) { return bitfieldMemory(ctx, opcode); }

// The original LINEE dispatcher recognizes this complete three-instruction
// sequence before consulting its opcode table. BSWAP implements its REV result.
uint32_t EMIT_ByteSwap(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint16_t* last = ctx->tc_M68kCodePtr + 1;
    uint8_t mask = M68K_GetSRMask(last);
    Register reg = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
    e.swap32(reg);

    // The final word rotate sets N/Z from the low word and leaves X alone.
    Emu68::M68k::FlagUpdate flags(tc, mask, mask & SR_NZ);
    if (mask & SR_NZ) { e.test(Width::WORD, reg, reg); }
    flags.finish();
    if (mask & SR_C) {
        bool left = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(last)) & 0x100;
        Register cc = static_cast<Register>(RA_ModifyCC(ctx));
        e.bit(Bit::TEST, Width::LONG, reg, left ? 0 : 15);
        e.arithmeticImmediate(Arithmetic::ADC, Width::LONG, cc, 0);
    }

    EMIT_AdvancePC(ctx, 6);
    ctx->tc_M68kCodePtr += 2;
    return 3;
}
