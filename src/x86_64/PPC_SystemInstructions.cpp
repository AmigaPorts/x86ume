/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__

#include <emu68/ReturnStack>
#include <emu68/LRUCache>

#include "PPC.h"
#include <emu68/x86_64/PPC_DataAccess.hpp>
#include "support.h"
#include "emu68/pc/timer.h"
#include "emu68/x86_64/mmu.h"
#include "emu68/x86_64/timer.h"

namespace Emu68::PPC {
extern ReturnStack return_stack;
extern LRUCache cache;
}

namespace Emu68::PPC::Emit {

using namespace Emu68::X86_64;

static Register nativeRegister(const GPR& reg)
{
    return static_cast<Register>(reg.get());
}

// As in the original handler, capture the exception before modifying the
// instruction's destination. Its register mappings belong to the check site.
class SupervisorCheck {
    PPCTranslatorContext* tc;
    Fixup branch{};
    uint8_t* exception = nullptr;
    size_t size = 0;
    size_t instruction_count = 0;

public:
    explicit SupervisorCheck(PPCTranslatorContext* context) : tc(context)
    {
        if (tc->tc_SupervisorChecked || !tc->good()) { return; }
        if (tc->pending_exit.branch_count) { tc->native().invalidate(); return; }
        auto& e = tc->native();
        tc->flushPC();
        // Test PR directly in the big-endian context: no scratch register or
        // endian conversion is needed on the normal path.
        e.testImmediate(Width::BYTE, Address(PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, MSR) + 2), 0x40);
        branch = e.jump(NOT_EQUAL);
        uint8_t* start = tc->save();
        size_t count = e.instructionCount();
        tc->emitException(0x700, PPCTranslatorContext::ProgramCause::PrivilegedInstruction);
        size = tc->tc_CodePtr - start;
        instruction_count = e.instructionCount() - count;
        if (tc->good()) {
            exception = new uint8_t[size];
            for (size_t i = 0; i < size; ++i) { exception[i] = start[i]; }
        }
        tc->restore();
        tc->tc_SupervisorChecked = true;
    }

    ~SupervisorCheck()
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
};

// All callees used here are compiled with general-regs-only, including their
// callees. Keep guest FP mappings resident and save only live volatile GPRs.
static void callTimer(PPCTranslatorContext* tc, uintptr_t target, Register result, Register argument = NO_REGISTER)
{
    if (!tc->good()) { return; }
    constexpr uint16_t VOLATILE = (1u << RAX) | (1u << RCX) | (1u << RDX) | (1u << RSI) | (1u << RDI) |
        (1u << R8) | (1u << R9) | (1u << R10) | (1u << R11);
    uint16_t saved = tc->getTempAllocMask() & VOLATILE;
    if (result != NO_REGISTER) { saved &= ~(1u << result); }
    auto& e = tc->native();
    e.saveRegisterFrame(saved);
    // Units enter with RSP = 8 modulo 16; the register frame has even size.
    e.address(Width::QUAD, RSP, Address(RSP, -8));
    if (argument != NO_REGISTER && argument != RDI) { e.mov32(RDI, argument); }
    e.mov64(RAX, target);
    e.call(RAX);
    if (result != NO_REGISTER && result != RAX) { e.mov64(result, RAX); }
    e.address(Width::QUAD, RSP, Address(RSP, 8));
    e.restoreRegisterFrame(saved);
}

static unsigned specialRegister(uint32_t opcode)
{
    unsigned spr = (opcode >> 11) & 0x3ff;
    return (spr >> 5) | ((spr & 31) << 5);
}

// The time base runs at the platform counter rate. Only its origin is
// programmable, independently of the decrementer and the 68k clock.
static void readTimeBase(PPCTranslatorContext* tc, Register ticks, Register value)
{
    callTimer(tc, reinterpret_cast<uintptr_t>(pcTimerCount), ticks);
    auto& e = tc->native();
    e.load64(value, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, TB_offset));
    e.swap64(value);
    e.arithmetic(Arithmetic::ADD, Width::QUAD, value, ticks);
}

static void writeTimeBase(PPCTranslatorContext* tc, Register source, bool upper)
{
    GPR counter = GPR::allocate();
    GPR current = GPR::allocate();
    Register ticks = nativeRegister(counter);
    Register value = nativeRegister(current);
    readTimeBase(tc, ticks, value);

    // Sample once so a rollover cannot change the half we must preserve.
    auto& e = tc->native();
    GPR replacement = GPR::allocate();
    Register half = nativeRegister(replacement);
    e.mov32(half, source);
    if (upper) {
        e.mov32(value, value);
        e.shift(Shift::SHL, Width::QUAD, half, 32);
    } else {
        e.shift(Shift::SHR, Width::QUAD, value, 32);
        e.shift(Shift::SHL, Width::QUAD, value, 32);
    }
    e.arithmetic(Arithmetic::OR, Width::QUAD, value, half);
    e.arithmetic(Arithmetic::SUB, Width::QUAD, value, ticks);
    e.swap64(value);
    e.store64(value, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, TB_offset));
}

static bool isReadableSPR(uint32_t spr)
{
    switch (spr) {
        case 1:             /* XER */
        case 8:             /* LR */
        case 9:             /* CTR */
        case 18:            /* DSISR */
        case 19:            /* DAR */
        case 22:            /* DEC */
        case 25:            /* SDR1 */
        case 26:            /* SRR0 */
        case 27:            /* SRR1 */
        case 272 ... 279:   /* SPRG0..SPRG7 */
        case 282:           /* EAR */
        case 287:           /* PVR */
        case 528 ... 543:   /* IBAT0..IBAT3, DBAT0..DBAT3 */
        case 900 ... 906:   /* Emu68 counters */
        case 916 ... 921:   /* Emu68 JIT status and control */
        case 936 ... 943:   /* Performance monitor, user access */
        case 944:           /* BASE */
        case 952 ... 959:   /* Performance monitor */
        case 1008:          /* HID0 */
        case 1009:          /* HID1 */
        case 1010:          /* IABR */
        case 1013:          /* DABR */
        case 1017:          /* L2CR */
        case 1019:          /* ICTC */
        case 1020 ... 1022: /* THRM1..THRM3 */
            return true;
        default:
            return false;
    }
}

static bool isWritableSPR(uint32_t spr)
{
    switch (spr) {
        case 284:           /* TBL */
        case 285:           /* TBU */
            return true;
        case 900 ... 906:   /* Read only on user level, there is no such register for mtspr */
        case 936 ... 943:
            return false;
        default:
            /* Writes to privileged read only registers are ignored, as for PVR in PowerPC 750 */
            return isReadableSPR(spr);
    }
}

int emitIllegalInstruction(PPCTranslatorContext* tc)
{
    tc->emitException(0x700, PPCTranslatorContext::ProgramCause::IllegalInstruction);
    tc->emitStop();
    return 1;
}

int externalControl(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 1) {
        return -1;
    }

    unsigned ra = (opcode >> 16) & 31;
    unsigned rb = (opcode >> 11) & 31;
    bool store = ((opcode >> 1) & 1023) == 438;
    auto& e = tc->native();

    // No external device is installed. EAR[E] reads as zero.
    {
        GPR temporary = GPR::allocate();
        auto value = nativeRegister(temporary);
        e.mov32(value, nativeRegister(tc->mapGPRForRead(rb)));
        if (ra) {
            e.add32(value, nativeRegister(tc->mapGPRForRead(ra)));
        }
        e.swap32(value);
        e.store32(value, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, DAR));
        e.storeImmediate(Width::LONG, Address(PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, DSISR)),
            BE32(store ? 0x02100000u : 0x00100000u));
    }

    tc->emitException(0x300);
    tc->emitStop();
    return 1;
}

int mftb(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 1) { return -1; }
    unsigned tbr = specialRegister(opcode);
    if (tbr != 268 && tbr != 269) {
        return emitIllegalInstruction(tc);
    }
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    auto& e = tc->native();
    GPR counter = GPR::allocate();
    Register address = nativeRegister(counter);
    e.mov64(address, pcTimerCounterAddress());

    if (tbr == 268) {
        // TBL is a modulo-32-bit sum. The upper counter word cannot affect it.
        e.load32(dest, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, TB_offset) + 4);
        e.swap32(dest);
        e.load32(address, address);
        e.add32(dest, address);
    } else {
        GPR offset = GPR::allocate();
        GPR sample = GPR::allocate();
        Register origin = nativeRegister(offset);
        Register low = nativeRegister(sample);
        e.load64(origin, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, TB_offset));
        e.swap64(origin);

        // TBU needs a coherent pair only when the programmed offset can
        // carry into it. Retry a split HPET read across low-word rollover.
        size_t retry = e.size();
        e.load32(dest, address, 4);
        e.test(Width::LONG, origin, origin);
        Fixup no_carry = e.jump(EQUAL);
        e.load32(low, address);
        e.arithmeticMemory(Arithmetic::CMP, Width::LONG, Address(address, 4), dest, false);
        e.bind(e.jump(NOT_EQUAL), retry);
        e.arithmetic(Arithmetic::ADD, Width::QUAD, origin, low);
        e.bind(no_carry, e.size());
        e.shift(Shift::SHR, Width::QUAD, origin, 32);
        e.add32(dest, origin);
    }
    tc->advancePC(4);
    return 1;
}

// PowerPC 750 HID0 (SPR 1008), user's manual table 2-4.
static constexpr uint32_t HID0_ICE = 0x8000;
static constexpr uint32_t HID0_DCE = 0x4000;
static constexpr uint32_t HID0_ICFI = 0x0800;
static constexpr uint32_t HID0_DCFI = 0x0400;
static constexpr uint32_t HID0_RESERVED = 0x040e0012;

static void invalidateInstructions(PPCTranslatorContext* tc, Register hid0);

static int specialOffset(unsigned spr)
{
    if (spr >= 528 && spr <= 535) {
        return offsetof(PPCState, IBAT) + 4 * (spr - 528);
    }
    if (spr >= 536 && spr <= 543) {
        return offsetof(PPCState, DBAT) + 4 * (spr - 536);
    }

    switch (spr) {
        case 18: return offsetof(PPCState, DSISR);
        case 19: return offsetof(PPCState, DAR);
        case 25: return offsetof(PPCState, SDR1);
        case 26: return offsetof(PPCState, SRR0);
        case 27: return offsetof(PPCState, SRR1);
        case 272: case 273: case 274: case 275: case 276: case 277: case 278: case 279:
            return offsetof(PPCState, SPRG) + 4 * (spr - 272);
        case 916: return offsetof(PPCState, JIT_CACHE_TOTAL);
        case 917: return offsetof(PPCState, JIT_CACHE_FREE);
        case 918: return offsetof(PPCState, JIT_CACHE_MISS);
        case 919: return offsetof(PPCState, JIT_UNIT_COUNT);
        case 920: return offsetof(PPCState, JIT_CONTROL);
        case 921: return offsetof(PPCState, JIT_CONTROL2);
        case 944: return offsetof(PPCState, BASEREG);
        case 1008: return offsetof(PPCState, HID0);
        default: return -1;
    }
}

static int segmentRegister(PPCTranslatorContext* tc, uint32_t opcode, bool write, bool indexed)
{
    if (opcode & (indexed ? 0x001f0001u : 0x0010f801u)) {
        return -1;
    }

    SupervisorCheck sc(tc);
    auto& e = tc->native();
    unsigned reg = (opcode >> 21) & 31;
    Address address(PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, SR));
    GPR index;

    if (indexed) {
        // Capture the segment before mfsrin can overwrite its own index register.
        GPR rb = tc->mapGPRForRead((opcode >> 11) & 31);
        index = GPR::allocate();
        e.mov32(nativeRegister(index), nativeRegister(rb));
        e.shiftRight32(nativeRegister(index), 28);
        address.index = nativeRegister(index);
        address.shift = 2;
    } else {
        address.displacement += 4 * ((opcode >> 16) & 15);
    }

    if (write) {
        GPR source = tc->mapGPRForRead(reg);
        GPR value = GPR::allocate();
        e.mov32(nativeRegister(value), nativeRegister(source));
        e.swap32(nativeRegister(value));
        e.store(Width::LONG, nativeRegister(value), address);
    } else {
        GPR dest = tc->mapGPRForWrite(reg);
        e.load(Width::LONG, nativeRegister(dest), address);
        e.swap32(nativeRegister(dest));
    }

    tc->advancePC(4);
    return 1;
}

int mtsr(PPCTranslatorContext* tc, uint32_t opcode)
{
    return segmentRegister(tc, opcode, true, false);
}

int mtsrin(PPCTranslatorContext* tc, uint32_t opcode)
{
    return segmentRegister(tc, opcode, true, true);
}

int mfsr(PPCTranslatorContext* tc, uint32_t opcode)
{
    return segmentRegister(tc, opcode, false, false);
}

int mfsrin(PPCTranslatorContext* tc, uint32_t opcode)
{
    return segmentRegister(tc, opcode, false, true);
}

int tlbie(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x03ff0001) {
        return -1;
    }

    SupervisorCheck sc(tc);
    GPR rb = tc->mapGPRForRead((opcode >> 11) & 31);
    GPR temporary = GPR::allocate();
    Register slot = nativeRegister(temporary);
    auto& e = tc->native();
    e.mov32(slot, nativeRegister(rb));
    e.shiftRight32(slot, TranslationLookasideBuffer::PAGE_SHIFT);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, slot, TranslationLookasideBuffer::SETS - 1);
    e.storeImmediate(Width::BYTE, Address(PPCTranslatorContext::NATIVE_CTX, slot, 0, offsetof(PPCState, tlb.valid)), 0);
    tc->advancePC(4);
    return 1;
}

int tlbsync(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x03fff801) {
        return -1;
    }

    SupervisorCheck sc(tc);
    // The single PPC performs invalidations synchronously in its own context.
    tc->native().memoryFence();
    tc->advancePC(4);
    return 1;
}

int mtspr(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 1) { return -1; }
    unsigned spr = specialRegister(opcode);
    if (!isWritableSPR(spr)) {
        return emitIllegalInstruction(tc);
    }

    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 21) & 31));
    auto& e = tc->native();
    if (spr & 0x10) {
        SupervisorCheck sc(tc);
        if (spr == 22) {
            callTimer(tc, reinterpret_cast<uintptr_t>(ppcWriteDecrementer), NO_REGISTER, source);
        } else if (spr == 284 || spr == 285) {
            writeTimeBase(tc, source, spr == 285);
        } else {
            int offset = specialOffset(spr);
            // The original silently ignores privileged writes without a case,
            // including writes to the four read-only JIT statistics registers.
            if (offset >= 0 && (spr < 916 || spr > 919)) {
                GPR temporary = GPR::allocate();
                Register tmp = nativeRegister(temporary);
                if (spr == 921) {
                    e.bit(Bit::TEST, Width::LONG, source, uint8_t(31));
                    Fixup no_interrupt = e.jump(ABOVE_EQUAL);
                    e.load64(tmp, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, M68K_FLAG));
                    e.storeImmediate(Width::BYTE, Address(tmp), 255);
                    e.memoryFence();
                    // Native waits poll with PAUSE; no host event instruction is needed.
                    e.bind(no_interrupt, e.size());
                }
                e.mov32(tmp, source);
                if (spr == 26) { e.arithmeticImmediate(Arithmetic::AND, Width::LONG, tmp, ~3u); }
                if (spr == 27) { e.arithmeticImmediate(Arithmetic::OR, Width::LONG, tmp, MSR_IP); }
                if (spr == 921) { e.arithmeticImmediate(Arithmetic::AND, Width::LONG, tmp, 0x7fffffff); }
                if (spr == 1008) {
                    // Flash requests clear only when the corresponding cache
                    // is enabled. Data accesses already use coherent memory.
                    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, tmp, ~HID0_RESERVED);
                    e.testImmediate(Width::LONG, source, HID0_DCE);
                    Fixup disabled = e.jump(EQUAL);
                    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, tmp, ~HID0_DCFI);
                    e.bind(disabled, e.size());

                    invalidateInstructions(tc, tmp);
                }
                e.swap32(tmp);
                e.store32(tmp, PPCTranslatorContext::NATIVE_CTX, offset);
            }
        }
    } else {
        unsigned guest;
        switch (spr) {
            case 1: guest = XERn; break;
            case 8: guest = LRn; return_stack.reset(); break;
            case 9: guest = CTRn; break;
            default: return -1;
        }
        Register dest = nativeRegister(tc->mapGPRForWrite(guest));
        if (dest != source) { e.mov32(dest, source); }
    }
    tc->advancePC(4);
    return 1;
}

static void readTimestamp(PPCTranslatorContext* tc, Register dest, bool high)
{
    if (!tc->good()) { return; }
    constexpr uint16_t COUNTER_REGS = (1u << RAX) | (1u << RDX);
    uint16_t live = tc->getTempAllocMask() & COUNTER_REGS & ~(1u << dest);
    Register low_saved = NO_REGISTER, high_saved = NO_REGISTER;
    auto& e = tc->native();
    if (live & (1u << RAX)) {
        low_saved = tc->allocNativeRegister(NO_REGISTER, COUNTER_REGS);
        e.mov64(low_saved, RAX);
    }
    if (live & (1u << RDX)) {
        high_saved = tc->allocNativeRegister(NO_REGISTER, COUNTER_REGS);
        e.mov64(high_saved, RDX);
    }
    e.readTimestamp();
    Register half = high ? RDX : RAX;
    if (dest != half) { e.mov32(dest, half); }
    if (low_saved != NO_REGISTER) { e.mov64(RAX, low_saved); tc->freeARMRegister(uint8_t(low_saved)); }
    if (high_saved != NO_REGISTER) { e.mov64(RDX, high_saved); tc->freeARMRegister(uint8_t(high_saved)); }
}

int mfspr(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 1) { return -1; }
    unsigned spr = specialRegister(opcode);

    // The 750 accepts both mfspr and mftb for TBL/TBU (section 2.3.5.1).
    if (spr == 268 || spr == 269) {
        return mftb(tc, opcode);
    }

    if (!isReadableSPR(spr)) {
        return emitIllegalInstruction(tc);
    }

    unsigned rd = (opcode >> 21) & 31;
    auto& e = tc->native();

    // JIT statistics are readable in user mode. JIT_CONTROL and JIT_CONTROL2 remain privileged.
    if (spr >= 916 && spr <= 919) {
        Register dest = nativeRegister(tc->mapGPRForWrite(rd));
        e.load32(dest, PPCTranslatorContext::NATIVE_CTX, specialOffset(spr));
        e.swap32(dest);
    } else if (spr & 0x10) {
        SupervisorCheck sc(tc);
        int offset = specialOffset(spr);
        Register dest = nativeRegister(tc->mapGPRForWrite(rd));
        if (spr == 22) {
            // DEC is the low word of CVAL - counter, including after expiry.
            // Only the addresses are constant across executions of this unit.
            GPR counter = GPR::allocate();
            Register ticks = nativeRegister(counter);
            e.mov64(dest, ppcTimerCompareAddress());
            e.load32(dest, dest);
            e.mov64(ticks, pcTimerCounterAddress());
            e.load32(ticks, ticks);
            e.sub32(dest, ticks);
        } else if (spr == 287) {
            e.mov32(dest, 0xee680000u | (EMU68_VERSION_MAJOR << 8) | EMU68_VERSION_MINOR);
        } else if (offset < 0) {
            // HID1 reflects the read-only PLL_CFG pins. With no external
            // clock straps, retain the 750 reset value (tables 2-6 and 4-9).
            e.mov32(dest, 0u);
        } else {
            e.load32(dest, PPCTranslatorContext::NATIVE_CTX, offset);
            e.swap32(dest);
        }
    } else {
        if (spr == 1 || spr == 8 || spr == 9) {
            unsigned guest = spr == 1 ? XERn : spr == 8 ? LRn : CTRn;
            Register source = nativeRegister(tc->mapGPRForRead(guest));
            Register dest = nativeRegister(tc->mapGPRForWrite(rd));
            if (dest != source) { e.mov32(dest, source); }
        } else if (spr >= 900 && spr <= 906) {
            Register dest = nativeRegister(tc->mapGPRForWrite(rd));
            if (spr == 900) {
                e.load32(dest, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, INSN_COUNT) + 4);
                e.swap32(dest);
                if (tc->tc_InsnCount & 0xffffff) {
                    e.address(Width::LONG, dest, Address(dest, tc->tc_InsnCount & 0xffffff));
                }
            } else if (spr == 901) {
                e.load64(dest, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, INSN_COUNT));
                e.swap64(dest);
                if (tc->tc_InsnCount & 0xffffff) {
                    e.address(Width::QUAD, dest, Address(dest, tc->tc_InsnCount & 0xffffff));
                }
                e.shift(Shift::SHR, Width::QUAD, dest, 32);
            } else if (spr == 904) {
                // HPET frequency is fixed before the PPC CPU starts.
                e.mov32(dest, pcTimerFrequency());
            } else if (spr >= 905) {
                e.load32(dest, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, IDLE_TIME) + (spr - 905) * 4);
            } else {
                // Same native counter exposed by M68k MOVEC: TSC ticks, not
                // retired instructions or frequency-independent core cycles.
                readTimestamp(tc, dest, spr == 903);
            }
        } else {
            e.mov32(nativeRegister(tc->mapGPRForWrite(rd)), 0u);
        }
    }
    tc->advancePC(4);
    return 1;
}

int mfmsr(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x001ff801) { return -1; }
    SupervisorCheck sc(tc);
    Register dest = nativeRegister(tc->mapGPRForWrite((opcode >> 21) & 31));
    tc->native().load32(dest, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, MSR));
    tc->native().swap32(dest);
    tc->advancePC(4);
    return 1;
}

int mtmsr(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x001ff801) { return -1; }
    SupervisorCheck sc(tc);
    Register source = nativeRegister(tc->mapGPRForRead((opcode >> 21) & 31));
    GPR temporary = GPR::allocate();
    Register tmp = nativeRegister(temporary);
    auto& e = tc->native();
    e.mov32(tmp, source);
    // Preserve instruction and data relocation as well as bits 8..15.
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, tmp, 0xff00 | MSR_IR | MSR_DR);
    e.arithmeticImmediate(Arithmetic::OR, Width::LONG, tmp, MSR_IP);
    e.swap32(tmp);
    e.store32(tmp, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, MSR));
    tc->advancePC(4);
    tc->emitStop();
    return 1;
}

int sc(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode != 0x44000002) { return -1; }
    tc->advancePC(4);
    tc->flushPC();
    GPR temporary = GPR::allocate();
    Register tmp = nativeRegister(temporary);
    auto& e = tc->native();
    Register ctx = PPCTranslatorContext::NATIVE_CTX;
    Register pc = PPCTranslatorContext::NATIVE_PC;
    e.load32(tmp, ctx, offsetof(PPCState, MSR));
    e.store32(tmp, ctx, offsetof(PPCState, SRR1));
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, tmp, ~__builtin_bswap32(MSR_PR | MSR_EE | MSR_DR | MSR_IR));
    e.store32(tmp, ctx, offsetof(PPCState, MSR));
    e.mov32(tmp, pc);
    e.swap32(tmp);
    e.store32(tmp, ctx, offsetof(PPCState, SRR0));
    e.mov32(pc, 0xfff00c00u);
    tc->emitStop();
    return 1;
}

int rfi(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode != 0x4c000064) { return -1; }
    SupervisorCheck sc(tc);
    GPR temporary = GPR::allocate();
    Register tmp = nativeRegister(temporary);
    auto& e = tc->native();
    Register ctx = PPCTranslatorContext::NATIVE_CTX;
    Register pc = PPCTranslatorContext::NATIVE_PC;
    e.load32(tmp, ctx, offsetof(PPCState, SRR1));
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, tmp, ~__builtin_bswap32(MSR_POW));
    e.store32(tmp, ctx, offsetof(PPCState, MSR));
    e.load32(pc, ctx, offsetof(PPCState, SRR0));
    e.swap32(pc);
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, pc, ~3u);
    tc->resetOffsetPC();
    tc->emitStop();
    return 1;
}

// Match the native instruction-cache publication path. CPUID is available on
// every supported host; save only its live implicit operands, not guest flags.
static void synchronizeInstructions(PPCTranslatorContext* tc)
{
    constexpr uint16_t CLOBBERS = (1u << RAX) | (1u << RBX) | (1u << RCX) | (1u << RDX);
    uint16_t saved = tc->getTempAllocMask() & CLOBBERS;
    auto& e = tc->native();
    e.saveRegisterFrame(saved);
    e.mov32(RAX, 0);
    e.cpuId();
    e.restoreRegisterFrame(saved);
}

int eieio(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x03fff800) { return -1; }
    tc->native().memoryFence();
    tc->advancePC(4);
    return 1;
}

int isync(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x03fff801) { return -1; }
    synchronizeInstructions(tc);
    tc->emitStop();
    tc->advancePC(4);
    return 1;
}

static void invalidateInstructions(PPCTranslatorContext* tc, Register hid0)
{
    GPR base_reg = GPR::allocate();
    GPR count_reg = GPR::allocate();
    FPR fill_reg = FPR::allocate();
    Register base = nativeRegister(base_reg);
    Register count = nativeRegister(count_reg);
    VectorRegister fill = static_cast<VectorRegister>(fill_reg.get());
    auto& e = tc->native();
    static_assert(sizeof(Entry) == 16 && offsetof(Entry, ppc) == 0 && offsetof(Entry, arm) == 8);
    static_assert(SET_COUNT % 4 == 0);

    // Allocate before branching so any register spills run on both paths.
    Fixup skip{};
    if (hid0 != NO_REGISTER) {
        e.mov32(count, hid0);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, count, HID0_ICE | HID0_ICFI);
        e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, count, HID0_ICE | HID0_ICFI);
        skip = e.jump(NOT_EQUAL);
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, hid0, ~HID0_ICFI);
    }

    // As in the original, invalidate the entire LRU, regardless of the guest
    // address. Each vector store writes an all-ones key and null code pointer;
    // two entries per iteration amortize pointer and loop-counter updates.
    e.mov64(base, cache.cacheLoc());
    e.mov64(count, UINT64_MAX);
    e.integerToVector(Width::QUAD, fill, count);
    e.mov32(count, SET_COUNT * WAY_COUNT / 2);
    size_t entries = e.size();
    e.storeVector(fill, base);
    e.storeVector(fill, base, 16);
    e.arithmeticImmediate(Arithmetic::ADD, Width::QUAD, base, 32);
    e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, count, 1);
    e.bind(e.jump(NOT_EQUAL), entries);

    e.mov64(base, cache.allocLoc());
    e.mov64(count, UINT64_MAX);
    e.insertLane(Width::QUAD, fill, fill, count, 1);
    e.mov32(count, SET_COUNT / 4);
    size_t allocation = e.size();
    e.storeVector(fill, base);
    e.arithmeticImmediate(Arithmetic::ADD, Width::QUAD, base, 16);
    e.arithmeticImmediate(Arithmetic::SUB, Width::LONG, count, 1);
    e.bind(e.jump(NOT_EQUAL), allocation);

    e.mov64(base, reinterpret_cast<uintptr_t>(&ppc_last_pc));
    e.storeImmediate(Width::LONG, Address(base), UINT32_MAX);
    // Advance the unit epoch and discard the previous chain generation.
    e.storeImmediate(Width::LONG, Address(PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, JIT_EPOCH)), 0);
    e.arithmeticMemoryImmediate(Arithmetic::ADD, Width::LONG,
        Address(PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, JIT_EPOCH) + 4), 1, false);
    if (hid0 != NO_REGISTER) {
        e.bind(skip, e.size());
    }
}

int icbi(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x03e00001) { return -1; }
    invalidateInstructions(tc, NO_REGISTER);
    tc->advancePC(4);
    return 1;
}

int wait(PPCTranslatorContext* tc, uint32_t opcode)
{
    unsigned wc = (opcode >> 21) & 3;
    if ((opcode & 0x039ff801) || wc > 1) { return -1; }

    auto& e = tc->native();
    GPR counter = GPR::allocate();
    GPR sample = GPR::allocate();
    auto timer = nativeRegister(counter);
    auto start = nativeRegister(sample);
    e.mov64(timer, pcTimerCounterAddress());
    e.load64(start, timer);

    // WAITRSV must let the other CPU invalidate the reservation without
    // contending with a fresh LWARX on every trip around a guest wait loop.
    Fixup lost{};
    auto poll = e.size();
    if (wc == 1) {
        GPR flag = GPR::allocate();
        Register address = nativeRegister(flag);
        e.mov64(address, mmuReservationFlagAddress());
        poll = e.size();
        e.arithmeticMemoryImmediate(Arithmetic::CMP, Width::LONG, Address(address), 0, false);
        lost = e.jump(EQUAL);
    }

    e.arithmeticMemoryImmediate(Arithmetic::CMP, Width::QUAD,
        Address(PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, INT64)), 0, false);
    auto ready = e.jump(NOT_EQUAL);
    e.pause();
    e.bind(e.jump(), poll);
    e.bind(ready, e.size());
    if (wc == 1) {
        e.bind(lost, e.size());
    }

    e.load64(timer, timer);
    e.arithmetic(Arithmetic::SUB, Width::QUAD, timer, start);
    e.arithmeticMemory(Arithmetic::ADD, Width::QUAD,
        Address(PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, IDLE_TIME)), timer, false);

    tc->advancePC(4);
    tc->flushPC();
    tc->emitStop();
    return 1;
}

int sync(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x001ff800) { return -1; }
    switch ((opcode >> 21) & 31) {
        case 0:
        case 1: tc->native().memoryFence(); break;
        default: return -1;
    }
    tc->advancePC(4);
    return 1;
}

static GPR dataCacheAddress(PPCTranslatorContext* tc, uint32_t opcode)
{
    unsigned ra = (opcode >> 16) & 31;
    GPR index = tc->mapGPRForRead((opcode >> 11) & 31);
    if (!ra) { return index; }

    GPR base = tc->mapGPRForRead(ra);
    GPR address = GPR::allocate();
    tc->native().address(Width::LONG, nativeRegister(address), Address(nativeRegister(base), nativeRegister(index), 0));
    return address;
}

// The 750 checks DCBST and DCBF as loads, DCBI and DCBZ as stores.
// Translation must precede any host cache operation, even for an address
// that happens to be accessible in real mode.
enum class CacheBlock { Flush, Invalidate, Zero };

template<CacheBlock operation>
static uint32_t mappedCacheBlock(PPCState* state, uint32_t pc, uint32_t address, MappedOperands)
{
    using MMU = PowerPCMMU;
    constexpr auto access = operation == CacheBlock::Flush ? MMU::Access::Load : MMU::Access::Store;
    auto mapping = MMU::translate(*state, access, address);
    if (mapping.fault == MMU::Fault::DirectStore) {
        return 0;
    }
    if (mapping.fault != MMU::Fault::None) {
        return MMU::storageException(*state, access, mapping.fault, pc, address);
    }

    // A 32-byte aligned block cannot cross a translated page boundary.
    auto* block = reinterpret_cast<void*>(uintptr_t(mapping.physical & ~31u));
    if constexpr (operation == CacheBlock::Zero) {
        __builtin_memset(block, 0, 32);
    } else if constexpr (operation == CacheBlock::Invalidate) {
        __builtin_ia32_clflush(block);
    } else {
        __builtin_ia32_mfence();
        __builtin_ia32_clflush(block);
        __builtin_ia32_mfence();
    }
    return 0;
}

int dcbst(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x03e00001) { return -1; }
    if (tc->data_relocated) {
        return emitMapped(tc, opcode, true, false, mappedCacheBlock<CacheBlock::Flush>, 0);
    }

    GPR base = dataCacheAddress(tc, opcode);
    auto& e = tc->native();
    e.memoryFence();
    e.flushCacheLine(Address(nativeRegister(base)));
    e.memoryFence();
    tc->advancePC(4);
    return 1;
}

int dcbt(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x03e00001) { return -1; }
    tc->native().prefetchData(Address(nativeRegister(dataCacheAddress(tc, opcode))));
    tc->advancePC(4);
    return 1;
}

int dcbtst(PPCTranslatorContext* tc, uint32_t opcode)
{
    // The original store-prefetch is a hint too. Use the supported L1 hint
    // without introducing an optional host feature requirement.
    return dcbt(tc, opcode);
}

int dcbf(PPCTranslatorContext* tc, uint32_t opcode)
{
    // CLFLUSH writes back and invalidates; it also implements DCBST's clean.
    return dcbst(tc, opcode);
}

int dcbz(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x03e00001) { return -1; }
    if (tc->data_relocated) {
        return emitMapped(tc, opcode, true, false, mappedCacheBlock<CacheBlock::Zero>, 0);
    }

    unsigned ra = (opcode >> 16) & 31;
    Register index = nativeRegister(tc->mapGPRForRead((opcode >> 11) & 31));
    Register base = ra ? nativeRegister(tc->mapGPRForRead(ra)) : NO_REGISTER;
    GPR address_reg = GPR::allocate();
    Register address = nativeRegister(address_reg);
    FPR zero_reg = FPR::allocate();
    VectorRegister zero = static_cast<VectorRegister>(zero_reg.get());
    auto& e = tc->native();
    if (ra) { e.address(Width::LONG, address, Address(base, index, 0)); }
    else { e.mov32(address, index); }
    e.arithmeticImmediate(Arithmetic::AND, Width::LONG, address, ~31u);
    e.logicalVector(VectorLogical::XOR, zero, zero, zero);
    e.storeVector(zero, address);
    e.storeVector(zero, address, 16);
    tc->advancePC(4);
    return 1;
}

int dcba(PPCTranslatorContext* tc, uint32_t opcode)
{
    return dcbt(tc, opcode);
}

int dcbi(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 0x03e00001) { return -1; }
    SupervisorCheck sc(tc);
    if (tc->data_relocated) {
        return emitMapped(tc, opcode, true, false, mappedCacheBlock<CacheBlock::Invalidate>, 0);
    }

    tc->native().flushCacheLine(Address(nativeRegister(dataCacheAddress(tc, opcode))));
    tc->advancePC(4);
    return 1;
}

static int trap(PPCTranslatorContext* tc, uint32_t opcode, bool immediate)
{
    if (!immediate && (opcode & 1)) { return -1; }
    unsigned conditions = (opcode >> 21) & 31;
    if (!conditions) { tc->advancePC(4); return 1; }
    tc->flushPC();
    if (conditions == 31) {
        tc->emitException(0x700, PPCTranslatorContext::ProgramCause::Trap);
        tc->emitStop();
        return 1;
    }
    Register left = nativeRegister(tc->mapGPRForRead((opcode >> 16) & 31));
    auto& e = tc->native();
    if (immediate) { e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, left, int32_t(int16_t(opcode))); }
    else {
        Register right = nativeRegister(tc->mapGPRForRead((opcode >> 11) & 31));
        e.arithmetic(Arithmetic::CMP, Width::LONG, left, right);
    }
    auto& pending = tc->pending_exit;
    if (pending.branch_count) { e.invalidate(); return -1; }
    const Condition native_conditions[] = {ABOVE, BELOW, EQUAL, GREATER, LESS};
    for (unsigned i = 0; i < 5; ++i) {
        if (conditions & (1u << i)) { pending.branches[pending.branch_count++] = e.jump(native_conditions[i]); }
    }
    uint8_t* code = tc->save();
    size_t start = e.size();
    size_t count = e.instructionCount();
    tc->emitException(0x700, PPCTranslatorContext::ProgramCause::Trap);
    size_t end = e.size();
    size_t instruction_count = e.instructionCount() - count;
    uint8_t* exception = new uint8_t[end - start];
    for (size_t i = 0; i < end - start; ++i) { exception[i] = code[i]; }
    tc->restore();
    e.append(exception, end - start, instruction_count);
    delete[] exception;
    pending.start = start;
    pending.end = end;
    pending.instruction_count = instruction_count;
    tc->advancePC(4);
    return 1;
}

int tw(PPCTranslatorContext* tc, uint32_t opcode)
{
    return trap(tc, opcode, false);
}

int twi(PPCTranslatorContext* tc, uint32_t opcode)
{
    return trap(tc, opcode, true);
}

} // namespace Emu68::PPC::Emit
