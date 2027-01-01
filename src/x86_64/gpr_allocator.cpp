/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#include "emu68/x86_64/gpr_allocator.hpp"

namespace Emu68::X86_64 {

GPRAllocator::GPRAllocator(Emitter& emitter, Register context, const int32_t* offsets,
    unsigned guest_count, uint16_t pool, uint16_t* changed_mask)
    : m_emitter(emitter), m_context(context), m_offsets(offsets), m_guest_count(guest_count), m_pool(pool),
      m_changed_mask(changed_mask)
{
    for (unsigned reg = 0; reg < 16; ++reg) { m_state.guest[reg] = 0xff; }
    if (context >= NO_REGISTER || context == RSP || guest_count > 64 || (guest_count && !offsets)) {
        fail();
        return;
    }
    m_pool &= ~((1u << RSP) | (1u << context));
}

Register GPRAllocator::fail()
{
    m_emitter.invalidate();
    return NO_REGISTER;
}

void GPRAllocator::changed(Register reg)
{
    if (m_changed_mask) { *m_changed_mask |= 1u << reg; }
}

Register GPRAllocator::tryGetGPR(unsigned guest) const
{
    if (guest >= m_guest_count) { return NO_REGISTER; }
    for (unsigned i = 0; i < m_state.count; ++i) {
        unsigned reg = m_state.order[i];
        if (m_state.guest[reg] == guest) { return static_cast<Register>(reg); }
    }
    return NO_REGISTER;
}

void GPRAllocator::bindGPR(unsigned guest, Register reg)
{
    if (guest >= m_guest_count || reg >= NO_REGISTER || !(m_pool & (1u << reg)) ||
        (getTempAllocMask() & (1u << reg)) || tryGetGPR(guest) != NO_REGISTER) {
        fail();
        return;
    }

    m_state.guest[reg] = guest;
    touch(reg);
}

void GPRAllocator::bindFixedGPR(unsigned guest, Register reg)
{
    bindGPR(guest, reg);
    if (good()) { m_fixed |= 1u << reg; }
}

void GPRAllocator::touch(Register reg)
{
    unsigned pos = 0;
    while (pos < m_state.count && m_state.order[pos] != reg) { ++pos; }
    if (pos == m_state.count) { ++m_state.count; }
    for (; pos > 0; --pos) { m_state.order[pos] = m_state.order[pos - 1]; }
    m_state.order[0] = reg;
}

void GPRAllocator::remove(Register reg)
{
    for (unsigned i = 0; i < m_state.count; ++i) {
        if (m_state.order[i] == reg) {
            for (unsigned j = i + 1; j < m_state.count; ++j) { m_state.order[j - 1] = m_state.order[j]; }
            --m_state.count;
            break;
        }
    }
    m_state.guest[reg] = 0xff;
    m_state.dirty &= ~(1u << reg);
    m_state.pinned &= ~(1u << reg);
}

void GPRAllocator::store(Register reg, bool retain)
{
    if (m_state.dirty & (1u << reg)) {
        changed(reg);
        if (m_use_movbe && (retain || !m_retain_only)) {
            m_emitter.storeBE32(reg, m_context, m_offsets[m_state.guest[reg]]);
            return;
        }
        // BSWAP and MOV preserve flags. An evicted value need not be converted
        // back; a retained mapping must remain a native integer.
        m_emitter.swap32(reg);
        m_emitter.store32(reg, m_context, m_offsets[m_state.guest[reg]]);
        if (retain) { m_emitter.swap32(reg); }
    }
}

Register GPRAllocator::acquire(Register required, uint16_t excluded)
{
    if (!good()) { return NO_REGISTER; }
    uint16_t allowed = m_pool & ~(m_state.temporary | m_state.pinned | m_fixed | excluded);
    if (required != NO_REGISTER) {
        if (required >= NO_REGISTER || !(allowed & (1u << required))) { return fail(); }
        allowed &= 1u << required;
    }
    // Prefer a free register to an eviction, and low registers for short encodings.
    for (unsigned reg = 0; reg < 16; ++reg) {
        if ((allowed & (1u << reg)) && m_state.guest[reg] == 0xff) { return static_cast<Register>(reg); }
    }
    for (unsigned i = m_state.count; i > 0; --i) {
        Register reg = static_cast<Register>(m_state.order[i - 1]);
        if (allowed & (1u << reg)) {
            store(reg, false);
            if (!good()) { return NO_REGISTER; }
            remove(reg);
            return reg;
        }
    }
    return fail();
}

Register GPRAllocator::allocGPR(Register required, uint16_t excluded)
{
    Register reg = acquire(required, excluded);
    if (reg != NO_REGISTER) {
        m_state.temporary |= 1u << reg;
        changed(reg);
    }
    return reg;
}

void GPRAllocator::freeGPR(Register reg)
{
    if (!good()) { return; }
    if (reg >= NO_REGISTER || !(m_state.temporary & (1u << reg))) { fail(); return; }
    m_state.temporary &= ~(1u << reg);
}

Register GPRAllocator::map(unsigned guest, bool load, bool dirty)
{
    if (!good()) { return NO_REGISTER; }
    if (guest >= m_guest_count) { return fail(); }
    Register reg = tryGetGPR(guest);
    if (reg == NO_REGISTER) {
        reg = acquire(NO_REGISTER);
        if (reg == NO_REGISTER) { return reg; }
        if (load) {
            if (m_use_movbe && !m_retain_only) {
                m_emitter.loadBE32(reg, m_context, m_offsets[guest]);
            } else {
                m_emitter.load32(reg, m_context, m_offsets[guest]);
                m_emitter.swap32(reg);
            }
            if (!good()) { return NO_REGISTER; }
        }
        m_state.guest[reg] = guest;
    }
    changed(reg);
    m_state.pinned |= 1u << reg;
    if (dirty) {
        m_state.dirty |= 1u << reg;
        m_state.fixed_zero_extended &= ~(1u << reg);
    }
    touch(reg);
    return reg;
}

void GPRAllocator::setDirtyGPR(unsigned guest)
{
    if (!good()) { return; }
    Register reg = tryGetGPR(guest);
    if (reg == NO_REGISTER) { fail(); return; }
    changed(reg);
    m_state.dirty |= 1u << reg;
    m_state.fixed_zero_extended &= ~(1u << reg);
}

void GPRAllocator::exchangeGPRs(unsigned first, unsigned second)
{
    if (!good()) { return; }
    if (first >= m_guest_count || second >= m_guest_count) { fail(); return; }
    if (first == second) { return; }
    Register first_reg = mapGPRForRead(first);
    Register second_reg = mapGPRForRead(second);
    if (!good()) { return; }
    if (m_fixed & ((1u << first_reg) | (1u << second_reg))) {
        m_emitter.exchange(first_reg, second_reg);
    } else {
        m_state.guest[first_reg] = second;
        m_state.guest[second_reg] = first;
    }
    uint16_t exchanged = (1u << first_reg) | (1u << second_reg);
    m_state.dirty |= exchanged;
    m_state.fixed_zero_extended &= ~exchanged;
}

void GPRAllocator::storeDirtyGPRs()
{
    if (!good()) { return; }
    for (unsigned i = 0; i < m_state.count && good(); ++i) {
        store(static_cast<Register>(m_state.order[i]), true);
    }
}

void GPRAllocator::flushAllGPRs()
{
    for (unsigned i = m_state.count; i > 0 && good(); --i) {
        Register reg = static_cast<Register>(m_state.order[i - 1]);
        if (!(m_fixed & (1u << reg))) {
            store(reg, false);
            if (good()) { remove(reg); }
        }
    }
}

void GPRAllocator::noteZeroExtended(Register reg)
{
    if (reg < NO_REGISTER) {
        m_state.fixed_zero_extended |= m_fixed & (1u << reg);
    }
}

void GPRAllocator::finishFixedGPRs()
{
    // The following unit expects a 32-bit value, just like a context reload.
    // Native address calculations within this unit may have used wider values.
    uint16_t changed = m_fixed & m_state.dirty & ~m_state.fixed_zero_extended;
    while (changed) {
        Register reg = static_cast<Register>(__builtin_ctz(changed));
        m_emitter.mov32(reg, reg);
        changed &= ~(1u << reg);
    }
}

uint16_t GPRAllocator::getTempAllocMask() const
{
    uint16_t mask = m_state.temporary;
    for (unsigned i = 0; i < m_state.count; ++i) { mask |= 1u << m_state.order[i]; }
    return mask;
}

void GPRAllocator::putToLocalState(uint8_t* map) const
{
    if (!good()) { return; }
    for (unsigned guest = 0; guest < m_guest_count; ++guest) {
        Register reg = tryGetGPR(guest);
        map[guest] = reg == NO_REGISTER ? 0xff : reg | ((m_state.dirty & (1u << reg)) ? 0x80 : 0);
    }
}

GPRAllocator::Snapshot::Snapshot(const GPRAllocator& allocator)
    : state(allocator.m_state), owner(&allocator), code_position(allocator.m_emitter.position()) {}

size_t GPRAllocator::restore(const Snapshot& snapshot, bool retain_code)
{
    size_t end = m_emitter.size();
    if (!good()) { return end; }
    if (snapshot.owner != this || snapshot.code_position.offset > end) { fail(); return end; }
    if (!retain_code) { m_emitter.rewind(snapshot.code_position); }
    m_state = snapshot.state;
    return end;
}

} // namespace Emu68::X86_64
