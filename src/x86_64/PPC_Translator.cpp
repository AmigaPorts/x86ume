/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__

#include "globals.h"
#include <emu68/LRUCache>
#include <emu68/ReturnStack>

#include "PPC.h"
#include <emu68/x86_64/PPC_MMU.hpp>
#include "config.h"
#include "support.h"
#include <emu68/ppc/PPCFirmware.hpp>
#include "tlsf.h"
#include "cache.h"
#include "DuffCopy.h"
#include "disasm.h"
#include "emu68/x86_64/PPC_ExitBlock.hpp"
#include "emu68/pc/timer.h"

namespace Emu68::PPC {
extern LRUCache cache;
#if EMU68_PPC_CHAINING
extern JumpCache jump_cache;
#endif
extern ReturnStack return_stack;
}

namespace Emu68::PPC::Emit {

using namespace Emu68::X86_64;
static constexpr Register PC = PPCTranslatorContext::NATIVE_PC;

static Register nativeRegister(const GPR& reg)
{
    return static_cast<Register>(reg.get());
}

// Capture the alternate path with the mappings at the branch. Append its
// bytes after the main path for the existing exit-block collector to move.
class BranchExit {
    PPCTranslatorContext* tc;
    PPCTranslatorContext::PendingExit pending;
    uint8_t* start;
    size_t before;
    uint8_t* code = nullptr;
    size_t size = 0;

public:
    BranchExit(PPCTranslatorContext* context, const PPCTranslatorContext::PendingExit& branches)
        : tc(context), pending(branches), start(tc->save()), before(tc->native().instructionCount())
    {
        if (tc->pending_exit.branch_count) { tc->native().invalidate(); }
    }

    void finish(Fixup loop)
    {
        // Only the jump back to the unit start leaves the relocated exit.
        if (loop.displacement) {
            pending.loop_displacement = loop.displacement - (start - tc->tc_CodeStart);
        }

        size = tc->tc_CodePtr - start;
        pending.instruction_count = tc->native().instructionCount() - before;
        if (tc->good()) {
            code = new uint8_t[size];
            for (size_t i = 0; i < size; ++i) { code[i] = start[i]; }
        }
        tc->restore();
    }

    ~BranchExit()
    {
        if (code) {
            auto& e = tc->native();
            pending.start = e.size();
            e.append(code, size, pending.instruction_count);
            pending.end = e.size();
            tc->pending_exit = pending;
            delete[] code;
        }
    }
};

static void checkInlineDistance(PPCTranslatorContext* tc, uint32_t* old_pc)
{
    uint32_t limit = (BE32(GET_HOST_CTX()->JIT_CONTROL) >> JCCB_INLINE_RANGE) & JCCB_INLINE_RANGE_MASK;
    intptr_t distance = intptr_t(tc->getPC()) - intptr_t(old_pc);
    if (distance > intptr_t(limit) || distance < -intptr_t(limit)) {
        tc->emitStopAtKnownPC();
    }
}

static void directTarget(PPCTranslatorContext* tc, bool absolute, int32_t offset, int8_t pc_offset)
{
    if (absolute) { tc->native().mov32(PC, uint32_t(offset)); }
    else { tc->emitAddImmediate(PC, int32_t(uint32_t(offset) + uint32_t(pc_offset) - 4)); }
}

static void registerTarget(PPCTranslatorContext* tc, Register target, Register link, int8_t pc_offset)
{
    auto& e = tc->native();
    if (target == link) {
        GPR temporary = GPR::allocate();
        Register address = nativeRegister(temporary);
        e.mov32(address, target);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, address, ~3u);
        e.address(Width::LONG, link, Address(PC, pc_offset));
        e.mov32(PC, address);
    } else {
        if (link != NO_REGISTER) { e.address(Width::LONG, link, Address(PC, pc_offset)); }
        e.mov32(PC, target);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, PC, ~3u);
    }
}

static Condition testCRBit(PPCTranslatorContext* tc, uint8_t bi, bool set)
{
    auto& e = tc->native();
    GPR cr = tc->tryGetGPR(CRn);
    if (cr.isValid()) {
        // TEST can fuse with the following conditional branch. CR6 and
        // CR7 also fit in a byte, including when cached in a high GPR.
        Width width = bi >= 24 ? Width::BYTE : Width::LONG;
        e.testImmediate(width, nativeRegister(cr), 0x80000000u >> bi);
        return set ? NOT_EQUAL : EQUAL;
    }

    // BI counts from the most significant bit. Test the big-endian byte
    // directly when the CR isn't already cached in a native register.
    Address byte(PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, CR) + (bi >> 3));
    e.testImmediate(Width::BYTE, byte, 0x80u >> (bi & 7));
    return set ? NOT_EQUAL : EQUAL;
}

// Emit exits for the path opposite the original branch prediction. For a
// combined CR/CTR test, short circuit instead of constructing a host boolean.
static PPCTranslatorContext::PendingExit branchCondition(PPCTranslatorContext* tc, uint8_t bo,
    uint8_t bi, bool predicted)
{
    PPCTranslatorContext::PendingExit result;
    bool decrement = !(bo & 4), test_cr = !(bo & 16);
    Register ctr = decrement ? nativeRegister(tc->mapGPRForReadAndWrite(CTRn)) : NO_REGISTER;
    Condition ctr_success = bo & 2 ? EQUAL : NOT_EQUAL;
    auto& e = tc->native();
    Fixup skip{};
    if (decrement) {
        e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, ctr, 1);
        if (!predicted && test_cr) { skip = e.jump(Condition(ctr_success ^ 1)); }
        else { result.branches[result.branch_count++] = e.jump(predicted ? Condition(ctr_success ^ 1) : ctr_success); }
    }
    if (test_cr) {
        Condition cr_success = testCRBit(tc, bi, bo & 8);
        result.branches[result.branch_count++] = e.jump(predicted ? Condition(cr_success ^ 1) : cr_success);
    }
    if (!predicted && decrement && test_cr) { e.bind(skip, e.size()); }
    return result;
}

int bx(PPCTranslatorContext* tc, uint32_t opcode)
{
    int32_t offset = int32_t(opcode << 6) >> 6;
    offset &= ~3;
    bool absolute = opcode & 2;
    uint32_t* old_pc = tc->getPC();
    int8_t pc_offset = 4;
    tc->getOffsetPC(&pc_offset);
    if (opcode & 1) {
        return_stack.push(old_pc + 1);
        Register link = nativeRegister(tc->mapGPRForWrite(LRn));
        tc->native().address(Width::LONG, link, Address(PC, pc_offset));
    }
    tc->resetOffsetPC();
    tc->setPC(absolute ? reinterpret_cast<uint32_t*>(uintptr_t(uint32_t(offset))) : old_pc + (offset >> 2));
    directTarget(tc, absolute, offset, pc_offset);
    checkInlineDistance(tc, old_pc);
    if (tc->getPC() == old_pc) { tc->native().nop(); tc->emitBreak(); }
    return 1;
}

int bcx(PPCTranslatorContext* tc, uint32_t opcode)
{
    int32_t offset = int16_t(opcode & 0xfffc);
    bool absolute = opcode & 2;
    uint8_t bo = (opcode >> 21) & 31;
    uint8_t bi = (opcode >> 16) & 31;
    bool predicted = bool(bo & 1) != (offset < 0);
    uint32_t* old_pc = tc->getPC();
    uint32_t target = absolute ? uint32_t(offset) : uint32_t(uintptr_t(old_pc)) + uint32_t(offset);
    int8_t pc_offset = 4;
    tc->getOffsetPC(&pc_offset);
    if (opcode & 1) {
        return_stack.push(old_pc + 1);
        Register link = nativeRegister(tc->mapGPRForWrite(LRn));
        tc->native().address(Width::LONG, link, Address(PC, pc_offset));
    }
    if ((bo & 20) == 20) {
        tc->resetOffsetPC();
        tc->setPC(absolute ? reinterpret_cast<uint32_t*>(uintptr_t(uint32_t(offset))) : old_pc + (offset >> 2));
        directTarget(tc, absolute, offset, pc_offset);
        checkInlineDistance(tc, old_pc);
    } else {
        auto branches = branchCondition(tc, bo, bi, predicted);
        BranchExit exit(tc, branches);
        tc->resetOffsetPC();
        if (predicted) { tc->emitAddImmediate(PC, pc_offset); }
        else { directTarget(tc, absolute, offset, pc_offset); }
        auto* other_pc = predicted ? old_pc + 1 : reinterpret_cast<uint32_t*>(uintptr_t(target));
        exit.finish(tc->emitLocalExit(1, other_pc));

        // BranchExit restores the pending displacement. A sequential
        // continuation can fold it into the next PC update.
        if (predicted) {
            tc->resetOffsetPC();
            directTarget(tc, absolute, offset, pc_offset);
            tc->setPC(reinterpret_cast<uint32_t*>(uintptr_t(target)));
        } else {
            tc->advancePC(4);
        }
        checkInlineDistance(tc, old_pc);
    }
    return 1;
}

int bclrx(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x0000f800) { return -1; }
    uint8_t bo = (opcode >> 21) & 31;
    uint8_t bi = (opcode >> 16) & 31;
    bool update_lr = opcode & 1, predicted = bo & 1;
    uint32_t* old_pc = tc->getPC();
    bool success = false;
    uint32_t* last_pc = return_stack.pop(&success);
    int8_t pc_offset = 4;
    if (update_lr || (bo & 20) != 20) { tc->getOffsetPC(&pc_offset); }
    Register target = nativeRegister(update_lr ? tc->mapGPRForReadAndWrite(LRn) : tc->mapGPRForRead(LRn));
    Register link = update_lr ? target : NO_REGISTER;
    if ((bo & 20) == 20) {
        tc->resetOffsetPC();
        if (update_lr) { return_stack.push(old_pc + 1); }
        registerTarget(tc, target, link, pc_offset);
        if (success) { tc->setPC(last_pc); }
        else { tc->emitStop(); }
    } else {
        return_stack.reset();
        auto branches = branchCondition(tc, bo, bi, predicted);
        BranchExit exit(tc, branches);
        tc->resetOffsetPC();
        if (predicted) {
            if (update_lr) { tc->native().address(Width::LONG, link, Address(PC, pc_offset)); }
            tc->emitAddImmediate(PC, pc_offset);
        }
        else { registerTarget(tc, target, link, pc_offset); }
        exit.finish(tc->emitLocalExit(1, predicted ? old_pc + 1 : nullptr));
        if (predicted) {
            tc->resetOffsetPC();
            registerTarget(tc, target, link, pc_offset);
            if (success) { tc->setPC(last_pc); }
            else { tc->emitStop(); }
        } else {
            if (update_lr) { tc->native().address(Width::LONG, link, Address(PC, pc_offset)); }
            tc->advancePC(4);
        }
        // Keep the original translation-time push: on the fallthrough path
        // the original has advanced getPC() before constructing its exit.
        if (update_lr) { return_stack.push(old_pc + (predicted ? 1 : 2)); }
    }
    return 1;
}

int bcctrx(PPCTranslatorContext* tc, uint32_t opcode)
{
    unsigned bo = (opcode >> 21) & 31;
    if ((opcode & 0x0000f800) || !(bo & 4)) { return -1; }
    if (!(bo & 16)) {
        uint8_t bi = (opcode >> 16) & 31;
        int8_t offset = 4;
        tc->getOffsetPC(&offset);
        tc->resetOffsetPC();
        auto& e = tc->native();
        Register ctr = nativeRegister(tc->mapGPRForRead(CTRn));
        GPR taken_reg = GPR::allocate();
        Register taken = nativeRegister(taken_reg);
        e.mov32(taken, ctr);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, taken, ~3u);
        e.address(Width::LONG, PC, Address(PC, offset));
        if (opcode & 1) { e.mov32(nativeRegister(tc->mapGPRForWrite(LRn)), PC); }
        Condition success = testCRBit(tc, bi, bo & 8);
        e.conditionalMove(Width::LONG, PC, taken, success);
        tc->emitStop();
        return 1;
    }
    int8_t pc_offset = 4;
    if (opcode & 1) { tc->getOffsetPC(&pc_offset); }
    Register target = nativeRegister(tc->mapGPRForRead(CTRn));
    Register link = opcode & 1 ? nativeRegister(tc->mapGPRForWrite(LRn)) : NO_REGISTER;
    registerTarget(tc, target, link, pc_offset);
    tc->resetOffsetPC();
    tc->emitStop();
    return 1;
}

static void alignConditionBits(PPCTranslatorContext* tc, Register value, unsigned source, unsigned dest)
{
    unsigned rotate = (dest - source) & 31;
    if (rotate) { tc->native().shift(Shift::ROR, Width::LONG, value, rotate); }
}

static void insertConditionBits(PPCTranslatorContext* tc, Register cr, Register value, uint32_t mask)
{
    auto& e = tc->native();
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, value, mask);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cr, ~mask);
    e.arithmetic(Arithmetic::OR, Width::LONG, cr, value);
}

enum class ConditionLogic { AND, ANDC, NAND, OR, ORC, NOR, XOR, EQV };

static int conditionLogic(PPCTranslatorContext* tc, uint32_t opcode, ConditionLogic operation)
{
    if (opcode & 1) { return -1; }
    unsigned dest = (opcode >> 21) & 31;
    unsigned left = (opcode >> 16) & 31;
    unsigned right = (opcode >> 11) & 31;
    uint32_t mask = 1u << (31 - dest);
    Register cr = nativeRegister(tc->mapGPRForReadAndWrite(CRn));
    auto& e = tc->native();
    if (operation == ConditionLogic::ANDC || operation == ConditionLogic::NAND || operation == ConditionLogic::NOR) {
        GPR temporary = GPR::allocate();
        Register value = nativeRegister(temporary);
        e.mov32(value, cr);
        alignConditionBits(tc, value, right, left);
        if (operation == ConditionLogic::ANDC) { e.complement(Width::LONG, value); }
        e.arithmetic(operation == ConditionLogic::NOR ? Arithmetic::OR : Arithmetic::AND, Width::LONG, value, cr);
        if (operation != ConditionLogic::ANDC) { e.complement(Width::LONG, value); }
        alignConditionBits(tc, value, left, dest);
        insertConditionBits(tc, cr, value, mask);
        tc->advancePC(4);
        return 1;
    }
    if (left == right) {
        if (operation == ConditionLogic::EQV || operation == ConditionLogic::ORC) {
            e.arithmeticImmediate(Arithmetic::OR, Width::LONG, cr, mask);
        } else if (operation == ConditionLogic::XOR) {
            e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cr, ~mask);

        } else if (dest != left) {
            GPR temporary = GPR::allocate();
            Register value = nativeRegister(temporary);
            e.mov32(value, cr);
            alignConditionBits(tc, value, left, dest);
            insertConditionBits(tc, cr, value, mask);
        }
    } else {
        bool conjunction = operation == ConditionLogic::AND;
        bool equivalence = operation == ConditionLogic::EQV;
        bool complement_right = operation == ConditionLogic::ORC;
        bool exclusive = equivalence || operation == ConditionLogic::XOR;
        Arithmetic combine = conjunction ? Arithmetic::AND : exclusive ? Arithmetic::XOR : Arithmetic::OR;
        GPR temporary = GPR::allocate();
        Register value = nativeRegister(temporary);
        e.mov32(value, cr);
        if (dest == left || dest == right) {
            unsigned source = dest == left ? right : left;
            alignConditionBits(tc, value, source, dest);
            if (equivalence || (complement_right && dest == left)) { e.complement(Width::LONG, value); }
            e.arithmeticImmediate(conjunction ? Arithmetic::OR : Arithmetic::AND, Width::LONG, value,
                conjunction ? ~mask : mask);
            if (complement_right && dest == right) { e.arithmeticImmediate(Arithmetic::XOR, Width::LONG, cr, mask); }
            e.arithmetic(combine, Width::LONG, cr, value);
        } else {
            if (complement_right) {
                e.complement(Width::LONG, value);
                alignConditionBits(tc, value, right, left);
                e.arithmetic(Arithmetic::OR, Width::LONG, value, cr);
                alignConditionBits(tc, value, left, dest);
            } else {
                alignConditionBits(tc, value, left, right);
                e.arithmetic(combine, Width::LONG, value, cr);
                if (equivalence) { e.complement(Width::LONG, value); }
                alignConditionBits(tc, value, right, dest);
            }
            insertConditionBits(tc, cr, value, mask);
        }
    }
    tc->advancePC(4);
    return 1;
}

int crand(PPCTranslatorContext* tc, uint32_t opcode)
{
    return conditionLogic(tc, opcode, ConditionLogic::AND);
}

int crandc(PPCTranslatorContext* tc, uint32_t opcode)
{
    return conditionLogic(tc, opcode, ConditionLogic::ANDC);
}

int crnand(PPCTranslatorContext* tc, uint32_t opcode)
{
    return conditionLogic(tc, opcode, ConditionLogic::NAND);
}

int cror(PPCTranslatorContext* tc, uint32_t opcode)
{
    return conditionLogic(tc, opcode, ConditionLogic::OR);
}

int crorc(PPCTranslatorContext* tc, uint32_t opcode)
{
    return conditionLogic(tc, opcode, ConditionLogic::ORC);
}

int crnor(PPCTranslatorContext* tc, uint32_t opcode)
{
    return conditionLogic(tc, opcode, ConditionLogic::NOR);
}

int crxor(PPCTranslatorContext* tc, uint32_t opcode)
{
    return conditionLogic(tc, opcode, ConditionLogic::XOR);
}

int creqv(PPCTranslatorContext* tc, uint32_t opcode)
{
    return conditionLogic(tc, opcode, ConditionLogic::EQV);
}

int mcrf(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x63f801) { return -1; }
    unsigned dest = (opcode >> 23) & 7;
    unsigned source = (opcode >> 18) & 7;
    if (dest != source) {
        Register cr = nativeRegister(tc->mapGPRForReadAndWrite(CRn));
        GPR temporary = GPR::allocate();
        Register value = nativeRegister(temporary);
        tc->native().mov32(value, cr);
        alignConditionBits(tc, value, source * 4, dest * 4);
        insertConditionBits(tc, cr, value, 15u << (4 * (7 - dest)));
    }
    tc->advancePC(4);
    return 1;
}

int mfcr(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x001ff801) { return -1; }
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    GPR cr = tc->tryGetGPR(CRn);
    if (cr.isValid()) { tc->native().mov32(dest, nativeRegister(cr)); }
    else {
        tc->native().load32(dest, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, CR));
        tc->native().swap32(dest);
    }
    tc->advancePC(4);
    return 1;
}

int mcrxr(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x007ff801) { return -1; }
    unsigned field = (opcode >> 23) & 7;
    Register xer = nativeRegister(tc->mapGPRForReadAndWrite(XERn));
    Register cr = nativeRegister(tc->mapGPRForReadAndWrite(CRn));
    GPR temporary = GPR::allocate();
    Register value = nativeRegister(temporary);
    tc->native().mov32(value, xer);
    if (field) { tc->native().shiftRight32(value, field * 4); }
    insertConditionBits(tc, cr, value, 15u << (4 * (7 - field)));
    tc->native().arithmeticImmediate(Arithmetic::AND, Width::LONG, xer, 0x0fffffff);
    tc->advancePC(4);
    return 1;
}

} // namespace Emu68::PPC::Emit

namespace Emu68::PPC {

using namespace Emu68::X86_64;

extern PPCTranslatorContext local_translator;
extern PPCLocalState* local_state;
extern TLSF jit_ppc;
extern List<PPCTranslationUnit> ICache[EMU68_HASHSIZE];
extern List<TranslationUnitLRU> LRU;
extern uint32_t* ppc_entry_point;
extern uint32_t* ppc_low;
extern uint32_t* ppc_high;
int EmitINSN(PPCTranslatorContext* tc);

struct DisasmOut {
    uint32_t* ppc;
    size_t offset, size;
    uint32_t count;
};

// One row per guest handler, the main epilogue and one alternate exit per handler.
static DisasmOut disasm_items[2 * (JCCB_INSN_DEPTH_MASK + 1) + 1];

static void recordExit(void* data, size_t offset, size_t size)
{
    auto** row = static_cast<DisasmOut**>(data);
    *(*row)++ = {nullptr, offset, size, 0};
}

bool PPCTranslatorContext::translate(uint32_t* guest, PPCLocalState* states)
{
    auto& e = native();
    if (!good() || e.size() || tc_InsnCount || !states || !GET_HOST_CTX() || getTempAllocMask()) {
        e.invalidate();
        return false;
    }
    GPR::setContext(this);
    FPR::setContext(this);
    uint32_t msr = BE32(GET_HOST_CTX()->MSR);
    fetch_mode = (msr & MSR_IR) ? msr & (MSR_IR | MSR_PR) : 0;
    data_relocated = (msr & MSR_DR) != 0;
    setPC(guest);
    setPCStart(guest);
    return_stack.reset();
    result.low = guest;
    result.high = guest + 4;
    uint32_t control = BE32(GET_HOST_CTX()->JIT_CONTROL);
    int loop_count = (control >> JCCB_LOOP_COUNT) & JCCB_LOOP_COUNT_MASK;
    if (!loop_count) { loop_count = JCCB_LOOP_COUNT_MASK + 1; }
    uint32_t depth = (control >> JCCB_INSN_DEPTH) & JCCB_INSN_DEPTH_MASK;
    if (!depth) { depth = JCCB_INSN_DEPTH_MASK + 1; }
    uint32_t address = reinterpret_cast<uintptr_t>(guest);
    uintptr_t page_end = uintptr_t(address) + TranslationLookasideBuffer::bytesRemaining(address);
    bool in_range = address >= globals.debug_range_min && address <= globals.debug_range_max;
    int debug_level = in_range ? globals.debug : 0;
#if defined(EMU68_ENABLE_DISASM)
    bool print_disasm = in_range && globals.disasm;
#else
    constexpr bool print_disasm = false;
#endif
    DisasmOut* row = disasm_items;
    if (debug_level) {
        kprintf("[PPC] Creating new translation unit with hash %04x (PPC code @ %p)\n",
            (address >> EMU68_HASHSHIFT) & EMU68_HASHMASK, guest);
    }
    if (print_disasm) { disasm_open(); }
    ExitBlockList exits(*this, tlsf);
    uint32_t* last_rev_jump = reinterpret_cast<uint32_t*>(uintptr_t(UINT32_MAX));
    int max_rev_jumps = 0;
    unsigned inner_loop_length = 0;
    int inner_loop_limit = 0;

    while (good() && !stop_translation && !soft_break && tc_InsnCount < depth) {
        uint32_t* in_code = getPC();
        size_t out_code = e.size();
        if (tc_InsnCount && reinterpret_cast<uintptr_t>(in_code) <
            reinterpret_cast<uintptr_t>(states[tc_InsnCount - 1].pls_PPCPtr)) {
            int found = -1;
            for (int i = tc_InsnCount - 1; i >= 0; --i) {
                if (states[i].pls_PPCPtr == in_code) { found = i; break; }
            }
            if (found > 0 && tc_InsnCount - found - 1 > depth - tc_InsnCount) { break; }
        }
        putToLocalState(&states[tc_InsnCount]);
        int consumed = EmitINSN(this);
        if (!good()) { break; }
        if (consumed < 1) { e.invalidate(); break; }
        tc_InsnCount += consumed;
        endInstruction();
        if (!exits.collect()) { break; }
        if (print_disasm) { *row++ = {in_code, out_code, e.size() - out_code, uint32_t(consumed)}; }
        // Extend the checksum only for instructions we actually translated.
        // A branch target is included if translation continues there.
        if (reinterpret_cast<uintptr_t>(in_code) < reinterpret_cast<uintptr_t>(result.low)) {
            result.low = in_code;
        }
        if (reinterpret_cast<uintptr_t>(in_code + consumed) > reinterpret_cast<uintptr_t>(result.high)) {
            result.high = in_code + consumed;
        }

        // The next page may be inaccessible, even for an inlined branch.
        // Leave its first fetch to the dispatcher and keep it out of the CRC.
        if ((reinterpret_cast<uintptr_t>(getPC()) ^ address) >= TranslationLookasideBuffer::PAGE_BYTES) {
            break;
        }
        if (reinterpret_cast<uintptr_t>(in_code) >= reinterpret_cast<uintptr_t>(getPC())) {
            if (last_rev_jump == getPC()) {
                if (--max_rev_jumps == 0) { break; }
            } else {
                last_rev_jump = getPC();
                max_rev_jumps = loop_count;
            }
        }
        if (!stop_translation && guest == getPC()) {
            if (!inner_loop_length) {
                inner_loop_length = tc_InsnCount;
                int capacity = depth / tc_InsnCount;
                if (capacity > loop_count) { capacity = loop_count; }
                if (capacity <= 1) { break; }
                inner_loop_limit = capacity - 1;
            } else if (--inner_loop_limit == 0) { break; }
            if (soft_break) { break; }
        }
    }
    if (reinterpret_cast<uintptr_t>(result.high) > page_end) {
        result.high = reinterpret_cast<uint32_t*>(page_end);
    }
    if (!good()) {
        if (print_disasm) { disasm_close(); }
        return false;
    }
    // Unrolling can stop at a different branch after passing the entry PC.
    // Only repeat the native block if the final guest PC is its entry.
    const bool inner_loop = inner_loop_length && !stop_translation && getPC() == guest;
    if (inner_loop && tc_InsnCount == 1 && BE32(*instructionAddress(getPC())) == 0x48000000) {
        kprintf("[PPC] Replacing x86_64 NOP at %08x for the endless PPC loop\n",
                static_cast<uint32_t>(reinterpret_cast<uintptr_t>(getPC())));
        // BX to itself emitted one trailing NOP. Poll INT64 with PAUSE between
        // iterations, corresponding to the original WFE loop.
        e.rewind({e.size() - 1, e.instructionCount() - 1});
        e.pause();
    }
    size_t epilogue = e.size();
    emitUnitExit(inner_loop);
    size_t main_count = e.instructionCount();
    if (print_disasm) { *row++ = {nullptr, epilogue, e.size() - epilogue, 0}; }
    if (!exits.emit(print_disasm ? recordExit : nullptr, &row)) {
        if (print_disasm) { disasm_close(); }
        return false;
    }
    if (print_disasm) {
        unsigned exit_number = 0;
        for (auto* item = disasm_items; item != row; ++item) {
            if (!item->ppc) {
                if (!exit_number) { kprintf("[PPC] EXIT_DEF:\n"); }
                else { kprintf("[PPC] EXIT_%03d:\n", exit_number); }
                ++exit_number;
            }
            disasm_print_ppc(instructionAddress(item->ppc), item->count, tc_CodeStart + item->offset, item->size, tc_CodeStart);
        }
        disasm_close();
    }
    if (debug_level) {
        kprintf("[PPC] Translated %d PPC instructions to %d x86_64 instructions\n",
            tc_InsnCount, static_cast<unsigned>(e.instructionCount()));
        uint32_t mean = 100 * main_count / tc_InsnCount;
        kprintf("[PPC] Mean x86_64 instructions per PPC instruction: %d.%02d\n", mean / 100, mean % 100);
    }
    return good();
}

static uint32_t instructionFingerprint(uint32_t address)
{
    uint32_t first = cache_read_32_phys(ICACHE, address);
    if (TranslationLookasideBuffer::bytesRemaining(address) < 8) {
        return first;
    }
    return first ^ cache_read_32_phys(ICACHE, address + 4);
}

PPCTranslationUnit* PPC_GetTranslationUnit(uint32_t* guest)
{
    auto* ctx = GET_HOST_CTX();
    uint32_t address = reinterpret_cast<uintptr_t>(guest);
    uint32_t hash = (address >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
    int debug_level = address >= globals.debug_range_min && address <= globals.debug_range_max ? globals.debug : 0;
    if (debug_level > 2) {
        kprintf("[PPC] GetTranslationUnit(%08x)\n[PPC] Hash: 0x%04x\n", address, hash);
    }
    uint64_t time_start = pcTimerCount();
    ppc_entry_point = guest;
    local_translator.reset(local_translator.tc_CodeStart, local_translator.native().capacity());
    auto fetch = PowerPCMMU::translate(*ctx, PowerPCMMU::Access::Fetch, address);
    if (fetch.fault != PowerPCMMU::Fault::None) { return nullptr; }
    local_translator.setFetchAddress(address, fetch.physical);
    if (!local_translator.translate(guest, local_state)) { return nullptr; }

    ppc_low = local_translator.instructionAddress(local_translator.result.low);
    ppc_high = ppc_low + (local_translator.result.high - local_translator.result.low);
    size_t line_length = local_translator.native().size();
    size_t unit_length = (sizeof(PPCTranslationUnit) + line_length + 63) & ~size_t(63);
    uint64_t time_end = pcTimerCount();
    PPCTranslationUnit* unit;
    do {
        unit = static_cast<PPCTranslationUnit*>(jit_ppc.malloc_aligned(unit_length, 64));
        ctx->JIT_CACHE_FREE = BE32(jit_ppc.free_size());
        if (!unit) {
            if (debug_level) {
                kprintf("[PPC] Requested block was %d bytes long\n", static_cast<unsigned>(unit_length));
            }
            unsigned removed = 0;
            for (; removed < 8; ++removed) {
                auto* tail = LRU.remTail();
                if (!tail) { break; }
                auto* old = tail->unit;
                old->remove();
                cache.invalidateByAddress(old->ptu_PPCAddress);
#if EMU68_PPC_CHAINING
                jump_cache.invalidate(old->ptu_PPCAddress);
#endif
                if (debug_level) {
                    kprintf("[PPC] Run out of cache. Removing least recently used cache line node @ %p\n", old);
                }
                ++ctx->JIT_EPOCH;
                jit_ppc.free(old);
                ctx->JIT_UNIT_COUNT = BE32(BE32(ctx->JIT_UNIT_COUNT) - 1);
            }
            ctx->JIT_CACHE_FREE = BE32(jit_ppc.free_size());
            ppc_last_pc = UINT32_MAX;
            if (!removed) { return nullptr; }
        }
    } while (!unit);

    unit->ptu_CompileTime = time_end - time_start;
    unit->ptu_HostEntryPoint = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(unit->ptu_HostCode) |
        UINT64_C(0x0000001000000000));
    // Both the translation buffer and the unit have whole cache lines.
    CopyAligned64(unit->ptu_HostCode, local_translator.tc_CodeStart, line_length);
    arm_flush_cache(reinterpret_cast<uintptr_t>(unit->ptu_HostCode), line_length);
    arm_icache_invalidate(reinterpret_cast<uintptr_t>(unit->ptu_HostEntryPoint), line_length);
    __builtin_prefetch(unit->ptu_HostEntryPoint, 0, 3);
    if (line_length > 64) { __builtin_prefetch(static_cast<uint8_t*>(unit->ptu_HostEntryPoint) + 64, 0, 3); }
    unit->ptu_PPCInsnCnt = local_translator.tc_InsnCount;
    unit->ptu_HostInsnCnt = local_translator.native().instructionCount();
    unit->ptu_PPCAddress = PowerPCMMU::unitKey(*ctx, address);
    unit->ptu_DataRelocated = (ctx->MSR & BE32(MSR_DR)) != 0;
    unit->ptu_PPCLow = reinterpret_cast<uintptr_t>(ppc_low);
    unit->ptu_PPCHigh = reinterpret_cast<uintptr_t>(ppc_high);
    unit->ptu_Fingerprint = instructionFingerprint(fetch.physical);
    time_start = pcTimerCount();
    unit->ptu_CRC32 = CalcCRC32(ppc_low, ppc_high);
    unit->ptu_VerifyTime = pcTimerCount() - time_start;
    unit->ptu_Epoch = GET_EPOCH();
    unit->ptu_LRU.unit = unit;
    LRU.addHead(&unit->ptu_LRU);
    ICache[hash].addHead(unit);
    ctx->JIT_UNIT_COUNT = BE32(BE32(ctx->JIT_UNIT_COUNT) + 1);
    ctx->JIT_CACHE_MISS = BE32(BE32(ctx->JIT_CACHE_MISS) + 1);
    if (debug_level) {
        kprintf("[PPC] Block checksum: %08x, Fingerprint: %08x\n", unit->ptu_CRC32, unit->ptu_Fingerprint);
        kprintf("[PPC] Compile time: %d, Verify time: %d\n", unit->ptu_CompileTime, unit->ptu_VerifyTime);
        kprintf("[PPC] x86_64 code at %p\n-- x86_64 Code dump --\n", unit->ptu_HostEntryPoint);
        auto* bytes = reinterpret_cast<const uint8_t*>(unit->ptu_HostCode);
        for (size_t i = 0; i < line_length; ++i) {
            if (i % 20 == 0) { kprintf("   "); }
            kprintf(" %02x", bytes[i]);
            if (i % 20 == 19) { kprintf("\n"); }
        }
        if (line_length % 20) { kprintf("\n"); }
    }
    return unit;
}

PPCTranslationUnit* ppcVerifyUnit(PPCTranslationUnit* unit)
{
    if (!unit) { return nullptr; }
    if ((unit->ptu_PPCAddress & 1) || !isFirmwareROM(unit->ptu_PPCLow, unit->ptu_PPCHigh)) {
        constexpr uint32_t mask = TranslationLookasideBuffer::PAGE_BYTES - 1;
        uint32_t address = (unit->ptu_PPCLow & ~mask) | (unit->ptu_PPCAddress & mask & ~3u);
        uint32_t fingerprint = instructionFingerprint(address);
        uint32_t crc = 0;
        if (fingerprint == unit->ptu_Fingerprint) {
            // The exclusive end of the final 32-bit page wraps to zero
            // in the guest-sized translation unit fields.
            uintptr_t end = unit->ptu_PPCHigh ? unit->ptu_PPCHigh : (UINT64_C(1) << 32);
            crc = CalcCRC32(reinterpret_cast<void*>(uintptr_t(unit->ptu_PPCLow)), reinterpret_cast<void*>(end));
        }
        if (fingerprint != unit->ptu_Fingerprint || crc != unit->ptu_CRC32) {
            auto* ctx = GET_HOST_CTX();
#if EMU68_PPC_CHAINING
            jump_cache.invalidate(unit->ptu_PPCAddress);
#endif
            unit->remove();
            unit->ptu_LRU.remove();
            ++ctx->JIT_EPOCH;
            jit_ppc.free(unit);
            ctx->JIT_UNIT_COUNT = BE32(BE32(ctx->JIT_UNIT_COUNT) - 1);
            ctx->JIT_CACHE_FREE = BE32(jit_ppc.free_size());
            return nullptr;
        }
    }
    unit->ptu_Epoch = GET_EPOCH();
    unit->ptu_LRU.remove();
    LRU.addHead(&unit->ptu_LRU);
    return unit;
}

} // namespace Emu68::PPC
