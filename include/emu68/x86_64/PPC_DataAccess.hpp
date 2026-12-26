// SPDX-License-Identifier: MPL-2.0
#pragma once

#include <emu68/x86_64/PPC_MMU.hpp>

namespace Emu68::PPC {

// Resolve the whole operand before changing the destination or writing data.
// Adjacent effective pages need not have adjacent physical backing.
class PPCDataAccess {
    uint32_t first;
    uint32_t second = 0;
    unsigned split;

    __attribute__((noinline)) uint32_t resolveTail(PPCState& state, uint32_t pc, uint32_t next,
                                                   PowerPCMMU::Access kind)
    {
        using MMU = PowerPCMMU;
        auto tail = MMU::translate(state, kind, next);
        if (tail.fault != MMU::Fault::None) {
            return MMU::storageException(state, kind, tail.fault, pc, next);
        }

        second = tail.physical;
        return 0;
    }

public:
    template<bool Store>
    __attribute__((always_inline)) uint32_t resolve(PPCState& state, uint32_t pc, uint32_t ea, unsigned bytes)
    {
        using MMU = PowerPCMMU;
        constexpr auto kind = Store ? MMU::Access::Store : MMU::Access::Load;
        auto page = MMU::translate(state, kind, ea);
        if (page.fault != MMU::Fault::None) {
            return MMU::storageException(state, kind, page.fault, pc, ea);
        }

        first = page.physical;
        split = TranslationLookasideBuffer::bytesRemaining(ea);
        if (__builtin_expect(bytes > split, false)) {
            return resolveTail(state, pc, ea + split, kind);
        }
        return 0;
    }

    template<typename T, bool Store>
    void transfer(T& data, unsigned offset = 0) const
    {
        if (offset >= split || offset + sizeof(T) <= split) {
            uint32_t address = offset >= split ? second + offset - split : first + offset;
            auto* p = reinterpret_cast<void*>(uintptr_t(address));
            if constexpr (Store) { __builtin_memcpy(p, &data, sizeof(T)); }
            else { __builtin_memcpy(&data, p, sizeof(T)); }
            return;
        }

        auto* raw = reinterpret_cast<uint8_t*>(&data);
        for (unsigned i = 0; i < sizeof(T); i++) {
            uint32_t index = offset + i;
            uint32_t address = index < split ? first + index : second + index - split;
            auto* p = reinterpret_cast<uint8_t*>(uintptr_t(address));
            if constexpr (Store) { *p = raw[i]; }
            else { raw[i] = *p; }
        }
    }
};

namespace Emit {

// A single SysV integer argument carries the instruction's constant operands.
struct MappedOperands {
    uint8_t reg;
    uint8_t update;
    uint8_t flags;
    uint8_t reserved;
};

using MappedAccess = uint32_t (*)(PPCState*, uint32_t, uint32_t, MappedOperands);

inline int emitMapped(PPCTranslatorContext* tc, uint32_t opcode, bool indexed, bool update, MappedAccess target, unsigned flags)
{
    using namespace Emu68::X86_64;

    tc->flushAllGPRs();
    tc->flushAllFPRs();
    tc->flushPC();

    auto& e = tc->native();
    unsigned ra = (opcode >> 16) & 31;
    auto read = [&](Register dest, unsigned reg) {
        e.load32(dest, PPCTranslatorContext::NATIVE_CTX, offsetof(PPCState, GPR) + reg * 4);
        e.swap32(dest);
    };
    if (indexed) {
        unsigned rb = (opcode >> 11) & 31;
        read(RDX, rb);
        if (ra == rb && ra) {
            e.arithmetic(Arithmetic::ADD, Width::LONG, RDX, RDX);
        } else if (ra) {
            read(RCX, ra);
            e.arithmetic(Arithmetic::ADD, Width::LONG, RDX, RCX);
        }
    } else if (ra) {
        read(RDX, ra);
        int16_t displacement = int16_t(opcode);
        if (displacement) {
            e.arithmeticImmediate(Arithmetic::ADD, Width::LONG, RDX, displacement);
        }
    } else {
        e.mov32(RDX, uint32_t(int32_t(int16_t(opcode))));
    }

    e.mov64(RDI, PPCTranslatorContext::NATIVE_CTX);
    e.mov32(RSI, PPCTranslatorContext::NATIVE_PC);
    MappedOperands operands = {
        uint8_t((opcode >> 21) & 31), uint8_t(update ? ra : 0), uint8_t(flags), 0
    };
    e.mov32(RCX, __builtin_bit_cast(uint32_t, operands));
    e.address(Width::QUAD, RSP, Address(RSP, -8));
    e.mov64(RAX, reinterpret_cast<uintptr_t>(target));
    e.call(RAX);
    e.address(Width::QUAD, RSP, Address(RSP, 8));

    e.arithmeticImmediate(Arithmetic::CMP, Width::LONG, RAX, 0);
    auto success = e.jump(EQUAL);
    e.mov32(PPCTranslatorContext::NATIVE_PC, RAX);
    tc->emitLocalExit(0);
    e.bind(success, e.size());
    tc->advancePC(4);
    return 1;
}

} // namespace Emit
} // namespace Emu68::PPC
