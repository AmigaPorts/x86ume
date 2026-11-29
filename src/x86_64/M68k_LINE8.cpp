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
#include "support.h"

using Emu68::M68k::M68kTranslatorContext;
using namespace Emu68::X86_64;

uint32_t EMIT_PACK_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_PACK_reg")));
uint32_t EMIT_PACK_reg(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& e = M68kTranslatorContext::from(ctx).native();
    uint16_t addend = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    uint8_t value = 0xff, ext_words = 0;
    if (opcode & 8) {
        EMIT_LoadFromEffectiveAddress(ctx, 0x82, &value, 0x20 | (opcode & 7), &ext_words, 0, nullptr);
    } else { value = RA_CopyFromM68kRegister(ctx, opcode & 7); }
    Register tmp = static_cast<Register>(value);
    if (addend) { e.arithmeticImmediate(Arithmetic::ADD, Width::LONG, tmp, addend); }
    Register high = static_cast<Register>(RA_AllocARMRegister(ctx));
    e.mov32(high, tmp);
    e.shift(Shift::SHR, Width::LONG, high, 4);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, high, 0xf0);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, tmp, 0x0f);
    e.or32(tmp, high);
    RA_FreeARMRegister(ctx, high);

    // Source predecrement precedes destination predecrement, even for the
    // same An. The EA helper also applies A7's two-byte byte access step.
    unsigned dest = (opcode >> 9) & 7;
    EMIT_StoreToEffectiveAddress(ctx, 1, &value, opcode & 8 ? 0x20 | dest : dest, &ext_words, 0);
    RA_FreeARMRegister(ctx, value);
    host_flags = 0;
    ++ctx->tc_M68kCodePtr;
    EMIT_AdvancePC(ctx, 4);
    return 1;
}

uint32_t EMIT_UNPK_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_UNPK_reg")));
uint32_t EMIT_UNPK_reg(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& e = M68kTranslatorContext::from(ctx).native();
    uint16_t addend = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    uint8_t value = 0xff, ext_words = 0;
    if (opcode & 8) {
        EMIT_LoadFromEffectiveAddress(ctx, 1, &value, 0x20 | (opcode & 7), &ext_words, 0, nullptr);
    } else {
        Register source = static_cast<Register>(RA_MapM68kRegister(ctx, opcode & 7));
        value = RA_AllocARMRegister(ctx);
        e.extend(Width::BYTE, Width::LONG, static_cast<Register>(value), source, false);
    }
    Register tmp = static_cast<Register>(value);
    Register high = static_cast<Register>(RA_AllocARMRegister(ctx));
    e.mov32(high, tmp);
    e.shift(Shift::SHL, Width::LONG, high, 4);
    e.or32(tmp, high);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, tmp, 0x0f0f);
    RA_FreeARMRegister(ctx, high);
    if (addend) { e.arithmeticImmediate(Arithmetic::ADD, Width::LONG, tmp, addend); }

    unsigned dest = (opcode >> 9) & 7;
    EMIT_StoreToEffectiveAddress(ctx, 2, &value, opcode & 8 ? 0x20 | dest : dest, &ext_words, 0);
    RA_FreeARMRegister(ctx, value);
    host_flags = 0;
    ++ctx->tc_M68kCodePtr;
    EMIT_AdvancePC(ctx, 4);
    return 1;
}

uint32_t EMIT_OR_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_OR_ext")));
uint32_t EMIT_OR_reg(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_OR_ext")));
uint32_t EMIT_OR_ext(struct TranslatorContext* ctx, uint16_t opcode)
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
        if (immediate) { e.arithmeticImmediate(Arithmetic::OR, width, dest, value); }
        else { e.arithmetic(Arithmetic::OR, width, dest, static_cast<Register>(source)); }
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
            e.arithmeticMemory(Arithmetic::OR, width, Address(base), value, false);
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
            e.arithmetic(Arithmetic::OR, width, value, source);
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

uint32_t EMIT_SBCD_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_SBCD_reg")));
uint32_t EMIT_SBCD_reg(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned source_guest = opcode & 7, dest_guest = (opcode >> 9) & 7;
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    Register source = tc.gpr.allocGPR(), value = tc.gpr.allocGPR();
    Register dest;
    if (opcode & 8) {
        kprintf("[ERROR] SBCD mem is not yet fixed!\n");
        Register base = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 8 + source_guest));
        dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 8 + dest_guest));
        // Source predecrement and load precede the destination, including
        // aliases. As in the original, these accesses retain native pointers.
        e.address(Width::QUAD, base, Address(base, source_guest == 7 ? -2 : -1));
        e.load8(source, base);
        e.address(Width::QUAD, dest, Address(dest, dest_guest == 7 ? -2 : -1));
        e.load8(value, dest);
    } else {
        kprintf("[ERROR] SBCD is not yet fixed!!!\n");
        Register input = static_cast<Register>(RA_MapM68kRegister(ctx, source_guest));
        dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, dest_guest));
        e.extend(Width::BYTE, Width::LONG, source, input, false);
        e.extend(Width::BYTE, Width::LONG, value, dest, false);
    }
    Register low = tc.gpr.allocGPR();
    e.mov32(low, value);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, low, 15);
    e.bit(Bit::TEST, Width::LONG, cc, SRB_X);
    e.arithmetic(Arithmetic::SBB, Width::LONG, value, source);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, source, 15);
    e.bit(Bit::TEST, Width::LONG, cc, SRB_X);
    e.arithmetic(Arithmetic::SBB, Width::LONG, low, source);
    e.mov32(source, value);
    Fixup low_decimal = e.jump(ABOVE_EQUAL);
    e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, value, 6);
    e.bind(low_decimal, e.size());

    // The original takes C/X from the low-corrected difference (-262..255),
    // but the high correction uses the uncorrected byte difference. Keep
    // these distinct for non-decimal input nibbles too. X-only also writes C.
    uint8_t carry_mask = mask & SR_XC;
    if (carry_mask) {
        carry_mask |= SR_C;
        Emu68::M68k::FlagUpdate flags(tc, carry_mask, carry_mask);
        e.bit(Bit::TEST, Width::LONG, value, 31);
        flags.finish();
    }
    e.bit(Bit::TEST, Width::LONG, source, 8);
    Fixup no_borrow = e.jump(ABOVE_EQUAL);
    e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, value, 0x60);
    e.bind(no_borrow, e.size());
    if (opcode & 8) { e.store8(value, dest); }
    else { e.mov(Width::BYTE, dest, value); }
    if (mask & SR_Z) {
        cc = static_cast<Register>(RA_ModifyCC(ctx));
        e.test(Width::BYTE, value, value);
        Fixup zero = e.jump(EQUAL);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~uint32_t(SR_Z));
        e.bind(zero, e.size());
    }
    tc.gpr.freeGPR(source);
    tc.gpr.freeGPR(low);
    tc.gpr.freeGPR(value);
    host_flags = 0;
    EMIT_AdvancePC(ctx, 2);
    return 1;
}
