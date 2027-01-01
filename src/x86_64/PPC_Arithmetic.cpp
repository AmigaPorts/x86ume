/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__

#include "PPC.h"
#include "cache.h"
#include "config.h"

namespace Emu68::PPC::Emit {

using namespace Emu68::X86_64;

static Register nativeRegister(const GPR& reg)
{
    return static_cast<Register>(reg.get());
}

// Consume the native comparison flags before inserting the guest CR field.
// Allocator loads/spills and MOV/CMOV preserve those flags. No host flag word
// or ARM condition-code representation is stored in the guest context.
static GPR selectCondition(PPCTranslatorContext* tc, uint8_t field, Condition less, bool negative)
{
    GPR result_reg = GPR::allocate();
    GPR choice_reg = GPR::allocate();
    Register result = nativeRegister(result_reg);
    Register choice = nativeRegister(choice_reg);
    auto& e = tc->native();

    // The destination is known at translation time. Select the bits in
    // their final positions so the guest does not need a shift after CMOV.
    unsigned shift = 4 * (7 - field);
    e.mov32(result, 4u << shift);
    e.mov32(choice, 2u << shift);
    e.conditionalMove(Width::LONG, result, choice, EQUAL);
    if (negative) {
        e.mov32(choice, 8u << shift);
        e.conditionalMove(Width::LONG, result, choice, less);
    }

    return result_reg;
}

static void storeConditionField(PPCTranslatorContext* tc, uint8_t field, Register result)
{
    Register cr = nativeRegister(tc->mapGPRForReadAndWrite(CRn));
    auto& e = tc->native();
    unsigned shift = 4 * (7 - field);

#if PPC_SO_PROPAGATION
    GPR choice_reg = GPR::allocate();
    Register choice = nativeRegister(choice_reg);
    Register xer = nativeRegister(tc->mapGPRForRead(XERn));
    e.mov32(choice, xer);
    e.shiftRight32(choice, 31);
    if (shift) {
        e.shiftLeft32(choice, shift);
    }
    e.arithmetic(Arithmetic::OR, Width::LONG, result, choice);
#endif

    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cr, ~(0xfu << shift));
    e.arithmetic(Arithmetic::OR, Width::LONG, cr, result);
}

static void setConditionField(PPCTranslatorContext* tc, uint8_t field, Condition less, bool negative = true)
{
    GPR result = selectCondition(tc, field, less, negative);
    storeConditionField(tc, field, nativeRegister(result));
}

static void finishArithmetic(PPCTranslatorContext* tc, bool carry, bool subtract, bool overflow, bool record)
{
    auto& e = tc->native();
    GPR ca, ov, cr;
    // Capture every needed condition before updating XER or CR clobbers flags.
    if (carry) {
        ca = GPR::allocate();
        e.set32(nativeRegister(ca), subtract ? ABOVE_EQUAL : BELOW);
    }
    if (overflow) {
        ov = GPR::allocate();
        e.set32(nativeRegister(ov), OVERFLOW);
    }
    if (record) {
        cr = selectCondition(tc, 0, SIGN, true);
    }
    if (carry || overflow) {
        Register xer = nativeRegister(tc->mapGPRForReadAndWrite(XERn));
        uint32_t mask = (carry ? 0x20000000u : 0) | (overflow ? 0x40000000u : 0);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, xer, ~mask);
        if (carry) {
            e.shiftLeft32(nativeRegister(ca), 29);
            e.arithmetic(Arithmetic::OR, Width::LONG, xer, nativeRegister(ca));
        }
        if (overflow) {
            // OV describes this result. SO remains set after any overflow.
            e.shiftLeft32(nativeRegister(ov), 30);
            e.arithmetic(Arithmetic::OR, Width::LONG, xer, nativeRegister(ov));
            e.shiftLeft32(nativeRegister(ov), 1);
            e.arithmetic(Arithmetic::OR, Width::LONG, xer, nativeRegister(ov));
        }
    }
    if (record) { storeConditionField(tc, 0, nativeRegister(cr)); }
}

static int arithmeticRegister(PPCTranslatorContext* tc, uint32_t opcode, bool subtract, bool carry, bool extended = false)
{
    Register left = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    Register right = nativeRegister(tc->mapGPRForRead((opcode >> 11) & 31));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    auto& e = tc->native();
    if (subtract) {
        if (dest == left && left != right) {
            GPR temporary = GPR::allocate();
            Register tmp = nativeRegister(temporary);
            e.mov32(tmp, right);
            e.arithmetic(Arithmetic::SUB, Width::LONG, tmp, left);
            e.mov32(dest, tmp);
        } else {
            if (dest != right) { e.mov32(dest, right); }
            e.arithmetic(Arithmetic::SUB, Width::LONG, dest, left);
        }
    } else if (!carry && !(opcode & 0x401) && dest != left && dest != right) {
        // LEA supplies the three-register add without a copy when no flags are needed.
        e.address(Width::LONG, dest, Address(left, right, 0));
    } else {
        Register source = right;
        if (dest == right) { source = left; }
        else if (dest != left) { e.mov32(dest, left); }
        if (extended) {
            Register xer = nativeRegister(tc->mapGPRForRead(XERn));
            e.bit(Bit::TEST, Width::LONG, xer, uint8_t(29));
        }
        e.arithmetic(extended ? Arithmetic::ADC : Arithmetic::ADD, Width::LONG, dest, source);
    }
    finishArithmetic(tc, carry, subtract, opcode & 0x400, opcode & 1);
    tc->advancePC(4);
    return 1;
}

int addx(PPCTranslatorContext* tc, uint32_t opcode) { return arithmeticRegister(tc, opcode, false, false); }
int addcx(PPCTranslatorContext* tc, uint32_t opcode) { return arithmeticRegister(tc, opcode, false, true); }
int addex(PPCTranslatorContext* tc, uint32_t opcode) { return arithmeticRegister(tc, opcode, false, true, true); }
int subfx(PPCTranslatorContext* tc, uint32_t opcode) { return arithmeticRegister(tc, opcode, true, false); }
int subfcx(PPCTranslatorContext* tc, uint32_t opcode) { return arithmeticRegister(tc, opcode, true, true); }

int subfex(PPCTranslatorContext* tc, uint32_t opcode)
{
    Register ra = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    Register rb = nativeRegister(tc->mapGPRForRead((opcode >> 11) & 31));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    Register xer = nativeRegister(tc->mapGPRForRead(XERn));
    GPR tmp = GPR::allocate();
    Register result = nativeRegister(tmp);
    auto& e = tc->native();
    e.mov32(result, ra);
    e.complement(Width::LONG, result);
    e.bit(Bit::TEST, Width::LONG, xer, uint8_t(29));
    e.arithmetic(Arithmetic::ADC, Width::LONG, result, rb);
    e.mov32(dest, result);
    finishArithmetic(tc, true, false, opcode & 0x400, opcode & 1);
    tc->advancePC(4);
    return 1;
}

static int extendedImmediate(PPCTranslatorContext* tc, uint32_t opcode, bool complement, uint32_t addend)
{
    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    Register xer = nativeRegister(tc->mapGPRForRead(XERn));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    auto& e = tc->native();

    if (source != dest) { e.mov32(dest, source); }
    if (complement) { e.complement(Width::LONG, dest); }
    e.bit(Bit::TEST, Width::LONG, xer, uint8_t(29));
    e.arithmeticImmediate(Arithmetic::ADC, Width::LONG, dest, addend);
    finishArithmetic(tc, true, false, opcode & 0x400, opcode & 1);
    tc->advancePC(4);
    return 1;
}

int addzex(PPCTranslatorContext* tc, uint32_t opcode)
{
    return extendedImmediate(tc, opcode, false, 0);
}

int addmex(PPCTranslatorContext* tc, uint32_t opcode)
{
    return extendedImmediate(tc, opcode, false, UINT32_MAX);
}

int subfzex(PPCTranslatorContext* tc, uint32_t opcode)
{
    return extendedImmediate(tc, opcode, true, 0);
}

int subfmex(PPCTranslatorContext* tc, uint32_t opcode)
{
    return extendedImmediate(tc, opcode, true, UINT32_MAX);
}

static int arithmeticImmediate(PPCTranslatorContext* tc, uint32_t opcode, bool subtract, bool record)
{
    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    uint32_t immediate = static_cast<int16_t>(opcode);
    auto& e = tc->native();
    if (subtract) {
        GPR temporary;
        Register result = dest;
        if (dest == source) { temporary = GPR::allocate(); result = nativeRegister(temporary); }
        e.mov32(result, immediate);
        e.arithmetic(Arithmetic::SUB, Width::LONG, result, source);
        if (result != dest) { e.mov32(dest, result); }
    } else {
        if (dest != source) { e.mov32(dest, source); }
        e.arithmeticImmediate(Arithmetic::ADD, Width::LONG, dest, immediate);
    }
    finishArithmetic(tc, true, subtract, false, record);
    tc->advancePC(4);
    return 1;
}

int addic(PPCTranslatorContext* tc, uint32_t opcode) { return arithmeticImmediate(tc, opcode, false, false); }
int addic_dot(PPCTranslatorContext* tc, uint32_t opcode) { return arithmeticImmediate(tc, opcode, false, true); }
int subfic(PPCTranslatorContext* tc, uint32_t opcode) { return arithmeticImmediate(tc, opcode, true, false); }

int negx(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x0000f800) { return -1; }
    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    if (dest != source) { tc->native().mov32(dest, source); }
    tc->native().negate(Width::LONG, dest);
    finishArithmetic(tc, false, false, opcode & 0x400, opcode & 1);
    tc->advancePC(4);
    return 1;
}

int mulli(PPCTranslatorContext* tc, uint32_t opcode)
{
    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    tc->native().multiplyImmediate(Width::LONG, dest, source, static_cast<int16_t>(opcode));
    tc->advancePC(4);
    return 1;
}

int mullwx(PPCTranslatorContext* tc, uint32_t opcode)
{
    Register left = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    Register right = nativeRegister(tc->mapGPRForRead((opcode >> 11) & 31));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    auto& e = tc->native();
    if (dest == right) { e.multiplyLow(Width::LONG, dest, left); }
    else {
        if (dest != left) { e.mov32(dest, left); }
        e.multiplyLow(Width::LONG, dest, right);
    }

    // IMUL supplies OF but leaves the sign and zero flags undefined.
    if (opcode & 0x400) {
        finishArithmetic(tc, false, false, true, false);
    }

    if (opcode & 1) {
        e.test(Width::LONG, dest, dest);
        setConditionField(tc, 0, SIGN);
    }
    tc->advancePC(4);
    return 1;
}

static int multiplyHigh(PPCTranslatorContext* tc, uint32_t opcode, bool is_signed)
{
    if (opcode & 0x400) { return -1; }
    Register left = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    Register right = nativeRegister(tc->mapGPRForRead((opcode >> 11) & 31));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    auto& e = tc->native();
    // A full 32x32 product fits in 64 bits. Widen copies, preserving cached
    // sources and avoiding fixed RAX/RDX spills for the implicit multiply.
    GPR temporary;
    Register factor = dest;
    if (left != right) {
        temporary = GPR::allocate();
        factor = nativeRegister(temporary);
        e.extend(Width::LONG, Width::QUAD, factor, right, is_signed);
    }
    e.extend(Width::LONG, Width::QUAD, dest, left, is_signed);
    e.multiplyLow(Width::QUAD, dest, factor);
    e.shift(Shift::SHR, Width::QUAD, dest, 32);
    if (opcode & 1) {
        e.test(Width::LONG, dest, dest);
        setConditionField(tc, 0, SIGN);
    }
    tc->advancePC(4);
    return 1;
}

int mulhwx(PPCTranslatorContext* tc, uint32_t opcode) { return multiplyHigh(tc, opcode, true); }
int mulhwux(PPCTranslatorContext* tc, uint32_t opcode) { return multiplyHigh(tc, opcode, false); }

static int divideRegister(PPCTranslatorContext* tc, uint32_t opcode, bool is_signed)
{
    Register quotient = tc->allocNativeRegister(RAX);
    Register remainder = tc->allocNativeRegister(RDX);
    Register left = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    Register right = nativeRegister(tc->mapGPRForRead((opcode >> 11) & 31));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    GPR overflow;
    if (opcode & 0x400) { overflow = GPR::allocate(); }
    auto& e = tc->native();
    e.mov32(quotient, left);
    e.test(Width::LONG, right, right);
    if (opcode & 0x400) { e.set32(nativeRegister(overflow), EQUAL); }
    Fixup zero = e.jump(EQUAL);
    Fixup negative{};
    if (is_signed) {
        // Negating handles every /-1 case, including INT_MIN, without #DE.
        e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, right, UINT32_MAX);
        negative = e.jump(EQUAL);
        e.signExtendDividend(Width::LONG);
    } else {
        e.xor32(remainder, remainder);
    }
    e.divide(Width::LONG, right, is_signed);
    Fixup done = e.jump();
    Fixup negated{};
    if (is_signed) {
        e.bind(negative, e.size());
        e.negate(Width::LONG, quotient);
        if (opcode & 0x400) {
            // NEG overflows only for INT_MIN. The divisor test cleared ov.
            e.set8(nativeRegister(overflow), OVERFLOW);
        }
        negated = e.jump();
    }
    e.bind(zero, e.size());
    e.xor32(quotient, quotient);
    e.bind(done, e.size());
    if (is_signed) { e.bind(negated, e.size()); }
    e.mov32(dest, quotient);
    tc->freeARMRegister(quotient);
    tc->freeARMRegister(remainder);
    if (opcode & 0x400) {
        // Replace OV and set sticky SO only on overflow.
        Register xer = nativeRegister(tc->mapGPRForReadAndWrite(XERn));
        Register ov = nativeRegister(overflow);
        e.negate(Width::LONG, ov);
        e.shiftLeft32(ov, 30);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, xer, ~0x40000000u);
        e.arithmetic(Arithmetic::OR, Width::LONG, xer, ov);
    }
    if (opcode & 1) {
        e.test(Width::LONG, dest, dest);
        setConditionField(tc, 0, SIGN);
    }
    tc->advancePC(4);
    return 1;
}

int divwx(PPCTranslatorContext* tc, uint32_t opcode) { return divideRegister(tc, opcode, true); }
int divwux(PPCTranslatorContext* tc, uint32_t opcode) { return divideRegister(tc, opcode, false); }

static void storeShiftCarry(PPCTranslatorContext* tc, Register carry)
{
    Register xer = nativeRegister(tc->mapGPRForReadAndWrite(XERn));
    auto& e = tc->native();
    e.set32(carry, NOT_EQUAL);
    e.shiftLeft32(carry, 29);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, xer, ~0x20000000u);
    e.arithmetic(Arithmetic::OR, Width::LONG, xer, carry);
}

static int shiftRegister(PPCTranslatorContext* tc, uint32_t opcode, Shift operation)
{
    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;
    // Retain a cached CL operand when the result does not overwrite it.
    bool cached_count = tc->tryGetGPR(rb).get() == RCX && ra != rb;
    Register count = cached_count ? RCX : tc->allocNativeRegister(RCX);
    Register source = nativeRegister(tc->mapGPRForRead(rs));
    Register amount = nativeRegister(tc->mapGPRForRead(rb));
    Register dest = nativeRegister(tc->mapGPRForWrite(ra));
    auto& e = tc->native();
    if (count != amount) { e.mov32(count, amount); }
    if (operation == Shift::SAR) {
        GPR selected_reg = GPR::allocate();
        GPR mask_reg = GPR::allocate();
        Register selected = nativeRegister(selected_reg);
        Register mask = nativeRegister(mask_reg);
        // Preserve the original CA calculation: discarded nonzero bits from
        // negative sources, using the low six count bits for its mask.
        e.mov32(selected, uint32_t(0));
        e.test(Width::LONG, source, source);
        e.conditionalMove(Width::LONG, selected, source, SIGN);
        e.mov32(mask, uint32_t(1));
        e.shiftCl(Shift::SHL, Width::QUAD, mask);
        e.arithmeticImmediate(Arithmetic::SUB, Width::QUAD, mask, 1);
        e.test(Width::LONG, selected, mask);
        storeShiftCarry(tc, mask);
    }
    if (dest != source) {
        e.mov32(dest, source);
    }

    if (operation == Shift::ROL) {
        e.shiftCl(operation, Width::LONG, dest);
    } else {
        e.extend(Width::LONG, Width::QUAD, dest, dest, operation == Shift::SAR);
        e.shiftCl(operation, Width::QUAD, dest);
        e.mov32(dest, dest);
    }
    if (!cached_count) { tc->freeARMRegister(count); }
    bool flags_set = false;
    if (operation == Shift::ROL) {
        unsigned mb = (opcode >> 6) & 31;
        unsigned me = (opcode >> 1) & 31;
        if (((me - mb) & 31) != 31) {
            // Retain the original mask, including its mb > me case.
            unsigned width = 1 + ((me - mb) & 31);
            unsigned rotation = (me + 1) & 31;
            uint32_t mask = (1u << width) - 1;
            mask = (mask >> rotation) | (mask << ((32 - rotation) & 31));
            e.arithmeticImmediate(Arithmetic::AND, Width::LONG, dest, mask);
            flags_set = true;
        }
    }
    if (opcode & 1) {
        // A zero shift leaves native flags untouched, so classify the result.
        if (!flags_set) { e.test(Width::LONG, dest, dest); }
        setConditionField(tc, 0, SIGN);
    }
    tc->advancePC(4);
    return 1;
}

int slwx(PPCTranslatorContext* tc, uint32_t opcode) { return shiftRegister(tc, opcode, Shift::SHL); }
int srwx(PPCTranslatorContext* tc, uint32_t opcode) { return shiftRegister(tc, opcode, Shift::SHR); }
int srawx(PPCTranslatorContext* tc, uint32_t opcode) { return shiftRegister(tc, opcode, Shift::SAR); }
int rlwnmx(PPCTranslatorContext* tc, uint32_t opcode) { return shiftRegister(tc, opcode, Shift::ROL); }

int srawix(PPCTranslatorContext* tc, uint32_t opcode)
{
    uint8_t sh = (opcode >> 11) & 31;
    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 21) & 31));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 16) & 31));
    auto& e = tc->native();
    if (sh) {
        GPR selected_reg = GPR::allocate();
        Register selected = nativeRegister(selected_reg);
        e.mov32(selected, uint32_t(0));
        e.test(Width::LONG, source, source);
        e.conditionalMove(Width::LONG, selected, source, SIGN);
        e.testImmediate(Width::LONG, selected, (1u << sh) - 1);
        storeShiftCarry(tc, selected);
    } else {
        Register xer = nativeRegister(tc->mapGPRForReadAndWrite(XERn));
        e.bit(Bit::RESET, Width::LONG, xer, uint8_t(29));
    }
    if (dest != source) { e.mov32(dest, source); }
    if (sh) { e.shiftSigned32(dest, sh); }
    if (opcode & 1) {
        e.test(Width::LONG, dest, dest);
        setConditionField(tc, 0, SIGN);
    }
    tc->advancePC(4);
    return 1;
}

int addi(PPCTranslatorContext* tc, uint32_t opcode)
{
    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    int32_t immediate = static_cast<int16_t>(opcode);
    if (ra == 0) {
        tc->emitLoadImmediate(tc->mapGPRForWrite(rd), immediate);
    } else {
        Register source = nativeRegister(tc->mapGPRForRead(ra));
        Register dest = nativeRegister(tc->mapGPRForWrite(rd));
        if (immediate || source != dest) { tc->native().address(Width::LONG, dest, Address(source, immediate)); }
    }
    tc->advancePC(4);
    return 1;
}

int addis(PPCTranslatorContext* tc, uint32_t opcode)
{
    uint8_t rd = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint32_t immediate = opcode << 16;
    if (ra == 0) {
        Register dest = nativeRegister(tc->mapGPRForWrite(rd));
        // A lookahead must not fetch from a different translation page.
        uintptr_t pc = reinterpret_cast<uintptr_t>(tc->instructionAddress(tc->getPC()));
        uint32_t next = TranslationLookasideBuffer::bytesRemaining(pc) >= 8 ? cache_read_32_phys(ICACHE, pc + 4) : 0;
        uint32_t expected = (rd << 21) | (rd << 16);
        uint32_t pair = next & 0xffff0000;
        if (pair == (expected | (24u << 26))) {
            immediate |= next & 0xffff;
        } else if (pair == (expected | (14u << 26))) {
            // ADDI with rA = 0 ignores the upper half loaded into r0.
            immediate = (rd ? immediate : 0u) + static_cast<int16_t>(next);
        } else {
            tc->emitLoadImmediate(dest, immediate);
            tc->advancePC(4);
            return 1;
        }
        tc->emitLoadImmediate(dest, immediate);
        tc->advancePC(8);
        return 2;
    } else {
        Register source = nativeRegister(tc->mapGPRForRead(ra));
        Register dest = nativeRegister(tc->mapGPRForWrite(rd));
        if (immediate || source != dest) {
            tc->native().address(Width::LONG, dest, Address(source, static_cast<int32_t>(immediate)));
        }
    }
    tc->advancePC(4);
    return 1;
}

int cmpi(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x00600000) { return -1; }
    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    int32_t immediate = static_cast<int16_t>(opcode);
    tc->native().arithmeticImmediate(Arithmetic::CMP, Width::LONG, source, immediate);
    setConditionField(tc, (opcode >> 23) & 7, LESS);
    tc->advancePC(4);
    return 1;
}

int cmpli(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x00600000) { return -1; }
    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    tc->native().arithmeticImmediate(Arithmetic::CMP, Width::LONG, source, opcode & 0xffff);
    setConditionField(tc, (opcode >> 23) & 7, BELOW);
    tc->advancePC(4);
    return 1;
}

int cmp(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x00600001) { return -1; }
    Register left = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    Register right = nativeRegister(tc->mapGPRForRead((opcode >> 11) & 31));
    tc->native().arithmetic(Arithmetic::CMP, Width::LONG, left, right);
    setConditionField(tc, (opcode >> 23) & 7, LESS);
    tc->advancePC(4);
    return 1;
}

int cmpl(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x00600001) { return -1; }
    Register left = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    Register right = nativeRegister(tc->mapGPRForRead((opcode >> 11) & 31));
    tc->native().arithmetic(Arithmetic::CMP, Width::LONG, left, right);
    setConditionField(tc, (opcode >> 23) & 7, BELOW);
    tc->advancePC(4);
    return 1;
}

static int logicalImmediate(PPCTranslatorContext* tc, uint32_t opcode, Arithmetic operation, bool upper)
{
    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint32_t immediate = (opcode & 0xffff) << (upper ? 16 : 0);
    Register source = nativeRegister(tc->mapGPRForRead(rs));
    Register dest = nativeRegister(tc->mapGPRForWrite(ra));
    auto& e = tc->native();
    if (source != dest) { e.mov32(dest, source); }
    if (immediate || operation == Arithmetic::AND) {
        e.arithmeticImmediate(operation, Width::LONG, dest, immediate);
    }
    if (operation == Arithmetic::AND) {
        setConditionField(tc, 0, SIGN, (immediate & 0x80000000u) != 0);
    }
    tc->advancePC(4);
    return 1;
}

int ori(PPCTranslatorContext* tc, uint32_t opcode) { return logicalImmediate(tc, opcode, Arithmetic::OR, false); }
int oris(PPCTranslatorContext* tc, uint32_t opcode) { return logicalImmediate(tc, opcode, Arithmetic::OR, true); }
int andi_dot(PPCTranslatorContext* tc, uint32_t opcode) { return logicalImmediate(tc, opcode, Arithmetic::AND, false); }
int andis_dot(PPCTranslatorContext* tc, uint32_t opcode) { return logicalImmediate(tc, opcode, Arithmetic::AND, true); }
int xori(PPCTranslatorContext* tc, uint32_t opcode) { return logicalImmediate(tc, opcode, Arithmetic::XOR, false); }
int xoris(PPCTranslatorContext* tc, uint32_t opcode) { return logicalImmediate(tc, opcode, Arithmetic::XOR, true); }

static int logicalRegister(PPCTranslatorContext* tc, uint32_t opcode, Arithmetic operation,
    bool complement_right = false, bool complement_result = false)
{
    uint8_t rs = (opcode >> 21) & 31;
    uint8_t ra = (opcode >> 16) & 31;
    uint8_t rb = (opcode >> 11) & 31;
    if (rs == rb && (operation == Arithmetic::XOR || complement_right)) {
        Register dest = nativeRegister(tc->mapGPRForWrite(ra));
        bool all_ones = complement_result || operation == Arithmetic::OR;
        if (all_ones) { tc->native().mov32(dest, UINT32_MAX); }
        else { tc->native().xor32(dest, dest); }
        if (opcode & 1) {
            if (all_ones) { tc->native().test(Width::LONG, dest, dest); }
            setConditionField(tc, 0, SIGN);
        }
        tc->advancePC(4);
        return 1;
    }
    Register left = nativeRegister(tc->mapGPRForRead(rs));
    Register right = nativeRegister(tc->mapGPRForRead(rb));
    Register dest = nativeRegister(tc->mapGPRForWrite(ra));
    auto& e = tc->native();
    bool flags_set = false;
    if (complement_right) {
        if (dest != left) {
            if (dest != right) { e.mov32(dest, right); }
            e.complement(Width::LONG, dest);
            e.arithmetic(operation, Width::LONG, dest, left);
        } else {
            GPR temporary = GPR::allocate();
            Register tmp = nativeRegister(temporary);
            e.mov32(tmp, right);
            e.complement(Width::LONG, tmp);
            e.arithmetic(operation, Width::LONG, dest, tmp);
        }
        flags_set = true;
    } else if (left == right && operation != Arithmetic::XOR) {
        if (dest != left) { e.mov32(dest, left); }
    } else {
        // Commutative operations can use an aliased second source in place.
        if (dest == right) { e.arithmetic(operation, Width::LONG, dest, left); }
        else {
            if (dest != left) { e.mov32(dest, left); }
            e.arithmetic(operation, Width::LONG, dest, right);
        }
        flags_set = true;
    }
    if (complement_result) { e.complement(Width::LONG, dest); flags_set = false; }
    if (opcode & 1) {
        if (!flags_set) { e.test(Width::LONG, dest, dest); }
        setConditionField(tc, 0, SIGN);
    }
    tc->advancePC(4);
    return 1;
}

int orx(PPCTranslatorContext* tc, uint32_t opcode)
{
    // Only the non-record form is a yield. OR. must update CR0.
    if (!(opcode & 1) && ((opcode >> 21) & 31) == 27 && ((opcode >> 16) & 31) == 27 &&
        ((opcode >> 11) & 31) == 27) {
        tc->native().pause();
        tc->advancePC(4);
        return 1;
    }
    return logicalRegister(tc, opcode, Arithmetic::OR);
}

int andx(PPCTranslatorContext* tc, uint32_t opcode) { return logicalRegister(tc, opcode, Arithmetic::AND); }
int xorx(PPCTranslatorContext* tc, uint32_t opcode) { return logicalRegister(tc, opcode, Arithmetic::XOR); }
int norx(PPCTranslatorContext* tc, uint32_t opcode) { return logicalRegister(tc, opcode, Arithmetic::OR, false, true); }
int nandx(PPCTranslatorContext* tc, uint32_t opcode) { return logicalRegister(tc, opcode, Arithmetic::AND, false, true); }
int eqvx(PPCTranslatorContext* tc, uint32_t opcode) { return logicalRegister(tc, opcode, Arithmetic::XOR, false, true); }
int andcx(PPCTranslatorContext* tc, uint32_t opcode) { return logicalRegister(tc, opcode, Arithmetic::AND, true); }
int orcx(PPCTranslatorContext* tc, uint32_t opcode) { return logicalRegister(tc, opcode, Arithmetic::OR, true); }

static int extendRegister(PPCTranslatorContext* tc, uint32_t opcode, Width width)
{
    if (opcode & 0x0000f800) { return -1; }
    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 21) & 31));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 16) & 31));
    tc->native().extend(width, Width::LONG, dest, source, true);
    if (opcode & 1) {
        tc->native().test(Width::LONG, dest, dest);
        setConditionField(tc, 0, SIGN);
    }
    tc->advancePC(4);
    return 1;
}

int extsbx(PPCTranslatorContext* tc, uint32_t opcode) { return extendRegister(tc, opcode, Width::BYTE); }
int extshx(PPCTranslatorContext* tc, uint32_t opcode) { return extendRegister(tc, opcode, Width::WORD); }

int cntlzwx(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x0000f800) { return -1; }
    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 21) & 31));
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 16) & 31));
    GPR temporary = GPR::allocate();
    Register tmp = nativeRegister(temporary);
    auto& e = tc->native();
    // BSR's zero result is undefined; select 63 before XOR so zero yields 32.
    // This avoids requiring LZCNT in addition to the existing CPU feature set.
    e.mov32(tmp, uint32_t(63));
    e.bitScan(Width::LONG, dest, source, true);
    e.conditionalMove(Width::LONG, dest, tmp, EQUAL);
    e.arithmeticImmediate(Arithmetic::XOR, Width::LONG, dest, 31);
    if (opcode & 1) { setConditionField(tc, 0, SIGN, false); }
    tc->advancePC(4);
    return 1;
}

static int rotateImmediate(PPCTranslatorContext* tc, uint32_t opcode, bool insert)
{
    unsigned rs = (opcode >> 21) & 31;
    unsigned ra = (opcode >> 16) & 31;
    unsigned sh = (opcode >> 11) & 31;
    unsigned mb = (opcode >> 6) & 31;
    unsigned me = (opcode >> 1) & 31;
    uint32_t mask = (UINT32_MAX >> mb) & (UINT32_MAX << (31 - me));
    if (mb > me) { mask = (UINT32_MAX >> mb) | (UINT32_MAX << (31 - me)); }
    Register source = nativeRegister(tc->mapGPRForRead(rs));
    Register dest = nativeRegister(insert ? tc->mapGPRForReadAndWrite(ra) : tc->mapGPRForWrite(ra));
    bool low_part = mask == 0xff || mask == 0xffff;
    bool merge = insert && mask != UINT32_MAX && !low_part;
    GPR temporary;
    Register result = dest;
    if (merge) {
        temporary = GPR::allocate();
        result = nativeRegister(temporary);
    }
    auto& e = tc->native();
    bool flags_set = false;
    if (low_part && insert) {
        if (sh) {
            temporary = GPR::allocate();
            Register rotated = nativeRegister(temporary);
            e.mov32(rotated, source);
            e.shift(Shift::ROL, Width::LONG, rotated, sh);
            source = rotated;
        }
        // A partial move preserves the upper bits. Record forms test the full result below.
        if (dest != source) {
            e.mov(mask == 0xff ? Width::BYTE : Width::WORD, dest, source);
        }
    } else if (!sh && low_part && !(opcode & 1)) {
        // MOVZX combines the copy and mask. Keep AND when CR0 needs its flags.
        e.extend(mask == 0xff ? Width::BYTE : Width::WORD, Width::LONG, result, source, false);
    } else {
        if (result != source) {
            e.mov32(result, source);
        }
        if (!insert && mb == 0 && me == 31 - sh) {
            if (sh) {
                e.shiftLeft32(result, sh);
                flags_set = true;
            }
        } else if (!insert && me == 31 && sh == 32 - mb) {
            e.shiftRight32(result, 32 - sh);
            flags_set = true;
        } else {
            if (sh) {
                e.shift(Shift::ROL, Width::LONG, result, sh);
            }
            if (mask != UINT32_MAX) {
                e.arithmeticImmediate(Arithmetic::AND, Width::LONG, result, mask);
                flags_set = true;
            }
        }
    }
    if (merge) {
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, dest, ~mask);
        e.arithmetic(Arithmetic::OR, Width::LONG, dest, result);
        flags_set = true;
    }
    if (opcode & 1) {
        if (!flags_set) {
            e.test(Width::LONG, dest, dest);
        }
        // RLWIMI can retain the original sign bit outside the mask.
        setConditionField(tc, 0, SIGN, insert || (mask & 0x80000000u));
    }
    tc->advancePC(4);
    return 1;
}

int rlwimix(PPCTranslatorContext* tc, uint32_t opcode)
{
    return rotateImmediate(tc, opcode, true);
}

int rlwinmx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return rotateImmediate(tc, opcode, false);
}

int mtcrf(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x00100801) { return -1; }
    unsigned fields = (opcode >> 12) & 255;
    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 21) & 31));
    Register cr = nativeRegister(tc->mapGPRForReadAndWrite(CRn));
    auto& e = tc->native();
    if (fields == 255) { e.mov32(cr, source); }
    else if (fields) {
        uint32_t mask = 0;
        for (unsigned i = 0; i < 8; ++i) {
            if (fields & (1u << i)) { mask |= 15u << (4 * i); }
        }
        GPR temporary = GPR::allocate();
        Register value = nativeRegister(temporary);
        e.mov32(value, source);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, value, mask);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cr, ~mask);
        e.arithmetic(Arithmetic::OR, Width::LONG, cr, value);
    }
    tc->advancePC(4);
    return 1;
}

} // namespace Emu68::PPC::Emit
