/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__

#include "PPC.h"
#include <emu68/x86_64/PPC_DataAccess.hpp>
#include "config.h"
#include "emu68/x86_64/mmu.h"

namespace Emu68::PPC::Emit {

using namespace Emu68::X86_64;

static Register nativeRegister(const GPR& reg)
{
    return static_cast<Register>(reg.get());
}

static uint32_t mappedReservation(PPCState* state, uint32_t pc, uint32_t address, MappedOperands op)
{
    unsigned reg = op.reg;
    bool store = op.flags;

    using MMU = PowerPCMMU;
    auto kind = store ? MMU::Access::Store : MMU::Access::Load;
    auto mapping = MMU::translate(*state, kind, address);
    if (mapping.fault != MMU::Fault::None) {
        return MMU::storageException(*state, kind, mapping.fault, pc, address);
    }

    if (store) {
        bool success = mmuStoreConditional(mapping.physical, state->GPR[reg]);
        uint32_t cr = BE32(state->CR) & 0x0fffffff;
#if PPC_SO_PROPAGATION
        cr |= (BE32(state->XER) >> 31) << 28;
#endif
        state->CR = BE32(cr | (success ? 1u << 29 : 0));
    } else {
        state->GPR[reg] = mmuLoadReserve(mapping.physical);
    }
    return 0;
}

// Reserve the helper's implicit operands before mapping guest registers.
// Guest GPRs remain allocated across the call; flush the volatile FP bank.
static int reservation(PPCTranslatorContext* tc, uint32_t opcode, bool store)
{
    if (bool(opcode & 1) != store) { return -1; }
    if (tc->data_relocated) {
        return emitMapped(tc, opcode, true, false, mappedReservation, store);
    }
    unsigned rd = (opcode >> 21) & 31;
    unsigned ra = (opcode >> 16) & 31;
    unsigned rb = (opcode >> 11) & 31;
    tc->flushAllFPRs();
    Register result = tc->allocNativeRegister(RAX);
    Register address = tc->allocNativeRegister(RDI);
    Register value = store ? tc->allocNativeRegister(RSI) : NO_REGISTER;
    auto& e = tc->native();
    {
        GPR index_reg = tc->mapGPRForRead(rb);
        GPR base_reg = ra ? tc->mapGPRForRead(ra) : GPR();
        if (ra) { e.address(Width::LONG, address, Address(nativeRegister(base_reg), nativeRegister(index_reg), 0)); }
        else { e.mov32(address, nativeRegister(index_reg)); }
        if (store) {
            GPR source_reg = tc->mapGPRForRead(rd);
            e.mov32(value, nativeRegister(source_reg));
            e.swap32(value);
        }
    }
    constexpr uint16_t VOLATILE = (1u << RCX) | (1u << RDX) | (1u << RSI) | (1u << RDI) |
        (1u << R8) | (1u << R9) | (1u << R10) | (1u << R11);
    uint16_t saved = tc->getTempAllocMask() & VOLATILE;
    // Exclude private arguments; preserve a live RSI mapping for load-reserve.
    saved &= ~(1u << RDI);
    if (store) { saved &= ~(1u << RSI); }
    e.saveRegisterFrame(saved);
    e.address(Width::QUAD, RSP, Address(RSP, -8));
    e.mov64(result, store ? reinterpret_cast<uintptr_t>(mmuStoreConditional) :
        reinterpret_cast<uintptr_t>(mmuLoadReserve));
    e.call(result);
    e.address(Width::QUAD, RSP, Address(RSP, 8));
    e.restoreRegisterFrame(saved);
    if (store) {
        GPR cr_reg = tc->mapGPRForReadAndWrite(CRn);
        Register cr = nativeRegister(cr_reg);
        // STWCX. replaces all of CR0. Reuse the now dead address register for SO.
        e.shiftLeft32(result, 29);
#if PPC_SO_PROPAGATION
        GPR xer = tc->mapGPRForRead(XERn);
        e.mov32(address, nativeRegister(xer));
        e.shiftRight32(address, 31);
        e.shiftLeft32(address, 28);
        e.arithmetic(Arithmetic::OR, Width::LONG, result, address);
#endif
        e.arithmeticImmediate(Arithmetic::AND, Width::LONG, cr, 0x0fffffff);
        e.arithmetic(Arithmetic::OR, Width::LONG, cr, result);
    } else {
        GPR dest_reg = tc->mapGPRForWrite(rd);
        e.swap32(result);
        e.mov32(nativeRegister(dest_reg), result);
    }
    if (store) { tc->freeARMRegister(value); }
    tc->freeARMRegister(address);
    tc->freeARMRegister(result);
    tc->advancePC(4);
    return 1;
}

int lwarx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return reservation(tc, opcode, false);
}

int stwcx_dot(PPCTranslatorContext* tc, uint32_t opcode)
{
    return reservation(tc, opcode, true);
}

// SysV returns the fault indicator in RAX and the native value in RDX.
// A load also writes the big-endian context, so the cached copy is clean.
struct MappedResult {
    uint64_t fault;
    uint64_t value;
};

template<typename T, bool Store>
static MappedResult mappedInteger(PPCState* state, uint32_t pc, uint32_t address, MappedOperands op)
{
    unsigned reg = op.reg;
    unsigned update = op.update;
    unsigned flags = op.flags;

    PPCDataAccess access;
    uint32_t fault = access.resolve<Store>(*state, pc, address, sizeof(T));
    if (fault) { return {fault, 0}; }

    bool reverse = flags & 1;
    uint32_t value = 0;
    T data = 0;
    if constexpr (Store) {
        data = BE32(state->GPR[reg]);
        if (!reverse && sizeof(T) == 2) { data = __builtin_bswap16(data); }
        if (!reverse && sizeof(T) == 4) { data = __builtin_bswap32(data); }
        access.transfer<T, true>(data);
    } else {
        access.transfer<T, false>(data);
        if (!reverse && sizeof(T) == 2) { data = __builtin_bswap16(data); }
        if (!reverse && sizeof(T) == 4) { data = __builtin_bswap32(data); }
        value = flags & 2 ? uint32_t(int32_t(int16_t(data))) : uint32_t(data);
        state->GPR[reg] = BE32(value);
    }

    if (update) { state->GPR[update] = BE32(address); }
    return {0, value};
}

template<bool Store>
static uint32_t mappedMultiple(PPCState* state, uint32_t pc, uint32_t address, MappedOperands op)
{
    unsigned first = op.reg;

    PPCDataAccess access;
    uint32_t fault = access.resolve<Store>(*state, pc, address, (32 - first) * 4);
    if (fault) { return fault; }

    for (unsigned i = first; i < 32; ++i) {
        access.transfer<uint32_t, Store>(state->GPR[i], (i - first) * 4);
    }
    return 0;
}

template<bool Store>
static uint32_t mappedFloat(PPCState* state, uint32_t pc, uint32_t address, MappedOperands op)
{
    unsigned reg = op.reg;
    unsigned update = op.update;
    unsigned format = op.flags;

    PPCDataAccess access;
    uint32_t fault = access.resolve<Store>(*state, pc, address, format ? 4 : 8);
    if (fault) { return fault; }

    if (!format) {
        access.transfer<uint64_t, Store>(state->FPR_u64[reg]);
    } else if (format == 2) {
        uint32_t value = BE32(uint32_t(BE64(state->FPR_u64[reg])));
        access.transfer<uint32_t, true>(value);
    } else if constexpr (Store) {
        uint64_t bits = BE64(state->FPR_u64[reg]);
        float single = float(__builtin_bit_cast(double, bits));
        uint32_t value = BE32(__builtin_bit_cast(uint32_t, single));
        access.transfer<uint32_t, true>(value);
    } else {
        uint32_t value;
        access.transfer<uint32_t, false>(value);
        double extended = double(__builtin_bit_cast(float, BE32(value)));
        state->FPR_u64[reg] = BE64(__builtin_bit_cast(uint64_t, extended));
    }
    if (update) { state->GPR[update] = BE32(address); }
    return 0;
}

template<bool Store>
static int mappedTransfer(PPCTranslatorContext* tc, uint32_t opcode, Width width, bool indexed, bool update,
                          bool reverse, bool sign)
{
    auto target = width == Width::BYTE ? mappedInteger<uint8_t, Store> :
                  width == Width::WORD ? mappedInteger<uint16_t, Store> : mappedInteger<uint32_t, Store>;
    int count = emitMapped<true>(tc, opcode, indexed, update, target, reverse | (sign << 1));
    if constexpr (!Store) {
        // Bind only after generating the fault exit with the old rD.
        tc->bindResult((opcode >> 21) & 31, RDX);
    }
    return count;
}

static int loadIndexed(PPCTranslatorContext* tc, uint32_t opcode, Width width,
    bool sign_extend, bool reverse, bool update)
{
    unsigned rd = (opcode >> 21) & 31;
    unsigned ra = (opcode >> 16) & 31;
    unsigned rb = (opcode >> 11) & 31;
    if ((opcode & 1) || (update && (ra == 0 || ra == rd))) { return -1; }
    if (tc->data_relocated) {
        return mappedTransfer<false>(tc, opcode, width, true, update, reverse, sign_extend);
    }
    Register index = nativeRegister(tc->mapGPRForRead(rb));
    Register base = ra ? nativeRegister(update ? tc->mapGPRForReadAndWrite(ra) : tc->mapGPRForRead(ra)) : NO_REGISTER;
    Register dest = nativeRegister(tc->mapGPRForWrite(rd));
    auto& e = tc->native();
    Address address(index);
    GPR offset;

    if (ra) {
        offset = GPR::allocate();
        Register temp = nativeRegister(offset);

        if (update && rd == rb) {
            // The load overwrites the index. Save the 32-bit effective
            // address and commit it to rA only after the load succeeds.
            e.address(Width::LONG, temp, Address(base, index, 0));
            address = Address(temp);
        } else {
            e.extend(Width::LONG, Width::QUAD, temp, index, true);
            address = Address(base, temp, 0);
        }
    }

    e.load(width, dest, address);
    if (!reverse && width != Width::BYTE) {
        e.swap32(dest);
        if (width == Width::WORD) { e.shift(sign_extend ? Shift::SAR : Shift::SHR, Width::LONG, dest, 16); }
    }

    if (update) {
        if (rd == rb) {
            e.mov32(base, nativeRegister(offset));
        } else {
            e.address(Width::LONG, base, Address(base, index, 0));
        }
    }

    tc->advancePC(4);
    return 1;
}

// Keep the source in native byte order, including when it is also rA
// in an update store. Reverse-order stores already match the host.
static void storeInteger(PPCTranslatorContext* tc, Width width, Register source, const Address& address)
{
    auto& e = tc->native();
    if (width == Width::BYTE) {
        e.store(width, source, address);
    } else if (tc->useMovbe()) {
        if (width == Width::WORD) {
            e.storeBE16(source, address);
        } else {
            e.storeBE32(source, address);
        }
    } else {
        GPR temporary = GPR::allocate();
        Register value = nativeRegister(temporary);
        e.mov32(value, source);
        if (width == Width::WORD) {
            e.shift(Shift::ROR, Width::WORD, value, 8);
        } else {
            e.swap32(value);
        }
        e.store(width, value, address);
    }
}

static int storeIndexed(PPCTranslatorContext* tc, uint32_t opcode, Width width, bool reverse, bool update)
{
    unsigned rs = (opcode >> 21) & 31;
    unsigned ra = (opcode >> 16) & 31;
    unsigned rb = (opcode >> 11) & 31;
    // Unlike loads, update stores may store the old base before replacing it.
    if ((opcode & 1) || (update && ra == 0)) { return -1; }
    if (tc->data_relocated) {
        return mappedTransfer<true>(tc, opcode, width, true, update, reverse, false);
    }
    Register source = nativeRegister(tc->mapGPRForRead(rs));
    Register index = nativeRegister(tc->mapGPRForRead(rb));
    Register base = ra ? nativeRegister(update ? tc->mapGPRForReadAndWrite(ra) : tc->mapGPRForRead(ra)) : NO_REGISTER;
    GPR offset;
    if (ra) {
        offset = GPR::allocate();
        Register signed_index = nativeRegister(offset);
        tc->native().extend(Width::LONG, Width::QUAD, signed_index, index, true);
    }
    Address address = ra ? Address(base, nativeRegister(offset), 0) : Address(index);
    auto& e = tc->native();
    if (reverse) {
        e.store(width, source, address);
    } else {
        storeInteger(tc, width, source, address);
    }

    if (update) { e.address(Width::LONG, base, Address(base, index, 0)); }
    tc->advancePC(4);
    return 1;
}

int lbzx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadIndexed(tc, opcode, Width::BYTE, false, false, false);
}

int lhax(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadIndexed(tc, opcode, Width::WORD, true, false, false);
}

int lhzx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadIndexed(tc, opcode, Width::WORD, false, false, false);
}

int lwzx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadIndexed(tc, opcode, Width::LONG, false, false, false);
}

int lhbrx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadIndexed(tc, opcode, Width::WORD, false, true, false);
}

int lwbrx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadIndexed(tc, opcode, Width::LONG, false, true, false);
}

int lbzux(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadIndexed(tc, opcode, Width::BYTE, false, false, true);
}

int lhaux(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadIndexed(tc, opcode, Width::WORD, true, false, true);
}

int lhzux(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadIndexed(tc, opcode, Width::WORD, false, false, true);
}

int lwzux(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadIndexed(tc, opcode, Width::LONG, false, false, true);
}

int stbx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeIndexed(tc, opcode, Width::BYTE, false, false);
}

int sthx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeIndexed(tc, opcode, Width::WORD, false, false);
}

int stwx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeIndexed(tc, opcode, Width::LONG, false, false);
}

int sthbrx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeIndexed(tc, opcode, Width::WORD, true, false);
}

int stwbrx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeIndexed(tc, opcode, Width::LONG, true, false);
}

int stbux(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeIndexed(tc, opcode, Width::BYTE, false, true);
}

int sthux(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeIndexed(tc, opcode, Width::WORD, false, true);
}

int stwux(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeIndexed(tc, opcode, Width::LONG, false, true);
}

static Register addressRegister(GPR& temporary)
{
    if (!temporary.isValid()) { temporary = GPR::allocate(); }
    return nativeRegister(temporary);
}

static Address displacementAddress(PPCTranslatorContext* tc, Register base, int16_t displacement, GPR& temporary)
{
    if (base == NO_REGISTER) {
        if (displacement >= 0) { return Address(NO_REGISTER, displacement); }
        Register address = addressRegister(temporary);
        tc->native().mov32(address, uint32_t(int32_t(displacement)));
        return Address(address);
    }
    return Address(base, displacement);
}

static int loadDisplacement(PPCTranslatorContext* tc, uint32_t opcode, Width width, bool sign_extend)
{
    if (tc->data_relocated) {
        return mappedTransfer<false>(tc, opcode, width, false, false, false, sign_extend);
    }
    unsigned rd = (opcode >> 21) & 31;
    unsigned ra = (opcode >> 16) & 31;
    Register base = ra ? nativeRegister(tc->mapGPRForRead(ra)) : NO_REGISTER;
    Register dest = nativeRegister(tc->mapGPRForWrite(rd));
    GPR temporary;
    Address address = displacementAddress(tc, base, int16_t(opcode), temporary);
    auto& e = tc->native();
    e.load(width, dest, address);
    if (width != Width::BYTE) {
        e.swap32(dest);
        if (width == Width::WORD) { e.shift(sign_extend ? Shift::SAR : Shift::SHR, Width::LONG, dest, 16); }
    }
    tc->advancePC(4);
    return 1;
}

static int storeDisplacement(PPCTranslatorContext* tc, uint32_t opcode, Width width)
{
    if (tc->data_relocated) {
        return mappedTransfer<true>(tc, opcode, width, false, false, false, false);
    }
    unsigned rs = (opcode >> 21) & 31;
    unsigned ra = (opcode >> 16) & 31;
    Register source = nativeRegister(tc->mapGPRForRead(rs));
    Register base = ra ? nativeRegister(tc->mapGPRForRead(ra)) : NO_REGISTER;
    GPR temporary;
    Address address = displacementAddress(tc, base, int16_t(opcode), temporary);
    storeInteger(tc, width, source, address);
    tc->advancePC(4);
    return 1;
}

int lbz(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadDisplacement(tc, opcode, Width::BYTE, false);
}

int lhz(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadDisplacement(tc, opcode, Width::WORD, false);
}

int lha(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadDisplacement(tc, opcode, Width::WORD, true);
}

int lwz(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadDisplacement(tc, opcode, Width::LONG, false);
}

int stb(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeDisplacement(tc, opcode, Width::BYTE);
}

int sth(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeDisplacement(tc, opcode, Width::WORD);
}

int stw(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeDisplacement(tc, opcode, Width::LONG);
}

static int loadDisplacementUpdate(PPCTranslatorContext* tc, uint32_t opcode, Width width, bool sign_extend)
{
    unsigned rd = (opcode >> 21) & 31;
    unsigned ra = (opcode >> 16) & 31;
    int16_t displacement = opcode;
    if (ra == 0 || ra == rd) { return -1; }
    if (tc->data_relocated) {
        return mappedTransfer<false>(tc, opcode, width, false, true, false, sign_extend);
    }

    Register base = nativeRegister(tc->mapGPRForReadAndWrite(ra));
    Register dest = nativeRegister(tc->mapGPRForWrite(rd));
    bool preindex = displacement >= -256 && displacement <= 255;
    GPR address_reg;
    Address address = displacementAddress(tc, base, displacement, address_reg);
    auto& e = tc->native();
    e.load(width, dest, address);
    if (width != Width::BYTE) {
        e.swap32(dest);
        if (width == Width::WORD) { e.shift(sign_extend ? Shift::SAR : Shift::SHR, Width::LONG, dest, 16); }
    }
    // Preindexed writeback retains the full address; the original fallback adds in 32 bits.
    if (displacement) { e.address(preindex ? Width::QUAD : Width::LONG, base, Address(base, displacement)); }
    tc->advancePC(4);
    return 1;
}

static int storeDisplacementUpdate(PPCTranslatorContext* tc, uint32_t opcode, Width width)
{
    unsigned rs = (opcode >> 21) & 31;
    unsigned ra = (opcode >> 16) & 31;
    int16_t displacement = opcode;
    if (!ra) { return -1; }
    if (tc->data_relocated) {
        return mappedTransfer<true>(tc, opcode, width, false, true, false, false);
    }
    Register source = nativeRegister(tc->mapGPRForRead(rs));
    Register base = nativeRegister(tc->mapGPRForReadAndWrite(ra));
    GPR address_reg;
    Address address = displacementAddress(tc, base, displacement, address_reg);
    auto& e = tc->native();
    storeInteger(tc, width, source, address);
    bool preindex = displacement >= -256 && displacement <= 255;
    if (displacement) { e.address(preindex ? Width::QUAD : Width::LONG, base, Address(base, displacement)); }
    tc->advancePC(4);
    return 1;
}

int lbzu(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadDisplacementUpdate(tc, opcode, Width::BYTE, false);
}

int lhau(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadDisplacementUpdate(tc, opcode, Width::WORD, true);
}

int lhzu(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadDisplacementUpdate(tc, opcode, Width::WORD, false);
}

int lwzu(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadDisplacementUpdate(tc, opcode, Width::LONG, false);
}

int stbu(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeDisplacementUpdate(tc, opcode, Width::BYTE);
}

int sthu(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeDisplacementUpdate(tc, opcode, Width::WORD);
}

int stwu(PPCTranslatorContext* tc, uint32_t opcode)
{
    return storeDisplacementUpdate(tc, opcode, Width::LONG);
}

static Address doubleAddress(PPCTranslatorContext* tc, Register base, int16_t displacement, GPR& temporary)
{
    if (base == NO_REGISTER) { return displacementAddress(tc, base, displacement, temporary); }
    if ((displacement >= -256 && displacement <= 255) ||
        (displacement >= 0 && displacement <= 0x3ffc && !(displacement & 7))) {
        return Address(base, displacement);
    }
    // Unlike the integer path, the original fallback computes a 32-bit sum
    // before accessing memory. LEA performs that calculation without flags.
    Register address = addressRegister(temporary);
    tc->native().address(Width::LONG, address, Address(base, displacement));
    return Address(address);
}

int lfd(PPCTranslatorContext* tc, uint32_t opcode)
{
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    if (tc->data_relocated) {
        return emitMapped(tc, opcode, false, false, mappedFloat<false>, 0);
    }
    unsigned ra = (opcode >> 16) & 31;
    Register base = ra ? nativeRegister(tc->mapGPRForRead(ra)) : NO_REGISTER;
    VectorRegister dest = static_cast<VectorRegister>(tc->mapFPRForWrite((opcode >> 21) & 31).get());
    GPR temporary = GPR::allocate();
    Register bits = nativeRegister(temporary);
    Address address = doubleAddress(tc, base, int16_t(opcode), temporary);
    auto& e = tc->native();
    e.load(Width::QUAD, bits, address);
    e.swap64(bits);
    e.integerToVector(Width::QUAD, dest, bits);
    tc->advancePC(4);
    return 1;
}

int lfs(PPCTranslatorContext* tc, uint32_t opcode)
{
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    if (tc->data_relocated) {
        return emitMapped(tc, opcode, false, false, mappedFloat<false>, 1);
    }
    unsigned ra = (opcode >> 16) & 31;
    Register base = ra ? nativeRegister(tc->mapGPRForRead(ra)) : NO_REGISTER;
    VectorRegister dest = static_cast<VectorRegister>(tc->mapFPRForWrite((opcode >> 21) & 31).get());
    GPR temporary = GPR::allocate();
    Register bits = nativeRegister(temporary);
    Address address = doubleAddress(tc, base, int16_t(opcode), temporary);
    auto& e = tc->native();
    e.load(Width::LONG, bits, address);
    e.swap32(bits);
    e.integerToVector(Width::LONG, dest, bits);
    e.convertScalar(Precision::SINGLE, Precision::DOUBLE, dest, dest, dest);
    tc->advancePC(4);
    return 1;
}

int stfd(PPCTranslatorContext* tc, uint32_t opcode)
{
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    if (tc->data_relocated) {
        return emitMapped(tc, opcode, false, false, mappedFloat<true>, 0);
    }
    VectorRegister source = static_cast<VectorRegister>(tc->mapFPRForRead((opcode >> 21) & 31).get());
    unsigned ra = (opcode >> 16) & 31;
    Register base = ra ? nativeRegister(tc->mapGPRForRead(ra)) : NO_REGISTER;
    GPR address_reg;
    Address address = doubleAddress(tc, base, int16_t(opcode), address_reg);
    GPR temporary = GPR::allocate();
    Register bits = nativeRegister(temporary);
    auto& e = tc->native();
    e.vectorToInteger(Width::QUAD, bits, source);
    e.swap64(bits);
    e.store(Width::QUAD, bits, address);
    tc->advancePC(4);
    return 1;
}

int stfs(PPCTranslatorContext* tc, uint32_t opcode)
{
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    if (tc->data_relocated) {
        return emitMapped(tc, opcode, false, false, mappedFloat<true>, 1);
    }
    VectorRegister source = static_cast<VectorRegister>(tc->mapFPRForRead((opcode >> 21) & 31).get());
    unsigned ra = (opcode >> 16) & 31;
    Register base = ra ? nativeRegister(tc->mapGPRForRead(ra)) : NO_REGISTER;
    GPR address_reg;
    int16_t displacement = opcode;
    Address address = ra && displacement >= 0 && displacement <= 0x3ffc && !(displacement & 3)
        ? Address(base, displacement) : doubleAddress(tc, base, displacement, address_reg);
    FPR temporary = FPR::allocate();
    VectorRegister single = static_cast<VectorRegister>(temporary.get());
    GPR bits_reg = GPR::allocate();
    Register bits = nativeRegister(bits_reg);
    auto& e = tc->native();
    e.convertScalar(Precision::DOUBLE, Precision::SINGLE, single, source, source);
    e.vectorToInteger(Width::LONG, bits, single);
    e.swap32(bits);
    e.store(Width::LONG, bits, address);
    tc->advancePC(4);
    return 1;
}

static int loadStoreMultiple(PPCTranslatorContext* tc, uint32_t opcode, bool store)
{
    unsigned first = (opcode >> 21) & 31;
    unsigned ra = (opcode >> 16) & 31;
    if (!store && ra && ra >= first) { return -1; }
    if (tc->data_relocated) {
        return emitMapped(tc, opcode, false, false, store ? mappedMultiple<true> : mappedMultiple<false>, 0);
    }

    auto& e = tc->native();
    GPR address_reg = GPR::allocate();
    Register address = nativeRegister(address_reg);
    GPR temporary = store ? GPR::allocate() : GPR();
    if (ra) {
        Register base = nativeRegister(tc->mapGPRForRead(ra));
        e.address(Width::LONG, address, Address(base, int16_t(opcode)));
    } else {
        e.mov32(address, uint32_t(int32_t(int16_t(opcode))));
    }

    for (unsigned reg = first; reg < 32; ++reg) {
        int offset = (reg - first) * 4;
        if (store) {
            Register bits = nativeRegister(temporary);
            e.mov32(bits, nativeRegister(tc->mapGPRForRead(reg)));
            e.swap32(bits);
            e.store32(bits, address, offset);
        } else {
            Register dest = nativeRegister(tc->mapGPRForWrite(reg));
            e.load32(dest, address, offset);
            e.swap32(dest);
        }
        // Each word is independent once its address has been calculated.
        tc->endInstruction();
    }
    tc->advancePC(4);
    return 1;
}

int lmw(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadStoreMultiple(tc, opcode, false);
}

int stmw(PPCTranslatorContext* tc, uint32_t opcode)
{
    return loadStoreMultiple(tc, opcode, true);
}

template<bool Store>
static uint32_t mappedString(PPCState* state, uint32_t pc, uint32_t address, MappedOperands op)
{
    PPCDataAccess access;
    unsigned count = op.flags ? op.flags : (BE32(state->XER) & 127);
    if (!count) {
        return 0;
    }

    uint32_t fault = access.resolve<Store>(*state, pc, address, count);
    if (fault) { return fault; }

    for (unsigned i = 0; i < count; ++i) {
        uint32_t& word = state->GPR[(op.reg + i / 4) & 31];
        if (!Store && !(i & 3)) { word = 0; }
        access.transfer<uint8_t, Store>(reinterpret_cast<uint8_t*>(&word)[i & 3], i);
    }
    return 0;
}

static int stringImmediate(PPCTranslatorContext* tc, uint32_t opcode, bool store)
{
    unsigned first = (opcode >> 21) & 31;
    unsigned ra = (opcode >> 16) & 31;
    unsigned count = (opcode >> 11) & 31;
    if (!count) { count = 32; }

    // A zero base field does not read r0.
    if ((opcode & 1) || (!store && ra && ((ra - first) & 31) < (count + 3) / 4)) {
        return -1;
    }

    if (tc->data_relocated) {
        return emitMapped(tc, opcode & 0xffff0000u, false, false,
            store ? mappedString<true> : mappedString<false>, count);
    }

    auto& e = tc->native();
    GPR temporary = store ? GPR::allocate() : GPR();
    for (unsigned offset = 0; offset < count; offset += 4) {
        unsigned reg = (first + offset / 4) & 31;
        unsigned bytes = count - offset < 4 ? count - offset : 4;
        Register base = ra ? nativeRegister(tc->mapGPRForRead(ra)) : NO_REGISTER;
        Register value = store ? nativeRegister(temporary) : nativeRegister(tc->mapGPRForWrite(reg));
        if (store) {
            e.mov32(value, nativeRegister(tc->mapGPRForRead(reg)));
            e.swap32(value);
        }

        // Transfer in address order, including across a 32-bit address
        // wrap. A short last word must not touch the following byte.
        for (unsigned i = 0; i < bytes; ++i) {
            Address address(base, offset + i);
            address.address32 = true;
            if (store) {
                if (i) { e.shift(Shift::SHR, Width::LONG, value, 8); }
                e.store(Width::BYTE, value, address);
            } else if (i == 0) {
                e.load(Width::BYTE, value, address);
            } else {
                e.shift(Shift::SHL, Width::LONG, value, 8);
                e.loadPartial(Width::BYTE, value, address);
            }
        }
        if (!store && bytes < 4) {
            e.shift(Shift::SHL, Width::LONG, value, (4 - bytes) * 8);
        }
        tc->endInstruction();
    }
    tc->advancePC(4);
    return 1;
}

static int stringIndexed(PPCTranslatorContext* tc, uint32_t opcode, bool store)
{
    unsigned first = (opcode >> 21) & 31;
    unsigned ra = (opcode >> 16) & 31;
    unsigned rb = (opcode >> 11) & 31;

    if ((opcode & 1) || (!store && ((ra && ra == first) || rb == first))) {
        return -1;
    }

    // XER selects a variable number of GPRs, including wraparound at r31.
    return emitMapped(tc, opcode, true, false, store ? mappedString<true> : mappedString<false>, 0);
}

int lswx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return stringIndexed(tc, opcode, false);
}

int stswx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return stringIndexed(tc, opcode, true);
}

int lswi(PPCTranslatorContext* tc, uint32_t opcode)
{
    return stringImmediate(tc, opcode, false);
}

int stswi(PPCTranslatorContext* tc, uint32_t opcode)
{
    return stringImmediate(tc, opcode, true);
}

static int transferFPR(PPCTranslatorContext* tc, uint32_t opcode, bool indexed, bool update,
    bool store, bool single)
{
    unsigned ra = (opcode >> 16) & 31;
    unsigned fr = (opcode >> 21) & 31;
    if (update && !ra) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    if (tc->data_relocated) {
        return emitMapped(tc, opcode, indexed, update, store ? mappedFloat<true> : mappedFloat<false>, single);
    }

    auto& e = tc->native();
    GPR base_reg = !ra ? GPR() : update ? tc->mapGPRForReadAndWrite(ra) : tc->mapGPRForRead(ra);
    Register base = nativeRegister(base_reg);
    Address address(base);
    if (indexed) {
        Register index = nativeRegister(tc->mapGPRForRead((opcode >> 11) & 31));
        address = ra ? Address(base, index, 0) : Address(index);
    } else {
        address.displacement = int16_t(opcode);
    }

    // Keep the original base live across the faultable access, even if rA == rB.
    address.address32 = true;
    GPR bits_reg = GPR::allocate();
    Register bits = nativeRegister(bits_reg);
    Width width = single ? Width::LONG : Width::QUAD;
    if (store) {
        VectorRegister source = static_cast<VectorRegister>(tc->mapFPRForRead(fr).get());
        FPR rounded;
        if (single) {
            rounded = FPR::allocate();
            auto value = static_cast<VectorRegister>(rounded.get());
            e.convertScalar(Precision::DOUBLE, Precision::SINGLE, value, source, source);
            source = value;
        }
        e.vectorToInteger(width, bits, source);
        if (single) { e.swap32(bits); } else { e.swap64(bits); }
        e.store(width, bits, address);
    } else {
        VectorRegister dest = static_cast<VectorRegister>(tc->mapFPRForWrite(fr).get());
        e.load(width, bits, address);
        if (single) { e.swap32(bits); } else { e.swap64(bits); }
        e.integerToVector(width, dest, bits);
        if (single) { e.convertScalar(Precision::SINGLE, Precision::DOUBLE, dest, dest, dest); }
    }

    if (update && (indexed || address.displacement)) {
        // A 32-bit LEA destination already truncates the sum.
        address.address32 = false;
        e.address(Width::LONG, base, address);
    }
    tc->advancePC(4);
    return 1;
}

int lfsu(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, false, true, false, true);
}

int lfdu(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, false, true, false, false);
}

int stfsu(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, false, true, true, true);
}

int stfdu(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, false, true, true, false);
}

int lfsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, true, false, false, true);
}

int lfsux(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, true, true, false, true);
}

int lfdx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, true, false, false, false);
}

int lfdux(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, true, true, false, false);
}

int stfsx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, true, false, true, true);
}

int stfsux(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, true, true, true, true);
}

int stfdx(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, true, false, true, false);
}

int stfdux(PPCTranslatorContext* tc, uint32_t opcode)
{
    return transferFPR(tc, opcode, true, true, true, false);
}

int stfiwx(PPCTranslatorContext* tc, uint32_t opcode)
{
    if (opcode & 1) { return -1; }
    MSRCheck fc(tc, MSRCheck::FloatingPoint);
    if (tc->data_relocated) {
        return emitMapped(tc, opcode, true, false, mappedFloat<true>, 2);
    }
    VectorRegister source = static_cast<VectorRegister>(tc->mapFPRForRead((opcode >> 21) & 31).get());
    Register index = nativeRegister(tc->mapGPRForRead((opcode >> 11) & 31));
    unsigned ra = (opcode >> 16) & 31;
    Register base = ra ? nativeRegister(tc->mapGPRForRead(ra)) : NO_REGISTER;
    GPR temporary = GPR::allocate();
    Register bits = nativeRegister(temporary);
    auto& e = tc->native();
    e.vectorToInteger(Width::LONG, bits, source);
    e.swap32(bits);
    e.store(Width::LONG, bits, ra ? Address(base, index, 0) : Address(index));
    tc->advancePC(4);
    return 1;
}

} // namespace Emu68::PPC::Emit
