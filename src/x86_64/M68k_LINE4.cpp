/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include "globals.h"
#include "emu68/x86_64/M68k_TranslatorContext.hpp"

#include "emu68/x86_64/M68k_CC.hpp"
#include "RegisterAllocator.h"
#include "emu68/pc/amiga.h"
#include "emu68/jit_control.h"
#include "cache.h"
#include "emu68/x86_64/mmu.h"
#include "emu68/x86_64/M68k_Cache.h"
#include "emu68/pc/timer.h"

extern "C" void do_reset(void);

using Emu68::M68k::M68kTranslatorContext;
using Emu68::M68k::privilegeExit;
using Emu68::M68k::switchSupervisorStack;
using Emu68::M68k::updateInterruptMask;
using namespace Emu68::X86_64;

static void callControl(M68kTranslatorContext& tc, uintptr_t target, Register result, bool cacr);

uint32_t EMIT_JSR(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    Register sp = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 15));
    uint8_t ea = 0xff, ext_words = 0;
    int32_t displacement = 0;
    // Resolve (A7) and (d16,A7) before pushing the return address.
    uint8_t mode = opcode & 0x3f;
    tc.loadJumpAddress(mode, &ea, &ext_words, mode != 0x17, mode == 0x2f ? nullptr : &displacement);
    if (ea == M68kTranslatorContext::NATIVE_PC) {
        // The effective address is relative to the old PC. After the push the
        // PC register holds the sequential return address.
        int8_t return_offset = 2 * (ext_words + 1);
        EMIT_GetOffsetPC(ctx, &return_offset);
        displacement -= return_offset;
    }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    EMIT_FlushPC(ctx);
    tc.pushReturnPC(sp, 0);
    if (displacement) {
        e.address(Width::LONG, M68kTranslatorContext::NATIVE_PC, Address(static_cast<Register>(ea), displacement));
    } else if (ea != M68kTranslatorContext::NATIVE_PC) {
        e.mov32(M68kTranslatorContext::NATIVE_PC, static_cast<Register>(ea));
    }
    RA_FreeARMRegister(ctx, ea);
    EMIT_ResetOffsetPC(ctx);
    ctx->tc_M68kCodePtr += ext_words;
    tc.stop_translation = true;
    return 1;
}

uint32_t EMIT_JMP(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    uint8_t ea = M68kTranslatorContext::NATIVE_PC, ext_words = 0;
    tc.loadJumpAddress(opcode & 0x3f, &ea, &ext_words, false, nullptr);
    EMIT_ResetOffsetPC(ctx);
    ctx->tc_M68kCodePtr += ext_words;
    RA_FreeARMRegister(ctx, ea);
    tc.stop_translation = true;
    return 1;
}

static void loadReturnPC(M68kTranslatorContext& tc, Register sp)
{
    auto& e = tc.native();
    if (tc.gpr.useMovbe()) {
        e.loadBE32(M68kTranslatorContext::NATIVE_PC, sp, 0);
    } else {
        e.load32(M68kTranslatorContext::NATIVE_PC, sp);
        e.swap32(M68kTranslatorContext::NATIVE_PC);
    }
}

uint32_t EMIT_RTD(struct TranslatorContext* ctx, uint16_t)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    int16_t addend = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    Register sp = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 15));
    loadReturnPC(tc, sp);
    if (addend != -4) {
        e.address(Width::LONG, sp, Address(sp, 4 + addend));
        tc.gpr.noteZeroExtended(sp);
    }
    EMIT_ResetOffsetPC(ctx);
    tc.stop_translation = true;
    tc.stop_at_return = true;
    // Like the original terminal handler, leave the input pointer at the
    // displacement word. Its value is consumed only by translation.
    return 1;
}

uint32_t EMIT_RTR(struct TranslatorContext* ctx, uint16_t)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    Register sp = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 15));
    Register value = static_cast<Register>(RA_AllocARMRegister(ctx));
    e.load16(value, sp);
    e.shift(Shift::ROR, Width::WORD, value, 8);
    // Retain the original word-pop followed by longword-pop access order.
    e.address(Width::QUAD, sp, Address(sp, 2));
    Register cc = static_cast<Register>(RA_ModifyCC(ctx));
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, value, SR_CCR);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~SR_CCR);
    e.arithmetic(Arithmetic::OR, Width::LONG, cc, value);
    loadReturnPC(tc, sp);
    e.address(Width::LONG, sp, Address(sp, 4));
    tc.gpr.noteZeroExtended(sp);
    RA_FreeARMRegister(ctx, value);
    host_flags = 0;
    EMIT_ResetOffsetPC(ctx);
    tc.stop_translation = true;
    return 1;
}

uint32_t EMIT_RTS(struct TranslatorContext* ctx, uint16_t)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    Register sp = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 15));
    loadReturnPC(tc, sp);
    e.address(Width::LONG, sp, Address(sp, 4));
    tc.gpr.noteZeroExtended(sp);
    EMIT_ResetOffsetPC(ctx);
    uint16_t* ret_addr = M68K_PopReturnAddress(nullptr);
    if (ret_addr == reinterpret_cast<uint16_t*>(UINT32_MAX)) {
        tc.stop_translation = true;
        tc.stop_at_return = true;
    } else {
        // Continue inlining only if guest memory still contains the expected
        // return address. A modified address returns to the execution loop.
        e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, M68kTranslatorContext::NATIVE_PC,
            static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ret_addr)));
        host_flags = 0;
        auto continuation = e.jump(EQUAL);
        tc.followBranch(ret_addr);
        auto saved = tc.save();
        tc.conditionalExit(1);
        tc.restore(saved, true);
        e.bind(continuation, e.size());
    }
    return 1;
}

uint32_t EMIT_ILLEGAL(struct TranslatorContext* ctx, uint16_t)
{
    EMIT_FlushPC(ctx);
    EMIT_Exception(ctx, VECTOR_ILLEGAL_INSTRUCTION, 0);
    M68kTranslatorContext::from(ctx).stop_translation = true;
    return 1;
}

uint32_t EMIT_BKPT(struct TranslatorContext* ctx, uint16_t opcode)
{
    // With no debugger acknowledging the breakpoint, stack the faulting PC.
    return EMIT_ILLEGAL(ctx, opcode);
}

uint32_t EMIT_TRAP(struct TranslatorContext* ctx, uint16_t opcode)
{
    EMIT_AdvancePC(ctx, 2);
    EMIT_FlushPC(ctx);
    EMIT_Exception(ctx, VECTOR_INT_TRAP(opcode & 15), 0);
    M68kTranslatorContext::from(ctx).stop_translation = true;
    return 1;
}

uint32_t EMIT_CHK(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uint32_t opcode_address = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr - 1));
    uint8_t ext_words = 0, source = 0xff;
    bool word = opcode & 0x80;
    Register dn = static_cast<Register>(RA_MapM68kRegister(ctx, (opcode >> 9) & 7));
    EMIT_LoadFromEffectiveAddress(ctx, word ? 2 : 4, &source, opcode & 0x3f, &ext_words, 1, nullptr);
    Register cc = static_cast<Register>(RA_ModifyCC(ctx));

    // The original clears C and sets N from the failing Dn's sign; Z, V and X
    // remain unchanged. A successful check always leaves N clear. Native word
    // comparisons avoid shifting either source and retain all register inputs.
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~static_cast<uint32_t>(SR_N | SR_C));
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    EMIT_FlushPC(ctx);
    Width width = word ? Width::WORD : Width::LONG;
    e.test(width, dn, dn);
    auto negative = e.jump(SIGN);
    e.arithmetic(Arithmetic::CMP, width, dn, static_cast<Register>(source));
    auto above_bound = e.jump(GREATER);
    host_flags = 0;
    RA_FreeARMRegister(ctx, source);

    auto saved = tc.save();
    auto start = e.position();
    // Both branches share one relocated exception. Determine its N bit here,
    // keeping the correction and frame construction off the successful path.
    e.test(width, dn, dn);
    auto nonnegative = e.jump(NOT_SIGN);
    e.arithmeticImmediate(Arithmetic::OR, Width::LONG, cc, SR_N);
    e.bind(nonnegative, e.size());
    EMIT_Exception(ctx, VECTOR_CHK, 2, opcode_address);
    tc.conditionalExit(1);
    tc.restore(saved, true);
    tc.pending_exit = {start.offset, e.size(), negative, true, above_bound, true};
    tc.pending_exit.instruction_count = e.instructionCount() - start.instruction_count;
    return 1;
}

uint32_t EMIT_TRAPV(struct TranslatorContext* ctx, uint16_t)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    EMIT_AdvancePC(ctx, 2);
    EMIT_FlushPC(ctx);
    Condition condition = static_cast<Condition>(EMIT_TestCondition(ctx, M_CC_VC));
    auto continuation = e.jump(condition);
    auto saved = tc.save();

    EMIT_Exception(ctx, VECTOR_TRAPcc, 2, static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr - 1)));
    // The original builder adds this instruction before emitting its side
    // exit. Account for it here, where insn_count still precedes the handler.
    tc.conditionalExit(1);

    // Exception-only allocations, spills and SR/A7 changes are bypassed on
    // the continuing path. Keep the exit bytes, but restore its entry state.
    tc.restore(saved, true);
    e.bind(continuation, e.size());
    return 1;
}

// A change of supervisor state ends the unit. Subsequent privileged
// instructions on the same path can reuse the first test.
Fixup M68kTranslatorContext::beginSupervisor()
{
    if (supervisor_checked) {
        return {};
    }

    EMIT_FlushPC(this);
    Register cc = static_cast<Register>(RA_GetCC(this));
    native().bit(Bit::TEST, Width::LONG, cc, SRB_S);
    host_flags = 0;
    supervisor_checked = true;
    return native().jump(ABOVE_EQUAL);
}

// The privilege branch bypasses all operand accesses and main-path cache
// changes. Build its exit from the state at the check, then restore the state
// following the instruction. The builder moves these bytes after its epilogue.
void Emu68::M68k::privilegeExit(M68kTranslatorContext& tc, const M68kTranslatorContext::Snapshot& entry, Fixup branch, bool conditional)
{
    if (!branch.displacement) {
        return;
    }

    auto& e = tc.native();
    auto continuation = tc.save();
    tc.restore(entry, true);
    auto start = e.position();
    EMIT_Exception(&tc, VECTOR_PRIVILEGE_VIOLATION, 0);
    if (conditional) { tc.conditionalExit(1); }
    else { EMIT_LocalExit(&tc, 1); }
    tc.restore(continuation, true);
    tc.pending_exit = {start.offset, e.size(), branch, true};
    tc.pending_exit.instruction_count = e.instructionCount() - start.instruction_count;
}

uint32_t EMIT_RESET(struct TranslatorContext* ctx, uint16_t)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    EMIT_FlushPC(ctx);
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    e.bit(Bit::TEST, Width::LONG, cc, SRB_S);
    host_flags = 0;
    auto branch = e.jump(ABOVE_EQUAL);
    auto entry = tc.save();

    callControl(tc, reinterpret_cast<uintptr_t>(do_reset), NO_REGISTER, false);
    EMIT_AdvancePC(ctx, 2);
    EMIT_FlushPC(ctx);
    tc.stop_translation = true;
    privilegeExit(tc, entry, branch, true);
    return 1;
}

uint32_t EMIT_NOP(struct TranslatorContext* ctx, uint16_t)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    // Retain the original NOP's ordering of preceding guest memory accesses.
    e.memoryFence();
    EMIT_AdvancePC(ctx, 2);
    EMIT_FlushPC(ctx);
    return 1;
}

uint32_t EMIT_MOVEUSP(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    auto branch = tc.beginSupervisor();
    auto entry = tc.save();

    unsigned guest = 8 + (opcode & 7);
    if (opcode & 8) {
        Register an = static_cast<Register>(tc.changed(tc.gpr.mapGPRForWrite(guest)));
        e.load32(an, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, USP));
        e.swap32(an);
    } else {
        Register an = static_cast<Register>(RA_MapM68kRegister(ctx, guest));
        Register value = static_cast<Register>(RA_AllocARMRegister(ctx));
        e.mov32(value, an);
        e.swap32(value);
        e.store32(value, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, USP));
        RA_FreeARMRegister(ctx, value);
    }
    EMIT_AdvancePC(ctx, 2);
    EMIT_FlushPC(ctx);
    privilegeExit(tc, entry, branch, true);
    return 1;
}

uint32_t EMIT_MOVEfromSR(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    auto branch = tc.beginSupervisor();
    auto entry = tc.save();

    // SR is already in guest bit order. The EA store preserves its source,
    // including when converting the word to big-endian guest memory order.
    uint8_t cc = RA_GetCC(ctx);
    uint8_t ext_words = 0;
    EMIT_StoreToEffectiveAddress(ctx, 2, &cc, opcode & 0x3f, &ext_words, 0);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    EMIT_FlushPC(ctx);
    ctx->tc_M68kCodePtr += ext_words;
    privilegeExit(tc, entry, branch, true);
    return 1;
}

// old contains the supervisor SR before the instruction. A7 already includes
// source-EA updates or the exception-frame pop. Clobbers old and native flags.
void Emu68::M68k::switchSupervisorStack(M68kTranslatorContext& tc, Register cc, Register old)
{
    auto& e = tc.native();
    // Allocate before branching so any cache spill also runs on the no-switch
    // path. Only S/M changes save the active supervisor stack and load another.
    Register sp = static_cast<Register>(RA_MapM68kRegisterForWrite(&tc, 15));
    Register value = static_cast<Register>(RA_AllocARMRegister(&tc));
    e.arithmetic(Arithmetic::XOR, Width::LONG, old, cc);
    e.testImmediate(Width::LONG, old, SR_S | SR_M);
    auto unchanged = e.jump(EQUAL);
    e.arithmetic(Arithmetic::XOR, Width::LONG, old, cc);
    e.mov32(value, sp);
    e.swap32(value);
    e.bit(Bit::TEST, Width::LONG, old, SRB_M);
    auto save_isp = e.jump(ABOVE_EQUAL);
    e.store32(value, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, MSP));
    auto saved = e.jump();
    e.bind(save_isp, e.size());
    e.store32(value, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, ISP));
    e.bind(saved, e.size());

    e.bit(Bit::TEST, Width::LONG, cc, SRB_S);
    auto load_usp = e.jump(ABOVE_EQUAL);
    e.bit(Bit::TEST, Width::LONG, cc, SRB_M);
    auto load_isp = e.jump(ABOVE_EQUAL);
    e.load32(sp, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, MSP));
    auto loaded_msp = e.jump();
    e.bind(load_isp, e.size());
    e.load32(sp, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, ISP));
    auto loaded_isp = e.jump();
    e.bind(load_usp, e.size());
    e.load32(sp, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, USP));
    e.bind(loaded_msp, e.size());
    e.bind(loaded_isp, e.size());
    e.swap32(sp);
    e.bind(unchanged, e.size());
    RA_FreeARMRegister(&tc, value);
}

void Emu68::M68k::updateInterruptMask(M68kTranslatorContext& tc, Register cc, Register scratch)
{
    auto& e = tc.native();
    e.mov32(scratch, cc);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, scratch, SR_IPL);
    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, scratch, 6 << SRB_IPL);
    auto mask = e.jump(ABOVE_EQUAL);
    e.maskInterrupts(false);
    auto done = e.jump();
    e.bind(mask, e.size());
    e.maskInterrupts(true);
    e.bind(done, e.size());
}

uint32_t EMIT_MOVEtoSR(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    EMIT_FlushPC(ctx);
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    e.bit(Bit::TEST, Width::LONG, cc, SRB_S);
    host_flags = 0;
    auto branch = e.jump(ABOVE_EQUAL);
    auto entry = tc.save();

    Register old = static_cast<Register>(RA_AllocARMRegister(ctx));
    e.mov32(old, cc);
    uint8_t ext_words = 0;
    uint16_t immediate = 0;
    bool is_immediate = (opcode & 0x3f) == 0x3c;
    if (is_immediate) {
        immediate = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)) & 0xf71f;
        e.mov32(cc, immediate);
        ext_words = 1;
    } else {
        uint8_t src = 0xff;
        EMIT_LoadFromEffectiveAddress(ctx, 2, &src, opcode & 0x3f, &ext_words, 1, nullptr);
        e.mov32(cc, static_cast<Register>(src));
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, 0xf71f);
        RA_FreeARMRegister(ctx, src);
    }
    RA_ModifyCC(ctx);

    // Source-EA updates, including (A7)+ and -(A7), precede the stack save.
    switchSupervisorStack(tc, cc, old);

    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    EMIT_FlushPC(ctx);
    // Preserve the original IPL threshold: levels 0..5 enable host IRQs;
    // levels 6 and 7 mask them. Immediate SR writes select this at translation.
    if (is_immediate) { e.maskInterrupts((immediate & SR_IPL) >= (6 << SRB_IPL)); }
    else {
        updateInterruptMask(tc, cc, old);
    }
    RA_FreeARMRegister(ctx, old);
    host_flags = 0;
    ctx->tc_M68kCodePtr += ext_words;
    tc.stop_translation = true;
    privilegeExit(tc, entry, branch);
    return 1;
}

// Back off only after an empty IRR scan. Each APIC access can cause a VM
// exit. Keep the first retries short and bound the delay for a late IRQ.
static void retryMaskedStop(Emitter& e, Register delay, size_t retry)
{
    constexpr unsigned max_pauses = 256;
    e.mov32(RAX, delay);
    size_t wait = e.size();
    e.pause();
    e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, RAX, 1);
    auto more = e.jump(NOT_EQUAL);
    e.bind(more, wait);
    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, delay, max_pauses);
    auto capped = e.jump(ABOVE_EQUAL);
    e.bind(capped, retry);
    e.arithmetic(Arithmetic::ADD, Width::LONG, delay, delay);
    auto repeat = e.jump();
    e.bind(repeat, retry);
}

// A store by the PPC core can wake STOP without raising a local APIC IRQ.
static void testStopRequests(Emitter& e)
{
    e.testImmediate(Width::QUAD, Address(M68kTranslatorContext::NATIVE_CTX,
        offsetof(M68KState, INT64)), UINT32_MAX);
}

// STOP at IPL 6/7 must resume on a pending IRQ without delivering it. HLT
// cannot do that with IF clear. Inspect the initialized local APIC's IRR while
// keeping IF clear; leave the request pending for the ordinary execution loop.
// TPR is zero and guest translation runs outside a host interrupt handler.
static void waitForMaskedInterrupt(M68kTranslatorContext& tc)
{
    auto& e = tc.native();
    constexpr uint32_t mask = (1u << RAX) | (1u << RCX) | (1u << RDX) | (1u << R11);
    EMIT_SaveRegFrame(&tc, mask);
    e.mov32(RCX, 0x1b);
    e.readMsr();
    e.testImmediate(Width::LONG, RAX, 1u << 10);
    auto x2apic = e.jump(NOT_EQUAL);
    e.mov64(R11, X86_APIC_VIRT_BASE + 0x200);
    e.mov32(RDX, 1);
    size_t retry = e.size();
    e.mov32(RCX, 0x70);
    size_t scan = e.size();
    e.load(Width::LONG, RAX, Address(R11, RCX, 0, 0));
    e.testImmediate(Width::LONG, RAX, UINT32_MAX);
    auto pending = e.jump(NOT_EQUAL);
    e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, RCX, 16);
    auto next = e.jump(NOT_SIGN);
    e.bind(next, scan);
    testStopRequests(e);
    auto pending_guest = e.jump(NOT_EQUAL);
    retryMaskedStop(e, RDX, retry);

    e.bind(x2apic, e.size());
    // RDMSR overwrites EDX:EAX, but this path needs no MMIO base.
    e.mov32(R11, 1);
    retry = e.size();
    e.mov32(RCX, 0x827);
    scan = e.size();
    e.readMsr();
    e.testImmediate(Width::LONG, RAX, UINT32_MAX);
    auto pending_x2 = e.jump(NOT_EQUAL);
    e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, RCX, 1);
    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, RCX, 0x820);
    next = e.jump(ABOVE_EQUAL);
    e.bind(next, scan);
    testStopRequests(e);
    auto pending_x2_guest = e.jump(NOT_EQUAL);
    retryMaskedStop(e, R11, retry);
    e.bind(pending, e.size());
    e.bind(pending_guest, e.size());
    e.bind(pending_x2, e.size());
    e.bind(pending_x2_guest, e.size());
    EMIT_RestoreRegFrame(&tc, mask);
}

uint32_t EMIT_STOP(struct TranslatorContext* ctx, uint16_t)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uint16_t next = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)) & 0xf71f;
    EMIT_FlushPC(ctx);
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    e.bit(Bit::TEST, Width::LONG, cc, SRB_S);
    host_flags = 0;
    auto branch = e.jump(ABOVE_EQUAL);
    auto entry = tc.save();
    Register old = static_cast<Register>(RA_AllocARMRegister(ctx));
    e.mov32(old, cc);
    e.mov32(cc, next);
    RA_ModifyCC(ctx);
    switchSupervisorStack(tc, cc, old);
    RA_FreeARMRegister(ctx, old);
    EMIT_AdvancePC(ctx, 4);
    EMIT_FlushPC(ctx);
    bool masked = (next & SR_IPL) >= (6 << SRB_IPL);
    Register timer = static_cast<Register>(RA_AllocARMRegister(ctx));
    Register start = static_cast<Register>(RA_AllocARMRegister(ctx));
    // Test all sources before sleeping. The execution loop applies the
    // guest IPL when deciding whether to take the interrupt.
    e.maskInterrupts(true);
    testStopRequests(e);
    auto wait = e.jump(EQUAL);
    if (!masked) {
        e.maskInterrupts(false);
    }
    auto accepted = e.jump();

    e.bind(wait, e.size());
    e.mov64(timer, pcTimerCounterAddress());
    e.load64(start, timer);
    if (masked) {
        waitForMaskedInterrupt(tc);
    } else if (globals.ppc_enable) {
        // A PPC store cannot wake HLT. Poll the shared word with IRQs enabled.
        e.maskInterrupts(false);
        size_t retry = e.size();
        e.pause();
        testStopRequests(e);
        e.bind(e.jump(EQUAL), retry);
    } else {
        // Keep STI/HLT adjacent and ignore unrelated wakeups such as TLB NMIs.
        size_t retry = e.size();
        e.maskInterrupts(false);
        e.halt();
        e.maskInterrupts(true);
        testStopRequests(e);
        e.bind(e.jump(EQUAL), retry);
    }

    e.load64(timer, timer);
    e.arithmetic(Arithmetic::SUB, Width::QUAD, timer, start);
    e.arithmeticMemory(Arithmetic::ADD, Width::QUAD,
        Address(M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, IDLE_TIME)), timer, false);
    e.bind(accepted, e.size());
    RA_FreeARMRegister(ctx, start);
    RA_FreeARMRegister(ctx, timer);
    host_flags = 0;
    ++ctx->tc_M68kCodePtr;
    tc.stop_translation = true;
    privilegeExit(tc, entry, branch);
    return 1;
}

uint32_t EMIT_RTE(struct TranslatorContext* ctx, uint16_t)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    EMIT_FlushPC(ctx);
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    e.bit(Bit::TEST, Width::LONG, cc, SRB_S);
    host_flags = 0;
    auto branch = e.jump(ABOVE_EQUAL);
    auto entry = tc.save();

    Register sp = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 15));
    Register format = static_cast<Register>(RA_AllocARMRegister(ctx));
    // Read the format word before touching SR or PC. In its native byte order,
    // bits 4, 6 and 7 reject every format except the original supported 0 and 2.
    e.load16(format, sp, 6);
    e.testImmediate(Width::LONG, format, 0xd0);
    auto valid = e.jump(EQUAL);
    auto frame_entry = tc.save();
    EMIT_Exception(ctx, VECTOR_FORMAT_ERROR, 0);
    EMIT_LocalExit(ctx, 1);
    tc.restore(frame_entry, true);
    e.bind(valid, e.size());

    Register old = static_cast<Register>(RA_AllocARMRegister(ctx));
    e.mov32(old, cc);
    e.load16(cc, sp);
    e.shift(Shift::ROR, Width::WORD, cc, 8);
    // RTE restores all sixteen stacked SR bits, unlike MOVE to SR. Preserve
    // the original word-pop/longword-pop order and contiguous accesses at 4 GiB.
    e.address(Width::QUAD, sp, Address(sp, 2));
    loadReturnPC(tc, sp);
    e.address(Width::LONG, sp, Address(sp, 6));
    e.testImmediate(Width::LONG, format, 0x20);
    auto short_frame = e.jump(EQUAL);
    e.address(Width::LONG, sp, Address(sp, 4));
    e.bind(short_frame, e.size());
    RA_FreeARMRegister(ctx, format);
    RA_ModifyCC(ctx);
    switchSupervisorStack(tc, cc, old);
    updateInterruptMask(tc, cc, old);
    RA_FreeARMRegister(ctx, old);
    host_flags = 0;
    EMIT_ResetOffsetPC(ctx);
    tc.stop_translation = true;
    privilegeExit(tc, entry, branch);
    return 1;
}

uint32_t EMIT_MOVEfromCCR(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& e = M68kTranslatorContext::from(ctx).native();
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    uint8_t ext_words = 0;
    if (!(opcode & 0x38)) {
        Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
        // Keep Dn's upper word and clear all unused bits of the low word.
        // Native CCR storage already has the guest C/V ordering.
        e.mov(Width::WORD, dest, cc);
        e.arithmeticImmediate(Arithmetic::AND, Width::WORD, dest, SR_CCR);
    } else {
        uint8_t value = RA_AllocARMRegister(ctx);
        e.mov32(static_cast<Register>(value), cc);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, static_cast<Register>(value), SR_CCR);
        EMIT_StoreToEffectiveAddress(ctx, 2, &value, opcode & 0x3f, &ext_words, 0);
        RA_FreeARMRegister(ctx, value);
    }
    // Masking the copied integer does not describe the unchanged guest CCR.
    host_flags = 0;
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_MOVEtoCCR(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& e = M68kTranslatorContext::from(ctx).native();
    Register cc = static_cast<Register>(RA_ModifyCC(ctx));
    uint8_t ext_words = 0;
    if ((opcode & 0x3f) == 0x3c) {
        uint16_t value = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)) & SR_CCR;
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~SR_CCR);
        if (value) { e.arithmeticImmediate(Arithmetic::OR, Width::LONG, cc, value); }
        ext_words = 1;
    } else {
        uint8_t source = 0xff;
        // Request an independent value so masking cannot modify a source Dn.
        EMIT_LoadFromEffectiveAddress(ctx, 2, &source, opcode & 0x3f, &ext_words, 0, nullptr);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, static_cast<Register>(source), SR_CCR);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~SR_CCR);
        e.arithmetic(Arithmetic::OR, Width::LONG, cc, static_cast<Register>(source));
        RA_FreeARMRegister(ctx, source);
    }
    // Only bits 0..4 change, including when unused SR bits were set on entry.
    host_flags = 0;
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_LEA(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    uint8_t ext_words = 0;
    unsigned guest = 8 + ((opcode >> 9) & 7);
    if ((opcode & 0x38) == 0x10) {
        if (guest != 8u + (opcode & 7)) {
            Register source = static_cast<Register>(RA_MapM68kRegister(ctx, 8 + (opcode & 7)));
            Register dest = tc.gpr.mapGPRForWrite(guest);
            tc.changed(dest);
            tc.native().mov32(dest, source);
        }
    } else {
        uint8_t ea = opcode & 0x3f;
        bool uses_dest = ea < 56 && guest == 8u + (ea & 7);
        if ((ea >> 3) == 6 || ea == 59) {
            uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
            bool full = extension & 0x0100;
            uses_dest &= !full || !(extension & 0x0080); // Base suppression.
            uses_dest |= (extension >> 12) == guest && (!full || !(extension & 0x0040));
        }
        // Load the old destination only when it supplies an unsuppressed
        // base or index. All other LEAs overwrite the entire register.
        uint8_t dest = uses_dest ? RA_MapM68kRegisterForWrite(ctx, guest) :
            tc.changed(tc.gpr.mapGPRForWrite(guest));
        EMIT_LoadFromEffectiveAddress(ctx, 0, &dest, ea, &ext_words, 1, nullptr);
    }
    ctx->tc_M68kCodePtr += ext_words;
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    return 1;
}

uint32_t EMIT_PEA(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t address = 0xff;
    uint8_t ext_words = 0;
    EMIT_LoadFromEffectiveAddress(ctx, 0, &address, opcode & 0x3f, &ext_words, 1, nullptr);
    // Resolve the EA before changing SP, including PEA (A7).
    Register saved = static_cast<Register>(address);
    if (saved < NO_REGISTER && !(tc.gpr.getTemporaryMask() & (1u << saved))) {
        saved = static_cast<Register>(RA_AllocARMRegister(ctx));
        e.mov32(saved, static_cast<Register>(address));
    }
    Register sp = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 15));
    e.swap32(saved);
    e.address(Width::LONG, sp, Address(sp, -4));
    e.store32(saved, sp);
    tc.gpr.noteZeroExtended(sp);
    if (saved != address) { RA_FreeARMRegister(ctx, saved); }
    RA_FreeARMRegister(ctx, address);
    ctx->tc_M68kCodePtr += ext_words;
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    return 1;
}

static uint32_t link(struct TranslatorContext* ctx, uint16_t opcode, bool long_displacement)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint32_t displacement = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    if (long_displacement) {
        displacement = (displacement << 16) | cache_read_16(ICACHE,
            reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + 1));
    } else { displacement = static_cast<int16_t>(displacement); }

    Register sp = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 15));
    Register reg = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, 8 + (opcode & 7)));
    Register saved = NO_REGISTER;
    if (!tc.gpr.useMovbe()) { saved = static_cast<Register>(RA_AllocARMRegister(ctx)); }
    e.address(Width::LONG, sp, Address(sp, -4));
    // LINK A7 saves the decremented SP, as in the original implementation.
    if (tc.gpr.useMovbe()) {
        e.storeBE32(reg, sp, 0);
    } else {
        e.mov32(saved, reg);
        e.swap32(saved);
        e.store32(saved, sp);
    }
    if (reg != sp) {
        e.mov32(reg, sp);
        tc.gpr.noteZeroExtended(reg);
    }
    if (displacement) { e.address(Width::LONG, sp, Address(sp, static_cast<int32_t>(displacement))); }
    tc.gpr.noteZeroExtended(sp);
    RA_FreeARMRegister(ctx, saved);

    ctx->tc_M68kCodePtr += long_displacement ? 2 : 1;
    EMIT_AdvancePC(ctx, long_displacement ? 6 : 4);
    return 1;
}

uint32_t EMIT_LINK16(struct TranslatorContext* ctx, uint16_t opcode)
{
    return link(ctx, opcode, false);
}

uint32_t EMIT_LINK32(struct TranslatorContext* ctx, uint16_t opcode)
{
    return link(ctx, opcode, true);
}

uint32_t EMIT_UNLK(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    unsigned guest = 8 + (opcode & 7);
    Register reg = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, guest));
    Register sp = reg;
    if (guest == 15) {
        // Retain the load even when postincrement overwrites its result.
        Register value = static_cast<Register>(RA_AllocARMRegister(ctx));
        e.load32(value, sp);
        RA_FreeARMRegister(ctx, value);
    } else {
        sp = static_cast<Register>(tc.changed(tc.gpr.mapGPRForWrite(15)));
        e.mov32(sp, reg);
        if (tc.gpr.useMovbe()) {
            e.loadBE32(reg, sp, 0);
        } else {
            e.load32(reg, sp);
            e.swap32(reg);
        }
        tc.gpr.noteZeroExtended(reg);
    }
    e.address(Width::LONG, sp, Address(sp, 4));
    tc.gpr.noteZeroExtended(sp);
    EMIT_AdvancePC(ctx, 2);
    return 1;
}

uint32_t EMIT_MOVEM(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    size_t begin = e.size();
    uint16_t mask = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr++));
    unsigned size = opcode & 0x40 ? 4 : 2;
    unsigned block_size = __builtin_popcount(mask) * size;
    unsigned base_guest = 8 + (opcode & 7);
    bool reading = opcode & 0x400;
    bool predecrement = !reading && (opcode & 0x38) == 0x20;
    bool postincrement = reading && (opcode & 0x38) == 0x18;
    EMIT_AdvancePC(ctx, 2);

    uint8_t ext_words = 0;
    uint8_t ea = 0xff;
    EMIT_LoadFromEffectiveAddress(ctx, 0, &ea, opcode & 0x3f, &ext_words, 0, nullptr);
    Register address = static_cast<Register>(ea);
    if (address < NO_REGISTER && !(tc.gpr.getTemporaryMask() & (1u << address))) {
        address = static_cast<Register>(RA_AllocARMRegister(ctx));
        e.mov32(address, static_cast<Register>(ea));
    }
    // Keep the transfer address independently of guest mappings: a load can
    // overwrite its base, and a full mask cannot fit in the native GPR cache.
    tc.gpr.endInstruction();
    if (predecrement && block_size) {
        e.address(Width::LONG, address, Address(address, -static_cast<int32_t>(block_size)));
        Register base = tc.gpr.mapGPRForWrite(base_guest);
        tc.changed(base);
        e.mov32(base, address);
        tc.gpr.endInstruction();
    }

    Register value = !reading && mask ? static_cast<Register>(RA_AllocARMRegister(ctx)) : NO_REGISTER;
    unsigned offset = 0;
    for (unsigned guest = 0; guest < 16; ++guest) {
        unsigned bit = predecrement ? 15 - guest : guest;
        if (!(mask & (1u << bit))) { continue; }
        if (reading) {
            // As in the original handler, a postincrement base on the list
            // occupies a slot but is not loaded from memory.
            if (!(postincrement && guest == base_guest)) {
                Register dest = tc.gpr.mapGPRForWrite(guest);
                tc.changed(dest);
                e.load(static_cast<Width>(size), dest, Address(address, offset));
                if (size == 4) { e.swap32(dest); }
                else {
                    e.shift(Shift::ROR, Width::WORD, dest, 8);
                    e.extend(Width::WORD, Width::LONG, dest, dest, true);
                    host_flags &= ~(SR_C | SR_V | FP_FLAGS);
                }
            }
        } else {
            bool native_value = true;
            if (predecrement && guest == base_guest) {
                // The original 68020+ rule saves initial An minus one operand
                // size, independently of the total number of registers saved.
                e.address(Width::LONG, value, Address(address, block_size - size));
            } else {
                Register source = tc.gpr.tryGetGPR(guest);
                if (source != NO_REGISTER) { e.mov32(value, source); }
                else {
                    // An uncached register is already big-endian in the
                    // context. Copy its bytes directly, avoiding two swaps
                    // and a cache eviction just to save it to guest memory.
                    unsigned context_offset = guest < 8 ? offsetof(M68KState, D) + 4 * guest :
                        offsetof(M68KState, A) + 4 * (guest - 8);
                    e.load(static_cast<Width>(size), value,
                        Address(M68kTranslatorContext::NATIVE_CTX, context_offset + 4 - size));
                    native_value = false;
                }
            }
            if (native_value && size == 4) { e.swap32(value); }
            else if (native_value) {
                e.shift(Shift::ROR, Width::WORD, value, 8);
                host_flags &= ~(SR_C | SR_V | FP_FLAGS);
            }
            e.store(static_cast<Width>(size), value, Address(address, offset));
        }
        offset += size;
        tc.gpr.endInstruction();
    }
    if (postincrement && block_size) {
        Register base = tc.gpr.mapGPRForWrite(base_guest);
        tc.changed(base);
        e.address(Width::LONG, base, Address(address, block_size));
    }
    RA_FreeARMRegister(ctx, value);
    RA_FreeARMRegister(ctx, address);
    ctx->tc_M68kCodePtr += ext_words;
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    if (e.size() == begin) { EMIT_FlushPC(ctx); }
    return 1;
}

namespace Emu68::M68k {

static void logicalFlags(M68kTranslatorContext& tc, Register value, Width width, uint8_t mask,
    const Address* address = nullptr, bool branch_on_flag = false)
{
    uint8_t native_mask = mask & SR_NZ;
    // Preserve GetNZ00's additional CCR clears for compound liveness masks.
    if (__builtin_popcount(mask) > 1 && (native_mask != SR_NZ || (mask & SR_VC))) {
        mask |= native_mask ? SR_NZVC : SR_VC;
    }
    if (branch_on_flag) { RA_ModifyCC(&tc); }
    FlagUpdate flags(tc, branch_on_flag ? 0 : mask, branch_on_flag ? 0 : native_mask);
    if (native_mask) {
        if (address) { tc.native().arithmeticMemoryImmediate(Arithmetic::CMP, width, *address, 0, false); }
        else { tc.native().test(width, value, value); }
    }
    flags.finish();
}

} // namespace Emu68::M68k

uint32_t EMIT_CLR(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned size = 1u << ((opcode >> 6) & 3);
    uint8_t ext_words = 0;
    if ((opcode & 0x38) == 0) {
        Register dest = size == 4 ? tc.gpr.mapGPRForWrite(opcode & 7) :
            static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
        e.arithmetic(Arithmetic::XOR, static_cast<Width>(size), dest, dest);
    } else {
        // CLR stores zero without reading the previous memory value.
        unsigned mode = (opcode >> 3) & 7;
        uint8_t native_base = 0xff;
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words,
            mode != 3 && mode != 4, nullptr);
        Register base = static_cast<Register>(native_base);
        unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
        if (mode == 4) { e.address(Width::QUAD, base, Address(base, -static_cast<int>(step))); }
        e.storeImmediate(static_cast<Width>(size), Address(base), 0);
        if (mode == 3) { e.address(Width::QUAD, base, Address(base, step)); }
        if (mode == 3 || mode == 4) { tc.gpr.setDirtyGPR(8 + (opcode & 7)); }
        RA_FreeARMRegister(ctx, native_base);
    }
    if (mask) {
        Register cc = static_cast<Register>(RA_ModifyCC(ctx));
        if (mask & ~SR_Z) { e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~uint32_t(mask)); }
        if (mask & SR_Z) { e.arithmeticImmediate(Arithmetic::OR, Width::LONG, cc, SR_Z); }
    }
    host_flags = 0;
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_NOT(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    uint8_t native_mask = mask & SR_NZ;
    // Preserve GetNZ00's additional CCR clears for compound liveness masks.
    if (__builtin_popcount(mask) > 1 && (native_mask != SR_NZ || (mask & SR_VC))) {
        mask |= native_mask ? SR_NZVC : SR_VC;
    }
    unsigned size = 1u << ((opcode >> 6) & 3);
    Width width = static_cast<Width>(size);
    unsigned mode = (opcode >> 3) & 7;
    uint8_t ext_words = 0;
    if (mode == 0) {
        Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
        Emu68::M68k::FlagUpdate flags(tc, mask, native_mask);
        // XOR all ones inverts the operand and supplies its N/Z in one step.
        if (native_mask) { e.arithmeticImmediate(Arithmetic::XOR, width, dest, UINT32_MAX); }
        else { e.complement(width, dest); }
        flags.finish();
    } else {
        uint8_t native_base = 0xff;
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words,
            mode != 3 && mode != 4, nullptr);
        Register base = static_cast<Register>(native_base);
        unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
        if (mode == 4) { e.address(Width::QUAD, base, Address(base, -static_cast<int>(step))); }
        // Inversion and Z commute with byte reversal. Bytes also supply N
        // directly; wider live-N results still need guest byte order.
        if (size == 1 || !(native_mask & SR_N)) {
            Emu68::M68k::FlagUpdate flags(tc, mask, native_mask);
            if (native_mask) {
                e.arithmeticMemoryImmediate(Arithmetic::XOR, width, Address(base), UINT32_MAX, false);
            } else { e.complement(width, Address(base)); }
            flags.finish();
        } else {
            Register value = tc.gpr.allocGPR();
            e.load(width, value, Address(base));
            if (size == 4) { e.swap32(value); }
            else if (size == 2) { e.shift(Shift::ROR, Width::WORD, value, 8); }
            Emu68::M68k::FlagUpdate flags(tc, mask, native_mask);
            e.arithmeticImmediate(Arithmetic::XOR, width, value, UINT32_MAX);
            flags.finish();
            if (size == 4) { e.swap32(value); }
            else if (size == 2) {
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

uint32_t EMIT_TST(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned size = 1u << ((opcode >> 6) & 3);
    uint8_t source = 0xff, ext_words = 0;
    unsigned ea = opcode & 0x3f, mode = ea >> 3;
    uint16_t branch = 0;
    bool flags_emitted = false;
    if (ea >= 16 && ea < 60) {
        uint8_t native_base = 0xff;
        int32_t offset = 0;
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, ea, &ext_words, mode != 3 && mode != 4, &offset);
        auto& e = tc.native();
        Register base = static_cast<Register>(native_base);
        unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
        if (mode == 4) { e.address(Width::QUAD, base, Address(base, -static_cast<int>(step))); }
        // Keep 32-bit guest address wraparound when folding a displacement
        // into the test or load.
        bool deferred_address = mode == 5 || ea == 58;
        Address operand(base, offset);
        operand.address32 = deferred_address;
        if ((mask & SR_NZ) && (size == 1 || !(mask & SR_N))) {
            // Zero is independent of byte order. A byte's sign is also native;
            // wider live N still needs the converted guest value below.
            if (mask == SR_Z || mask == SR_N) { branch = tc.followingFlagBranch(ext_words, mask); }
            Emu68::M68k::logicalFlags(tc, NO_REGISTER, static_cast<Width>(size), mask, &operand, branch != 0);
            flags_emitted = true;
        } else {
            // Replace the address in place only when it is a temporary.
            source = (mode <= 4 || deferred_address) ? RA_AllocARMRegister(ctx) : native_base;
            Register value = static_cast<Register>(source);
            e.load(static_cast<Width>(size), value, operand);
            if (mask & SR_NZ) {
                if (size == 4) { e.swap32(value); }
                else if (size == 2) { e.shift(Shift::ROR, Width::WORD, value, 8); }
            }
        }
        if (mode == 3) { e.address(Width::QUAD, base, Address(base, step)); }
        if (mode == 3 || mode == 4) { tc.gpr.setDirtyGPR(8 + (opcode & 7)); }
        if (source != native_base) { RA_FreeARMRegister(ctx, native_base); }
    } else if (ea == 60 || (mask & SR_NZ)) {
        // Register tests with dead NZ need no operand load. Immediate forms
        // still consume their extension words through the original EA interface.
        EMIT_LoadFromEffectiveAddress(ctx, size, &source, ea, &ext_words, 1, nullptr);
    }
    if (!flags_emitted) {
        if (mask == SR_Z || mask == SR_N) { branch = tc.followingFlagBranch(ext_words, mask); }
        Emu68::M68k::logicalFlags(tc, static_cast<Register>(source), static_cast<Width>(size), mask, nullptr,
            branch != 0);
    }
    RA_FreeARMRegister(ctx, source);
    if (branch) { return tc.branchOnFlag(branch, ext_words, mask); }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_EXT(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    unsigned mode = (opcode >> 6) & 7;
    uint32_t consumed = 1;
    if (mode == 2 && (opcode ^ cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr))) == 0x40) {
        ++ctx->tc_M68kCodePtr;
        mode = 7;
        ++consumed;
        EMIT_AdvancePC(ctx, 2);
    }
    // The original scans after folding the pair, so flags are those of EXT.L.
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
    Width width = mode == 2 ? Width::WORD : Width::LONG;
    e.extend(mode == 3 ? Width::WORD : Width::BYTE, width, dest, dest, true);
    Emu68::M68k::logicalFlags(tc, dest, width, mask);
    EMIT_AdvancePC(ctx, 2);
    return consumed;
}

uint32_t EMIT_SWAP(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
    tc.native().shift(Shift::ROR, Width::LONG, dest, 16);
    Emu68::M68k::logicalFlags(tc, dest, Width::LONG, mask);
    EMIT_AdvancePC(ctx, 2);
    return 1;
}

namespace Emu68::M68k {

static uint32_t negate(TranslatorContext* ctx, uint16_t opcode, bool extend)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    uint8_t updated = mask, from_native = mask;
    unsigned size = 1u << ((opcode >> 6) & 3);
    Width width = static_cast<Width>(size);
    unsigned mode = (opcode >> 3) & 7;
    bool invert_carry = false;
    if (extend) {
        // Narrow NEGX clears X/V/C together, then restores only live bits.
        if (size < 4 && (mask & SR_XVC)) { updated |= SR_XVC; }
    } else if (__builtin_popcount(mask) > ((mask & SR_X) ? 2 : 1)) {
        // GetNZnCV[X] copies all NZVC for these compound masks. Without a
        // requested C or X, that copy leaves C as the no-borrow result.
        updated |= SR_NZVC;
        from_native = updated;
        invert_carry = !(mask & SR_XC);
    }
    Register cc = NO_REGISTER, carry = NO_REGISTER;
    if (extend) {
        cc = static_cast<Register>(RA_GetCC(ctx));
        carry = cc;
        if (updated & SR_X) {
            carry = tc.gpr.allocGPR();
            e.mov32(carry, cc);
        }
    }
    uint8_t ext_words = 0, native_base = 0xff;
    Register base = NO_REGISTER, value = NO_REGISTER;
    unsigned step = size == 1 && (opcode & 7) == 7 ? 2 : size;
    bool memory_negate = mode != 0 && size == 1 && !extend;
    if (mode == 0) {
        value = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
    } else {
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words,
            mode != 3 && mode != 4, nullptr);
        base = static_cast<Register>(native_base);
        if (mode == 4) { e.address(Width::QUAD, base, Address(base, -static_cast<int>(step))); }
        if (!memory_negate) {
            value = tc.gpr.allocGPR();
            e.load(width, value, Address(base));
            if (size == 4) { e.swap32(value); }
            else if (size == 2) { e.shift(Shift::ROR, Width::WORD, value, 8); }
        }
    }
    Register result = value;
    bool in_place = extend && !(mask & SR_XVC);
    if (extend && !in_place) {
        result = tc.gpr.allocGPR();
        e.xor32(result, result);
    }
    FlagUpdate flags(tc, updated, from_native, extend);
    if (extend) {
        // With dead X/V/C, NEG followed by subtracting X gives the required
        // result and NZ directly, without a second result register.
        if (in_place) { e.negate(width, value); }
        e.bit(Bit::TEST, Width::LONG, carry, uint8_t(SRB_X));
        if (in_place) { e.arithmeticImmediate(Arithmetic::SBB, width, value, 0); }
        else { e.arithmetic(Arithmetic::SBB, width, result, value); }
    } else if (memory_negate) { e.negate(width, Address(base)); }
    else { e.negate(width, value); }
    flags.finish();
    if (invert_carry) {
        e.arithmeticImmediate(Arithmetic::XOR, Width::LONG, static_cast<Register>(RA_ModifyCC(ctx)), SR_C);
        host_flags = 0;
    }
    if (mode == 0) {
        if (result != value) { e.mov(width, value, result); }
    } else {
        if (!memory_negate) {
            if (size == 4) { e.swap32(result); }
            else if (size == 2) {
                e.shift(Shift::ROR, Width::WORD, result, 8);
                host_flags &= ~(SR_C | SR_V);
            }
            e.store(width, result, Address(base));
        }
        if (mode == 3) { e.address(Width::QUAD, base, Address(base, step)); }
        if (mode == 3 || mode == 4) { tc.gpr.setDirtyGPR(8 + (opcode & 7)); }
    }
    if (result != value) { tc.gpr.freeGPR(result); }
    if (carry != cc) { tc.gpr.freeGPR(carry); }
    RA_FreeARMRegister(ctx, value);
    RA_FreeARMRegister(ctx, native_base);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

} // namespace Emu68::M68k

uint32_t EMIT_NEG(struct TranslatorContext* ctx, uint16_t opcode)
{
    return Emu68::M68k::negate(ctx, opcode, false);
}

uint32_t EMIT_NEGX(struct TranslatorContext* ctx, uint16_t opcode)
{
    return Emu68::M68k::negate(ctx, opcode, true);
}

uint32_t EMIT_TAS(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned mode = (opcode >> 3) & 7;
    uint8_t ext_words = 0;
    if (mode == 0) {
        Register dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
        // TAS reports the original byte, before setting its high bit.
        Emu68::M68k::logicalFlags(tc, dest, Width::BYTE, mask);
        e.arithmeticImmediate(Arithmetic::OR, Width::BYTE, dest, 0x80);
        host_flags = 0;
    } else {
        bool needs_value = mask & SR_NZ;
        if (needs_value) {
            // CMPXCHG owns AL. Relocate cached controls before reserving RAX;
            // the GPR allocator handles any ordinary guest mapping there.
            M68kTranslatorContext::ControlRegister* controls[] = {&tc.cc, &tc.fpcr, &tc.fpsr};
            for (auto* control : controls) {
                if (control->reg == RAX) {
                    Register replacement = tc.gpr.allocGPR();
                    e.mov32(replacement, RAX);
                    tc.gpr.freeGPR(RAX);
                    control->reg = replacement;
                }
            }
            tc.gpr.allocGPR(RAX);
        }
        uint8_t native_base = 0xff;
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words,
            mode != 3 && mode != 4, nullptr);
        Register base = static_cast<Register>(native_base);
        unsigned step = (opcode & 7) == 7 ? 2 : 1;
        // The original TAS uses explicit 32-bit An arithmetic, unlike NOT/NEG.
        if (mode == 4) { e.address(Width::LONG, base, Address(base, -static_cast<int>(step))); }
        if (needs_value) {
            Register replacement = tc.gpr.allocGPR();
            e.load8(RAX, base);
            size_t retry = e.size();
            e.mov32(replacement, RAX);
            e.arithmeticImmediate(Arithmetic::OR, Width::BYTE, replacement, 0x80);
            e.compareExchange(Width::BYTE, Address(base), replacement);
            e.bind(e.jump(NOT_EQUAL), retry);
            tc.gpr.freeGPR(replacement);
        } else {
            e.arithmeticMemoryImmediate(Arithmetic::OR, Width::BYTE, Address(base), 0x80, true);
        }
        if (mode == 3) { e.address(Width::LONG, base, Address(base, step)); }
        if (mode == 3 || mode == 4) { tc.gpr.setDirtyGPR(8 + (opcode & 7)); }
        Emu68::M68k::logicalFlags(tc, needs_value ? RAX : NO_REGISTER, Width::BYTE, mask);
        if (needs_value) { tc.gpr.freeGPR(RAX); }
        RA_FreeARMRegister(ctx, native_base);
    }
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

uint32_t EMIT_NBCD(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr - 1);
    unsigned mode = (opcode >> 3) & 7;
    unsigned step = (opcode & 7) == 7 ? 2 : 1;
    uint8_t ext_words = 0, native_base = 0xff;
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    Register dest = NO_REGISTER, base = NO_REGISTER;
    Register value = tc.gpr.allocGPR();
    if (mode == 0) {
        dest = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, opcode & 7));
        e.extend(Width::BYTE, Width::LONG, value, dest, false);
    } else {
        // NBCD's (An) address is copied at 32 bits; pre/postindex retains
        // the original cached native pointer until An is spilled.
        EMIT_LoadFromEffectiveAddress(ctx, 0, &native_base, opcode & 0x3f, &ext_words, 0, nullptr);
        base = static_cast<Register>(native_base);
        if (mode == 4) { e.address(Width::QUAD, base, Address(base, -static_cast<int>(step))); }
        e.load8(value, base);
    }
    Register low = tc.gpr.allocGPR();
    e.mov32(low, value);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, low, 15);
    e.bit(Bit::TEST, Width::LONG, cc, SRB_X);
    e.arithmeticImmediate(Arithmetic::ADC, Width::LONG, low, 0);
    e.bit(Bit::TEST, Width::LONG, cc, SRB_X);
    e.arithmeticImmediate(Arithmetic::ADC, Width::LONG, value, 0);

    // For byte + X in 0..256, the original upper-nibble correction and
    // decimal borrow are both required exactly when that sum is nonzero.
    // Keep the low-nibble sum wide: 15 + X must still receive its correction.
    Emu68::M68k::FlagUpdate flags(tc, mask & SR_XC, mask & SR_XC);
    e.negate(Width::LONG, value);
    flags.finish();
    Fixup no_borrow = e.jump(ABOVE_EQUAL);
    e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, value, 0x60);
    e.test(Width::LONG, low, low);
    Fixup low_zero = e.jump(EQUAL);
    e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, value, 6);
    e.bind(no_borrow, e.size());
    e.bind(low_zero, e.size());
    if (mask & SR_Z) {
        cc = static_cast<Register>(RA_ModifyCC(ctx));
        e.test(Width::BYTE, value, value);
        Fixup zero = e.jump(EQUAL);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~uint32_t(SR_Z));
        e.bind(zero, e.size());
    }
    host_flags = 0;
    if (mode == 0) { e.mov(Width::BYTE, dest, value); }
    else {
        e.store8(value, base);
        if (mode == 3) { e.address(Width::QUAD, base, Address(base, step)); }
        if (mode == 3 || mode == 4) { tc.gpr.setDirtyGPR(8 + (opcode & 7)); }
    }
    tc.gpr.freeGPR(low);
    tc.gpr.freeGPR(value);
    RA_FreeARMRegister(ctx, native_base);
    EMIT_AdvancePC(ctx, 2 * (ext_words + 1));
    ctx->tc_M68kCodePtr += ext_words;
    return 1;
}

// Control helpers have no guest-register arguments. Preserve only allocated
// caller-saved registers and vector mappings; the PC/context use callee-saved
// registers. The eight-byte slot aligns a call from the native JIT entry ABI.
static void callControl(M68kTranslatorContext& tc, uintptr_t target, Register result, bool cacr = false)
{
    auto& e = tc.native();
    constexpr uint16_t CALLER_SAVED = (1u << RAX) | (1u << RCX) | (1u << RDX) |
        (1u << RSI) | (1u << RDI) | (1u << R8) | (1u << R9) | (1u << R10) | (1u << R11);
    uint16_t integers = tc.gpr.getTempAllocMask() & CALLER_SAVED;
    if (result != NO_REGISTER) { integers &= ~(1u << result); }
    // RESET and CACR call ordinary C code, which may clobber vector registers.
    uint16_t vectors = tc.fpr.getTempAllocMask();
    unsigned frame_size = 8 + 16 * __builtin_popcount(vectors), slot = 8;
    e.saveRegisterFrame(integers);
    e.address(Width::QUAD, RSP, Address(RSP, -static_cast<int>(frame_size)));
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (vectors & (1u << reg)) { e.storeVector(static_cast<VectorRegister>(reg), RSP, slot); slot += 16; }
    }
    if (cacr) {
        e.mov64(RDI, M68kTranslatorContext::NATIVE_CTX);
        e.mov64(RSI, reinterpret_cast<uintptr_t>(&m68k_last_pc));
    }
    e.mov64(RAX, target); e.call(RAX);
    if (result != NO_REGISTER && result != RAX) { e.mov64(result, RAX); }
    slot = 8;
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (vectors & (1u << reg)) { e.loadVector(static_cast<VectorRegister>(reg), RSP, slot); slot += 16; }
    }
    e.address(Width::QUAD, RSP, Address(RSP, frame_size));
    e.restoreRegisterFrame(integers);
    tc.changed_mask |= CALLER_SAVED;
    host_flags = 0;
}

uint32_t EMIT_MOVEC(struct TranslatorContext* ctx, uint16_t opcode)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    if (tc.pending_exit.present) { e.invalidate(); return 1; }
    uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr++));
    unsigned control = extension & 0xfff;
    bool write = opcode & 1, illegal = false;
    auto branch = tc.beginSupervisor();
    auto entry = tc.save();
    Register cc = static_cast<Register>(RA_GetCC(ctx));
    Register reg = static_cast<Register>(write ? RA_MapM68kRegister(ctx, extension >> 12) :
        RA_MapM68kRegisterForWrite(ctx, extension >> 12));
    Register value = NO_REGISTER, address = NO_REGISTER;
    int offset = -1;
    Width width = Width::LONG;
    uint32_t mask = UINT32_MAX;
    switch (control) {
        case 0x000: offset = offsetof(M68KState, SFC); width = Width::BYTE; mask = 7; break;
        case 0x001: offset = offsetof(M68KState, DFC); width = Width::BYTE; mask = 7; break;
        case 0x002: offset = offsetof(M68KState, CACR); mask = 0x80008000; break;
        case 0x003: offset = offsetof(M68KState, TCR); width = Width::WORD; mask = 0x4000; break;
        case 0x004: offset = offsetof(M68KState, ITT0); mask = ~0x1c9bu; break;
        case 0x005: offset = offsetof(M68KState, ITT1); mask = ~0x1c9bu; break;
        case 0x006: offset = offsetof(M68KState, DTT0); mask = ~0x1c9bu; break;
        case 0x007: offset = offsetof(M68KState, DTT1); mask = ~0x1c9bu; break;
        case 0x800: offset = offsetof(M68KState, USP); break;
        case 0x801: offset = offsetof(M68KState, VBR); break;
        case 0x805: offset = offsetof(M68KState, MMUSR); break;
        case 0x806: offset = offsetof(M68KState, URP); mask = ~0x1ffu; break;
        case 0x807: offset = offsetof(M68KState, SRP); mask = ~0x1ffu; break;
        case 0x0e7: if (!write) { offset = offsetof(M68KState, JIT_CACHE_TOTAL); } break;
        case 0x0e8: if (!write) { offset = offsetof(M68KState, JIT_CACHE_FREE); } break;
        case 0x0e9: if (!write) { offset = offsetof(M68KState, JIT_UNIT_COUNT); } break;
        case 0x0ea: offset = offsetof(M68KState, JIT_SOFTFLUSH_THRESH); break;
        case 0x0eb: offset = offsetof(M68KState, JIT_CONTROL); break;
        case 0x0ec: if (!write) { offset = offsetof(M68KState, JIT_CACHE_MISS); } break;
    }
    if (offset >= 0) {
        if (write) {
            value = tc.gpr.allocGPR(); e.mov32(value, reg);
            if (mask != UINT32_MAX) { e.arithmeticImmediate(Arithmetic::AND, Width::LONG, value, mask); }
            if (width == Width::LONG) { e.swap32(value); }
            else if (width == Width::WORD) { e.shift(Shift::ROR, Width::WORD, value, 8); }
            e.store(width, value, Address(M68kTranslatorContext::NATIVE_CTX, offset));
            tc.gpr.freeGPR(value); value = NO_REGISTER;
            if (control == 2) { callControl(tc, reinterpret_cast<uintptr_t>(check_cacr), NO_REGISTER, true); }
        } else {
            e.load(width, reg, Address(M68kTranslatorContext::NATIVE_CTX, offset));
            if (width == Width::LONG) { e.swap32(reg); }
            else if (width == Width::WORD) { e.shift(Shift::ROR, Width::WORD, reg, 8); }
        }
    } else if (control == 0x803 || control == 0x804) {
        Register sp = static_cast<Register>(RA_MapM68kRegister(ctx, 15));
        offset = control == 0x803 ? offsetof(M68KState, MSP) : offsetof(M68KState, ISP);
        value = tc.gpr.allocGPR();
        if (write) {
            e.mov32(value, reg); e.swap32(value);
            e.store32(value, M68kTranslatorContext::NATIVE_CTX, offset);
            e.bit(Bit::TEST, Width::LONG, cc, SRB_M);
            e.conditionalMove(Width::LONG, sp, reg, control == 0x803 ? BELOW : ABOVE_EQUAL);
            RA_SetDirtyM68kRegister(ctx, 15);
        } else {
            e.load32(value, M68kTranslatorContext::NATIVE_CTX, offset); e.swap32(value);
            e.bit(Bit::TEST, Width::LONG, cc, SRB_M);
            e.conditionalMove(Width::LONG, value, sp, control == 0x803 ? BELOW : ABOVE_EQUAL);
            e.mov32(reg, value);
        }
    } else if ((control == 0x1e1 || control == 0x1e2) && !write) {
        e.load32(reg, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, IDLE_TIME) + (control - 0x1e1) * 4);
    } else if (control >= 0xe0 && control <= 0xe6 && !write) {
        if (control == 0xe0) {
            e.mov32(reg, pcTimerFrequency());
        } else if (control <= 0xe2) {
            // Each MOVEC reads one counter half independently.
            e.mov64(reg, pcTimerCounterAddress() + (control - 0xe1) * sizeof(uint32_t));
            e.load32(reg, reg);
        } else if (control <= 0xe4) {
            if (control == 0xe3) {
                // Only the low word contributes to a low-word read.
                e.load32(reg, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, INSN_COUNT));
                if (insn_count & 0xffffff) { e.address(Width::LONG, reg, Address(reg, insn_count & 0xffffff)); }
            } else {
                e.load64(reg, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, INSN_COUNT));
                if (insn_count & 0xffffff) { e.address(Width::QUAD, reg, Address(reg, insn_count & 0xffffff)); }
                e.shift(Shift::SHR, Width::QUAD, reg, 32);
            }
        } else {
            // The native host counter is the x86 timestamp counter. It is
            // independent of the HPET counter exposed by CNTVAL/CNTFRQ.
            constexpr uint16_t COUNTER_REGS = (1u << RAX) | (1u << RDX);
            uint16_t live = tc.gpr.getTempAllocMask() & COUNTER_REGS & ~(1u << reg);
            Register saved_low = NO_REGISTER, saved_high = NO_REGISTER;
            if (live & (1u << RAX)) {
                saved_low = tc.gpr.allocGPR(NO_REGISTER, COUNTER_REGS); e.mov64(saved_low, RAX);
            }
            if (live & (1u << RDX)) {
                saved_high = tc.gpr.allocGPR(NO_REGISTER, COUNTER_REGS); e.mov64(saved_high, RDX);
            }
            e.readTimestamp();
            Register half = control == 0xe5 ? RAX : RDX;
            if (reg != half) { e.mov32(reg, half); }
            if (saved_low != NO_REGISTER) { e.mov64(RAX, saved_low); tc.gpr.freeGPR(saved_low); }
            if (saved_high != NO_REGISTER) { e.mov64(RDX, saved_high); tc.gpr.freeGPR(saved_high); }
            tc.changed_mask |= COUNTER_REGS;
        }
    } else if (control >= 0xed && control <= 0xef) {
        address = tc.gpr.allocGPR();
        e.mov64(address, control == 0xed ? reinterpret_cast<uintptr_t>(&globals.debug) :
            control == 0xee ? reinterpret_cast<uintptr_t>(&globals.debug_range_min) : reinterpret_cast<uintptr_t>(&globals.debug_range_max));
        if (control != 0xed) {
            if (write) { e.store32(reg, address); } else { e.load32(reg, address); }
        } else {
            value = tc.gpr.allocGPR();
            if (write) {
                e.mov32(value, reg); e.arithmeticImmediate(Arithmetic::AND, Width::LONG, value, 3);
                e.store32(value, address);
                e.mov64(address, reinterpret_cast<uintptr_t>(&globals.disasm));
                e.mov32(value, reg); e.shift(Shift::SHR, Width::LONG, value, 2);
                e.arithmeticImmediate(Arithmetic::AND, Width::LONG, value, 1); e.store8(value, address);
            } else {
                e.load32(reg, address); e.arithmeticImmediate(Arithmetic::AND, Width::LONG, reg, 3);
                e.mov64(address, reinterpret_cast<uintptr_t>(&globals.disasm));
                e.load8(value, address);
                e.shift(Shift::SHL, Width::LONG, value, 2); e.arithmetic(Arithmetic::OR, Width::LONG, reg, value);
            }
        }
    } else if (control == 0x1e0) {
        value = tc.gpr.allocGPR();
        if (write) {
            e.bit(Bit::TEST, Width::LONG, reg, 31); auto no_interrupt = e.jump(ABOVE_EQUAL);
            e.load64(value, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, PPC_EE_FLAG));
            e.storeImmediate(Width::BYTE, Address(value), 255);
            // The PPC execution loop polls this byte. Native wait loops use
            // PAUSE, so the coherent store needs no ARM-style event signal.
            e.bind(no_interrupt, e.size());
            e.bit(Bit::TEST, Width::LONG, reg, 30); auto keep_ppc = e.jump(ABOVE_EQUAL);
            e.storeImmediate(Width::BYTE, Address(M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, INTF.PPC)), 0);
            e.bind(keep_ppc, e.size());
            e.bit(Bit::TEST, Width::LONG, reg, 29); auto keep_arm = e.jump(ABOVE_EQUAL);
            e.storeImmediate(Width::BYTE, Address(M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, INTF.ARM)), 0);
            e.bind(keep_arm, e.size());
#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
            Register old = tc.gpr.allocGPR();
            e.load32(old, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, JIT_CONTROL2));
#endif
            e.mov32(value, reg);
            e.arithmeticImmediate(Arithmetic::AND, Width::LONG, value, 0x1fffffff);
            e.swap32(value);
            e.store32(value, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, JIT_CONTROL2));
#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
            // A pending level must move even if no new request arrives.
            e.arithmetic(Arithmetic::XOR, Width::LONG, old, value);
            e.swap32(old);
            e.bit(Bit::TEST, Width::LONG, old, JC2B_DISOWN_IPL);
            tc.gpr.freeGPR(old);
            auto unchanged = e.jump(ABOVE_EQUAL);
            callControl(tc, reinterpret_cast<uintptr_t>(&pcRefreshIPL), NO_REGISTER, false);
            e.bind(unchanged, e.size());
#endif
        } else {
            e.load32(reg, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, JIT_CONTROL2)); e.swap32(reg);
            e.arithmeticImmediate(Arithmetic::AND, Width::LONG, reg, ~0x60000000u);
            e.load8(value, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, INTF.PPC));
            e.arithmeticImmediate(Arithmetic::AND, Width::LONG, value, 1); e.shift(Shift::SHL, Width::LONG, value, 30);
            e.arithmetic(Arithmetic::OR, Width::LONG, reg, value);
            e.load8(value, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, INTF.ARM));
            e.arithmeticImmediate(Arithmetic::AND, Width::LONG, value, 1); e.shift(Shift::SHL, Width::LONG, value, 29);
            e.arithmetic(Arithmetic::OR, Width::LONG, reg, value);
        }
    } else { illegal = true; }
    if (value != NO_REGISTER) { tc.gpr.freeGPR(value); }
    if (address != NO_REGISTER) { tc.gpr.freeGPR(address); }
    if (illegal) { EMIT_Exception(ctx, VECTOR_ILLEGAL_INSTRUCTION, 0); }
    else { EMIT_AdvancePC(ctx, 4); EMIT_FlushPC(ctx); }
    host_flags = 0;
    // Only writes affecting translation require a new unit.
    bool data_only = control == 0x000 || control == 0x001 || control == 0x800 || control == 0x801 ||
        control == 0x803 || control == 0x804 || control == 0x805;
    tc.stop_translation = illegal || (write && !data_only);
    privilegeExit(tc, entry, branch, true);
    return 1;
}
