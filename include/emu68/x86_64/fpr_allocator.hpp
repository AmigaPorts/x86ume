/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "emu68/x86_64/gpr_allocator.hpp"

namespace Emu68::X86_64 {

// Both guest contexts store FPRs as big-endian binary64. Cached values occupy
// the low 64 bits of native vector registers; upper lanes carry no guest state.
// The integer allocator supplies temporary registers for endian conversion,
// respecting live integer operands and spilling dirty integer mappings as needed.
class FPRAllocator {
    struct State {
        uint8_t guest[16];
        uint8_t order[16]; // Most recently used first.
        uint8_t count;
        uint16_t dirty;
        uint16_t pinned;
        uint16_t temporary;
    } m_state{};

    GPRAllocator& m_gpr;
    Emitter& m_emitter;
    const int32_t* m_offsets;
    unsigned m_guest_count;
    uint16_t m_pool;

    VectorRegister acquire(VectorRegister required);
    VectorRegister map(unsigned guest, bool load, bool dirty);
    void touch(VectorRegister reg);
    void remove(VectorRegister reg);
    void store(VectorRegister reg);
    VectorRegister fail();

public:
    class Snapshot {
        friend class FPRAllocator;
        State state;
        const FPRAllocator* owner;
        GPRAllocator::Snapshot integers;
        Snapshot(const FPRAllocator& allocator);
    };

    // offsets remains valid for the allocator's lifetime and names distinct
    // 64-bit context fields. The vector pool excludes fixed execution-state regs.
    FPRAllocator(GPRAllocator& gpr, const int32_t* offsets, unsigned guest_count, uint16_t pool);
    FPRAllocator(const FPRAllocator&) = delete;
    FPRAllocator& operator=(const FPRAllocator&) = delete;

    bool good() const { return m_emitter.good(); }
    VectorRegister allocFPRegister(VectorRegister required = NO_VECTOR_REGISTER);
    void freeFPRegister(VectorRegister reg);
    VectorRegister mapFPRForRead(unsigned guest) { return map(guest, true, false); }
    VectorRegister mapFPRForReadAndWrite(unsigned guest) { return map(guest, true, true); }
    // The caller must overwrite all 64 bits of a write-only mapping.
    VectorRegister mapFPRForWrite(unsigned guest) { return map(guest, false, true); }
    VectorRegister tryGetFPR(unsigned guest) const;
    void setDirtyFPR(unsigned guest);
    // Each bank releases its own pins; explicit temporaries retain their lifetime.
    void endInstruction() { m_state.pinned = 0; }
    void storeDirtyFPRs();
    void flushAllFPRs();
    uint16_t getTempAllocMask() const;
    uint16_t getTemporaryMask() const { return m_state.temporary; }
    // Save/restore both banks together, including GPR evictions during FP spills.
    // As in the original PPC context, restore also rewinds the emission cursor,
    // unless retain_code keeps a completed side exit.
    Snapshot save() const { return Snapshot(*this); }
    size_t restore(const Snapshot& snapshot, bool retain_code = false);
};

} // namespace Emu68::X86_64
