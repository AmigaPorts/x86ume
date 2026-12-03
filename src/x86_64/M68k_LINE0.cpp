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
#include "support.h"
#include "cache.h"

using Emu68::M68k::M68kTranslatorContext;
using namespace Emu68::X86_64;

static uint32_t immediateCCR(struct TranslatorContext* ctx, Arithmetic operation)
{
    auto& e = M68kTranslatorContext::from(ctx).native();
    uint16_t value = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    value &= SR_CCR;
    // Retain the original ANDI behavior for unused bits 5..7, too. Native CCR
    // storage is canonical, so immediates do not need ARM's C/V permutation.
    if (operation == Arithmetic::AND) { value |= 0xff00; }
    if (operation == Arithmetic::AND || value != 0) {
        Register cc = static_cast<Register>(RA_ModifyCC(ctx));
        e.arithmeticImmediate(operation, Width::LONG, cc, value);
        // The resulting native flags describe the SR integer, not the CCR.
        host_flags = 0;
    }
    EMIT_AdvancePC(ctx, 4);
    ++ctx->tc_M68kCodePtr;
    return 1;
}

uint32_t EMIT_ORI_TO_CCR(struct TranslatorContext* ctx, uint16_t)
{
    return immediateCCR(ctx, Arithmetic::OR);
}

uint32_t EMIT_ANDI_TO_CCR(struct TranslatorContext* ctx, uint16_t)
{
    return immediateCCR(ctx, Arithmetic::AND);
}

uint32_t EMIT_EORI_TO_CCR(struct TranslatorContext* ctx, uint16_t)
{
    return immediateCCR(ctx, Arithmetic::XOR);
}

uint32_t EMIT_MOVEP(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    int32_t offset = static_cast<int16_t>(cache_read_16(ICACHE,
        reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)));
    Register an = static_cast<Register>(RA_MapM68kRegister(ctx, 8 + (opcode & 7)));
    unsigned guest = (opcode >> 9) & 7;
    bool writing = opcode & 0x80;
    unsigned size = opcode & 0x40 ? 4 : 2;
    Register dn = writing ? static_cast<Register>(RA_MapM68kRegister(ctx, guest)) :
        size == 2 ? static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, guest)) :
        static_cast<Register>(tc.changed(tc.gpr.mapGPRForWrite(guest)));
    Register temporary = writing || size == 2 ? static_cast<Register>(RA_AllocARMRegister(ctx)) : NO_REGISTER;
    Register addr = an;
    if (offset) {
        addr = static_cast<Register>(RA_AllocARMRegister(ctx));
        e.address(Width::LONG, addr, Address(an, offset));
    }

    // Keep the original ascending byte-access order and two-byte spacing.
    // Wider accesses would touch unrelated peripheral registers.
    if (writing) {
        e.mov32(temporary, dn);
        if (size == 4) { e.swap32(temporary); }
        else { e.shift(Shift::SHR, Width::LONG, temporary, 8); }
        for (unsigned byte = 0; byte + 1 < size; ++byte) {
            if (byte) { e.shift(Shift::SHR, Width::LONG, temporary, 8); }
            e.store8(temporary, addr, byte * 2);
        }
        e.store8(dn, addr, (size - 1) * 2);
    } else {
        Register result = size == 4 ? dn : temporary;
        e.load8(result, addr);
        for (unsigned byte = 1; byte < size; ++byte) {
            e.shift(Shift::SHL, Width::LONG, result, 8);
            e.loadPartial(Width::BYTE, result, Address(addr, byte * 2));
        }
        if (size == 2) { e.mov(Width::WORD, dn, result); }
    }
    host_flags = 0;
    RA_FreeARMRegister(ctx, addr);
    RA_FreeARMRegister(ctx, temporary);
    EMIT_AdvancePC(ctx, 4);
    ++ctx->tc_M68kCodePtr;
    return 1;
}

uint32_t EMIT_CMP2(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uint32_t opcode_address = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr - 1));
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    unsigned size = 1u << ((opcode >> 9) & 3);
    Register reg = static_cast<Register>(RA_MapM68kRegister(ctx, extension >> 12));
    uint8_t ea = 0xff, ext_words = 1;
    EMIT_LoadFromEffectiveAddress(ctx, 0, &ea, opcode & 0x3f, &ext_words, 1, nullptr);
    Register lower = static_cast<Register>(RA_AllocARMRegister(ctx));
    Register higher = static_cast<Register>(RA_AllocARMRegister(ctx));
    Register value = static_cast<Register>(RA_AllocARMRegister(ctx));
    Register cc = static_cast<Register>(RA_ModifyCC(ctx));
    for (unsigned i = 0; i < 2; ++i) {
        Register bound = i ? higher : lower;
        if (size == 1) {
            e.loadSigned(Width::BYTE, Width::LONG, bound, Address(static_cast<Register>(ea), i));
        } else if (size == 2) {
            e.load16(bound, static_cast<Register>(ea), i * 2);
            e.shift(Shift::ROR, Width::WORD, bound, 8);
            e.extend(Width::WORD, Width::LONG, bound, bound, true);
        } else {
            e.load32(bound, static_cast<Register>(ea), i * 4);
            e.swap32(bound);
        }
    }
    if (!(extension & 0x8000) && size < 4) {
        e.extend(size == 1 ? Width::BYTE : Width::WORD, Width::LONG, value, reg, true);
    } else { e.mov32(value, reg); }
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~static_cast<uint32_t>(SR_Z | SR_C));

    // Unsigned distance from the lower bound handles both ordinary and
    // reversed intervals. Endpoints set Z and never set C, including equal
    // bounds. An keeps its full width; Dn uses the instruction's signed size.
    e.arithmetic(Arithmetic::SUB, Width::LONG, value, lower);
    auto equal_lower = e.jump(EQUAL);
    e.arithmetic(Arithmetic::SUB, Width::LONG, higher, lower);
    e.arithmetic(Arithmetic::CMP, Width::LONG, higher, value);
    auto not_equal = e.jump(NOT_EQUAL);
    e.bind(equal_lower, e.size());
    e.arithmeticImmediate(Arithmetic::OR, Width::LONG, cc, SR_Z);
    e.bind(not_equal, e.size());
    // OR clears native carry at an endpoint; otherwise CMP supplies the
    // out-of-range bit. C was cleared above, so ADC cannot affect other bits.
    e.arithmeticImmediate(Arithmetic::ADC, Width::LONG, cc, 0);
    host_flags = 0;
    RA_FreeARMRegister(ctx, lower);
    RA_FreeARMRegister(ctx, higher);
    RA_FreeARMRegister(ctx, value);
    RA_FreeARMRegister(ctx, ea);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;

    if (extension & 0x0800) {
        EMIT_FlushPC(ctx);
        e.bit(Bit::TEST, Width::LONG, cc, SRB_C);
        auto outside = e.jump(BELOW);
        auto saved = tc.save();
        auto start = e.position();
        EMIT_Exception(ctx, VECTOR_CHK, 2, opcode_address);
        tc.conditionalExit(1);
        tc.restore(saved, true);
        tc.pending_exit = {start.offset, e.size(), outside, true};
        tc.pending_exit.instruction_count = e.instructionCount() - start.instruction_count;
    }
    return 1;
}

uint32_t EMIT_MOVES(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    unsigned guest = extension >> 12;
    unsigned size = 1u << ((opcode >> 6) & 3);
    unsigned mode = (opcode >> 3) & 7;
    bool alias = guest == 8u + (opcode & 7) && (mode == 3 || mode == 4);
    EMIT_FlushPC(ctx);
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    e.bit(Bit::TEST, Width::LONG, cc, SRB_S);
    host_flags = 0;
    auto branch = e.jump(ABOVE_EQUAL);
    auto entry = tc.save();

    uint8_t reg = RA_MapM68kRegister(ctx, guest);
    uint8_t ext_words = 1;
    if (extension & 0x0800) {
        if (alias) {
            uint8_t value = RA_AllocARMRegister(ctx);
            // The original stored value changes by the operand size even for
            // A7 byte transfers, whose EA update separately uses two bytes.
            e.address(Width::LONG, static_cast<Register>(value),
                Address(static_cast<Register>(reg), mode == 3 ? static_cast<int>(size) : -static_cast<int>(size)));
            reg = value;
        }
        EMIT_StoreToEffectiveAddress(ctx, size, &reg, opcode & 0x3f, &ext_words, 0);
    } else {
        RA_SetDirtyM68kRegister(ctx, guest);
        if (size == 4 || (guest >= 8 && !alias)) {
            EMIT_LoadFromEffectiveAddress(ctx, size | (size < 4 ? 0x80 : 0), &reg,
                opcode & 0x3f, &ext_words, 0, nullptr);
        } else {
            uint8_t value = 0xff;
            EMIT_LoadFromEffectiveAddress(ctx, size | (guest >= 8 ? 0x80 : 0), &value,
                opcode & 0x3f, &ext_words, 0, nullptr);
            e.mov(guest >= 8 ? Width::LONG : static_cast<Width>(size),
                static_cast<Register>(reg), static_cast<Register>(value));
            RA_FreeARMRegister(ctx, value);
        }
    }
    RA_FreeARMRegister(ctx, reg);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    EMIT_FlushPC(ctx);
    ctx->tc_M68kCodePtr += ext_words;

    // Restore the entry mappings for privilege failure: main-path loads,
    // stores and register changes must not become visible on this exit.
    auto continuation = tc.save();
    tc.restore(entry, true);
    auto start = e.position();
    EMIT_Exception(ctx, VECTOR_PRIVILEGE_VIOLATION, 0);
    tc.conditionalExit(1);
    tc.restore(continuation, true);
    tc.pending_exit = {start.offset, e.size(), branch, true};
    tc.pending_exit.instruction_count = e.instructionCount() - start.instruction_count;
    return 1;
}

static uint32_t immediateSR(struct TranslatorContext* ctx, Arithmetic operation)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uint16_t value = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)) & 0xf71f;
    EMIT_FlushPC(ctx);
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    e.bit(Bit::TEST, Width::LONG, cc, SRB_S);
    host_flags = 0;
    auto branch = e.jump(ABOVE_EQUAL);
    auto entry = tc.save();

    bool switch_stack = operation == Arithmetic::OR ? value & SR_M :
        (operation == Arithmetic::AND ? ~value : value) & (SR_S | SR_M);
    Register old = NO_REGISTER;
    if (switch_stack) {
        old = static_cast<Register>(RA_AllocARMRegister(ctx));
        e.mov32(old, cc);
    }
    if (operation == Arithmetic::AND || value) {
        e.arithmeticImmediate(operation, Width::LONG, cc, value);
        RA_ModifyCC(ctx);
    }
    if (switch_stack) {
        if (operation == Arithmetic::OR) {
            // Preserve the original ORI path: on M=0 -> M=1 it saves A7 to
            // MSP and loads ISP. ANDI/EORI use the ordinary bank selection.
            Register sp = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 15));
            e.bit(Bit::TEST, Width::LONG, old, SRB_M);
            auto unchanged = e.jump(BELOW);
            e.mov32(old, sp);
            e.swap32(old);
            e.store32(old, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, MSP));
            e.load32(sp, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, ISP));
            e.swap32(sp);
            e.bind(unchanged, e.size());
        } else { Emu68::M68k::switchSupervisorStack(tc, cc, old); }
    }
    EMIT_AdvancePC(ctx, 4);
    EMIT_FlushPC(ctx);
    // OR can force IPL >= 6, and AND can force IPL < 6. Otherwise the result
    // depends on the incoming SR and uses the same test as MOVE to SR.
    if (operation == Arithmetic::OR && (value & SR_IPL) >= (6 << SRB_IPL)) {
        e.maskInterrupts(true);
    } else if (operation == Arithmetic::AND && (value & SR_IPL) < (6 << SRB_IPL)) {
        e.maskInterrupts(false);
    } else {
        if (old == NO_REGISTER) { old = static_cast<Register>(RA_AllocARMRegister(ctx)); }
        Emu68::M68k::updateInterruptMask(tc, cc, old);
    }
    RA_FreeARMRegister(ctx, old);
    host_flags = 0;
    ++ctx->tc_M68kCodePtr;
    tc.stop_translation = true;
    Emu68::M68k::privilegeExit(tc, entry, branch);
    return 1;
}

uint32_t EMIT_ORI_TO_SR(struct TranslatorContext* ctx, uint16_t)
{
    return immediateSR(ctx, Arithmetic::OR);
}

uint32_t EMIT_ANDI_TO_SR(struct TranslatorContext* ctx, uint16_t)
{
    return immediateSR(ctx, Arithmetic::AND);
}

uint32_t EMIT_EORI_TO_SR(struct TranslatorContext* ctx, uint16_t)
{
    return immediateSR(ctx, Arithmetic::XOR);
}

static uint32_t bitOperation(struct TranslatorContext* ctx, uint16_t opcode, Bit operation)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    bool update_zero = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1) & SR_Z;
    bool immediate = !(opcode & 0x100);
    bool memory = opcode & 0x38;
    uint8_t ext_words = 0, value = 0xff, base = 0xff, number = 0xff;
    uint8_t bit = 0;
    if (immediate) {
        bit = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)) & (memory ? 7 : 31);
        ++ext_words;
    } else if (update_zero || operation != Bit::TEST) {
        if (memory) {
            number = RA_CopyFromM68kRegister(ctx, (opcode >> 9) & 7);
            e.arithmeticImmediate(Arithmetic::AND, Width::LONG, static_cast<Register>(number), 7);
        } else { number = RA_MapM68kRegister(ctx, (opcode >> 9) & 7); }
    }

    unsigned mode = (opcode >> 3) & 7;
    bool memory_bit = immediate && memory &&
        (operation == Bit::TEST ? update_zero && mode <= 4 : !update_zero);
    int step = (opcode & 7) == 7 ? 2 : 1;
    if (!memory) {
        if (operation != Bit::TEST) { value = RA_MapM68kRegisterForWrite(ctx, opcode & 7); }
        else if (update_zero) { value = RA_MapM68kRegister(ctx, opcode & 7); }
    } else if (operation == Bit::TEST && mode > 4) {
        // Retain the read even when Z is dead, including BTST's #data EA.
        EMIT_LoadFromEffectiveAddress(ctx, 1, &value, opcode & 0x3f, &ext_words, 0, nullptr);
    } else {
        EMIT_LoadFromEffectiveAddress(ctx, 0, &base, opcode & 0x3f, &ext_words, 1, nullptr);
        if (!memory_bit) { value = RA_AllocARMRegister(ctx); }
        // Original native pre/post-indexed accesses retain the full pointer.
        if (mode == 4) {
            e.address(Width::QUAD, static_cast<Register>(base), Address(static_cast<Register>(base), -step));
        }
        if (!memory_bit) { e.load8(static_cast<Register>(value), static_cast<Register>(base)); }
    }

    Register cc = NO_REGISTER, zero = NO_REGISTER;
    if (update_zero) {
        cc = static_cast<Register>(RA_ModifyCC(ctx));
        zero = tc.gpr.allocGPR();
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~uint32_t(SR_Z));
        e.xor32(zero, zero);
    }
    if (memory_bit) {
        // Byte TEST captures the old bit without a load temporary. When Z
        // is dead, a byte logical operation can also perform the write.
        uint32_t bit_mask = 1u << bit;
        Address operand(static_cast<Register>(base));
        if (operation == Bit::TEST) { e.testImmediate(Width::BYTE, operand, bit_mask); }
        else {
            Arithmetic logical = operation == Bit::COMPLEMENT ? Arithmetic::XOR :
                operation == Bit::RESET ? Arithmetic::AND : Arithmetic::OR;
            if (operation == Bit::RESET) { bit_mask = ~bit_mask; }
            e.arithmeticMemoryImmediate(logical, Width::BYTE, operand, bit_mask, false);
        }
    } else if (update_zero || operation != Bit::TEST) {
        // Register BT/BTC/BTR/BTS use the low five index bits and capture the
        // old bit in CF, including when the index aliases the destination.
        if (immediate) { e.bit(operation, Width::LONG, static_cast<Register>(value), bit); }
        else { e.bit(operation, Width::LONG, static_cast<Register>(value), static_cast<Register>(number)); }
    }
    if (update_zero) {
        e.set8(zero, memory_bit ? EQUAL : ABOVE_EQUAL);
        e.address(Width::LONG, cc, Address(cc, zero, 2));
        tc.gpr.freeGPR(zero);
    }
    if (memory && base != 0xff) {
        // Native BT/BTC/BTR/BTS memory operands would exceed a guest byte.
        if (operation != Bit::TEST && !memory_bit) {
            e.store8(static_cast<Register>(value), static_cast<Register>(base));
        }
        if (mode == 3) {
            e.address(Width::QUAD, static_cast<Register>(base), Address(static_cast<Register>(base), step));
        }
        if (mode == 3 || mode == 4) { RA_SetDirtyM68kRegister(ctx, 8 + (opcode & 7)); }
    }
    RA_FreeARMRegister(ctx, number);
    RA_FreeARMRegister(ctx, value);
    RA_FreeARMRegister(ctx, base);
    host_flags = 0;
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_BTST(struct TranslatorContext* ctx, uint16_t opcode)
{
    return bitOperation(ctx, opcode, Bit::TEST);
}

uint32_t EMIT_BCHG(struct TranslatorContext* ctx, uint16_t opcode)
{
    return bitOperation(ctx, opcode, Bit::COMPLEMENT);
}

uint32_t EMIT_BCLR(struct TranslatorContext* ctx, uint16_t opcode)
{
    return bitOperation(ctx, opcode, Bit::RESET);
}

uint32_t EMIT_BSET(struct TranslatorContext* ctx, uint16_t opcode)
{
    return bitOperation(ctx, opcode, Bit::SET);
}

static uint32_t immediateArithmetic(struct TranslatorContext* ctx, uint16_t opcode, Arithmetic operation)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned size = 1u << ((opcode >> 6) & 3);
    Width width = static_cast<Width>(size);
    unsigned mode = (opcode >> 3) & 7;
    bool compare = operation == Arithmetic::CMP;
    uint8_t ext_words = 1;
    uint32_t immediate = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    if (size == 1) { immediate &= 255; }
    else if (size == 4) {
        immediate = (immediate << 16) | cache_read_16(ICACHE,
            reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + ext_words++));
    }
    if (!compare && size < 4 && (mask == SR_N || mask == SR_Z)) {
        kprintf("%s.%s%s with update_mask == SR_%s\n", operation == Arithmetic::ADD ? "ADDI" : "SUBI",
            size == 1 ? "B" : "W", mode ? " (EA)" : "", mask == SR_N ? "N" : "Z");
    }

    // Original compound captures also write NZVC outside the live mask.
    // Without X or C requested, subtraction leaves that additional C as
    // not-borrow. Preserve these guest writes, not the ARM flag encoding.
    uint8_t written = mask;
    bool compound = __builtin_popcount(mask) > ((mask & SR_X) ? 2 : 1);
    if (compound) { written |= SR_NZVC; }
    bool inverse_carry = compound && operation != Arithmetic::ADD && !(mask & SR_XC);
    uint8_t value = 0xff, base = 0xff;
    bool arithmetic = mask || (!compare && immediate);
    unsigned ea = opcode & 0x3f;
    bool displaced_compare = compare && (mode == 5 || ea == 58);
    bool memory_arithmetic = arithmetic && mode != 0 && (!compare || mode <= 4 || displaced_compare) &&
        (size == 1 || (compare && written == SR_Z));
    int32_t offset = 0;
    if (mode == 0) {
        if (arithmetic) {
            value = compare ? RA_MapM68kRegister(ctx, opcode & 7) : RA_MapM68kRegisterForWrite(ctx, opcode & 7);
        }
    } else if (compare && mode > 4 && !memory_arithmetic) {
        EMIT_LoadFromEffectiveAddress(ctx, size, &value, ea, &ext_words, 1, nullptr);
    } else {
        EMIT_LoadFromEffectiveAddress(ctx, 0, &base, ea, &ext_words,
            mode != 3 && mode != 4, displaced_compare ? &offset : nullptr);
        if (!memory_arithmetic) { value = RA_AllocARMRegister(ctx); }
        unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
        if (mode == 4) {
            e.address(Width::QUAD, static_cast<Register>(base), Address(static_cast<Register>(base), -int(step)));
        }
        // Retain the read, store and native pointer updates even with dead
        // flags or an identity immediate. Swap only if arithmetic uses it.
        if (!memory_arithmetic) {
            e.load(width, static_cast<Register>(value), Address(static_cast<Register>(base)));
            if (arithmetic) {
                if (size == 4) { e.swap32(static_cast<Register>(value)); }
                else if (size == 2) { e.shift(Shift::ROR, Width::WORD, static_cast<Register>(value), 8); }
            }
        }
    }
    uint16_t branch = compare && written == SR_Z ? tc.followingZeroBranch(ext_words) : 0;
    if (arithmetic) {
        if (branch) { RA_ModifyCC(ctx); }
        uint8_t update = branch ? 0 : written;
        Emu68::M68k::FlagUpdate flags(tc, update, update);
        if (memory_arithmetic) {
            // Byte arithmetic needs no conversion. Equality also commutes
            // with byte reversal, so wider Z-only compares reverse the constant.
            uint32_t encoded = size == 4 ? BE32(immediate) : size == 2 ? BE16(immediate) : immediate;
            Address operand(static_cast<Register>(base), offset);
            if (displaced_compare) {
                operand = Emu68::M68k::guestMemoryAddress(operand, size, true);
            }
            e.arithmeticMemoryImmediate(operation, width, operand, encoded, false);
        } else { e.arithmeticImmediate(operation, width, static_cast<Register>(value), immediate); }
        flags.finish();
        if (inverse_carry) {
            e.arithmeticImmediate(Arithmetic::XOR, Width::LONG, tc.cc.reg, SR_C);
            host_flags = 0;
        }
    }
    if (base != 0xff) {
        if (!compare && !memory_arithmetic) {
            if (arithmetic) {
                if (size == 4) { e.swap32(static_cast<Register>(value)); }
                else if (size == 2) {
                    e.shift(Shift::ROR, Width::WORD, static_cast<Register>(value), 8);
                    host_flags &= ~SR_VC;
                }
            }
            e.store(width, static_cast<Register>(value), Address(static_cast<Register>(base)));
        }
        unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
        if (mode == 3) {
            e.address(Width::QUAD, static_cast<Register>(base), Address(static_cast<Register>(base), step));
        }
        if (mode == 3 || mode == 4) { RA_SetDirtyM68kRegister(ctx, 8 + (opcode & 7)); }
    }
    RA_FreeARMRegister(ctx, value);
    RA_FreeARMRegister(ctx, base);
    if (branch) { return tc.branchOnZero(branch, ext_words); }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_CMPI(struct TranslatorContext* ctx, uint16_t opcode)
{
    return immediateArithmetic(ctx, opcode, Arithmetic::CMP);
}

uint32_t EMIT_SUBI(struct TranslatorContext* ctx, uint16_t opcode)
{
    return immediateArithmetic(ctx, opcode, Arithmetic::SUB);
}

uint32_t EMIT_ADDI(struct TranslatorContext* ctx, uint16_t opcode)
{
    return immediateArithmetic(ctx, opcode, Arithmetic::ADD);
}

static uint32_t immediateLogical(struct TranslatorContext* ctx, uint16_t opcode, Arithmetic operation)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    uint8_t native_mask = mask & SR_NZ;
    unsigned size = 1u << ((opcode >> 6) & 3);
    Width width = static_cast<Width>(size);
    unsigned mode = (opcode >> 3) & 7;
    uint8_t ext_words = 1;
    uint32_t immediate = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    if (size == 1) { immediate &= 255; }
    else if (size == 4) {
        immediate = (immediate << 16) | cache_read_16(ICACHE,
            reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + ext_words++));
    }
    if (operation == Arithmetic::OR && size < 4 && mask == SR_N) {
        kprintf("ORI.%s%s with update_mask == SR_N\n", size == 1 ? "B" : "W", mode ? " (EA)" : "");
    }
    // Preserve the additional guest CCR clears made by EMIT_GetNZ00.
    if (__builtin_popcount(mask) > 1 && (native_mask != SR_NZ || (mask & SR_VC))) {
        mask |= native_mask ? SR_NZVC : SR_VC;
    }
    if (mode == 0) {
        uint32_t identity = operation == Arithmetic::AND ? UINT32_MAX >> (32 - 8 * size) : 0;
        bool calculate = immediate != identity || native_mask;
        uint8_t dest = calculate ? RA_MapM68kRegisterForWrite(ctx, opcode & 7) : 0xff;
        Emu68::M68k::FlagUpdate flags(tc, mask, native_mask);
        if (calculate) { e.arithmeticImmediate(operation, width, static_cast<Register>(dest), immediate); }
        flags.finish();
        RA_FreeARMRegister(ctx, dest);
    } else {
        uint8_t native_base = 0xff;
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words,
            mode != 3 && mode != 4, nullptr);
        Register base = static_cast<Register>(native_base);
        unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
        if (mode == 4) { e.address(Width::QUAD, base, Address(base, -static_cast<int>(step))); }
        if (size == 1 || !(native_mask & SR_N)) {
            // Bitwise operations and Z commute with byte reversal. Change the
            // immediate's byte order at translation time, keeping the native
            // memory read and write even for an identity immediate.
            if (size == 4) { immediate = __builtin_bswap32(immediate); }
            else if (size == 2) { immediate = __builtin_bswap16(immediate); }
            Emu68::M68k::FlagUpdate flags(tc, mask, native_mask);
            e.arithmeticMemoryImmediate(operation, width, Address(base), immediate, false);
            flags.finish();
        } else {
            Register value = tc.gpr.allocGPR();
            e.load(width, value, Address(base));
            if (size == 4) { e.swap32(value); }
            else { e.shift(Shift::ROR, Width::WORD, value, 8); }
            Emu68::M68k::FlagUpdate flags(tc, mask, native_mask);
            e.arithmeticImmediate(operation, width, value, immediate);
            flags.finish();
            if (size == 4) { e.swap32(value); }
            else { e.shift(Shift::ROR, Width::WORD, value, 8); }
            e.store(width, value, Address(base));
            tc.gpr.freeGPR(value);
        }
        if (mode == 3) { e.address(Width::QUAD, base, Address(base, step)); }
        if (mode == 3 || mode == 4) { RA_SetDirtyM68kRegister(ctx, 8 + (opcode & 7)); }
        RA_FreeARMRegister(ctx, native_base);
    }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_ORI(struct TranslatorContext* ctx, uint16_t opcode)
{
    return immediateLogical(ctx, opcode, Arithmetic::OR);
}

uint32_t EMIT_ANDI(struct TranslatorContext* ctx, uint16_t opcode)
{
    return immediateLogical(ctx, opcode, Arithmetic::AND);
}

uint32_t EMIT_EORI(struct TranslatorContext* ctx, uint16_t opcode)
{
    return immediateLogical(ctx, opcode, Arithmetic::XOR);
}

uint32_t EMIT_CAS2(struct TranslatorContext* ctx, uint16_t opcode) __attribute__((alias("EMIT_CAS")));
uint32_t EMIT_CAS(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    uint8_t written = __builtin_popcount(mask) > 1 ? mask | SR_NZVC : mask;
    bool inverse_carry = written != mask && !(mask & SR_C);
    unsigned size = 1u << (((opcode >> 9) & 3) - 1);
    Width width = static_cast<Width>(size);
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    uint8_t ext_words;
    if ((opcode & 0xfdff) == 0x0cfc) {
        ext_words = 2;
        uint16_t second = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + 1));
        Register rn1 = static_cast<Register>(RA_MapM68kRegister(ctx, extension >> 12));
        Register rn2 = static_cast<Register>(RA_MapM68kRegister(ctx, second >> 12));
        Register du1 = static_cast<Register>(RA_MapM68kRegister(ctx, (extension >> 6) & 7));
        Register du2 = static_cast<Register>(RA_MapM68kRegister(ctx, (second >> 6) & 7));
        Register dc1 = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, extension & 7));
        Register dc2 = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, second & 7));
        Register val1 = tc.gpr.allocGPR(), val2 = tc.gpr.allocGPR();
        Emu68::M68k::FlagUpdate flags(tc, written, written);
        // Both reads precede either comparison, including when the first fails.
        e.load(width, val1, Address(rn1));
        e.load(width, val2, Address(rn2));
        if (size == 4) { e.swap32(val1); e.swap32(val2); }
        else { e.shift(Shift::ROR, width, val1, 8); e.shift(Shift::ROR, width, val2, 8); }
        e.arithmetic(Arithmetic::CMP, width, val1, dc1);
        Fixup first_failed = e.jump(NOT_EQUAL);
        e.arithmetic(Arithmetic::CMP, width, val2, dc2);
        Fixup second_failed = e.jump(NOT_EQUAL);
        // The original CAS2 is a pair of ordinary stores, du2 before du1.
        // Reuse val1 only on success; the failure path still needs both reads.
        e.mov32(val1, du2);
        if (size == 4) { e.swap32(val1); }
        else { e.shift(Shift::ROR, width, val1, 8); }
        e.store(width, val1, Address(rn2));
        e.mov32(val1, du1);
        if (size == 4) { e.swap32(val1); }
        else { e.shift(Shift::ROR, width, val1, 8); }
        e.store(width, val1, Address(rn1));
        if (size == 2 && (written & SR_VC)) { e.arithmetic(Arithmetic::CMP, width, val2, val2); }
        Fixup success = e.jump();
        e.bind(first_failed, e.size());
        e.bind(second_failed, e.size());
        e.mov(width, dc1, val1);
        e.mov(width, dc2, val2);
        e.bind(success, e.size());
        e.memoryFence();
        flags.finish();
        tc.gpr.freeGPR(val1);
        tc.gpr.freeGPR(val2);
    } else {
        ext_words = 1;
        bool atomic = true, unaligned = false;
        if (size > 1) {
            unsigned ea = opcode & 0x3f;
            if (ea == 56 || ea == 57) {
                uint16_t low = cache_read_16(ICACHE,
                    reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + (ea == 56 ? 1 : 2)));
                unaligned = low & (size - 1);
                atomic = !unaligned;
            } else { unaligned = true; }
        }
        unsigned mode = (opcode >> 3) & 7;
        Register retained_base = NO_REGISTER;
        if (atomic && (mode == 2 || mode == 3) && tc.gpr.tryGetGPR(8 + (opcode & 7)) == RAX) {
            // The memory access uses the complete cached native pointer. A
            // forced accumulator spill stores only the architectural low word.
            retained_base = tc.gpr.allocGPR(NO_REGISTER, 1u << RAX);
            e.mov64(retained_base, RAX);
        }
        // CMPXCHG owns RAX. Relocate cached controls before pinning operands;
        // the allocator handles any ordinary guest mapping in that register.
        M68kTranslatorContext::ControlRegister* controls[] = {&tc.cc, &tc.fpcr, &tc.fpsr};
        for (auto* control : controls) {
            if (atomic && control->reg == RAX) {
                Register replacement = tc.gpr.allocGPR();
                e.mov32(replacement, RAX);
                tc.gpr.freeGPR(RAX);
                control->reg = replacement;
            }
        }
        Register observed = tc.gpr.allocGPR(atomic ? RAX : NO_REGISTER);
        Register du = static_cast<Register>(RA_MapM68kRegister(ctx, (extension >> 6) & 7));
        Register dc = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, extension & 7));
        uint8_t native_base = 0xff;
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words,
            mode != 3 && mode != 4, nullptr);
        Register base = static_cast<Register>(native_base);
        if (retained_base != NO_REGISTER) {
            e.mov64(base, retained_base);
            tc.gpr.freeGPR(retained_base);
        }
        unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
        if (mode == 4) { e.address(Width::LONG, base, Address(base, -static_cast<int>(step))); }
        Register replacement = du;
        if (size > 1) {
            replacement = tc.gpr.allocGPR();
            e.mov32(replacement, du);
            if (size == 4) { e.swap32(replacement); }
            else { e.shift(Shift::ROR, width, replacement, 8); }
        }
        Emu68::M68k::FlagUpdate flags(tc, written, written);
        size_t retry = e.size();
        e.load(width, observed, Address(base));
        if (size == 4) { e.swap32(observed); }
        else if (size == 2) { e.shift(Shift::ROR, width, observed, 8); }
        // Compare memory minus Dc, and keep failed comparisons read-only.
        e.arithmetic(Arithmetic::CMP, width, observed, dc);
        Fixup failed = e.jump(NOT_EQUAL), unsafe{}, success{}, stored{};
        if (atomic && unaligned) {
            e.testImmediate(Width::LONG, base, size - 1);
            unsafe = e.jump(NOT_EQUAL);
        }
        if (atomic) {
            if (size == 4) { e.swap32(observed); }
            else if (size == 2) { e.shift(Shift::ROR, width, observed, 8); }
            e.compareExchange(width, Address(base), replacement);
            e.bind(e.jump(NOT_EQUAL), retry);
            success = e.jump();
        }
        if (unaligned) {
            if (atomic) { e.bind(unsafe, e.size()); }
            e.store(width, replacement, Address(base));
            if (atomic && mask) { e.arithmetic(Arithmetic::CMP, width, dc, dc); }
            stored = e.jump();
        }
        e.bind(failed, e.size());
        e.mov(width, dc, observed);
        if (unaligned) { e.bind(stored, e.size()); }
        e.memoryFence();
        // A successful locked CMPXCHG already supplies the required barrier.
        if (atomic) { e.bind(success, e.size()); }
        flags.finish();
        if (mode == 3) { e.address(Width::LONG, base, Address(base, step)); }
        if (mode == 3 || mode == 4) { RA_SetDirtyM68kRegister(ctx, 8 + (opcode & 7)); }
        if (size > 1) { tc.gpr.freeGPR(replacement); }
        tc.gpr.freeGPR(observed);
        RA_FreeARMRegister(ctx, native_base);
    }
    if (inverse_carry) {
        e.arithmeticImmediate(Arithmetic::XOR, Width::LONG, tc.cc.reg, SR_C);
        host_flags = 0;
    }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}
