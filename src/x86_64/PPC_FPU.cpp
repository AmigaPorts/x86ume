/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__

#include <emu68/ppc/Opcode>
#include "PPC.h"
#include "support.h"
#include "config.h"

namespace Emu68::PPC::Emit {

using namespace Emu68::X86_64;

static VectorRegister nativeRegister(const FPR& reg)
{
    return static_cast<VectorRegister>(reg.get());
}

static void roundToSingle(Emitter& e, VectorRegister dest, VectorRegister source)
{
    e.convertScalar(Precision::DOUBLE, Precision::SINGLE, dest, source, source);
    e.convertScalar(Precision::SINGLE, Precision::DOUBLE, dest, dest, dest);
}

#if PPC_NAN_PROPAGATION
static void propagateNaN(Emitter& e, VectorRegister result, VectorRegister a, VectorRegister b,
    VectorRegister c = NO_VECTOR_REGISTER)
{
    GPR bits_reg = GPR::allocate();
    Register bits = static_cast<Register>(bits_reg.get());
    e.compareScalar(Precision::DOUBLE, result, result, true);
    auto ordinary = e.jump(NOT_PARITY);
    e.mov64(bits, UINT64_C(0x7ff8000000000000));
    VectorRegister inputs[] = {c, b, a};
    for (auto input : inputs) {
        if (input == NO_VECTOR_REGISTER) { continue; }
        e.compareScalar(Precision::DOUBLE, input, input, true);
        auto numeric = e.jump(NOT_PARITY);
        e.vectorToInteger(Width::QUAD, bits, input);
        e.bind(numeric, e.size());
    }
    e.bit(Bit::SET, Width::QUAD, bits, uint8_t(51));
    e.integerToVector(Width::QUAD, result, bits);
    e.bind(ordinary, e.size());
}
#endif

static void copyFPSCRField(PPCTranslatorContext* tc, unsigned src, unsigned dst, uint32_t clear)
{
    auto fpscr = static_cast<Register>((clear ? tc->mapGPRForReadAndWrite(FPSCRn) : tc->mapGPRForRead(FPSCRn)).get());
    auto cr = static_cast<Register>(tc->mapGPRForReadAndWrite(CRn).get());
    GPR temporary = GPR::allocate();
    auto bits = static_cast<Register>(temporary.get());
    auto& e = tc->native();

    e.mov32(bits, fpscr);
    if (src != 7) {
        e.shift(Shift::SHR, Width::LONG, bits, 4 * (7 - src));
    }
    if (src) {
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, bits, 15);
    }
    if (dst != 7) {
        e.shiftLeft32(bits, 4 * (7 - dst));
    }

    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cr, ~(15u << (4 * (7 - dst))));
    e.arithmetic(Arithmetic::OR, Width::LONG, cr, bits);
    if (clear) {
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, fpscr, ~clear);
    }
}

static void finishFP(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 1) {
        copyFPSCRField(tc, 0, 1, 0);
    }
    tc->advancePC(4);
}

int mcrfs(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x0063f801) {
        return -1;
    }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);

    static constexpr uint32_t exceptions[] = {
        0x90000000, 0x0f000000, 0x00f00000, 0x00080000, 0, 0x00000700, 0, 0
    };
    unsigned src = (opcode >> 18) & 7;
    unsigned dst = (opcode >> 23) & 7;

    copyFPSCRField(tc, src, dst, exceptions[src]);
    tc->advancePC(4);
    return 1;
}

static int arithmetic(PPCTranslatorContext* tc, uint32_t opcode, Scalar operation, bool single = false)
{
    bool multiply = operation == Scalar::MULTIPLY;
    if (opcode & (multiply ? 0x0000f800u : 0x000007c0u)) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    VectorRegister left = nativeRegister(tc->mapFPRForRead((opcode >> 16) & 31));
    VectorRegister right = nativeRegister(tc->mapFPRForRead((opcode >> (multiply ? 6 : 11)) & 31));
    VectorRegister dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    // The original handlers do not transfer host FP status into FPSCR.
    auto& e = tc->native();
#if PPC_NAN_PROPAGATION
    FPR temporary = FPR::allocate();
    auto result = nativeRegister(temporary);
    e.scalar(operation, Precision::DOUBLE, result, left, right);
    propagateNaN(e, result, left, right);
    e.moveScalarZero(Precision::DOUBLE, dest, result);
#else
    e.scalar(operation, Precision::DOUBLE, dest, left, right);
#endif
    if (single) { roundToSingle(e, dest, dest); }
    finishFP(tc, opcode);
    return 1;
}

int faddx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, Scalar::ADD);
}

int fsubx(PPCTranslatorContext* tc, Opcode opcode)
{
    return arithmetic(tc, opcode.u32(), Scalar::SUBTRACT);
}

int fmulx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, Scalar::MULTIPLY);
}

int fdivx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, Scalar::DIVIDE);
}

int fcmpu(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x00600001) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    unsigned field = (opcode >> 23) & 7;
    VectorRegister right = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    VectorRegister left = nativeRegister(tc->mapFPRForRead((opcode >> 16) & 31));
    Register cr = static_cast<Register>(tc->mapGPRForReadAndWrite(CRn).get());
    Register fpscr = static_cast<Register>(tc->mapGPRForReadAndWrite(FPSCRn).get());
    GPR result_reg = GPR::allocate();
    GPR choice_reg = GPR::allocate();
    Register result = static_cast<Register>(result_reg.get());
    Register choice = static_cast<Register>(choice_reg.get());
    auto& e = tc->native();
    e.compareScalar(Precision::DOUBLE, left, right, true);
    e.mov32(result, uint32_t(4));
    e.mov32(choice, uint32_t(2));
    e.conditionalMove(Width::LONG, result, choice, EQUAL);
    e.mov32(choice, uint32_t(8));
    e.conditionalMove(Width::LONG, result, choice, BELOW);
    e.mov32(choice, uint32_t(1));
    e.conditionalMove(Width::LONG, result, choice, PARITY);
    unsigned shift = 4 * (7 - field);
    if (shift) { e.shiftLeft32(result, shift); }
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cr, ~(15u << shift));
    e.arithmetic(Arithmetic::OR, Width::LONG, cr, result);

    // Move the same condition from the selected CR field to FPSCR.FPCC.
    if (shift < 12) {
        e.shiftLeft32(result, 12 - shift);
    } else if (shift > 12) {
        e.shiftRight32(result, shift - 12);
    }
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, fpscr, ~0xf000u);
    e.arithmetic(Arithmetic::OR, Width::LONG, fpscr, result);

    tc->advancePC(4);
    return 1;
}

static int convertToInt(PPCTranslatorContext* tc, uint32_t opcode, bool truncate)
{
    if (opcode & 0x001f0000) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    VectorRegister source = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    VectorRegister dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    GPR value_reg = GPR::allocate();
    GPR bits_reg = GPR::allocate();
    Register value = static_cast<Register>(value_reg.get());
    Register bits = static_cast<Register>(bits_reg.get());
    auto& e = tc->native();
    e.scalarToInteger(Precision::DOUBLE, Width::LONG, value, source, truncate);
    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, value, 0x80000000);
    Fixup ordinary = e.jump(NOT_EQUAL);
    // Only x86's indefinite result requires classification.
    e.compareScalar(Precision::DOUBLE, source, source, true);
    Fixup nan = e.jump(PARITY);
    e.vectorToInteger(Width::QUAD, bits, source);
    e.test(Width::QUAD, bits, bits);
    Fixup negative = e.jump(SIGN);
    e.mov32(value, uint32_t(0x7fffffff));
    Fixup saturated = e.jump();
    e.bind(ordinary, e.size());
    e.bind(negative, e.size());
    e.bind(saturated, e.size());
    e.extend(Width::LONG, Width::QUAD, value, value, true);
    // NaN returns the unsigned word 0x80000000 as in the upstream conversion.
    e.bind(nan, e.size());
    e.integerToVector(Width::QUAD, dest, value);
    finishFP(tc, opcode);
    return 1;
}

int fmrx(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x001f0000) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    VectorRegister source = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    VectorRegister dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    if (dest != source) { tc->native().moveScalarZero(Precision::DOUBLE, dest, source); }
    finishFP(tc, opcode);
    return 1;
}

static int multiplyAdd(PPCTranslatorContext* tc, uint32_t opcode, bool subtract, bool negate, bool single)
{
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    VectorRegister left = nativeRegister(tc->mapFPRForRead((opcode >> 16) & 31));
    VectorRegister addend = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    VectorRegister right = nativeRegister(tc->mapFPRForRead((opcode >> 6) & 31));
    VectorRegister dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    auto& e = tc->native();
    // FMA3 has a destructive destination. Select its operand order to consume
    // an aliased guest input directly, keeping the operation fused throughout.
#if PPC_NAN_PROPAGATION
    FPR temporary = FPR::allocate();
    auto result = nativeRegister(temporary);
#else
    auto result = dest;
#endif
    Fused operation = subtract ? Fused::SUBTRACT : Fused::ADD;
    if (result == left || result == right) {
        VectorRegister factor = result == left ? right : left;
        e.fused(operation, FusedOrder::ORDER_213, Precision::DOUBLE, result, factor, addend);
    } else {
        if (result != addend) { e.moveScalarZero(Precision::DOUBLE, result, addend); }
        e.fused(operation, FusedOrder::ORDER_231, Precision::DOUBLE, result, left, right);
    }
    if (negate) {
        GPR bits_reg = GPR::allocate();
        auto bits = static_cast<Register>(bits_reg.get());
        e.vectorToInteger(Width::QUAD, bits, result);
        e.bit(Bit::COMPLEMENT, Width::QUAD, bits, uint8_t(63));
        e.integerToVector(Width::QUAD, result, bits);
    }
#if PPC_NAN_PROPAGATION
    propagateNaN(e, result, left, addend, right);
#endif
    if (single) { roundToSingle(e, dest, result); }
    else if (result != dest) { e.moveScalarZero(Precision::DOUBLE, dest, result); }
    finishFP(tc, opcode);
    return 1;
}

int faddsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, Scalar::ADD, true);
}

int fsubsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, Scalar::SUBTRACT, true);
}

int fmulsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, Scalar::MULTIPLY, true);
}

int fdivsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, Scalar::DIVIDE, true);
}

int fmadd(PPCTranslatorContext* tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, false, false, false);
}

int fmsubx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, true, false, false);
}

int fnmaddx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, false, true, false);
}

int fnmsubx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, true, true, false);
}

int fmaddsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, false, false, true);
}

int fmsubsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, true, false, true);
}

int fnmaddsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, false, true, true);
}

int fnmsubsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return multiplyAdd(tc, opcode, true, true, true);
}

int fctiwx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return convertToInt(tc, opcode, false);
}

int fctiwzx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return convertToInt(tc, opcode, true);
}

static int reciprocal(PPCTranslatorContext* tc, uint32_t opcode, bool root)
{
    if (opcode & 0x001f07c0) {
        return -1;
    }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);

    auto source = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    auto dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    FPR numerator = FPR::allocate();
    GPR constant = GPR::allocate();
    auto one = nativeRegister(numerator);
    auto bits = static_cast<Register>(constant.get());
    auto& e = tc->native();

    // Double precision keeps the exponent range for subnormal inputs.
    e.mov64(bits, UINT64_C(0x3ff0000000000000));
    e.integerToVector(Width::QUAD, one, bits);
    if (root) {
        e.scalar(Scalar::SQRT, Precision::DOUBLE, dest, source, source);
        source = dest;
    }
    e.scalar(Scalar::DIVIDE, Precision::DOUBLE, dest, one, source);
    if (!root) {
        roundToSingle(e, dest, dest);
    }

    finishFP(tc, opcode);
    return 1;
}

int fresx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return reciprocal(tc, opcode, false);
}

int frsqrtex(PPCTranslatorContext* tc, uint32_t opcode)
{
    return reciprocal(tc, opcode, true);
}

static int squareRoot(PPCTranslatorContext* tc, uint32_t opcode, bool single)
{
    if (opcode & 0x001f07c0) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    auto source = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    auto dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    auto& e = tc->native();
    e.scalar(Scalar::SQRT, Precision::DOUBLE, dest, source, source);
    if (single) { roundToSingle(e, dest, dest); }
    finishFP(tc, opcode);
    return 1;
}

int fsqrtx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return squareRoot(tc, opcode, false);
}

int fsqrtsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return squareRoot(tc, opcode, true);
}

static int signOperation(PPCTranslatorContext* tc, uint32_t opcode, Bit operation)
{
    if (opcode & 0x001f0000) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    auto source = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    auto dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    GPR bits_reg = GPR::allocate();
    auto bits = static_cast<Register>(bits_reg.get());
    auto& e = tc->native();
    e.vectorToInteger(Width::QUAD, bits, source);
    e.bit(operation, Width::QUAD, bits, uint8_t(63));
    e.integerToVector(Width::QUAD, dest, bits);
    finishFP(tc, opcode);
    return 1;
}

int fnegx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return signOperation(tc, opcode, Bit::COMPLEMENT);
}

int fabsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return signOperation(tc, opcode, Bit::RESET);
}

int fnabsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return signOperation(tc, opcode, Bit::SET);
}

int frspx(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x001f0000) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    auto source = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    auto dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    roundToSingle(tc->native(), dest, source);
    finishFP(tc, opcode);
    return 1;
}

int fselx(PPCTranslatorContext* tc, uint32_t opcode)
{
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    auto a = nativeRegister(tc->mapFPRForRead((opcode >> 16) & 31));
    auto b = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    auto c = nativeRegister(tc->mapFPRForRead((opcode >> 6) & 31));
    auto dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    FPR zero_reg = FPR::allocate();
    auto zero = nativeRegister(zero_reg);
    auto& e = tc->native();
    e.logicalVector(VectorLogical::XOR, zero, zero, zero);
    e.compareScalar(Precision::DOUBLE, a, zero, true);
    auto less_or_unordered = e.jump(BELOW);
    if (dest != c) { e.moveScalarZero(Precision::DOUBLE, dest, c); }
    auto done = e.jump();
    e.bind(less_or_unordered, e.size());
    if (dest != b) { e.moveScalarZero(Precision::DOUBLE, dest, b); }
    e.bind(done, e.size());
    finishFP(tc, opcode);
    return 1;
}

static void updateRounding(PPCTranslatorContext* tc, Register fpscr)
{
    GPR mode_reg = GPR::allocate();
    auto mode = static_cast<Register>(mode_reg.get());
    auto& e = tc->native();
    // PPC RN 0,1,2,3 corresponds to MXCSR RC 0,3,2,1.
    e.mov32(mode, fpscr);
    e.negate(Width::LONG, mode);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, mode, 3);
    e.shiftLeft32(mode, 13);
    e.address(Width::QUAD, RSP, Address(RSP, -8));
    e.storeMxcsr(RSP);
    e.arithmeticMemoryImmediate(Arithmetic::AND, Width::LONG, Address(RSP), ~0x6000u, false);
    GPR saved_reg = GPR::allocate();
    auto saved = static_cast<Register>(saved_reg.get());
    e.load32(saved, RSP);
    e.arithmetic(Arithmetic::OR, Width::LONG, mode, saved);
    e.store32(mode, RSP);
    e.loadMxcsr(RSP);
    e.address(Width::QUAD, RSP, Address(RSP, 8));
}

int mffsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x001ff800) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    auto fpscr = static_cast<Register>(tc->mapGPRForRead(FPSCRn).get());
    auto dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    tc->native().integerToVector(Width::LONG, dest, fpscr);
    finishFP(tc, opcode);
    return 1;
}

int mtfsfx(PPCTranslatorContext* tc, uint32_t opcode)
{
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    unsigned fields = (opcode >> 17) & 255;
    uint32_t mask = 0;
    for (unsigned i = 0; i < 8; ++i) {
        if (fields & (1u << i)) { mask |= 15u << (4 * i); }
    }
    auto source = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    auto fpscr = static_cast<Register>(tc->mapGPRForReadAndWrite(FPSCRn).get());
    GPR bits_reg = GPR::allocate();
    auto bits = static_cast<Register>(bits_reg.get());
    auto& e = tc->native();
    e.vectorToInteger(Width::LONG, bits, source);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, bits, mask);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, fpscr, ~mask);
    e.arithmetic(Arithmetic::OR, Width::LONG, fpscr, bits);
    if (fields & 1) { updateRounding(tc, fpscr); }
    finishFP(tc, opcode);
    return 1;
}

int mtfsfix(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x007f0800) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    unsigned shift = 4 * (7 - ((opcode >> 23) & 7));
    uint32_t value = (opcode >> 12) & 15;
    auto fpscr = static_cast<Register>(tc->mapGPRForReadAndWrite(FPSCRn).get());
    auto& e = tc->native();
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, fpscr, ~(15u << shift));
    e.arithmeticImmediate(Arithmetic::OR, Width::LONG, fpscr, value << shift);
    if (!shift) { updateRounding(tc, fpscr); }
    finishFP(tc, opcode);
    return 1;
}

static int setFPSCRBit(PPCTranslatorContext* tc, uint32_t opcode, Bit operation)
{
    if (opcode & 0x001ff800) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    uint8_t index = 31 - ((opcode >> 21) & 31);
    auto fpscr = static_cast<Register>(tc->mapGPRForReadAndWrite(FPSCRn).get());
    tc->native().bit(operation, Width::LONG, fpscr, index);
    if (index < 2) { updateRounding(tc, fpscr); }
    finishFP(tc, opcode);
    return 1;
}

int mtfsb0x(PPCTranslatorContext* tc, uint32_t opcode)
{
    return setFPSCRBit(tc, opcode, Bit::RESET);
}

int mtfsb1x(PPCTranslatorContext* tc, uint32_t opcode)
{
    return setFPSCRBit(tc, opcode, Bit::SET);
}

} // namespace Emu68::PPC::Emit
