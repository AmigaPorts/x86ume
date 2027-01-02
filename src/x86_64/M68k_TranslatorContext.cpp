/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include "emu68/x86_64/M68k_TranslatorContext.hpp"

namespace Emu68::M68k {

using namespace Emu68::X86_64;

M68kTranslatorContext* M68kTranslatorContext::active;
static_assert(offsetof(M68KState, D) == 0 && offsetof(M68KState, A) == 32);
const int32_t M68kTranslatorContext::gpr_offsets[16] = {
    0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60
};
const int32_t M68kTranslatorContext::fpr_offsets[8] = {
    offsetof(M68KState, FP[0]), offsetof(M68KState, FP[1]), offsetof(M68KState, FP[2]),
    offsetof(M68KState, FP[3]), offsetof(M68KState, FP[4]), offsetof(M68KState, FP[5]),
    offsetof(M68KState, FP[6]), offsetof(M68KState, FP[7])
};

M68kTranslatorContext::M68kTranslatorContext(uint8_t* code, size_t capacity)
    : ::TranslatorContext{}, previous(active), previous_flags(host_flags), previous_pc_rel(_pc_rel),
      previous_insn_count(insn_count), previous_fpiar(val_FPIAR), emitter(code, capacity, &tc_CodePtr),
      gpr(emitter, NATIVE_CTX, gpr_offsets, 16, 0xffff & ~(1u << NATIVE_PC), &changed_mask),
      fpr(gpr, fpr_offsets, 8, 0xffff),
      cc{NO_REGISTER, false, offsetof(M68KState, SR), Width::WORD},
      fpcr{NO_REGISTER, false, offsetof(M68KState, FPCR), Width::WORD},
      fpsr{NO_REGISTER, false, offsetof(M68KState, FPSR), Width::LONG}
{
    tc_CodeStart = code;
    tc_CodeEnd = code ? code + capacity : code;
    active = this;
    host_flags = 0;
    _pc_rel = 0;
    insn_count = 0;
    val_FPIAR = 0xffffffff;
}

M68kTranslatorContext::~M68kTranslatorContext()
{
    active = previous;
    host_flags = previous_flags;
    _pc_rel = previous_pc_rel;
    insn_count = previous_insn_count;
    val_FPIAR = previous_fpiar;
}

M68kTranslatorContext::Snapshot::Snapshot(const M68kTranslatorContext& ctx)
    : owner(&ctx), registers(ctx.fpr.save()), cc(ctx.cc), fpcr(ctx.fpcr), fpsr(ctx.fpsr),
      changed_mask(ctx.changed_mask), reg_ctx(ctx.reg_ctx), flags(host_flags), code_ptr(ctx.tc_M68kCodePtr),
      pc_rel(_pc_rel), count(insn_count), fpiar(val_FPIAR), stop_target(ctx.stop_target),
      epilogue_size(ctx.result.epilogue_size), conditionals_count(ctx.result.conditionals_count),
      supervisor_checked(ctx.supervisor_checked), stop_translation(ctx.stop_translation),
      stop_at_return(ctx.stop_at_return), soft_break(ctx.soft_break), pending_exit(ctx.pending_exit)
{
}

size_t M68kTranslatorContext::restore(const Snapshot& snapshot, bool retain_code)
{
    if (snapshot.owner != this) { emitter.invalidate(); return emitter.size(); }
    uint16_t emitted_mask = changed_mask;
    size_t end = fpr.restore(snapshot.registers, retain_code);
    if (!good()) { return end; }
    cc = snapshot.cc;
    fpcr = snapshot.fpcr;
    fpsr = snapshot.fpsr;
    changed_mask = snapshot.changed_mask | (retain_code ? emitted_mask : 0);
    reg_ctx = snapshot.reg_ctx;
    host_flags = snapshot.flags;
    tc_M68kCodePtr = snapshot.code_ptr;
    _pc_rel = snapshot.pc_rel;
    insn_count = snapshot.count;
    val_FPIAR = snapshot.fpiar;
    stop_target = snapshot.stop_target;
    supervisor_checked = snapshot.supervisor_checked;
    stop_translation = snapshot.stop_translation;
    stop_at_return = snapshot.stop_at_return;
    soft_break = snapshot.soft_break;
    pending_exit = snapshot.pending_exit;
    if (!retain_code) {
        result.epilogue_size = snapshot.epilogue_size;
        result.conditionals_count = snapshot.conditionals_count;
    }
    return end;
}

uint8_t M68kTranslatorContext::changed(Register reg)
{
    if (reg == NO_REGISTER) { return 0xff; }
    changed_mask |= 1u << reg;
    return reg;
}

uint8_t M68kTranslatorContext::getControl(ControlRegister& control)
{
    if (control.reg == NO_REGISTER) {
        Register reg = gpr.allocGPR();
        if (reg == NO_REGISTER) { return 0xff; }
        Address memory(NATIVE_CTX, control.offset);
        if (control.width == Width::WORD) {
            emitter.load(Width::WORD, reg, memory);
            emitter.shift(Shift::ROR, Width::WORD, reg, 8);
            // A native word rotate preserves ZF/SF, but overwrites CF/OF.
            host_flags &= ~(SR_C | SR_V | FP_FLAGS);
        } else if (gpr.useMovbe()) {
            emitter.loadBE32(reg, memory);
        } else {
            emitter.load(Width::LONG, reg, memory);
            emitter.swap32(reg);
        }
        control.reg = reg;
        control.modified = false;
    }
    return changed(control.reg);
}

void M68kTranslatorContext::storeControl(ControlRegister& control, bool retain)
{
    if (control.reg == NO_REGISTER || !control.modified) { return; }
    changed(control.reg);
    Address memory(NATIVE_CTX, control.offset);
    if (gpr.useMovbe()) {
        if (control.width == Width::WORD) { emitter.storeBE16(control.reg, memory); }
        else { emitter.storeBE32(control.reg, memory); }
    } else if (control.width == Width::WORD) {
        emitter.shift(Shift::ROR, Width::WORD, control.reg, 8);
        emitter.store(Width::WORD, control.reg, memory);
        if (retain) { emitter.shift(Shift::ROR, Width::WORD, control.reg, 8); }
        host_flags &= ~(SR_C | SR_V | FP_FLAGS);
    } else {
        emitter.swap32(control.reg);
        emitter.store(Width::LONG, control.reg, memory);
        if (retain) { emitter.swap32(control.reg); }
    }
    // Side exits store without clearing the main path's dirty state.
}

void M68kTranslatorContext::flushControl(ControlRegister& control)
{
    storeControl(control, false);
    if (control.reg != NO_REGISTER) { gpr.freeGPR(control.reg); }
    control.reg = NO_REGISTER;
    control.modified = false;
}

void M68kTranslatorContext::pushReturnPC(Register sp, int32_t offset)
{
    Register value = NATIVE_PC;

    if (offset || !gpr.useMovbe()) {
        value = gpr.allocGPR();
        changed(value);

        if (offset) {
            emitter.address(Width::LONG, value, Address(NATIVE_PC, offset));
        } else {
            emitter.mov32(value, NATIVE_PC);
        }

        if (!gpr.useMovbe()) {
            emitter.swap32(value);
        }
    }

    emitter.address(Width::LONG, sp, Address(sp, -4));
    gpr.noteZeroExtended(sp);
    if (gpr.useMovbe()) {
        emitter.storeBE32(value, Address(sp));
    } else {
        emitter.store32(value, sp);
    }

    if (value != NATIVE_PC) {
        gpr.freeGPR(value);
    }
}

} // namespace Emu68::M68k
