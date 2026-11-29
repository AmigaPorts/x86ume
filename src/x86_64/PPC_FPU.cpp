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

static int arithmetic(PPCTranslatorContext* tc, uint32_t opcode, Scalar operation, const char* diagnostic)
{
    bool multiply = operation == Scalar::MULTIPLY;
    if (opcode & (multiply ? 0x0000f800u : 0x000007c0u)) { return -1; }
    if (opcode & 1) { kprintf("%s", diagnostic); return -1; }
    VectorRegister left = nativeRegister(tc->mapFPRForRead((opcode >> 16) & 31));
    VectorRegister right = nativeRegister(tc->mapFPRForRead((opcode >> (multiply ? 6 : 11)) & 31));
    VectorRegister dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    // The original handlers do not transfer host FP status into FPSCR.
    tc->native().scalar(operation, Precision::DOUBLE, dest, left, right);
    tc->advancePC(4);
    return 1;
}

int faddx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, Scalar::ADD, "fadd. not supported yet!");
}

int fsubx(PPCTranslatorContext* tc, Opcode opcode)
{
    return arithmetic(tc, opcode.u32(), Scalar::SUBTRACT, "fsub. not supported yet!");
}

int fmulx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, Scalar::MULTIPLY, "fmul. not supported yet!");
}

int fdivx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return arithmetic(tc, opcode, Scalar::DIVIDE, "fdiv. not supported yet!");
}

int fcmpu(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x00600001) { return -1; }
    unsigned field = (opcode >> 23) & 7;
    VectorRegister right = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    VectorRegister left = nativeRegister(tc->mapFPRForRead((opcode >> 16) & 31));
    Register cr = static_cast<Register>(tc->mapGPRForReadAndWrite(CRn).get());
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
    // The original signed condition selection reports unordered as LT. CF
    // overrides the equality selection for both unordered and less-than.
    e.conditionalMove(Width::LONG, result, choice, BELOW);
#if PPC_SO_PROPAGATION
    Register xer = static_cast<Register>(tc->mapGPRForRead(XERn).get());
    e.mov32(choice, xer);
    e.shiftRight32(choice, 31);
    e.arithmetic(Arithmetic::OR, Width::LONG, result, choice);
#endif
    unsigned shift = 4 * (7 - field);
    if (shift) { e.shiftLeft32(result, shift); }
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cr, ~(15u << shift));
    e.arithmetic(Arithmetic::OR, Width::LONG, cr, result);
    tc->advancePC(4);
    return 1;
}

int fctiwzx(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x001f07c0) { return -1; }
    if (opcode & 1) { kprintf("fctiwzx. not supported yet!"); return -1; }
    VectorRegister source = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    VectorRegister dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    GPR value_reg = GPR::allocate();
    GPR bits_reg = GPR::allocate();
    Register value = static_cast<Register>(value_reg.get());
    Register bits = static_cast<Register>(bits_reg.get());
    auto& e = tc->native();
    e.scalarToInteger(Precision::DOUBLE, Width::LONG, value, source, true);
    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, value, 0x80000000);
    Fixup ordinary = e.jump(NOT_EQUAL);
    // Preserve the original numeric saturation and NaN-to-zero conversion.
    // Only x86's indefinite result requires classification.
    e.compareScalar(Precision::DOUBLE, source, source, true);
    Fixup nan = e.jump(PARITY);
    e.vectorToInteger(Width::QUAD, bits, source);
    e.test(Width::QUAD, bits, bits);
    Fixup negative = e.jump(SIGN);
    e.mov32(value, uint32_t(0x7fffffff));
    Fixup saturated = e.jump();
    e.bind(nan, e.size());
    e.mov32(value, uint32_t(0));
    e.bind(ordinary, e.size());
    e.bind(negative, e.size());
    e.bind(saturated, e.size());
    e.integerToVector(Width::LONG, dest, value);
    tc->advancePC(4);
    return 1;
}

int fmrx(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x001f0000) { return -1; }
    if (opcode & 1) { kprintf("fmr. not supported yet!"); return -1; }
    VectorRegister source = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    VectorRegister dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    if (dest != source) { tc->native().moveScalarZero(Precision::DOUBLE, dest, source); }
    tc->advancePC(4);
    return 1;
}

int fmadd(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 1) { kprintf("fmadd. not supported yet!"); return -1; }
    VectorRegister left = nativeRegister(tc->mapFPRForRead((opcode >> 16) & 31));
    VectorRegister addend = nativeRegister(tc->mapFPRForRead((opcode >> 11) & 31));
    VectorRegister right = nativeRegister(tc->mapFPRForRead((opcode >> 6) & 31));
    VectorRegister dest = nativeRegister(tc->mapFPRForWrite((opcode >> 21) & 31));
    auto& e = tc->native();
    // FMA3 has a destructive destination. Select its operand order to consume
    // an aliased guest input directly, keeping the operation fused throughout.
    if (dest == left || dest == right) {
        VectorRegister factor = dest == left ? right : left;
        e.fused(Fused::ADD, FusedOrder::ORDER_213, Precision::DOUBLE, dest, factor, addend);
    } else {
        if (dest != addend) { e.moveScalarZero(Precision::DOUBLE, dest, addend); }
        e.fused(Fused::ADD, FusedOrder::ORDER_231, Precision::DOUBLE, dest, left, right);
    }
    tc->advancePC(4);
    return 1;
}

} // namespace Emu68::PPC::Emit
