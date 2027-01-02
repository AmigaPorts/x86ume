/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "emu68/x86_64/emitter.hpp"

namespace Emu68::X86_64 {

// Cache architectural 32-bit guest GPRs in native registers. The existing
// M68k/PPC context fields remain big-endian; cached values are native integers.
// The guest translator supplies its field offsets and register pool, excluding
// fixed execution-state registers. No execution ABI is chosen by this class.
class GPRAllocator {
    friend class FPRAllocator;
    struct State {
        uint8_t guest[16];
        uint8_t order[16]; // Most recently used first.
        uint8_t count;
        uint16_t dirty;
        uint16_t pinned;
        uint16_t temporary;
        uint16_t fixed_zero_extended;
    } m_state{};

    Emitter& m_emitter;
    Register m_context;
    const int32_t* m_offsets;
    unsigned m_guest_count;
    uint16_t m_pool;
    uint16_t m_fixed = 0;
    uint16_t* m_changed_mask;
    bool m_use_movbe = false;
    bool m_retain_only = false;

    Register acquire(Register required, uint16_t excluded = 0);
    Register map(unsigned guest, bool load, bool dirty);
    void touch(Register reg);
    void remove(Register reg);
    void store(Register reg, bool retain);
    Register fail();
    void changed(Register reg);

public:
    class Snapshot {
        friend class GPRAllocator;
        State state;
        const GPRAllocator* owner;
        Emitter::Position code_position;
        Snapshot(const GPRAllocator& allocator);
    };

    // offsets remains valid for the allocator's lifetime and names distinct
    // 32-bit context fields. RSP and context are never available for allocation.
    // Optional changed_mask accumulates registers used by allocations, mappings
    // and stores. Its owner controls clearing and rollback, independently of
    // allocator snapshots that may be restored while emitted exits are retained.
    GPRAllocator(Emitter& emitter, Register context, const int32_t* offsets,
        unsigned guest_count, uint16_t pool, uint16_t* changed_mask = nullptr);
    GPRAllocator(const GPRAllocator&) = delete;
    GPRAllocator& operator=(const GPRAllocator&) = delete;

    bool good() const { return m_emitter.good(); }
    // Install a clean mapping when the native register already holds the value.
    void bindGPR(unsigned guest, Register reg);
    // Fixed entry mappings survive unit exits.
    void bindFixedGPR(unsigned guest, Register reg);
    bool hasFixedGPRs() const { return m_fixed != 0; }
    // Record a fixed mapping overwritten on every path with a 32-bit result.
    // Mapping it for another write discards this proof.
    void noteZeroExtended(Register reg);
    void finishFixedGPRs();
    void setMovbe(bool enabled, bool retain_only = false)
    {
        m_use_movbe = enabled;
        m_retain_only = retain_only;
    }
    bool useMovbe() const { return m_use_movbe; }
    // Exclude native registers whose current values the caller must copy before
    // reserving them for an instruction with implicit operands.
    Register allocGPR(Register required = NO_REGISTER, uint16_t excluded = 0);
    void freeGPR(Register reg);
    Register mapGPRForRead(unsigned guest) { return map(guest, true, false); }
    Register mapGPRForReadAndWrite(unsigned guest) { return map(guest, true, true); }
    // A write-only mapping requires the caller to overwrite the whole GPR.
    Register mapGPRForWrite(unsigned guest) { return map(guest, false, true); }
    Register tryGetGPR(unsigned guest) const;
    void setDirtyGPR(unsigned guest);
    // Exchange complete guest values by renaming their cache mappings. Both
    // become dirty and pinned. Callers must query their native numbers again
    // after the exchange; old numbers now belong to the opposite guest.
    void exchangeGPRs(unsigned first, unsigned second);
    // Mapped operands remain pinned until the current guest instruction ends.
    // Temporaries have explicit lifetimes and survive this boundary.
    void endInstruction() { m_state.pinned = 0; }
    void storeDirtyGPRs();
    // The execution loop owns the fixed mappings across unit exits.
    void flushAllGPRs();
    // As in the original PPC pool, this includes both cached and temporary GPRs.
    uint16_t getTempAllocMask() const;
    uint16_t getTemporaryMask() const { return m_state.temporary; }
    // Same 0xff / native register | dirty-bit representation as local-state maps.
    void putToLocalState(uint8_t* map) const;
    Snapshot save() const { return Snapshot(*this); }
    // Restore allocation state and the emission cursor, returning the old end.
    // retain_code restores only allocation state. Previously emitted bytes remain available for the translator's exit copy.
    size_t restore(const Snapshot& snapshot, bool retain_code = false);
};

} // namespace Emu68::X86_64
