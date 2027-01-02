/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include "emu68/x86_64/M68k_TranslatorContext.hpp"

#include "RegisterAllocator.h"

using Emu68::M68k::M68kTranslatorContext;
using namespace Emu68::X86_64;

void EMIT_Exception(struct TranslatorContext* ctx, uint16_t exception, uint8_t format, ...)
{
    auto& e = M68kTranslatorContext::from(ctx).native();
    // These are the frame formats supported by the original emitter.
    if (format != 0 && format != 2 && format != 3 && format != 4) {
        e.invalidate();
        return;
    }
    uint32_t ea = 0, fault = 0;
    va_list args;
    va_start(args, format);
    if (format == 2 || format == 3) { ea = va_arg(args, uint32_t); }
    else if (format == 4) {
        fault = va_arg(args, uint32_t);
        ea = va_arg(args, uint32_t);
    }
    va_end(args);

    Register sr = static_cast<Register>(RA_ModifyCC(ctx));
    Register sp = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 15));
    Register scratch = static_cast<Register>(RA_AllocARMRegister(ctx));
    if (!e.good()) { return; }

    // Emit the guest operations from M68K_Exception directly against the
    // native register cache. No host-call save/reload of guest registers is
    // needed. SR is already in canonical guest order, including C and V.
    e.bit(Bit::TEST, Width::LONG, sr, SRB_S);
    auto supervisor = e.jump(BELOW);
    e.mov32(scratch, sp);
    e.swap32(scratch);
    e.store32(scratch, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, USP));
    e.bit(Bit::TEST, Width::LONG, sr, SRB_M);
    e.load32(sp, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, ISP));
    auto interrupt_stack = e.jump(ABOVE_EQUAL);
    e.load32(sp, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, MSP));
    e.bind(interrupt_stack, e.size());
    e.swap32(sp);
    e.bind(supervisor, e.size());

    // Preserve the original write order: extra frame words first, followed by
    // the common SR/PC/format frame. Guest stack arithmetic is 32-bit.
    if (format == 2 || format == 3) {
        e.address(Width::LONG, sp, Address(sp, -4));
        e.mov32(scratch, __builtin_bswap32(ea));
        e.store32(scratch, sp);
    } else if (format == 4) {
        e.address(Width::LONG, sp, Address(sp, -8));
        e.mov32(scratch, __builtin_bswap32(fault));
        e.store32(scratch, sp);
        e.mov32(scratch, __builtin_bswap32(ea));
        e.store32(scratch, sp, 4);
    }
    e.address(Width::LONG, sp, Address(sp, -8));
    e.mov32(scratch, sr);
    e.shift(Shift::ROR, Width::WORD, scratch, 8);
    e.store16(scratch, sp);
    e.mov32(scratch, M68kTranslatorContext::NATIVE_PC);
    e.swap32(scratch);
    e.store32(scratch, sp, 2);
    e.mov32(scratch, __builtin_bswap16((format << 12) | (exception & 0xfff)));
    e.store16(scratch, sp, 6);

    e.arithmeticImmediate(Arithmetic::OR, Width::LONG, sr, SR_S);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, sr, ~(SR_T0 | SR_T1));
    e.load32(scratch, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, VBR));
    e.swap32(scratch);
    if (exception & 0xfff) { e.address(Width::LONG, scratch, Address(scratch, exception & 0xfff)); }
    e.load32(M68kTranslatorContext::NATIVE_PC, scratch);
    e.swap32(M68kTranslatorContext::NATIVE_PC);

    RA_FreeARMRegister(ctx, scratch);
    host_flags = 0;
}
