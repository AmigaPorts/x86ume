/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include <emu68/ppc/PPCTranslatorContext>

#include "PPC.h"
#include "config.h"
#include "support.h"

namespace Emu68::PPC {

using namespace Emu68::X86_64;

// GPR[32], CR and XER are contiguous by the original context contract.
static_assert(offsetof(PPCState, GPR) == 0 && offsetof(PPCState, CR) == 128 && offsetof(PPCState, XER) == 132);
const int32_t PPCTranslatorContext::gpr_offsets[37] = {
    0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60,
    64, 68, 72, 76, 80, 84, 88, 92, 96, 100, 104, 108, 112, 116, 120, 124,
    offsetof(PPCState, CR), offsetof(PPCState, XER), offsetof(PPCState, LR),
    offsetof(PPCState, CTR), offsetof(PPCState, FPSCR)
};
const int32_t PPCTranslatorContext::fpr_offsets[32] = {
    offsetof(PPCState, FPR[0]), offsetof(PPCState, FPR[1]), offsetof(PPCState, FPR[2]), offsetof(PPCState, FPR[3]),
    offsetof(PPCState, FPR[4]), offsetof(PPCState, FPR[5]), offsetof(PPCState, FPR[6]), offsetof(PPCState, FPR[7]),
    offsetof(PPCState, FPR[8]), offsetof(PPCState, FPR[9]), offsetof(PPCState, FPR[10]), offsetof(PPCState, FPR[11]),
    offsetof(PPCState, FPR[12]), offsetof(PPCState, FPR[13]), offsetof(PPCState, FPR[14]), offsetof(PPCState, FPR[15]),
    offsetof(PPCState, FPR[16]), offsetof(PPCState, FPR[17]), offsetof(PPCState, FPR[18]), offsetof(PPCState, FPR[19]),
    offsetof(PPCState, FPR[20]), offsetof(PPCState, FPR[21]), offsetof(PPCState, FPR[22]), offsetof(PPCState, FPR[23]),
    offsetof(PPCState, FPR[24]), offsetof(PPCState, FPR[25]), offsetof(PPCState, FPR[26]), offsetof(PPCState, FPR[27]),
    offsetof(PPCState, FPR[28]), offsetof(PPCState, FPR[29]), offsetof(PPCState, FPR[30]), offsetof(PPCState, FPR[31])
};

PPCTranslatorContext::PPCTranslatorContext(uint8_t* start, size_t capacity)
    : TranslatorContext(start, capacity),
      gpr(native(), NATIVE_CTX, gpr_offsets, 37, 0xffff & ~(1u << NATIVE_PC)),
      fpr(gpr, fpr_offsets, 32, 0xffff) {}

PPCTranslatorContext::~PPCTranslatorContext()
{
    while (auto snapshot = snapshots.remHead()) { delete snapshot; }
}

void PPCTranslatorContext::reset(uint8_t* start, size_t capacity)
{
    if (gpr.getTempAllocMask() || fpr.getTempAllocMask() || !snapshots.isEmpty() || pending_exit.branch_count) {
        native().invalidate();
        return;
    }
    setCodeBuffer(start, capacity);
    tc_InsnCount = 0;
    stop_translation = soft_break = target_known = false;
    result = {};
    tc_SupervisorChecked = false;
    tc_FPUChecked = false;
    tc_pc_rel = 0;
    reg_ctx = 0xff;
    tc_PPCCodeStart = tc_PPCCodePtr = nullptr;
    fetch_offset = 0;
    fetch_mode = 0;
    data_relocated = false;
}

uint8_t PPCTranslatorContext::allocARMRegister()
{
    Register reg = gpr.allocGPR();
    return reg == NO_REGISTER ? 0xff : reg;
}

uint8_t PPCTranslatorContext::allocFPRegister()
{
    VectorRegister reg = fpr.allocFPRegister();
    return reg == NO_VECTOR_REGISTER ? 0xff : reg;
}

void PPCTranslatorContext::freeARMRegister(uint8_t reg) { gpr.freeGPR(static_cast<Register>(reg)); }
void PPCTranslatorContext::freeFPRegister(uint8_t reg) { fpr.freeFPRegister(static_cast<VectorRegister>(reg)); }

uint8_t PPCTranslatorContext::intMapGPR(uint8_t reg, int load, int set_dirty)
{
    if (!good()) { return 0xff; }
    if (reg == PCn) { return NATIVE_PC; }
    Register mapped = load ? (set_dirty ? gpr.mapGPRForReadAndWrite(reg) : gpr.mapGPRForRead(reg)) :
        gpr.mapGPRForWrite(reg);
    return mapped == NO_REGISTER ? 0xff : mapped;
}

uint8_t PPCTranslatorContext::intMapFPR(uint8_t reg, int load, int set_dirty)
{
    VectorRegister mapped = load ? (set_dirty ? fpr.mapFPRForReadAndWrite(reg) : fpr.mapFPRForRead(reg)) :
        fpr.mapFPRForWrite(reg);
    return mapped == NO_VECTOR_REGISTER ? 0xff : mapped;
}

GPR PPCTranslatorContext::tryGetGPR(uint8_t reg)
{
    if (reg == PCn) { return GPR(NATIVE_PC); }
    Register mapped = gpr.tryGetGPR(reg);
    return GPR(mapped == NO_REGISTER ? 0xff : mapped);
}

FPR PPCTranslatorContext::tryGetFPR(uint8_t reg)
{
    VectorRegister mapped = fpr.tryGetFPR(reg);
    return FPR(mapped == NO_VECTOR_REGISTER ? 0xff : mapped);
}

void PPCTranslatorContext::setDirtyGPR(uint8_t reg)
{
    // PC is fixed in the execution ABI and is saved by the execution loop.
    if (reg != PCn) { gpr.setDirtyGPR(reg); }
}

GPR PPCTranslatorContext::getCTX()
{
    reg_ctx = NATIVE_CTX;
    return GPR(reg_ctx);
}

void PPCTranslatorContext::flushCTX()
{
    // R15 belongs to the execution ABI, not to the temporary register pool.
    reg_ctx = 0xff;
}

void PPCTranslatorContext::emitAddImmediate(uint8_t rd, int32_t delta)
{
    if (rd >= NO_REGISTER || rd == RSP || rd == NATIVE_CTX) { native().invalidate(); return; }
    if (delta) {
        Register reg = static_cast<Register>(rd);
        native().address(Width::LONG, reg, Address(reg, delta));
    }
}

void PPCTranslatorContext::getOffsetPC(int8_t* offset)
{
    int new_offset = tc_pc_rel + *offset;
    if (new_offset > 127 || new_offset < -127) {
        flushPC();
        new_offset = *offset;
    }
    *offset = new_offset;
}

void PPCTranslatorContext::advancePC(uint8_t offset)
{
    tc_PPCCodePtr += offset / 4;
    tc_pc_rel += offset;
    if (tc_pc_rel > 120 || tc_pc_rel < -120) { flushPC(); }
}

void PPCTranslatorContext::flushPC()
{
    emitAddImmediate(NATIVE_PC, tc_pc_rel);
    tc_pc_rel = 0;
}

void PPCTranslatorContext::emitInsnCount(uint32_t count)
{
#if EMU68_INSN_COUNTER
    count &= 0xfff;
    if (count) {
        Register tmp = gpr.allocGPR();
        if (tmp == NO_REGISTER) { return; }
        native().load64(tmp, NATIVE_CTX, offsetof(PPCState, INSN_COUNT));
        native().swap64(tmp);
        native().address(Width::QUAD, tmp, Address(tmp, count));
        native().swap64(tmp);
        native().store64(tmp, NATIVE_CTX, offsetof(PPCState, INSN_COUNT));
        gpr.freeGPR(tmp);
    }
#else
    (void)count;
#endif
}

void PPCTranslatorContext::emitChainJump(uint32_t* target)
{
    auto& e = native();
#if EMU68_PPC_CHAINING
    // The dispatcher validated this instruction page on entry. Another
    // effective page needs its own fetch, even on an identity mapping.
    if (target && (!fetch_mode ||
        (uintptr_t(target) ^ uintptr_t(tc_PPCCodeStart)) < TranslationLookasideBuffer::PAGE_BYTES)) {
        // Never return a patchable slot across a change of translation mode.
        // In particular, user and supervisor fetch permissions can differ.
        if (fetch_mode || data_relocated) {
            uint32_t mode = fetch_mode | (data_relocated ? MSR_DR : 0);
            uint32_t mask = MSR_IR | MSR_DR | (fetch_mode ? MSR_PR : 0);
            e.load32(RCX, NATIVE_CTX, offsetof(PPCState, MSR));
            e.arithmeticImmediate(Arithmetic::AND, Width::LONG, RCX, BE32(mask));
            e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, RCX, BE32(mode));
        } else {
            e.testImmediate(Width::BYTE, Address(NATIVE_CTX, offsetof(PPCState, MSR) + 3), MSR_IR | MSR_DR);
        }
        auto changed = e.jumpShort(NOT_EQUAL);

        // The RIP-relative slot travels with its side exit. RAX returns the
        // slot on a miss, once all guest register mappings have been flushed.
        auto address = e.addressRelative(RAX);
        e.load64(RCX, NATIVE_CTX, offsetof(PPCState, JIT_EPOCH));
        e.arithmeticMemory(Arithmetic::CMP, Width::QUAD, Address(RAX, offsetof(ChainSlot, cs_Epoch)), RCX, false);
        auto stale = e.jumpShort(NOT_EQUAL);
        e.arithmeticMemoryImmediate(Arithmetic::CMP, Width::QUAD,
            Address(NATIVE_CTX, offsetof(PPCState, INT64)), 0, false);
        auto interrupt = e.jumpShort(NOT_EQUAL);

        e.jump(Address(RAX, offsetof(ChainSlot, cs_HostEntry)));
        e.bindShort(stale, e.size());
        e.bindShort(interrupt, e.size());
        e.ret();
        e.bindShort(changed, e.size());
        e.mov32(RAX, 0u);
        e.ret();

        e.bind(address, e.size());
        ChainSlot slot = {0, CHAIN_EPOCH_NONE, uint32_t(uintptr_t(target))};
        e.append(reinterpret_cast<const uint8_t*>(&slot), sizeof(slot), 0);
        return;
    }
    e.mov32(RAX, 0u);
#else
    (void)target;
#endif
    e.ret();
}

void PPCTranslatorContext::emitIndirectJump()
{
#if EMU68_PPC_CHAINING
    if (!data_relocated) {
        static_assert(sizeof(JumpTarget) == 16 && offsetof(JumpTarget, jt_HostEntry) == 8);
        auto& e = native();

        // As with direct links, leave interrupt delivery and translated
        // instruction fetches to the dispatcher, even on identity mappings.
        e.arithmeticMemoryImmediate(Arithmetic::CMP, Width::QUAD,
            Address(NATIVE_CTX, offsetof(PPCState, INT64)), 0, false);
        auto interrupt = e.jump(NOT_EQUAL);
        e.testImmediate(Width::BYTE, Address(NATIVE_CTX, offsetof(PPCState, MSR) + 3), MSR_IR | MSR_DR);
        auto mapped = e.jump(NOT_EQUAL);

        e.load64(RAX, NATIVE_CTX, offsetof(PPCState, JUMP_CACHE));
        e.test(Width::QUAD, RAX, RAX);
        auto uncached = e.jump(EQUAL);

        // Keep the index shifted by two so SIB scaling by four addresses
        // a 16-byte JumpTarget without a separate multiply.
        constexpr unsigned bits = EMU68_PPC_JUMP_CACHE_BITS;
        e.mov32(RCX, NATIVE_PC);
        e.shift(Shift::SHR, Width::LONG, RCX, bits);
        e.arithmetic(Arithmetic::XOR, Width::LONG, RCX, NATIVE_PC);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, RCX, ((1u << bits) - 1) << 2);

        // Only the upper half of JIT_EPOCH identifies the unit generation.
        e.load32(RDX, NATIVE_CTX, offsetof(PPCState, JIT_EPOCH) + 4);
        e.shift(Shift::SHL, Width::QUAD, RDX, 32);
        e.arithmetic(Arithmetic::OR, Width::QUAD, RDX, NATIVE_PC);
        e.arithmeticMemory(Arithmetic::CMP, Width::QUAD, Address(RAX, RCX, 2, offsetof(JumpTarget, jt_Key)), RDX, false);
        auto miss = e.jump(NOT_EQUAL);
        e.jump(Address(RAX, RCX, 2, offsetof(JumpTarget, jt_HostEntry)));

        e.bind(interrupt, e.size());
        e.bind(mapped, e.size());
        e.bind(uncached, e.size());
        e.bind(miss, e.size());
    }
#endif
    // No writable chain slot accompanies an indirect exit.
    emitChainJump(nullptr);
}

Fixup PPCTranslatorContext::emitLocalExit(uint32_t insn_fixup, uint32_t* target)
{
    flushAllGPRs();
    flushAllFPRs();
    flushPC();
    emitInsnCount(tc_InsnCount + insn_fixup);
    if (target && target == tc_PPCCodeStart) {
        native().arithmeticMemoryImmediate(Arithmetic::CMP, Width::QUAD,
            Address(NATIVE_CTX, offsetof(PPCState, INT64)), 0, false);
        auto loop = native().jump(EQUAL);
        emitChainJump(nullptr);
        return loop;
    }

    if (target) {
        emitChainJump(target);
    } else {
        emitIndirectJump();
    }
    return {};
}

void PPCTranslatorContext::emitUnitExit(bool inner_loop)
{
    flushAllFPRs();
    flushAllGPRs();
    flushPC();
    emitInsnCount(tc_InsnCount);
    if (inner_loop) {
        native().arithmeticMemoryImmediate(Arithmetic::CMP, Width::QUAD,
            Address(NATIVE_CTX, offsetof(PPCState, INT64)), 0, false);
        auto repeat = native().jump(EQUAL);
        native().bind(repeat, 0);
        emitChainJump(nullptr);
    } else if (stop_translation && !target_known) {
        emitIndirectJump();
    } else {
        emitChainJump(getPC());
    }
    flushCTX();
}

void PPCTranslatorContext::emitException(uint16_t type, ProgramCause cause)
{
    flushAllFPRs();
    flushAllGPRs();
    flushPC();

    Register tmp = gpr.allocGPR();
    if (tmp == NO_REGISTER) { return; }
    auto& e = native();
    e.mov32(tmp, NATIVE_PC);
    e.swap32(tmp);
    e.store32(tmp, NATIVE_CTX, offsetof(PPCState, SRR0));

    // The program handler distinguishes a trap from a privilege violation
    // using SRR1, even though both enter through vector 0x700.
    e.load32(tmp, NATIVE_CTX, offsetof(PPCState, MSR));
    e.mov32(NATIVE_PC, tmp);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, NATIVE_PC, __builtin_bswap32(0x87c0ffffu));
    if (cause != ProgramCause::None) {
        e.arithmeticImmediate(Arithmetic::OR, Width::LONG, NATIVE_PC, __builtin_bswap32(uint32_t(cause)));
    }
    e.store32(NATIVE_PC, NATIVE_CTX, offsetof(PPCState, SRR1));

    // Exception entry uses real addressing and copies ILE into LE.
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, tmp, __builtin_bswap32(MSR_ILE | MSR_ME | MSR_IP));
    e.testImmediate(Width::LONG, tmp, __builtin_bswap32(MSR_ILE));
    Fixup big_endian = e.jump(EQUAL);
    e.arithmeticImmediate(Arithmetic::OR, Width::LONG, tmp, __builtin_bswap32(MSR_LE));
    e.bind(big_endian, e.size());
    e.store32(tmp, NATIVE_CTX, offsetof(PPCState, MSR));

    e.testImmediate(Width::LONG, tmp, __builtin_bswap32(MSR_IP));
    e.mov32(NATIVE_PC, type);
    e.mov32(tmp, 0xfff00000u | type);
    e.conditionalMove(Width::LONG, NATIVE_PC, tmp, NOT_EQUAL);
    gpr.freeGPR(tmp);
    emitInsnCount(tc_InsnCount);
    emitChainJump(nullptr);
}

void PPCTranslatorContext::putToLocalState(PPCLocalState* state)
{
    if (!good()) { return; }
    state->pls_HostOffset = native().size();
    state->pls_PPCPtr = tc_PPCCodePtr;
    state->pls_PCRel = tc_pc_rel;
    gpr.putToLocalState(state->pls_RegMap);
    state->pls_RegMap[PCn] = NATIVE_PC;
}

uint8_t* PPCTranslatorContext::save()
{
    if (good()) { snapshots.addHead(new RegisterSnapshot(fpr.save(), tc_pc_rel, reg_ctx)); }
    return tc_CodePtr;
}

uint8_t* PPCTranslatorContext::restore()
{
    uint8_t* old_ptr = tc_CodePtr;
    RegisterSnapshot* snapshot = snapshots.remHead();
    if (!snapshot) { native().invalidate(); return old_ptr; }
    fpr.restore(snapshot->registers);
    if (good()) {
        tc_pc_rel = snapshot->tc_pc_rel;
        reg_ctx = snapshot->reg_ctx;
    }
    delete snapshot;
    return old_ptr;
}

MSRCheck::MSRCheck(PPCTranslatorContext* context, Test test) : tc(context)
{
    bool& checked = test == Supervisor ? tc->tc_SupervisorChecked : tc->tc_FPUChecked;
    if (checked || !tc->good()) {
        return;
    }

    auto& e = tc->native();
    if (tc->pending_exit.branch_count) {
        e.invalidate();
        return;
    }

    tc->flushPC();

    // PR and FP are in the same byte of the big-endian MSR.
    uint8_t mask = (test == Supervisor ? MSR_PR : MSR_FP) >> 8;
    e.testImmediate(Width::BYTE, Address(PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, MSR) + 2), mask);
    branch = e.jump(test == Supervisor ? NOT_EQUAL : EQUAL);

    uint8_t* start = tc->save();
    size_t count = e.instructionCount();
    if (test == Supervisor) {
        tc->emitException(0x700, PPCTranslatorContext::ProgramCause::PrivilegedInstruction);
    } else {
        tc->emitException(0x800);
    }

    size = tc->tc_CodePtr - start;
    instruction_count = e.instructionCount() - count;
    if (tc->good()) {
        exception = new uint8_t[size];
        for (size_t i = 0; i < size; ++i) {
            exception[i] = start[i];
        }
    }
    tc->restore();
    checked = true;
}

MSRCheck::~MSRCheck()
{
    if (exception) {
        auto& e = tc->native();
        auto& pending = tc->pending_exit;
        pending.start = e.size();
        pending.instruction_count = instruction_count;
        pending.branches[0] = branch;
        pending.branch_count = 1;
        e.append(exception, size, instruction_count);
        pending.end = e.size();
        delete[] exception;
    }
}

} // namespace Emu68::PPC
