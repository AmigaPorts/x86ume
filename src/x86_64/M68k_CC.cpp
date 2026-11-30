/*
    Copyright © 2019-2020 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include "emu68/x86_64/M68k_CC.hpp"
#include "emu68/x86_64/M68k_TranslatorContext.hpp"
#include "M68k.h"
#include "RegisterAllocator.h"

namespace Emu68::M68k {

using namespace Emu68::X86_64;

FlagUpdate::FlagUpdate(M68kTranslatorContext& ctx, uint8_t update_mask, uint8_t native_mask, bool sticky_zero)
    : context(ctx), updated(update_mask), from_native(native_mask)
{
    auto& e = context.native();
    if ((updated & ~SR_CCR) || (from_native & ~updated)) { e.invalidate(); return; }
    if (!updated) { return; }
    cc = static_cast<Register>(RA_ModifyCC(&context));
    if (from_native) { scratch = static_cast<Register>(RA_AllocARMRegister(&context)); }
    if (sticky_zero && (from_native & SR_Z)) {
        old_zero = static_cast<Register>(RA_AllocARMRegister(&context));
        e.mov32(old_zero, cc);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, old_zero, SR_Z);
    }
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~static_cast<uint32_t>(updated));
    if (updated == SR_X && from_native == SR_X) {
        // X is clear in cc. Prepare the SR value to select if the operation carries.
        e.address(Width::LONG, scratch, Address(cc, SR_X));
    } else if (scratch != NO_REGISTER) {
        // SETcc replaces only the low byte. Clear the upper bits before the arithmetic.
        e.xor32(scratch, scratch);
    }
    host_flags = 0;
}

FlagUpdate::~FlagUpdate()
{
    if (!finished) { context.native().invalidate(); }
    RA_FreeARMRegister(&context, old_zero);
    RA_FreeARMRegister(&context, scratch);
}

void FlagUpdate::finish()
{
    auto& e = context.native();
    if (finished) { e.invalidate(); return; }
    finished = true;
    if (old_zero != NO_REGISTER) {
        e.conditionalMove(Width::LONG, old_zero, scratch, NOT_EQUAL);
        e.address(Width::LONG, cc, Address(cc, old_zero, 0));
    }
    if (updated == SR_X && from_native == SR_X) {
        e.conditionalMove(Width::LONG, cc, scratch, BELOW);
    } else if (from_native & (SR_C | SR_X)) {
        e.set8(scratch, BELOW);
        if (from_native & SR_C) { e.address(Width::LONG, cc, Address(cc, scratch, 0)); }
        if (from_native & SR_X) {
            e.address(Width::LONG, scratch, Address(scratch, scratch, 0));
            e.address(Width::LONG, cc, Address(cc, scratch, 3));
        }
    }
    if (from_native & SR_V) {
        e.set8(scratch, OVERFLOW);
        e.address(Width::LONG, cc, Address(cc, scratch, 1));
    }
    if ((from_native & SR_Z) && old_zero == NO_REGISTER) {
        e.set8(scratch, EQUAL);
        e.address(Width::LONG, cc, Address(cc, scratch, 2));
    }
    if (from_native & SR_N) {
        e.set8(scratch, SIGN);
        e.address(Width::LONG, cc, Address(cc, scratch, 3));
    }
    host_flags = from_native & SR_NZVC;
    if (old_zero != NO_REGISTER) { host_flags &= ~SR_Z; }
    RA_FreeARMRegister(&context, old_zero);
    RA_FreeARMRegister(&context, scratch);
    old_zero = scratch = NO_REGISTER;
}

Condition testCondition(Emitter& e, uint8_t condition, Register ccr, Register scratch, uint8_t native_flags)
{
    if (condition > M_CC_LE || ccr >= NO_REGISTER || scratch >= NO_REGISTER ||
        ccr == RSP || scratch == RSP || ccr == scratch) {
        e.invalidate();
        return EQUAL;
    }
    // Pairs differ only by inversion, matching the original M68k condition map.
    static constexpr uint8_t required[] = {0, SR_ZC, SR_C, SR_Z, SR_V, SR_N, SR_NV, SR_NZV};
    static constexpr Condition direct[] = {
        EQUAL, ABOVE, ABOVE_EQUAL, NOT_EQUAL, NO_OVERFLOW, NOT_SIGN, GREATER_EQUAL, GREATER
    };
    unsigned pair = condition >> 1;
    bool inverse = condition & 1;
    Condition result;
    if (pair == 0) {
        e.arithmetic(Arithmetic::CMP, Width::LONG, ccr, ccr);
        result = EQUAL;
    } else if ((native_flags & required[pair]) == required[pair]) {
        result = direct[pair];
    } else if (pair == 1) {
        e.testImmediate(Width::LONG, ccr, SR_ZC);
        result = EQUAL;
    } else if (pair <= 5) {
        static constexpr uint8_t bit[] = {0, 0, SRB_C, SRB_Z, SRB_V, SRB_N};
        e.bit(Bit::TEST, Width::LONG, ccr, bit[pair]);
        result = ABOVE_EQUAL;
    } else if (pair == 6) {
        // With only N and V selected, even parity means N == V.
        e.testImmediate(Width::LONG, ccr, SR_NV);
        result = PARITY;
    } else {
        // GT = !Z && N == V. BT indexes the complete five-bit CCR truth table;
        // duplicated halves make X irrelevant, and higher SR bits are ignored.
        e.mov32(scratch, 0x0c030c03u);
        e.bit(Bit::TEST, Width::LONG, scratch, ccr);
        result = BELOW;
    }
    return static_cast<Condition>(result ^ inverse);
}

} // namespace Emu68::M68k

uint8_t EMIT_TestCondition(struct TranslatorContext* ctx, uint8_t condition)
{
    using namespace Emu68::X86_64;
    using Emu68::M68k::M68kTranslatorContext;
    auto& tc = M68kTranslatorContext::from(ctx);
    static constexpr uint8_t required[] = {0, SR_ZC, SR_C, SR_Z, SR_V, SR_N, SR_NV, SR_NZV};
    if (condition > M_CC_LE) { tc.native().invalidate(); return EQUAL; }
    if (condition >= M_CC_HI && (host_flags & required[condition >> 1]) == required[condition >> 1]) {
        // No CCR load or temporary is needed when the producer's flags survive.
        return Emu68::M68k::testCondition(tc.native(), condition,
            M68kTranslatorContext::NATIVE_PC, M68kTranslatorContext::NATIVE_CTX, host_flags);
    }
    Register cc = condition < M_CC_HI ? M68kTranslatorContext::NATIVE_PC :
        static_cast<Register>(RA_GetCC(ctx));
    Register scratch = M68kTranslatorContext::NATIVE_CTX;
    if (condition >= M_CC_GT) { scratch = static_cast<Register>(RA_AllocARMRegister(ctx)); }
    Condition result = Emu68::M68k::testCondition(tc.native(), condition, cc, scratch);
    if (condition >= M_CC_GT) { RA_FreeARMRegister(ctx, scratch); }
    host_flags = 0;
    return result;
}

void EMIT_JumpOnCondition(struct TranslatorContext* ctx, uint8_t condition, uint32_t distance, uint32_t* type)
{
    auto& e = Emu68::M68k::M68kTranslatorContext::from(ctx).native();
    uint8_t native = EMIT_TestCondition(ctx, condition);
    // As in the original interface, distance starts at the branch instruction.
    // Native x86 offsets are bytes; a near Jcc occupies six of them.
    e.jumpRelative(static_cast<Emu68::X86_64::Condition>(native), static_cast<int32_t>(distance - 6));
    if (type) { *type = FIXUP_JCC; }
}

// Capture a scalar compare's four outcomes directly as guest FPSR conditions.
// Unlike integer comparisons, unordered sets CF/ZF/PF together. Preserve those
// flags until all three selections finish; guest I is cleared as in A64.h.
void EMIT_GetFPUFlags(struct TranslatorContext* ctx, uint8_t fpsr)
{
    using namespace Emu68::X86_64;
    using Emu68::M68k::M68kTranslatorContext;
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (fpsr >= NO_REGISTER || fpsr == RSP || fpsr == M68kTranslatorContext::NATIVE_PC ||
        fpsr == M68kTranslatorContext::NATIVE_CTX) {
        e.invalidate();
        return;
    }
    Register result = static_cast<Register>(RA_AllocARMRegister(ctx));
    Register value = static_cast<Register>(RA_AllocARMRegister(ctx));
    e.mov32(result, FPSR_N);
    e.mov32(value, 0);
    e.conditionalMove(Width::LONG, result, value, ABOVE);
    e.mov32(value, FPSR_Z);
    e.conditionalMove(Width::LONG, result, value, EQUAL);
    e.mov32(value, FPSR_NAN);
    e.conditionalMove(Width::LONG, result, value, PARITY);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, static_cast<Register>(fpsr),
        ~(FPSR_N | FPSR_Z | FPSR_I | FPSR_NAN));
    e.arithmetic(Arithmetic::OR, Width::LONG, static_cast<Register>(fpsr), result);
    RA_FreeARMRegister(ctx, value);
    RA_FreeARMRegister(ctx, result);
    host_flags = 0;
}

uint8_t EMIT_TestFPUCondition(struct TranslatorContext* ctx, uint8_t predicate)
{
    using namespace Emu68::X86_64;
    using Emu68::M68k::M68kTranslatorContext;
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    // As in the original helper, the caller handles signaling predicates.
    // This tests guest FPSR condition bits without changing guest FP status.
    predicate &= 15;
    if (predicate == F_CC_F || predicate == F_CC_T) {
        e.arithmetic(Arithmetic::CMP, Width::LONG, M68kTranslatorContext::NATIVE_PC,
            M68kTranslatorContext::NATIVE_PC);
        host_flags = 0;
        return predicate == F_CC_T ? EQUAL : NOT_EQUAL;
    }
    Register fpsr = static_cast<Register>(RA_GetFPSR(ctx));
    Register scratch = NO_REGISTER;
    Condition result = EQUAL;
    switch (predicate) {
        case F_CC_EQ:
        case F_CC_NE:
            e.bit(Bit::TEST, Width::LONG, fpsr, FPSRB_Z);
            result = predicate == F_CC_EQ ? BELOW : ABOVE_EQUAL;
            break;
        case F_CC_OR:
        case F_CC_UN:
            e.bit(Bit::TEST, Width::LONG, fpsr, FPSRB_NAN);
            result = predicate == F_CC_UN ? BELOW : ABOVE_EQUAL;
            break;
        case F_CC_OGT:
        case F_CC_ULE:
            e.testImmediate(Width::LONG, fpsr, FPSR_N | FPSR_Z | FPSR_NAN);
            result = predicate == F_CC_OGT ? EQUAL : NOT_EQUAL;
            break;
        case F_CC_OGL:
        case F_CC_UEQ:
            e.testImmediate(Width::LONG, fpsr, FPSR_Z | FPSR_NAN);
            result = predicate == F_CC_OGL ? EQUAL : NOT_EQUAL;
            break;
        case F_CC_OLT:
        case F_CC_UGE:
            scratch = static_cast<Register>(RA_AllocARMRegister(ctx));
            e.mov32(scratch, fpsr);
            e.arithmeticImmediate(Arithmetic::AND, Width::LONG, scratch, FPSR_N | FPSR_Z | FPSR_NAN);
            e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, scratch, FPSR_N);
            result = predicate == F_CC_OLT ? EQUAL : NOT_EQUAL;
            break;
        case F_CC_OGE:
        case F_CC_ULT:
        case F_CC_OLE:
        case F_CC_UGT: {
            // Four-instruction truth-table lookup, including guest-written
            // combinations such as Z and NAN together. I is ignored. Repeat
            // each 16-bit table so FPSR bit 28 cannot affect BT's low-five-bit index.
            uint32_t table = predicate == F_CC_OGE ? 0xf0f5f0f5u :
                predicate == F_CC_ULT ? 0xafaaafaau : predicate == F_CC_OLE ? 0xf5f0f5f0u : 0xaaafaaafu;
            scratch = static_cast<Register>(RA_AllocARMRegister(ctx));
            Register index = static_cast<Register>(RA_AllocARMRegister(ctx));
            e.mov32(index, fpsr);
            e.shift(Shift::SHR, Width::LONG, index, FPSRB_NAN);
            e.mov32(scratch, table);
            e.bit(Bit::TEST, Width::LONG, scratch, index);
            RA_FreeARMRegister(ctx, index);
            result = BELOW;
            break;
        }
    }
    RA_FreeARMRegister(ctx, scratch);
    host_flags = 0;
    return result;
}

void EMIT_JumpOnFPUCondition(struct TranslatorContext* ctx, uint8_t predicate, uint32_t distance, uint32_t* type)
{
    auto& e = Emu68::M68k::M68kTranslatorContext::from(ctx).native();
    uint8_t condition = EMIT_TestFPUCondition(ctx, predicate);
    e.jumpRelative(static_cast<Emu68::X86_64::Condition>(condition), static_cast<int32_t>(distance - 6));
    if (type) { *type = FIXUP_JCC; }
}
