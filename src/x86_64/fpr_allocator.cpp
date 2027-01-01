/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#include "emu68/x86_64/fpr_allocator.hpp"

namespace Emu68::X86_64 {

FPRAllocator::FPRAllocator(GPRAllocator& gpr, const int32_t* offsets, unsigned guest_count, uint16_t pool)
    : m_gpr(gpr), m_emitter(gpr.m_emitter), m_offsets(offsets), m_guest_count(guest_count), m_pool(pool)
{
    for (unsigned reg = 0; reg < 16; ++reg) { m_state.guest[reg] = 0xff; }
    if (guest_count > 32 || (guest_count && !offsets)) { fail(); }
}

VectorRegister FPRAllocator::fail()
{
    m_emitter.invalidate();
    return NO_VECTOR_REGISTER;
}

VectorRegister FPRAllocator::tryGetFPR(unsigned guest) const
{
    if (guest >= m_guest_count) { return NO_VECTOR_REGISTER; }
    for (unsigned i = 0; i < m_state.count; ++i) {
        unsigned reg = m_state.order[i];
        if (m_state.guest[reg] == guest) { return static_cast<VectorRegister>(reg); }
    }
    return NO_VECTOR_REGISTER;
}

void FPRAllocator::touch(VectorRegister reg)
{
    unsigned pos = 0;
    while (pos < m_state.count && m_state.order[pos] != reg) { ++pos; }
    if (pos == m_state.count) { ++m_state.count; }
    for (; pos > 0; --pos) { m_state.order[pos] = m_state.order[pos - 1]; }
    m_state.order[0] = reg;
}

void FPRAllocator::remove(VectorRegister reg)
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

void FPRAllocator::store(VectorRegister reg)
{
    if (m_state.dirty & (1u << reg)) {
        Register scratch = m_gpr.allocGPR();
        if (scratch == NO_REGISTER) { return; }
        // Bit transfers preserve NaN payloads, FP status and integer flags.
        // The cached FP value stays intact, also for a retaining store.
        m_emitter.vectorToInteger(Width::QUAD, scratch, reg);
        const Address slot(m_gpr.m_context, m_offsets[m_state.guest[reg]]);
        if (m_gpr.useMovbe()) {
            m_emitter.storeBE64(scratch, slot);
        } else {
            m_emitter.swap64(scratch);
            m_emitter.store(Width::QUAD, scratch, slot);
        }
        m_gpr.freeGPR(scratch);
    }
}

VectorRegister FPRAllocator::acquire(VectorRegister required)
{
    if (!good()) { return NO_VECTOR_REGISTER; }
    uint16_t allowed = m_pool & ~(m_state.temporary | m_state.pinned);
    if (required != NO_VECTOR_REGISTER) {
        if (required >= NO_VECTOR_REGISTER || !(allowed & (1u << required))) { return fail(); }
        allowed &= 1u << required;
    }
    for (unsigned reg = 0; reg < 16; ++reg) {
        if ((allowed & (1u << reg)) && m_state.guest[reg] == 0xff) { return static_cast<VectorRegister>(reg); }
    }
    for (unsigned i = m_state.count; i > 0; --i) {
        VectorRegister reg = static_cast<VectorRegister>(m_state.order[i - 1]);
        if (allowed & (1u << reg)) {
            store(reg);
            if (!good()) { return NO_VECTOR_REGISTER; }
            remove(reg);
            return reg;
        }
    }
    return fail();
}

VectorRegister FPRAllocator::allocFPRegister(VectorRegister required)
{
    VectorRegister reg = acquire(required);
    if (reg != NO_VECTOR_REGISTER) { m_state.temporary |= 1u << reg; }
    return reg;
}

void FPRAllocator::freeFPRegister(VectorRegister reg)
{
    if (!good()) { return; }
    if (reg >= NO_VECTOR_REGISTER || !(m_state.temporary & (1u << reg))) { fail(); return; }
    m_state.temporary &= ~(1u << reg);
}

VectorRegister FPRAllocator::map(unsigned guest, bool load, bool dirty)
{
    if (!good()) { return NO_VECTOR_REGISTER; }
    if (guest >= m_guest_count) { return fail(); }
    VectorRegister reg = tryGetFPR(guest);
    if (reg == NO_VECTOR_REGISTER) {
        reg = acquire(NO_VECTOR_REGISTER);
        if (reg == NO_VECTOR_REGISTER) { return reg; }
        if (load) {
            Register scratch = m_gpr.allocGPR();
            if (scratch == NO_REGISTER) { return NO_VECTOR_REGISTER; }
            const Address slot(m_gpr.m_context, m_offsets[guest]);
            if (m_gpr.useMovbe()) {
                m_emitter.loadBE64(scratch, slot);
            } else {
                m_emitter.load(Width::QUAD, scratch, slot);
                m_emitter.swap64(scratch);
            }
            m_emitter.integerToVector(Width::QUAD, reg, scratch);
            m_gpr.freeGPR(scratch);
            if (!good()) { return NO_VECTOR_REGISTER; }
        }
        m_state.guest[reg] = guest;
    }
    m_state.pinned |= 1u << reg;
    if (dirty) { m_state.dirty |= 1u << reg; }
    touch(reg);
    return reg;
}

void FPRAllocator::setDirtyFPR(unsigned guest)
{
    if (!good()) { return; }
    VectorRegister reg = tryGetFPR(guest);
    if (reg == NO_VECTOR_REGISTER) { fail(); return; }
    m_state.dirty |= 1u << reg;
}

void FPRAllocator::storeDirtyFPRs()
{
    if (!good()) { return; }
    for (unsigned i = 0; i < m_state.count && good(); ++i) {
        store(static_cast<VectorRegister>(m_state.order[i]));
    }
}

void FPRAllocator::flushAllFPRs()
{
    if (!good()) { return; }
    while (m_state.count && good()) {
        VectorRegister reg = static_cast<VectorRegister>(m_state.order[m_state.count - 1]);
        store(reg);
        if (good()) { remove(reg); }
    }
}

uint16_t FPRAllocator::getTempAllocMask() const
{
    uint16_t mask = m_state.temporary;
    for (unsigned i = 0; i < m_state.count; ++i) { mask |= 1u << m_state.order[i]; }
    return mask;
}

FPRAllocator::Snapshot::Snapshot(const FPRAllocator& allocator)
    : state(allocator.m_state), owner(&allocator), integers(allocator.m_gpr.save()) {}

size_t FPRAllocator::restore(const Snapshot& snapshot, bool retain_code)
{
    size_t end = m_emitter.size();
    if (!good()) { return end; }
    if (snapshot.owner != this) { fail(); return end; }
    m_gpr.restore(snapshot.integers, retain_code);
    if (good()) { m_state = snapshot.state; }
    return end;
}

} // namespace Emu68::X86_64
