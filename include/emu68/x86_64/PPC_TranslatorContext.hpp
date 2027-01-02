/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#pragma once

#include <emu68/TranslatorContext>
#include <emu68/List>
#include <emu68/GPR>
#include <emu68/FPR>
#include <emu68/ppc/PPCLocalState.hpp>
#include "emu68/x86_64/fpr_allocator.hpp"

namespace Emu68::PPC {

struct RegisterSnapshot : public Node {
    X86_64::FPRAllocator::Snapshot registers;
    int32_t tc_pc_rel;
    uint8_t reg_ctx;

    RegisterSnapshot(const X86_64::FPRAllocator::Snapshot& state, int32_t pc_rel, uint8_t ctx)
        : registers(state), tc_pc_rel(pc_rel), reg_ctx(ctx) {}
};

class PPCTranslatorContext : public TranslatorContext {
    uint32_t* tc_PPCCodeStart = nullptr;
    uint32_t* tc_PPCCodePtr = nullptr;
    uint32_t fetch_offset = 0;
    int32_t tc_pc_rel = 0;
    uint8_t reg_ctx = 0xff;

    static const int32_t gpr_offsets[37];
    static const int32_t fpr_offsets[32];
    X86_64::GPRAllocator gpr;
    X86_64::FPRAllocator fpr;
    List<RegisterSnapshot> snapshots;

    uint8_t intMapGPR(uint8_t reg, int load, int set_dirty);
    uint8_t intMapFPR(uint8_t reg, int load, int set_dirty);
    void emitInsnCount(uint32_t count);

public:
    // Entry/return contract: R15 points to PPCState and R14D holds the guest PC.
    // Other guest registers reside in PPCState between translation units.
    static constexpr X86_64::Register NATIVE_CTX = X86_64::R15;
    static constexpr X86_64::Register NATIVE_PC = X86_64::R14;

    PPCTranslatorContext() : PPCTranslatorContext(nullptr, 0) {}
    PPCTranslatorContext(uint8_t* start, size_t capacity);
    ~PPCTranslatorContext();
    // Reuse a context only after its prior register mappings and snapshots ended.
    void reset(uint8_t* start, size_t capacity);
    void setMovbe(bool enabled)
    {
        // PPC loop edges spill and immediately reload the same GPRs. MOVBE
        // reloads cost more on Zen 3. Use it for retained stores where it
        // avoids swapping a live register twice.
        gpr.setMovbe(enabled, true);
    }

    bool useMovbe() const { return gpr.useMovbe(); }

    uint8_t allocARMRegister() override;
    // Reserve implicit instruction operands before mapping guest registers.
    // Release these temporaries through the existing freeARMRegister interface.
    X86_64::Register allocNativeRegister(X86_64::Register required, uint16_t excluded = 0)
    {
        return gpr.allocGPR(required, excluded);
    }
    uint8_t allocFPRegister() override;
    void freeARMRegister(uint8_t reg) override;
    void freeFPRegister(uint8_t reg) override;
    void freeARMRegister(GPR) = delete;
    void freeARMRegister(FPR) = delete;
    void freeFPRegister(FPR) = delete;
    void freeFPRegister(GPR) = delete;

    int32_t getPCRel() const { return tc_pc_rel; }
    void getOffsetPC(int8_t* offset);
    void advancePC(uint8_t offset);
    uint32_t* getPC() const { return tc_PPCCodePtr; }
    // A unit never crosses a page. Keep branches and LR in effective addresses.
    void setFetchAddress(uint32_t pc, uint32_t physical) { fetch_offset = physical - pc; }
    uint32_t* instructionAddress(uint32_t* pc) const
    {
        uint32_t address = uint32_t(uintptr_t(pc)) + fetch_offset;
        return reinterpret_cast<uint32_t*>(uintptr_t(address));
    }
    void setPC(uint32_t* pc) { tc_PPCCodePtr = pc; }
    void setPCStart(uint32_t* pc) { tc_PPCCodeStart = pc; }
    void flushPC();
    void resetOffsetPC() { tc_pc_rel = 0; }
    enum class ProgramCause : uint32_t {
        None = 0,
        Trap = 0x00020000,
        PrivilegedInstruction = 0x00040000,
        IllegalInstruction = 0x00080000
    };

    void emitException(uint16_t type, ProgramCause cause = ProgramCause::None);
    X86_64::Fixup emitLocalExit(uint32_t insn_fixup, uint32_t* target = nullptr);
    void emitChainJump(uint32_t* target);
    void emitIndirectJump();
    void emitUnitExit(bool inner_loop);
    uint32_t fetch_mode = 0;
    bool data_relocated = false;
    // Termination requests are metadata, never bytes in a native instruction stream.
    bool target_known = false;
    bool stop_translation = false;
    bool soft_break = false;
    void emitStop() { stop_translation = true; }
    void emitStopAtKnownPC()
    {
        target_known = true;
        emitStop();
    }
    void emitBreak() { soft_break = true; }
    struct TranslationResult {
        uint32_t* low = nullptr;
        uint32_t* high = nullptr;
    } result;
    bool translate(uint32_t* guest, PPCLocalState* local_state);
    void storeDirtyGPRs() { gpr.storeDirtyGPRs(); }
    void storeDirtyFPRs() { fpr.storeDirtyFPRs(); }
    GPR tryCTX() const { return GPR(reg_ctx); }
    GPR getCTX();
    void flushCTX();
    uint32_t getTempAllocMask() const { return gpr.getTempAllocMask(); }
    void emitAddImmediate(uint8_t rd, int32_t delta);
    GPR mapGPRForRead(uint8_t reg) { return GPR(intMapGPR(reg, 1, 0)); }
    GPR mapGPRForReadAndWrite(uint8_t reg) { return GPR(intMapGPR(reg, 1, 1)); }
    GPR mapGPRForWrite(uint8_t reg) { return GPR(intMapGPR(reg, 0, 1)); }
    FPR mapFPRForRead(uint8_t reg) { return FPR(intMapFPR(reg, 1, 0)); }
    FPR mapFPRForReadAndWrite(uint8_t reg) { return FPR(intMapFPR(reg, 1, 1)); }
    FPR mapFPRForWrite(uint8_t reg) { return FPR(intMapFPR(reg, 0, 1)); }
    FPR tryGetFPR(uint8_t reg);
    GPR tryGetGPR(uint8_t reg);
    void bindResult(uint8_t guest, X86_64::Register result) { gpr.bindGPR(guest, result); }
    void setDirtyGPR(uint8_t reg);
    void setDirtyFPR(uint8_t reg) { fpr.setDirtyFPR(reg); }
    void flushAllFPRs() { fpr.flushAllFPRs(); }
    void flushAllGPRs() { gpr.flushAllGPRs(); }
    void putToLocalState(PPCLocalState* state);
    // Operands stay protected until the guest handler has finished emitting.
    void endInstruction() { gpr.endInstruction(); fpr.endInstruction(); }

    // Collected after each handler and appended after the unit's main return.
    // TW/TWI can branch to one exception from up to five comparisons.
    struct PendingExit {
        size_t start = 0;
        size_t end = 0;
        size_t instruction_count = 0;
        X86_64::Fixup branches[5]{};
        size_t loop_displacement = 0;
        unsigned branch_count = 0;
    } pending_exit;

    uint8_t* save();
    uint8_t* restore();
};

// Both checks capture the exception path before any operand is mapped.
// Instructions changing MSR end the unit, so each check is needed only once.
class MSRCheck {
    PPCTranslatorContext* tc;
    X86_64::Fixup branch{};
    uint8_t* exception = nullptr;
    size_t size = 0;
    size_t instruction_count = 0;

public:
    enum Test { Supervisor, FloatingPoint };

    MSRCheck(PPCTranslatorContext* context, Test test);
    ~MSRCheck();
    MSRCheck(const MSRCheck&) = delete;
    MSRCheck& operator=(const MSRCheck&) = delete;
};

} // namespace Emu68::PPC
