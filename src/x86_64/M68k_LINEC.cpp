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

uint32_t EMIT_EXG(struct TranslatorContext* ctx, uint16_t opcode)
{
    uint8_t first = (opcode >> 9) & 7;
    uint8_t second = opcode & 7;
    switch ((opcode >> 3) & 0x1f) {
        case 0x08: // Dn,Dn
            break;
        case 0x09: // An,An
            first += 8;
            second += 8;
            break;
        case 0x11: // Dn,An
            second += 8;
            break;
        default:
            // The original handler leaves registers alone for other opmodes.
            EMIT_AdvancePC(ctx, 2);
            return 1;
    }
    if (first != second) {
        RA_MapM68kRegister(ctx, first);
        RA_MapM68kRegister(ctx, second);
        Emu68::M68k::M68kTranslatorContext::from(ctx).gpr.exchangeGPRs(first, second);
    }
    EMIT_AdvancePC(ctx, 2);
    return 1;
}

uint32_t EMIT_AND(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_AND_ext")));

uint32_t EMIT_AND_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_AND_ext")));
uint32_t EMIT_AND_reg(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_AND_ext")));
uint32_t EMIT_AND_ext(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t update_mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    uint8_t native_mask = update_mask & SR_NZ;
    // Retain EMIT_GetNZ00's additional clears for compound liveness masks.
    if (__builtin_popcount(update_mask) > 1) {
        if (native_mask != SR_NZ || (update_mask & SR_VC)) {
            update_mask |= native_mask ? SR_NZVC : SR_VC;
        }
    }
    unsigned size = 1u << ((opcode >> 6) & 3);
    Width width = static_cast<Width>(size);
    uint8_t ext_words = 0;
    if (!(opcode & 0x100)) {
        Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, (opcode >> 9) & 7));
        uint8_t source = 0xff;
        bool immediate = (opcode & 0x3f) == 0x3c;
        uint32_t value = 0;
        if (immediate) {
            // Keep the guest operand width, encoding its constant directly.
            uintptr_t extension = reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr);
            value = size == 4 ? cache_read_32(ICACHE, extension) : cache_read_16(ICACHE, extension);
            ext_words = size == 4 ? 2 : 1;
        } else {
            EMIT_LoadFromEffectiveAddress(ctx, size, &source, opcode & 0x3f, &ext_words, 1, nullptr);
        }
        Emu68::M68k::FlagUpdate flags(tc, update_mask, native_mask);
        if (immediate) { e.arithmeticImmediate(Arithmetic::AND, width, dest, value); }
        else { e.arithmetic(Arithmetic::AND, width, dest, static_cast<Register>(source)); }
        flags.finish();
        RA_FreeARMRegister(ctx, source);
    } else {
        Register source = static_cast<Register>(RA_MapM68kRegister(ctx, (opcode >> 9) & 7));
        uint8_t native_base = 0xff;
        unsigned mode = (opcode >> 3) & 7;
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words,
            mode != 3 && mode != 4, nullptr);
        Register base = static_cast<Register>(native_base);
        unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
        // Preserve native pre/post-indexed pointers and A7 byte stepping.
        if (mode == 4) { e.address(Width::QUAD, base, Address(base, -static_cast<int>(step))); }
        if (width == Width::BYTE || !(native_mask & SR_N)) {
            // Bitwise operations and Z commute with byte reversal. Convert
            // a copy of the source, leaving the guest register unchanged.
            Register value = source;
            if (width != Width::BYTE) {
                value = tc.gpr.allocGPR();
                e.mov32(value, source);
                if (width == Width::LONG) { e.swap32(value); }
                else { e.shift(Shift::ROR, Width::WORD, value, 8); }
            }
            Emu68::M68k::FlagUpdate flags(tc, update_mask, native_mask);
            e.arithmeticMemory(Arithmetic::AND, width, Address(base), value, false);
            flags.finish();
            if (value != source) { tc.gpr.freeGPR(value); }
        } else {
            Register value = tc.gpr.allocGPR();
            e.load(width, value, Address(base));
            if (width == Width::LONG) { e.swap32(value); }
            else if (width == Width::WORD) {
                e.shift(Shift::ROR, Width::WORD, value, 8);
                host_flags = 0;
            }
            Emu68::M68k::FlagUpdate flags(tc, update_mask, native_mask);
            e.arithmetic(Arithmetic::AND, width, value, source);
            flags.finish();
            if (width == Width::LONG) { e.swap32(value); }
            else if (width == Width::WORD) {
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

uint32_t EMIT_ABCD_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ABCD_reg")));
uint32_t EMIT_ABCD_reg(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned source_guest = opcode & 7, dest_guest = (opcode >> 9) & 7;
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    Register source = tc.gpr.allocGPR(), value = tc.gpr.allocGPR();
    Register dest;
    if (opcode & 8) {
        Register base = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 8 + source_guest));
        dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 8 + dest_guest));
        // Load the source before decrementing the destination, including
        // aliased An operands. The original preindex retains native pointers.
        e.address(Width::QUAD, base, Address(base, source_guest == 7 ? -2 : -1));
        e.load8(source, base);
        e.address(Width::QUAD, dest, Address(dest, dest_guest == 7 ? -2 : -1));
        e.load8(value, dest);
    } else {
        Register input = static_cast<Register>(RA_MapM68kRegister(ctx, source_guest));
        dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, dest_guest));
        e.extend(Width::BYTE, Width::LONG, source, input, false);
        e.extend(Width::BYTE, Width::LONG, value, dest, false);
    }
    Register low = tc.gpr.allocGPR();
    e.mov32(low, value);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, low, 15);
    e.bit(Bit::TEST, Width::LONG, cc, SRB_X);
    e.arithmetic(Arithmetic::ADC, Width::LONG, value, source);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, source, 15);
    e.bit(Bit::TEST, Width::LONG, cc, SRB_X);
    e.arithmetic(Arithmetic::ADC, Width::LONG, low, source);
    tc.gpr.freeGPR(source);
    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, low, 9);
    Fixup low_decimal = e.jump(BELOW_EQUAL);
    e.arithmeticImmediate(Arithmetic::ADD, Width::LONG, value, 6);
    e.bind(low_decimal, e.size());

    // The corrected sum is in 0..517, so the original (sum & 0x3f0) > 0x90
    // test is exactly sum > 0x9f, including non-decimal input nibbles.
    // ABCD also writes C when only X is live, before copying that C into X.
    uint8_t carry_mask = mask & SR_XC;
    if (carry_mask) { carry_mask |= SR_C; }
    Emu68::M68k::FlagUpdate flags(tc, carry_mask, carry_mask);
    e.mov32(low, 0x9f);
    e.arithmetic(Arithmetic::CMP, Width::LONG, low, value);
    flags.finish();
    Fixup no_carry = e.jump(ABOVE_EQUAL);
    e.arithmeticImmediate(Arithmetic::ADD, Width::LONG, value, 0x60);
    e.bind(no_carry, e.size());
    if (opcode & 8) { e.store8(value, dest); }
    else { e.mov(Width::BYTE, dest, value); }
    if (mask & SR_Z) {
        cc = static_cast<Register>(RA_ModifyCC(ctx));
        e.test(Width::BYTE, value, value);
        Fixup zero = e.jump(EQUAL);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~uint32_t(SR_Z));
        e.bind(zero, e.size());
    }
    tc.gpr.freeGPR(low);
    tc.gpr.freeGPR(value);
    host_flags = 0;
    EMIT_AdvancePC(ctx, 2);
    return 1;
}
