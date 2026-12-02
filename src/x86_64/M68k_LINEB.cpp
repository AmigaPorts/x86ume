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

static uint32_t emitCompare(struct TranslatorContext* ctx, uint16_t opcode, bool address, bool memory)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    uint8_t update_mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    uint8_t size = address ? (opcode & 0x100 ? 4 : 2) : 1 << ((opcode >> 6) & 3);
    uint8_t source = 0xff, dest = 0xff, ext_words = 0;
    bool immediate = !memory && (opcode & 0x3f) == 0x3c;
    uint32_t value = 0;
    if (memory) {
        // CMPM reads and advances its source before accessing the destination,
        // including when both operands use the same An.
        EMIT_LoadFromEffectiveAddress(ctx, size, &source, 0x18 | (opcode & 7), &ext_words, 1, nullptr);
        EMIT_LoadFromEffectiveAddress(ctx, size, &dest, 0x18 | ((opcode >> 9) & 7), &ext_words, 1, nullptr);
    } else if (immediate) {
        uintptr_t extension = reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr);
        value = size == 4 ? cache_read_32(ICACHE, extension) : cache_read_16(ICACHE, extension);
        ext_words = size == 4 ? 2 : 1;
        if (size == 1) { value &= 0xff; }
        else if (address && size == 2) { value = static_cast<int16_t>(value); }
        // The encoded constant needs no native temporary. With dead flags,
        // consume its extension words without loading either guest operand.
        if (update_mask) {
            dest = RA_MapM68kRegister(ctx, (address ? 8 : 0) + ((opcode >> 9) & 7));
        }
    } else {
        dest = RA_MapM68kRegister(ctx, (address ? 8 : 0) + ((opcode >> 9) & 7));
        EMIT_LoadFromEffectiveAddress(ctx, address && size == 2 ? 0x82 : size, &source, opcode & 0x3f,
            &ext_words, !(address && size == 2), nullptr);
    }
    // Retain EA reads/updates even when no comparison flags remain live.
    if (update_mask) {
        Emu68::M68k::FlagUpdate flags(tc, update_mask, update_mask);
        Width width = address ? Width::LONG : static_cast<Width>(size);
        if (immediate) {
            tc.native().arithmeticImmediate(Arithmetic::CMP, width, static_cast<Register>(dest), value);
        } else {
            tc.native().arithmetic(Arithmetic::CMP, width, static_cast<Register>(dest), static_cast<Register>(source));
        }
        flags.finish();
        tc.next_branch_flags = host_flags;
    }
    RA_FreeARMRegister(ctx, source);
    RA_FreeARMRegister(ctx, dest);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_CMP(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_CMP_ext")));
uint32_t EMIT_CMP_reg(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_CMP_ext")));
uint32_t EMIT_CMP_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_CMP_ext")));
uint32_t EMIT_CMP_ext(struct TranslatorContext* ctx, uint16_t opcode)
{
    return emitCompare(ctx, opcode, false, false);
}

uint32_t EMIT_CMPA(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_CMPA_ext")));
uint32_t EMIT_CMPA_reg(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_CMPA_ext")));
uint32_t EMIT_CMPA_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_CMPA_ext")));
uint32_t EMIT_CMPA_ext(struct TranslatorContext* ctx, uint16_t opcode)
{
    return emitCompare(ctx, opcode, true, false);
}

uint32_t EMIT_CMPM(struct TranslatorContext* ctx, uint16_t opcode)
{
    return emitCompare(ctx, opcode, false, true);
}

uint32_t EMIT_EOR(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_EOR_ext")));
uint32_t EMIT_EOR_reg(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_EOR_ext")));
uint32_t EMIT_EOR_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_EOR_ext")));
uint32_t EMIT_EOR_ext(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t update_mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    uint8_t native_mask = update_mask & SR_NZ;
    // EMIT_GetNZ00 clears additional CCR bits for compound masks. Preserve
    // those original guest writes without copying the ARM flag representation.
    if (__builtin_popcount(update_mask) > 1) {
        if (native_mask != SR_NZ || (update_mask & SR_VC)) {
            update_mask |= native_mask ? SR_NZVC : SR_VC;
        }
    }
    unsigned size = 1u << ((opcode >> 6) & 3);
    Width width = static_cast<Width>(size);
    unsigned mode = (opcode >> 3) & 7;
    uint8_t ext_words = 0;
    Register source = static_cast<Register>(RA_MapM68kRegister(ctx, (opcode >> 9) & 7));
    if (mode == 0) {
        Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
        Emu68::M68k::FlagUpdate flags(tc, update_mask, native_mask);
        e.arithmetic(Arithmetic::XOR, width, dest, source);
        flags.finish();
    } else {
        uint8_t native_base = 0xff;
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words,
            mode != 3 && mode != 4, nullptr);
        Register base = static_cast<Register>(native_base);
        unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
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
            e.arithmeticMemory(Arithmetic::XOR, width, Address(base), value, false);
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
            e.arithmetic(Arithmetic::XOR, width, value, source);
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
    RA_FreeARMRegister(ctx, source);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}
