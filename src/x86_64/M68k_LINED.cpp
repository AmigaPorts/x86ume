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

uint32_t EMIT_ADDA(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ADDA_reg")));
uint32_t EMIT_ADDA_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ADDA_reg")));
uint32_t EMIT_ADDA_ext(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ADDA_reg")));
uint32_t EMIT_ADDA_reg(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t ext_words = 0;
    uint8_t size = opcode & 0x0100 ? 4 : 2;
    uint8_t dest_guest = 8 + ((opcode >> 9) & 7);
    if ((opcode & 0x3f) == 0x3c) {
        uint32_t immediate = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
        if (size == 2) {
            immediate = static_cast<int16_t>(immediate);
            ext_words = 1;
        } else {
            immediate = (immediate << 16) | cache_read_16(ICACHE,
                reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + 1));
            ext_words = 2;
        }
        if (immediate) {
            Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, dest_guest));
            e.address(Width::LONG, dest, Address(dest, static_cast<int32_t>(immediate)));
            tc.gpr.noteZeroExtended(dest);
        }
    } else {
        Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, dest_guest));
        uint8_t source = 0xff;
        EMIT_LoadFromEffectiveAddress(ctx, size == 2 ? 0x82 : 4, &source, opcode & 0x3f,
            &ext_words, size == 4, nullptr);
        // Read the destination after EA side effects, including (An)+ and
        // -(An) aliases. LEA wraps to 32 bits without changing native flags.
        e.address(Width::LONG, dest, Address(dest, static_cast<Register>(source), 0));
        tc.gpr.noteZeroExtended(dest);
        RA_FreeARMRegister(ctx, source);
    }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

static void loadOperand(M68kTranslatorContext& tc, Width width, Register value, Register base)
{
    auto& e = tc.native();
    e.load(width, value, Address(base));
    if (width == Width::LONG) { e.swap32(value); }
    else if (width == Width::WORD) {
        e.shift(Shift::ROR, Width::WORD, value, 8);
        host_flags = 0;
    }
}

static void storeOperand(M68kTranslatorContext& tc, Width width, Register value, Register base)
{
    auto& e = tc.native();
    if (width == Width::LONG) { e.swap32(value); }
    else if (width == Width::WORD) {
        e.shift(Shift::ROR, Width::WORD, value, 8);
        host_flags &= ~(SR_C | SR_V);
    }
    e.store(width, value, Address(base));
}

uint32_t EMIT_ADD(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ADD_ext")));
uint32_t EMIT_ADD_reg(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ADD_ext")));
uint32_t EMIT_ADD_mem(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ADD_ext")));
uint32_t EMIT_ADD_ext(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t update_mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    uint8_t size = 1 << ((opcode >> 6) & 3);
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
        Emu68::M68k::FlagUpdate flags(tc, update_mask, update_mask);
        if (immediate) { e.arithmeticImmediate(Arithmetic::ADD, width, dest, value); }
        else { e.arithmetic(Arithmetic::ADD, width, dest, static_cast<Register>(source)); }
        flags.finish();
        if (width == Width::LONG) {
            tc.gpr.noteZeroExtended(dest);
        }
        RA_FreeARMRegister(ctx, source);
    } else {
        Register source = static_cast<Register>(RA_MapM68kRegister(ctx, (opcode >> 9) & 7));
        uint8_t native_base = 0xff;
        unsigned mode = (opcode >> 3) & 7;
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words,
            mode != 3 && mode != 4, nullptr);
        Register base = static_cast<Register>(native_base);
        unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
        // These accesses use native pre/post-indexed pointers in the original.
        if (mode == 4) { e.address(Width::QUAD, base, Address(base, -static_cast<int>(step))); }
        if (width == Width::BYTE) {
            // Bytes need no endian conversion; use one native read/modify/write.
            Emu68::M68k::FlagUpdate flags(tc, update_mask, update_mask);
            e.arithmeticMemory(Arithmetic::ADD, width, Address(base), source, false);
            flags.finish();
        } else {
            Register value = tc.gpr.allocGPR();
            loadOperand(tc, width, value, base);
            Emu68::M68k::FlagUpdate flags(tc, update_mask, update_mask);
            e.arithmetic(Arithmetic::ADD, width, value, source);
            flags.finish();
            storeOperand(tc, width, value, base);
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

uint32_t EMIT_ADDX(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ADDX_mem")));
uint32_t EMIT_ADDX_reg(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_ADDX_mem")));
uint32_t EMIT_ADDX_mem(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t update_mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned size = 1u << ((opcode >> 6) & 3);
    Width width = static_cast<Width>(size);
    unsigned source_guest = opcode & 7, dest_guest = (opcode >> 9) & 7;
    bool memory = opcode & 8;
    // Byte/word ADDX in the original writes C and V together whenever either
    // is live, or X is live. Preserve those guest writes even for partial masks.
    if (size < 4 && (update_mask & SR_XVC)) { update_mask |= SR_C | SR_V; }
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    Register carry = cc;
    if (update_mask & SR_X) {
        carry = tc.gpr.allocGPR();
        e.mov32(carry, cc);
    }
    Register source, dest, base = NO_REGISTER;
    if (memory) {
        Register source_base = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 8 + source_guest));
        base = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 8 + dest_guest));
        source = tc.gpr.allocGPR();
        dest = tc.gpr.allocGPR();
        // Source is fetched before decrementing the destination, including
        // when both operands use the same An. A7 byte steps are two bytes.
        unsigned source_step = size == 1 && source_guest == 7 ? 2 : size;
        unsigned dest_step = size == 1 && dest_guest == 7 ? 2 : size;
        e.address(Width::QUAD, source_base, Address(source_base, -static_cast<int>(source_step)));
        loadOperand(tc, width, source, source_base);
        e.address(Width::QUAD, base, Address(base, -static_cast<int>(dest_step)));
        loadOperand(tc, width, dest, base);
    } else {
        source = static_cast<Register>(RA_MapM68kRegister(ctx, source_guest));
        dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, dest_guest));
    }
    Emu68::M68k::FlagUpdate flags(tc, update_mask, update_mask, true);
    e.bit(Bit::TEST, Width::LONG, carry, uint8_t(SRB_X));
    e.arithmetic(Arithmetic::ADC, width, dest, source);
    flags.finish();
    if (!memory && width == Width::LONG) {
        tc.gpr.noteZeroExtended(dest);
    }
    if (memory) { storeOperand(tc, width, dest, base); }
    RA_FreeARMRegister(ctx, dest);
    RA_FreeARMRegister(ctx, source);
    if (carry != cc) { tc.gpr.freeGPR(carry); }
    EMIT_AdvancePC(ctx, 2);
    return 1;
}
