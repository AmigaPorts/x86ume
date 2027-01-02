/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#include <cpuid.h>
#define restrict __restrict__
#include "emu68/x86_64/M68k_ExecutionLoop.h"
#include "globals.h"
#include "emu68/x86_64/M68k_TranslatorContext.hpp"

#include "RegisterAllocator.h"
#include "config.h"
#include "support.h"
#include "cache.h"
#include "cmdline.h"
#include "disasm.h"
#include "DuffCopy.h"
#include "tlsf.h"
#include "emu68/x86_64/M68k_Cache.h"
#include "emu68/x86_64/M68k_ExitBlock.hpp"
#include "emu68/x86_64/cpu.h"

using Emu68::M68k::M68kTranslatorContext;
using namespace Emu68::X86_64;

int32_t _pc_rel;
uint32_t insn_count;
uint32_t val_FPIAR;
uint8_t host_flags;

// Original translator/runtime globals, in host byte order.
extern "C" {
extern M68KState* __m68k_state;
struct List LRU;
struct List ICache[EMU68_HASHSIZE];
extern const int debug_cnt;
uint32_t m68k_debug_instructions;
uint32_t m68k_debug_blocks;
}

void EMIT_GetOffsetPC(struct TranslatorContext* ctx, int8_t* offset)
{
    int new_offset = _pc_rel + *offset;
    if (new_offset > 127 || new_offset < -127) {
        EMIT_FlushPC(ctx);
        new_offset = *offset;
    }
    *offset = new_offset;
}

void EMIT_AdvancePC(struct TranslatorContext* ctx, uint8_t offset)
{
    _pc_rel += offset;
    if (_pc_rel > 120 || _pc_rel < -120) { EMIT_FlushPC(ctx); }
}

void EMIT_FlushPC(struct TranslatorContext* ctx)
{
    if (_pc_rel) {
        M68kTranslatorContext::from(ctx).native().address(Width::LONG,
            M68kTranslatorContext::NATIVE_PC, Address(M68kTranslatorContext::NATIVE_PC, _pc_rel));
    }
    _pc_rel = 0;
}

void EMIT_ResetOffsetPC(struct TranslatorContext*)
{
    _pc_rel = 0;
}

void EMIT_LoadImmediate(struct TranslatorContext* ctx, uint8_t reg, uint32_t immediate)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    if (reg >= NO_REGISTER || reg == RSP || reg == M68kTranslatorContext::NATIVE_CTX) {
        tc.native().invalidate();
        return;
    }
    // MOV leaves a preceding guest condition valid, also for a zero immediate.
    tc.native().mov32(static_cast<Register>(reg), immediate);
}

static void emitChainJump(Emitter& e, uint32_t target, bool check_pc)
{
    using TC = M68kTranslatorContext;
    auto address = e.addressRelative(RAX);
    Fixup wrong_pc{};
    if (check_pc) {
        e.arithmeticMemory(Arithmetic::CMP, Width::LONG,
            Address(RAX, offsetof(ChainSlot, cs_M68kAddress)), TC::NATIVE_PC, false);
        wrong_pc = e.jump(NOT_EQUAL);
    }
    e.load64(RCX, TC::NATIVE_CTX, offsetof(M68KState, JIT_EPOCH));
    e.arithmeticMemory(Arithmetic::CMP, Width::QUAD, Address(RAX, offsetof(ChainSlot, cs_Epoch)),
        RCX, false);
    auto stale = e.jump(NOT_EQUAL);
    e.arithmeticMemoryImmediate(Arithmetic::CMP, Width::QUAD,
        Address(TC::NATIVE_CTX, offsetof(M68KState, INT64)), 0, false);
    auto interrupt = e.jump(NOT_EQUAL);
    e.jump(Address(RAX, offsetof(ChainSlot, cs_HostEntry)));
    if (check_pc) { e.bind(wrong_pc, e.size()); }
    e.bind(stale, e.size());
    e.bind(interrupt, e.size());
    e.ret();

    // The slot moves with the exit when the builder relocates a side branch.
    e.bind(address, e.size());
    ChainSlot slot = {0, CHAIN_EPOCH_NONE, target};
    e.append(reinterpret_cast<const uint8_t*>(&slot), sizeof(slot), 0);
}

static Fixup emitExit(struct TranslatorContext* ctx, uint32_t insn_fixup, uint16_t* target = nullptr,
    bool final_exit = false)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    auto saved = tc.fpr.save();
    uint8_t saved_flags = host_flags;

    // The exit returns immediately, so instruction-local operands are dead on
    // this path. Keep the control values until their context stores finish.
    // Restore allocation state below for the continuing translation path.
    tc.endInstruction();
    uint16_t temporaries = tc.gpr.getTemporaryMask();
    temporaries &= ~((1u << tc.cc.reg) | (1u << tc.fpcr.reg) | (1u << tc.fpsr.reg));
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (temporaries & (1u << reg)) { tc.gpr.freeGPR(static_cast<Register>(reg)); }
    }

#if EMU68_INSN_COUNTER
    uint32_t count = (insn_count + insn_fixup) & 0xfff;
#else
    uint32_t count = 0;
    (void)insn_fixup;
#endif
    if (final_exit) {
        RA_FlushFPURegs(ctx);
    } else {
        RA_StoreDirtyFPURegs(ctx);
    }
    // Dynamic mappings die at RET; do not swap them back after their stores.
    // The allocator snapshot restores mappings for the continuing path.
    RA_FlushM68kRegs(ctx);
    EMIT_FlushPC(ctx);
    if (final_exit) {
        RA_FlushCC(ctx);
        RA_FlushFPCR(ctx);
        RA_FlushFPSR(ctx);
    } else {
        tc.storeControl(tc.cc, false);
        tc.storeControl(tc.fpcr, false);
        tc.storeControl(tc.fpsr, false);
    }

    if (count) {
        // Keep the instruction counter in host byte order for a direct add.
        e.arithmeticMemoryImmediate(Arithmetic::ADD, Width::QUAD,
            Address(M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, INSN_COUNT)), count, false);
    }
    if (val_FPIAR != UINT32_MAX) {
        e.storeImmediate(Width::LONG, Address(M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, FPIAR)),
            __builtin_bswap32(val_FPIAR));
    }
    tc.gpr.finishFixedGPRs();
    Fixup loop{};
    if (target && target == tc.tc_OrigM68kCodePtr) {
        // Keep the entire interrupt check in one memory comparison.
        e.arithmeticMemoryImmediate(Arithmetic::CMP, Width::QUAD,
            Address(M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, INT64)), 0, false);
        loop = e.jump(EQUAL);
    }
    uint32_t pc = reinterpret_cast<uintptr_t>(target);
    bool check_pc = final_exit && tc.stop_at_return;
    if (!loop.displacement && tc.chain_exits && (pc || check_pc)) {
        emitChainJump(e, pc, check_pc);
    } else {
        e.arithmetic(Arithmetic::XOR, Width::LONG, RAX, RAX);
        e.ret();
    }

    // Retain the generated exit bytes, but undo exit-only evictions and frees.
    // The translation-unit builder can relocate this exit using its byte span.
    if (!final_exit) { tc.fpr.restore(saved, true); }
    host_flags = final_exit ? 0 : saved_flags;
    return loop;
}

void EMIT_LocalExit(struct TranslatorContext* ctx, uint32_t insn_fixup)
{
    emitExit(ctx, insn_fixup);
}

Fixup M68kTranslatorContext::localExit(uint32_t insn_fixup, uint16_t* pc)
{
    return emitExit(this, insn_fixup, pc);
}

void M68kTranslatorContext::conditionalExit(uint32_t insn_fixup)
{
    // Statistics formerly recorded by the original 0xfffffffe marker path.
    size_t start = native().instructionCount();
    EMIT_LocalExit(this, insn_fixup);
    result.epilogue_size += native().instructionCount() - start;
    ++result.conditionals_count;
}

// Debug output runs inside translated code. Preserve the live native caches
// without flushing or changing their allocation state. PUSHFQ also aligns the
// JIT entry stack for the SysV call; the remaining frame has a multiple-of-16
// size. Native flags and MXCSR may still describe a preceding guest operation.
struct DebugFrame {
    uint16_t integers, vectors;
    unsigned size;
};

static DebugFrame saveDebugFrame(M68kTranslatorContext& tc)
{
    auto& e = tc.native();
    constexpr uint16_t CALLER_SAVED = (1u << RAX) | (1u << RCX) | (1u << RDX) |
        (1u << RSI) | (1u << RDI) | (1u << R8) | (1u << R9) | (1u << R10) | (1u << R11);
    DebugFrame frame{static_cast<uint16_t>(tc.gpr.getTempAllocMask() & CALLER_SAVED),
        tc.fpr.getTempAllocMask(), 0};
    frame.size = 16 + 16 * __builtin_popcount(frame.vectors);
    e.pushFlags();
    e.saveRegisterFrame(frame.integers);
    e.address(Width::QUAD, RSP, Address(RSP, -static_cast<int>(frame.size)));
    e.storeMxcsr(RSP);
    unsigned slot = 16;
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (frame.vectors & (1u << reg)) {
            e.storeVector(static_cast<VectorRegister>(reg), RSP, slot);
            slot += 16;
        }
    }
    tc.changed_mask |= CALLER_SAVED;
    return frame;
}

static void restoreDebugFrame(M68kTranslatorContext& tc, const DebugFrame& frame)
{
    auto& e = tc.native();
    unsigned slot = 16;
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (frame.vectors & (1u << reg)) {
            e.loadVector(static_cast<VectorRegister>(reg), RSP, slot);
            slot += 16;
        }
    }
    e.loadMxcsr(RSP);
    e.address(Width::QUAD, RSP, Address(RSP, frame.size));
    e.restoreRegisterFrame(frame.integers);
    e.popFlags();
}

void EMIT_InjectPrintContext(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    auto frame = saveDebugFrame(tc);
    if (tc.gpr.hasFixedGPRs()) {
        constexpr unsigned resident[] = {0, 8, 15};
        for (unsigned guest : resident) {
            Register reg = tc.gpr.tryGetGPR(guest);
            int offset = guest < 8 ? offsetof(M68KState, D) + 4 * guest :
                offsetof(M68KState, A) + 4 * (guest - 8);
            if (tc.gpr.useMovbe()) {
                e.storeBE32(reg, M68kTranslatorContext::NATIVE_CTX, offset);
            } else {
                e.mov32(RAX, reg);
                e.swap32(RAX);
                e.store32(RAX, M68kTranslatorContext::NATIVE_CTX, offset);
            }
        }
    }
    e.mov64(RDI, M68kTranslatorContext::NATIVE_CTX);
    e.mov64(RAX, reinterpret_cast<uintptr_t>(M68K_PrintContext));
    e.call(RAX);
    restoreDebugFrame(tc, frame);
}

static void put_to_stream(void* data, char value)
{
    static_cast<Emitter*>(data)->data8(static_cast<uint8_t>(value));
}

void EMIT_InjectDebugStringV(struct TranslatorContext* ctx, const char* restrict format, va_list args)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    auto frame = saveDebugFrame(tc);
    auto literal = e.addressRelative(RDI);
    e.mov64(R11, reinterpret_cast<uintptr_t>(kprintf));
    // SysV variadic calls report the number of vector arguments in AL.
    e.mov32(RAX, 0);
    e.call(R11);
    restoreDebugFrame(tc, frame);
    auto continuation = e.jump();
    e.bind(literal, e.size());
    if (e.good()) { vkprintf_raw(put_to_stream, &e, format, args); }
    e.bind(continuation, e.size());
}

void EMIT_InjectDebugString(struct TranslatorContext* ctx, const char* restrict format, ...)
{
    va_list args;
    va_start(args, format);
    EMIT_InjectDebugStringV(ctx, format, args);
    va_end(args);
}

// Snapshots for the original SVC 0x100/0x101 diagnostics. Native register
// numbering follows ModRM; guest values use the allocator maps at this point.
struct DebugRegisters {
    uint64_t native[16], flags;
    uint32_t guest[16], pc, sr;
};
static_assert(sizeof(DebugRegisters) % 16 == 0);

static void printRegisters(const DebugRegisters* regs, uint32_t address, uint32_t size)
{
    static const char* names[] = {"RAX", "RCX", "RDX", "RBX", "RSP", "RBP", "RSI", "RDI",
        "R8", "R9", "R10", "R11", "R12", "R13", "R14", "R15"};
    kprintf("[JIT:SYS] x86_64 RegDump:\n");
    for (unsigned i = 0; i < 16; i += 4) {
        kprintf("[JIT:SYS]   %s=%p   %s=%p   %s=%p   %s=%p\n",
            names[i], (void*)regs->native[i], names[i + 1], (void*)regs->native[i + 1],
            names[i + 2], (void*)regs->native[i + 2], names[i + 3], (void*)regs->native[i + 3]);
    }
    kprintf("[JIT:SYS]   RFLAGS=%08x\n", (uint32_t)regs->flags);
    kprintf("[JIT:SYS] M68k RegDump:\n[JIT] ");
    for (unsigned bank = 0; bank < 2; ++bank) {
        for (unsigned i = 0; i < 8; ++i) {
            if (i == 4) { kprintf("\n[JIT] "); }
            kprintf("    %c%d = 0x%08x", bank ? 'A' : 'D', i, regs->guest[8 * bank + i]);
        }
        kprintf("\n[JIT] ");
    }
    uint32_t sr = regs->sr;
    kprintf("    PC = 0x%08x    SR = T%d|%c%c|IPM%d|%c%c%c%c%c\n", regs->pc, sr >> 14,
        sr & SR_S ? 'S' : '.', sr & SR_M ? 'M' : '.', (sr >> 8) & 7,
        sr & SR_X ? 'X' : '.', sr & SR_N ? 'N' : '.', sr & SR_Z ? 'Z' : '.',
        sr & SR_V ? 'V' : '.', sr & SR_C ? 'C' : '.');
    // SVC 0x103 reads current guest memory, independently of the instruction
    // cache. Its printed length is in words, as in the original handler.
    auto* from = reinterpret_cast<const uint16_t*>(static_cast<uintptr_t>(address));
    uint32_t length = size / 2;
    kprintf("[SYS:JIT] RAM dump from 0x%08x, len 0x%x\n[SYS:JIT]   ", address, length);
    while (length) {
        if ((length & 7) == 0) { kprintf("\n[SYS:JIT]   "); }
        kprintf("%04x ", BE16(*from++));
        --length;
    }
    kprintf("\n");
}

void EMIT_InjectRegisterDump(struct TranslatorContext* ctx, uint32_t address, uint32_t size)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    auto frame = saveDebugFrame(tc);
    constexpr unsigned SNAPSHOT_SIZE = sizeof(DebugRegisters);
    unsigned flags_offset = SNAPSHOT_SIZE + frame.size + 8 * ((__builtin_popcount(frame.integers) + 1) & ~1u);
    e.address(Width::QUAD, RSP, Address(RSP, -static_cast<int>(SNAPSHOT_SIZE)));
    // Save all native values before using RAX as scratch, including values
    // which are not currently allocated. Report the pre-diagnostic RSP.
    for (unsigned reg = 0; reg < 16; ++reg) {
        if (reg != RSP) { e.store64(static_cast<Register>(reg), RSP, offsetof(DebugRegisters, native) + 8 * reg); }
    }
    e.address(Width::QUAD, RAX, Address(RSP, flags_offset + 8));
    e.store64(RAX, RSP, offsetof(DebugRegisters, native) + 8 * RSP);
    e.load64(RAX, RSP, flags_offset); e.store64(RAX, RSP, offsetof(DebugRegisters, flags));
    for (unsigned guest = 0; guest < 16; ++guest) {
        Register reg = tc.gpr.tryGetGPR(guest);
        if (reg == NO_REGISTER) {
            int offset = guest < 8 ? offsetof(M68KState, D) + 4 * guest : offsetof(M68KState, A) + 4 * (guest - 8);
            e.load32(RAX, M68kTranslatorContext::NATIVE_CTX, offset); e.swap32(RAX);
        } else { e.load32(RAX, RSP, offsetof(DebugRegisters, native) + 8 * reg); }
        e.store32(RAX, RSP, offsetof(DebugRegisters, guest) + 4 * guest);
    }
    e.store32(M68kTranslatorContext::NATIVE_PC, RSP, offsetof(DebugRegisters, pc));
    if (tc.cc.reg == NO_REGISTER) {
        e.load16(RAX, M68kTranslatorContext::NATIVE_CTX, offsetof(M68KState, SR));
        e.shift(Shift::ROR, Width::WORD, RAX, 8);
    } else { e.load32(RAX, RSP, offsetof(DebugRegisters, native) + 8 * tc.cc.reg); }
    e.store32(RAX, RSP, offsetof(DebugRegisters, sr));
    e.mov64(RDI, RSP); e.mov32(RSI, address); e.mov32(RDX, size);
    e.mov64(RAX, reinterpret_cast<uintptr_t>(printRegisters)); e.call(RAX);
    e.address(Width::QUAD, RSP, Address(RSP, SNAPSHOT_SIZE));
    restoreDebugFrame(tc, frame);
}

void EMIT_NotImplemented(struct TranslatorContext* ctx, uint16_t opcode)
{
    EMIT_FlushPC(ctx);
    if (globals.debug_not_implemented) {
        EMIT_InjectDebugString(ctx, "[JIT] opcode %04x at %08x not implemented\n", opcode, ctx->tc_M68kCodePtr - 1);
        EMIT_InjectRegisterDump(ctx, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr - 8)), 48);
    }
    EMIT_Exception(ctx, VECTOR_ILLEGAL_INSTRUCTION, 0);
    M68kTranslatorContext::from(ctx).stop_translation = true;
}

uint32_t EMIT_lineA(struct TranslatorContext* ctx)
{
    uint16_t opcode = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr++));
    EMIT_FlushPC(ctx);
    if (globals.debug) {
        EMIT_InjectDebugString(ctx, "[JIT] LINE A exception (opcode %04x) at %08x not implemented\n",
            opcode, ctx->tc_M68kCodePtr - 1);
    }
    EMIT_Exception(ctx, VECTOR_LINE_A, 0);
    M68kTranslatorContext::from(ctx).stop_translation = true;
    return 1;
}

void EMIT_RejectTranslation(struct TranslatorContext* ctx)
{
    M68kTranslatorContext::from(ctx).native().invalidate();
}

uint16_t M68kTranslatorContext::followingFlagBranch(unsigned ext_words, uint8_t flag) const
{
    uint16_t pair;
    switch (flag) {
        case SR_C: pair = 0x6400; break;
        case SR_Z: pair = 0x6600; break;
        case SR_V: pair = 0x6800; break;
        case SR_N: pair = 0x6a00; break;
        default: return 0;
    }
    if (globals.debug >= 2 || (debug_cnt & 1)) { return 0; }

    unsigned depth = (BE32(__m68k_state->JIT_CONTROL) >> JCCB_INSN_DEPTH) & JCCB_INSN_DEPTH_MASK;
    if (!depth) { depth = JCCB_INSN_DEPTH_MASK + 1; }
    if (insn_count + 1 >= depth) { return 0; }

    uintptr_t next = reinterpret_cast<uintptr_t>(tc_M68kCodePtr + ext_words);
    if (next < 0x200000 && (BE32(__m68k_state->JIT_CONTROL2) & JC2F_CHIP_SLOWDOWN)) { return 0; }

    uint16_t branch = cache_read_16(ICACHE, next);
    return (branch & 0xfe00) == pair ? branch : 0;
}

static uint32_t slowdown_counter;

// The original software-increment PMU events count dispatch groups and unit
// entries. Native counters have the same 32-bit width, owned by the M68k CPU.
// At these boundaries no guest condition depends on the temporary host flags.
static void emitDebugCounter(M68kTranslatorContext& tc, uint32_t* counter)
{
    Register scratch = tc.gpr.allocGPR();
    tc.native().mov64(scratch, reinterpret_cast<uintptr_t>(counter));
    tc.native().arithmeticMemoryImmediate(Arithmetic::ADD, Width::LONG, Address(scratch), 1, false);
    tc.gpr.freeGPR(scratch);
}

extern "C" uint16_t EMIT_InstructionPrefix(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint16_t opcode = cache_read_16(ICACHE, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)));
    host_flags = 0;
    if (globals.debug > 2) {
        e.nop();
        e.nop(opcode);
        e.nop(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)));
    }
    if (globals.debug > 1) { e.pause(); }
    if (debug_cnt & 1) { emitDebugCounter(tc, &m68k_debug_instructions); }

    uint32_t control = BE32(__m68k_state->JIT_CONTROL2);
    if ((control & JC2F_CHIP_SLOWDOWN) && reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr) < 0x200000) {
        uint32_t repeat_every = 1 + ((control >> JC2B_CHIP_SLOWDOWN_RATIO) & JC2_CHIP_SLOWDOWN_RATIO_MASK);
        if (slowdown_counter++ % repeat_every == 0) {
            int8_t offset = 0;
            EMIT_GetOffsetPC(ctx, &offset);
            Register scratch = tc.gpr.allocGPR();
            e.load16(scratch, M68kTranslatorContext::NATIVE_PC, offset);
            tc.gpr.freeGPR(scratch);
        }
    }
    return opcode;
}

struct DisasmOut {
    uint16_t* m68k;
    size_t offset, size;
    uint16_t count;
};
// One row per decoded group, the main epilogue and one exit per group.
static DisasmOut disasm_items[2 * (JCCB_INSN_DEPTH_MASK + 1) + 1];

static void recordExit(void* data, size_t offset, size_t size)
{
    auto** row = static_cast<DisasmOut**>(data);
    *(*row)++ = {nullptr, offset, size, 0};
}

// As on AArch64, keep fixups and chain slots stationary until all exits are bound.
static constexpr size_t JIT_SCRATCH_SIZE = 256 * 1024;
static constexpr size_t JIT_SCRATCH_RESERVE = 16 * 1024;
static constexpr size_t JIT_SCRATCH_STEP = 64 * 1024;
static constexpr size_t JIT_SCRATCH_MAX = 1024 * 1024;
static uint8_t* jit_scratch;
static size_t jit_scratch_size;

static bool growScratch()
{
    if (jit_scratch_size >= JIT_SCRATCH_MAX) {
        return false;
    }

    size_t size = jit_scratch_size + JIT_SCRATCH_STEP;
    auto* buffer = static_cast<uint8_t*>(tlsf_malloc_aligned(tlsf, size, 64));
    if (!buffer) {
        return false;
    }

    tlsf_free(tlsf, jit_scratch);
    jit_scratch = buffer;
    jit_scratch_size = size;
    return true;
}

bool M68kTranslatorContext::translate(uint16_t* guest, M68KLocalState* local_state)
{
    auto& e = native();
    // A context represents exactly one translation unit. Never publish a
    // partial unit after an emission failure.
    if (!good() || current() != this || e.size() || insn_count || !local_state || !__m68k_state) {
        e.invalidate();
        return false;
    }
    uint32_t saved_slowdown = slowdown_counter;
    tc_M68kCodeStart = tc_M68kCodePtr = guest;
    tc_OrigM68kCodePtr = guest;
    result = {};
    result.low = guest;
    result.high = guest + 2;
    M68K_ResetReturnStack();
    // Peepholes may consume more than one guest instruction. Unused map slots
    // must not participate in the original backwards-target search.
    for (unsigned i = 0; i < 2 * (JCCB_INSN_DEPTH_MASK + 1); ++i) {
        local_state[i].mls_M68kPtr = nullptr;
    }
    chain_exits = (__m68k_state->CACR & BE32(CACR_IE)) != 0;
    uint32_t control = BE32(__m68k_state->JIT_CONTROL);
    int loop_count = (control >> JCCB_LOOP_COUNT) & JCCB_LOOP_COUNT_MASK;
    if (!loop_count) { loop_count = JCCB_LOOP_COUNT_MASK + 1; }
    uint32_t depth = (control >> JCCB_INSN_DEPTH) & JCCB_INSN_DEPTH_MASK;
    if (!depth) { depth = JCCB_INSN_DEPTH_MASK + 1; }
    uint32_t address = reinterpret_cast<uintptr_t>(guest);
    bool in_range = address >= globals.debug_range_min && address <= globals.debug_range_max;
    int debug_level = in_range ? globals.debug : 0;
#if defined(EMU68_ENABLE_DISASM)
    bool print_disasm = in_range && globals.disasm;
#else
    constexpr bool print_disasm = false;
#endif
    DisasmOut* row = disasm_items;
    if (debug_level) {
        kprintf("[ICache] Creating new translation unit with hash %04x (m68k code @ %p)\n",
            (address >> EMU68_HASHSHIFT) & EMU68_HASHMASK, guest);
        if (debug_level > 1) { M68K_PrintContext(__m68k_state); }
    }

    Emu68::M68k::ExitBlockList exits(*this, tlsf);
    uint16_t* last_rev_jump = reinterpret_cast<uint16_t*>(UINT32_MAX);
    int max_rev_jumps = 0;
    bool inner_loop = false;
    unsigned inner_loop_length = 0;
    int inner_loop_limit = 0;
    if (debug_cnt & 2) { emitDebugCounter(*this, &m68k_debug_blocks); }
    result.prologue_size = e.instructionCount();

    size_t pending_exit_bytes = 0;
    while (good() && !stop_translation && !soft_break && insn_count < depth) {
        // Collected side exits are appended after the main epilogue.
        if (tc_CodeStart == jit_scratch && e.size() + pending_exit_bytes + JIT_SCRATCH_RESERVE >= e.capacity()) {
            result.scratch_exhausted = true;
            break;
        }

        uint16_t* in_code = tc_M68kCodePtr;
        size_t out_code = e.size();
        if (insn_count && reinterpret_cast<uintptr_t>(in_code) <
            reinterpret_cast<uintptr_t>(local_state[insn_count - 1].mls_M68kPtr)) {
            int found = -1;
            for (int i = insn_count - 1; i >= 0; --i) {
                if (local_state[i].mls_M68kPtr == in_code) { found = i; break; }
            }
            if (found > 0 && insn_count - found - 1 > depth - insn_count) { break; }
        }
        auto& state = local_state[insn_count];
        state.mls_HostOffset = out_code;
        state.mls_M68kPtr = in_code;
        state.mls_PCRel = _pc_rel;
        gpr.putToLocalState(state.mls_RegMap);

        // As in EmitINSN, an odd instruction address faults before the
        // opcode fetch. This also covers a branch followed within the unit.
        uint32_t pc = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(in_code));
        if (unlikely(pc & 1)) {
            EMIT_FlushPC(this);
            EMIT_Exception(this, VECTOR_ADDRESS_ERROR, 2, pc);
            stop_translation = true;
            if (!insn_count) {
                result.high = guest;
            }
            ++insn_count;
            break;
        }

        uint16_t consumed = EMIT_Instruction(this);
        if (!good()) { break; }
        if (!consumed) { e.invalidate(); break; }
        // A branch can leave the decoder at an odd address. Fault on entry
        // to that address without including it in this unit's checksum.
        const uintptr_t next_pc = reinterpret_cast<uintptr_t>(tc_M68kCodePtr);
        if (unlikely(next_pc & 1)) {
            stop_translation = true;
            stop_target = static_cast<uint32_t>(next_pc);
        } else if (next_pc < reinterpret_cast<uintptr_t>(result.low)) {
            result.low = tc_M68kCodePtr;
        } else if (next_pc > reinterpret_cast<uintptr_t>(result.high)) {
            result.high = tc_M68kCodePtr;
        }
        insn_count += consumed;
        endInstruction();
        size_t before_collect = e.size();
        if (!exits.collect()) { break; }
        pending_exit_bytes += before_collect - e.size();
        if (print_disasm) { *row++ = {in_code, out_code, e.size() - out_code, consumed}; }

        if (reinterpret_cast<uintptr_t>(in_code) > reinterpret_cast<uintptr_t>(tc_M68kCodePtr)) {
            if (last_rev_jump == tc_M68kCodePtr) {
                if (--max_rev_jumps == 0) { break; }
            } else {
                last_rev_jump = tc_M68kCodePtr;
                max_rev_jumps = loop_count - 1;
            }
        }
        if (!stop_translation && guest == tc_M68kCodePtr) {
            inner_loop = true;
            if (!inner_loop_length) {
                inner_loop_length = insn_count;
                int capacity = depth / insn_count;
                if (capacity > loop_count) { capacity = loop_count; }
                if (capacity <= 1) { break; }
                inner_loop_limit = capacity - 1;
            } else if (--inner_loop_limit == 0) { break; }
            if (soft_break) { break; }
        }
    }
    if (guest != tc_M68kCodePtr) { inner_loop = false; }
    if (!good()) { slowdown_counter = saved_slowdown; return false; }
    auto epilogue = e.position();
    uint16_t* target = tc_M68kCodePtr;
    if (stop_translation && !inner_loop) {
        target = chain_exits ? reinterpret_cast<uint16_t*>(static_cast<uintptr_t>(stop_target)) : nullptr;
    }
    Fixup loop = emitExit(this, 0, target, true);
    if (loop.displacement) { e.bind(loop, 0); }
    result.epilogue_size += e.instructionCount() - epilogue.instruction_count;
    if (print_disasm) { *row++ = {nullptr, epilogue.offset, e.size() - epilogue.offset, 0}; }
    if (!exits.emit(print_disasm ? recordExit : nullptr, &row)) {
        slowdown_counter = saved_slowdown;
        return false;
    }
    result.m68k_count = insn_count;

    if (print_disasm) {
        disasm_open();
        unsigned exit_number = 0;
        for (auto* item = disasm_items; item != row; ++item) {
            if (!item->m68k) {
                if (!exit_number) { kprintf("[JIT] EXIT_DEF:\n"); }
                else { kprintf("[JIT] EXIT_%03d:\n", exit_number); }
                ++exit_number;
            }
            disasm_print(item->m68k, item->count, tc_CodeStart + item->offset, item->size, tc_CodeStart);
        }
        disasm_close();
    }
    if (debug_level) {
        kprintf("[ICache]   Translated %d M68k instructions to %d x86_64 instructions\n",
            insn_count, static_cast<unsigned>(e.instructionCount()));
        kprintf("[ICache]   Prologue size: %d, Epilogue size: %d, Conditionals: %d\n",
            result.prologue_size, result.epilogue_size, result.conditionals_count);
        kprintf("[ICache]   Mean epilogue size pro exit point: %d\n",
            result.epilogue_size / (1 + result.conditionals_count));
        uint32_t mean = 100 * (e.instructionCount() - result.prologue_size - result.epilogue_size) / insn_count;
        kprintf("[ICache]   Mean x86_64 instructions per m68k instruction: %d.%02d\n", mean / 100, mean % 100);
    }
    return good();
}

static M68KLocalState* local_state;
static bool cpu_has_movbe;
static bool cpu_has_bmi2;

void M68K_InitializeCache()
{
    unsigned eax, ebx, ecx, edx;
    __cpuid(1, eax, ebx, ecx, edx);
    cpu_has_movbe = (ecx & bit_MOVBE) != 0;
    cpu_has_bmi2 = __get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx) && (ebx & bit_BMI2);

    kprintf("[ICache] Initializing caches\n");
    kprintf("[ICache] Setting up LRU\n");
    NEWLIST(&LRU);
    kprintf("[ICache] Setting up ICache\n");
    // On first startup M68K_InitContext sets the context after cache setup.
    if (__m68k_state) {
        __m68k_state->JIT_CACHE_FREE = BE32(tlsf_get_free_size(jit_tlsf));
    }
    jit_scratch_size = JIT_SCRATCH_SIZE;
    jit_scratch = static_cast<uint8_t*>(tlsf_malloc_aligned(tlsf, jit_scratch_size, 64));
    local_state = static_cast<M68KLocalState*>(tlsf_malloc(tlsf,
        sizeof(M68KLocalState) * (JCCB_INSN_DEPTH_MASK + 1) * 2));
    kprintf("[ICache] ICache array at %p\n", ICache);
    for (unsigned i = 0; i < EMU68_HASHSIZE; ++i) { NEWLIST(&ICache[i]); }
}

// Call outside translated code. The caller advances the epoch and invalidates the execution loop LRU.
void M68K_ResetCache()
{
    tlsf_reset(jit_tlsf);
    NEWLIST(&LRU);

    for (unsigned i = 0; i < EMU68_HASHSIZE; ++i) {
        NEWLIST(&ICache[i]);
    }

    __m68k_state->JIT_UNIT_COUNT = 0;
    __m68k_state->JIT_CACHE_FREE = BE32(tlsf_get_free_size(jit_tlsf));
}

static void freeUnit(M68KTranslationUnit* unit)
{
    ++__m68k_state->JIT_EPOCH;
    REMOVE(&unit->mt_LRUNode);
    REMOVE(&unit->mt_HashNode);
    tlsf_free(jit_tlsf, unit);
    __m68k_state->JIT_UNIT_COUNT = BE32(BE32(__m68k_state->JIT_UNIT_COUNT) - 1);
    __m68k_state->JIT_CACHE_FREE = BE32(tlsf_get_free_size(jit_tlsf));
}

M68KTranslationUnit* M68K_VerifyUnit(M68KTranslationUnit* unit)
{
    if (!unit) { return nullptr; }
    if (unit->mt_JIT_CONTROL != BE32(__m68k_state->JIT_CONTROL) ||
        unit->mt_JIT_CONTROL2 != BE32(__m68k_state->JIT_CONTROL2)) {
        freeUnit(unit);
        return nullptr;
    }
    // Preserve the original ROM shortcut, including its unchanged hash order.
    if (unit->mt_M68kAddress >= 0xf80000 && unit->mt_M68kAddress < 0x1000000) {
        unit->mt_Epoch = EPOCH;
        REMOVE(&unit->mt_LRUNode);
        ADDHEAD(&LRU, &unit->mt_LRUNode);
        return unit;
    }
    uint32_t fingerprint = unit->mt_Fingerprint;
    if (unit->mt_M68kHigh - unit->mt_M68kLow > 8) {
        fingerprint = cache_read_32(ICACHE, unit->mt_M68kAddress) ^
            cache_read_32(ICACHE, unit->mt_M68kAddress + 4);
    }
    uint32_t crc = 0;
    if (fingerprint == unit->mt_Fingerprint) {
        crc = CalcCRC32(reinterpret_cast<void*>(static_cast<uintptr_t>(unit->mt_M68kLow)),
            reinterpret_cast<void*>(static_cast<uintptr_t>(unit->mt_M68kHigh)));
    }
    if (fingerprint != unit->mt_Fingerprint || crc != unit->mt_CRC32) {
        freeUnit(unit);
        return nullptr;
    }
    unit->mt_Epoch = EPOCH;
    REMOVE(&unit->mt_LRUNode);
    ADDHEAD(&LRU, &unit->mt_LRUNode);
    uint32_t hash = (unit->mt_M68kAddress >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
    REMOVE(&unit->mt_HashNode);
    ADDHEAD(&ICache[hash], &unit->mt_HashNode);
    return unit;
}

M68KTranslationUnit* M68K_VerifyUnitCRC32(M68KTranslationUnit* unit)
{
    if (unit && CalcCRC32(reinterpret_cast<void*>(static_cast<uintptr_t>(unit->mt_M68kLow)),
        reinterpret_cast<void*>(static_cast<uintptr_t>(unit->mt_M68kHigh))) != unit->mt_CRC32) {
        freeUnit(unit);
        return nullptr;
    }
    return unit;
}

static M68KTranslationUnit* allocateUnit(size_t length, int debug_level)
{
    M68KTranslationUnit* unit;
    do {
        unit = static_cast<M68KTranslationUnit*>(tlsf_malloc_aligned(jit_tlsf, length, 64));
        __m68k_state->JIT_CACHE_FREE = BE32(tlsf_get_free_size(jit_tlsf));
        if (!unit) {
            if (debug_level) {
                kprintf("[ICache] Requested block was %d bytes long\n", static_cast<unsigned>(length));
                kprintf("[ICache] JIT cache free: %d kB, total: %d kB\n",
                    BE32(__m68k_state->JIT_CACHE_FREE), BE32(__m68k_state->JIT_CACHE_TOTAL));
            }
            unsigned removed = 0;
            for (; removed < 64; ++removed) {
                Node* node = REMTAIL(&LRU);
                if (!node) { break; }
                auto* old = reinterpret_cast<M68KTranslationUnit*>(reinterpret_cast<char*>(node) -
                    offsetof(M68KTranslationUnit, mt_LRUNode));
                REMOVE(&old->mt_HashNode);
                LRU_InvalidateByM68kAddress(old->mt_M68kAddress);
                if (debug_level) {
                    kprintf("[ICache] Run out of cache. Removing least recently used cache line node @ %p\n", old);
                }
                tlsf_free(jit_tlsf, old);
                __m68k_state->JIT_UNIT_COUNT = BE32(BE32(__m68k_state->JIT_UNIT_COUNT) - 1);
            }
            __m68k_state->JIT_CACHE_FREE = BE32(tlsf_get_free_size(jit_tlsf));
            m68k_last_pc = UINT32_MAX;
            if (!removed) { return nullptr; }
            ++__m68k_state->JIT_EPOCH;
        }
    } while (!unit);

    return unit;
}

M68KTranslationUnit* M68K_GetTranslationUnit(uint16_t* guest)
{
    if (!jit_scratch) {
        return nullptr;
    }
    uint32_t address = reinterpret_cast<uintptr_t>(guest);
    unsigned hash = (address >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
    int debug_level = address >= globals.debug_range_min && address <= globals.debug_range_max ? globals.debug : 0;
    if (debug_level > 2) {
        kprintf("[ICache] GetTranslationUnit(%08x)\n[ICache] Hash: 0x%04x\n", address, hash);
    }
    M68KTranslationUnit* unit;
    for (;;) {
        M68kTranslatorContext ctx(jit_scratch, jit_scratch_size);
        ctx.gpr.bindFixedGPR(0, static_cast<Register>(M68K_NATIVE_D0_NUMBER));
        ctx.gpr.bindFixedGPR(8, static_cast<Register>(M68K_NATIVE_A0_NUMBER));
        ctx.gpr.bindFixedGPR(15, static_cast<Register>(M68K_NATIVE_A7_NUMBER));
        ctx.gpr.setMovbe(cpu_has_movbe);
        ctx.use_bmi2 = cpu_has_bmi2;

        if (!ctx.translate(guest, local_state)) {
            // A single variable-length instruction can exceed the reserve.
            // Only retry a buffer overflow, never an unsupported instruction.
            if (!ctx.native().bufferFull() || !growScratch()) {
                return nullptr;
            }
            continue;
        }

        size_t code_size = ctx.native().size();
        size_t length = (sizeof(M68KTranslationUnit) + code_size + 63) & ~size_t(63);
        unit = allocateUnit(length, debug_level);
        if (!unit) {
            return nullptr;
        }

        CopyAligned64(unit->mt_HostCode, jit_scratch, code_size);
        unit->mt_CodeSize = code_size;
        unit->mt_HostInsnCnt = ctx.native().instructionCount();
        unit->mt_M68kInsnCnt = ctx.result.m68k_count;
        unit->mt_M68kLow = reinterpret_cast<uintptr_t>(ctx.result.low);
        unit->mt_M68kHigh = reinterpret_cast<uintptr_t>(ctx.result.high);
        unit->mt_PrologueSize = ctx.result.prologue_size;
        unit->mt_EpilogueSize = ctx.result.epilogue_size;
        unit->mt_Conditionals = ctx.result.conditionals_count;
        if (ctx.result.scratch_exhausted) {
            growScratch();
        }
        break;
    }

    // Keep the original writable/executable pool aliases. Both are canonical
    // x86_64 virtual addresses; startup maps the same underlying JIT pages.
    unit->mt_HostEntryPoint = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(unit->mt_HostCode) |
        M68K_JIT_EXEC_ALIAS);
    // The translating CPU executes these write-back pages through their
    // second alias. Serialize its instruction fetch after the final write.
    cpuSynchronizeInstructions();
    __builtin_prefetch(unit->mt_HostEntryPoint, 0, 3);
    if (unit->mt_CodeSize > 64) { __builtin_prefetch(static_cast<uint8_t*>(unit->mt_HostEntryPoint) + 64, 0, 3); }
    unit->mt_Epoch = EPOCH;
    unit->mt_UseCount = 0;
    unit->mt_FetchCount = 0;
    unit->mt_LocalState = nullptr;
    unit->mt_M68kAddress = address;
    // An address-error unit has no instruction bytes to fingerprint.
    unit->mt_Fingerprint = (address & 1) ? 0 :
        cache_read_32(ICACHE, address) ^ cache_read_32(ICACHE, address + 4);
    unit->mt_CRC32 = CalcCRC32(reinterpret_cast<void*>(static_cast<uintptr_t>(unit->mt_M68kLow)),
        reinterpret_cast<void*>(static_cast<uintptr_t>(unit->mt_M68kHigh)));
    unit->mt_JIT_CONTROL = BE32(__m68k_state->JIT_CONTROL);
    unit->mt_JIT_CONTROL2 = BE32(__m68k_state->JIT_CONTROL2);
    ADDHEAD(&LRU, &unit->mt_LRUNode);
    ADDHEAD(&ICache[hash], &unit->mt_HashNode);
    __m68k_state->JIT_UNIT_COUNT = BE32(BE32(__m68k_state->JIT_UNIT_COUNT) + 1);
    __m68k_state->JIT_CACHE_MISS = BE32(BE32(__m68k_state->JIT_CACHE_MISS) + 1);
    if (debug_level) {
        kprintf("[ICache]   Block checksum: %08x, Fingerprint: %08x\n", unit->mt_CRC32, unit->mt_Fingerprint);
        kprintf("[ICache]   x86_64 code at %p\n-- x86_64 Code dump --\n", unit->mt_HostEntryPoint);
        const auto* bytes = reinterpret_cast<const uint8_t*>(unit->mt_HostCode);
        for (unsigned i = 0; i < unit->mt_CodeSize; ++i) {
            if (!(i % 20)) { kprintf("   "); }
            kprintf(" %02x", bytes[i]);
            if (i % 20 == 19) { kprintf("\n"); }
        }
        if (unit->mt_CodeSize % 20) { kprintf("\n"); }
        if (debug_level > 3) {
            kprintf("\n-- Local State --\n");
            for (unsigned i = 0; i < unit->mt_M68kInsnCnt; ++i) {
                if (!local_state[i].mls_M68kPtr) { continue; }
                kprintf("    %p -> %08x", local_state[i].mls_M68kPtr, local_state[i].mls_HostOffset);
                for (unsigned r = 0; r < 16; ++r) {
                    uint8_t reg = local_state[i].mls_RegMap[r];
                    if (reg != 0xff) { kprintf(" %c%d=r%d%s", r < 8 ? 'D' : 'A', r % 8,
                        reg & 15, reg & 0x80 ? "!" : ""); }
                }
                kprintf(" PC_Rel=%d\n", local_state[i].mls_PCRel);
            }
        }
    }
    return unit;
}

void M68K_DumpStats()
{
    unsigned count = 0, m68k_count = 0, native_count = 0, total_native_count = 0;
    size_t size = 0;
    Node* node;
    if (globals.debug) { kprintf("[ICache] Listing translation units:\n"); }
    for (node = LRU.lh_Head.ln_Next; node->ln_Next; node = node->ln_Next) {
        auto* unit = reinterpret_cast<M68KTranslationUnit*>(reinterpret_cast<char*>(node) -
            offsetof(M68KTranslationUnit, mt_LRUNode));
        ++count;
        if (globals.debug) {
            kprintf("[ICache]   Unit %p, mt_UseCount=%lld, mt_FetchCount=%lld, M68K address %08x "
                "(range %08x-%08x)\n[ICache]      M68K insn count=%d, x86_64 insn count=%d\n",
                unit, unit->mt_UseCount, unit->mt_FetchCount, unit->mt_M68kAddress,
                unit->mt_M68kLow, unit->mt_M68kHigh, unit->mt_M68kInsnCnt, unit->mt_HostInsnCnt);
        }
        size += sizeof(M68KTranslationUnit) + unit->mt_CodeSize;
        m68k_count += unit->mt_M68kInsnCnt;
        total_native_count += unit->mt_HostInsnCnt;
        native_count += unit->mt_HostInsnCnt - unit->mt_PrologueSize - unit->mt_EpilogueSize;
    }
    kprintf("[ICache] In total %d units (%d bytes) in cache\n", count, size);
    uint32_t mean = m68k_count ? 100 * native_count / m68k_count : 0;
    kprintf("[ICache] Mean x86_64 instructions per m68k instruction: %d.%02d\n", mean / 100, mean % 100);
    mean = m68k_count ? 100 * total_native_count / m68k_count : 0;
    kprintf("[ICache] Mean total x86_64 instructions per m68k instruction: %d.%02d\n", mean / 100, mean % 100);
}
