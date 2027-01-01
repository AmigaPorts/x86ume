/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "M68k.h"
#include "emu68/x86_64/fpr_allocator.hpp"

extern "C" {
// Original M68k translation metadata, also used by the instruction handlers.
extern int32_t _pc_rel;
extern uint32_t val_FPIAR;
}

void EMIT_LocalExit(struct TranslatorContext* ctx, uint32_t insn_fixup);

namespace Emu68::M68k {

// Native storage behind the original C TranslatorContext and RA_* interfaces.
// Its lifetime encloses one translation; no heap allocation is required.
class M68kTranslatorContext : public ::TranslatorContext {
    static const int32_t gpr_offsets[16];
    static const int32_t fpr_offsets[8];
    static M68kTranslatorContext* active;
    M68kTranslatorContext* previous;
    uint8_t previous_flags;
    int32_t previous_pc_rel;
    uint32_t previous_insn_count;
    uint32_t previous_fpiar;
    X86_64::Emitter emitter;

public:
    // R15 addresses the original big-endian M68KState. R14D holds the guest PC.
    static constexpr X86_64::Register NATIVE_CTX = X86_64::R15;
    static constexpr X86_64::Register NATIVE_PC = X86_64::R14;

    // Metadata produced by the complete translation-unit builder. As in the
    // original translator, native sizes count instructions, not encoded bytes.
    struct TranslationResult {
        uint16_t* low = nullptr;
        uint16_t* high = nullptr;
        uint32_t m68k_count = 0;
        uint32_t prologue_size = 0;
        uint32_t epilogue_size = 0;
        uint32_t conditionals_count = 0;
        bool scratch_exhausted = false;
    } result;
    // local_state has the original 2*(JCCB_INSN_DEPTH_MASK+1) entries. The
    // caller owns both it and the code buffer; good() gates code publication.
    bool translate(uint16_t* guest, M68KLocalState* local_state);
    X86_64::Fixup localExit(uint32_t insn_fixup, uint16_t* pc);
    X86_64::Fixup beginSupervisor();
    void conditionalExit(uint32_t insn_fixup);

    uint16_t changed_mask = 0;
    X86_64::GPRAllocator gpr;
    X86_64::FPRAllocator fpr;
    uint8_t reg_ctx = 0xff;
    // Native counterpart of MARKER_STOP. The builder stops decoding after
    // this handler and emits the ordinary block epilogue.
    bool supervisor_checked = false;
    bool stop_translation = false;
    bool stop_at_return = false;
    // Guest address of a fixed control transfer that ends this unit.
    uint32_t stop_target = 0;
    // MARKER_BREAK requests a soft translation boundary, including DBcc's
    // backward jump before the current unit and its configured slowdown.
    bool soft_break = false;
    bool chain_exits = false;
    bool use_bmi2 = false;
    // Native counterpart of MARKER_EXIT_BLOCK / MARKER_DOUBLE_EXIT. The builder collects this
    // trailing span before emitting the next instruction, then appends it
    // after the ordinary epilogue and binds the branch to its new location.
    struct PendingExit {
        size_t start = 0, end = 0;
        X86_64::Fixup branch{};
        bool present = false;
        X86_64::Fixup second_branch{};
        bool double_exit = false;
        size_t instruction_count = 0;
        X86_64::Fixup loop{};
    } pending_exit;
    struct ControlRegister {
        X86_64::Register reg = X86_64::NO_REGISTER;
        bool modified = false;
        int32_t offset;
        X86_64::Width width;
    } cc, fpcr, fpsr;

    class Snapshot {
        friend class M68kTranslatorContext;
        const M68kTranslatorContext* owner;
        X86_64::FPRAllocator::Snapshot registers;
        ControlRegister cc, fpcr, fpsr;
        uint16_t changed_mask;
        uint8_t reg_ctx, flags;
        uint16_t* code_ptr;
        int32_t pc_rel;
        uint32_t count, fpiar, stop_target;
        uint32_t epilogue_size, conditionals_count;
        bool supervisor_checked;
        bool stop_translation;
        bool stop_at_return;
        bool soft_break;
        PendingExit pending_exit;
        Snapshot(const M68kTranslatorContext& ctx);
    };

    M68kTranslatorContext(uint8_t* code, size_t capacity);
    ~M68kTranslatorContext();
    M68kTranslatorContext(const M68kTranslatorContext&) = delete;
    M68kTranslatorContext& operator=(const M68kTranslatorContext&) = delete;

    static M68kTranslatorContext* current() { return active; }
    static M68kTranslatorContext& from(::TranslatorContext* ctx)
    {
        return *static_cast<M68kTranslatorContext*>(ctx);
    }
    X86_64::Emitter& native() { return emitter; }
    bool good() const { return emitter.good(); }
    void endInstruction() { gpr.endInstruction(); fpr.endInstruction(); }

    void followBranch(uint16_t* target)
    {
        // Record the entire instruction, including any displacement, before
        // a backward branch moves the decoder away from its sequential end.
        if (reinterpret_cast<uintptr_t>(tc_M68kCodePtr) > reinterpret_cast<uintptr_t>(result.high)) {
            result.high = tc_M68kCodePtr;
        }

        tc_M68kCodePtr = target;
    }

    void pushReturnPC(X86_64::Register sp, int32_t offset);
    void loadJumpAddress(uint8_t ea, uint8_t* reg, uint8_t* ext_words, bool read_only,
        int32_t* displacement);
    // Load a byte or word from an address-register mode (2–5), preserving the upper bits.
    void loadPartialEA(uint8_t size, X86_64::Register dest, uint8_t ea, uint8_t* ext_words);
    uint16_t followingFlagBranch(unsigned ext_words, uint8_t flag) const;
    uint32_t branchOnFlag(uint16_t opcode, unsigned ext_words, uint8_t flag);
    uint8_t changed(X86_64::Register reg);
    uint8_t getControl(ControlRegister& control);
    void storeControl(ControlRegister& control, bool retain = true);
    void flushControl(ControlRegister& control);
    // Save translation state for a path that will exit. By default restore
    // rewinds the code cursor and returns its previous offset, like the
    // allocators. retain_code keeps side-exit bytes and their clobber mask.
    Snapshot save() const { return Snapshot(*this); }
    size_t restore(const Snapshot& snapshot, bool retain_code = false);
};

// Apply the effective-address width used for guest memory accesses.
X86_64::Address guestMemoryAddress(X86_64::Address address, uint8_t size, bool displacement_mode);

// Shared by the native privileged instruction handlers.
void privilegeExit(M68kTranslatorContext& tc, const M68kTranslatorContext::Snapshot& entry, X86_64::Fixup branch,
    bool conditional = false);
void switchSupervisorStack(M68kTranslatorContext& tc, X86_64::Register cc, X86_64::Register old);
void updateInterruptMask(M68kTranslatorContext& tc, X86_64::Register cc, X86_64::Register scratch);

} // namespace Emu68::M68k
