/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "PPC.h"
#include "support.h"

namespace Emu68::PPC {

// 32-bit PowerPC OEA, chapters 6 and 7. The 750 maintains separate instruction
// and data translation caches and records references even on a PP violation.
class PowerPCMMU {
public:
    enum class Access { Fetch, Load, Store };

    enum class Fault : uint32_t {
        None = 0,
        Page = 0x40000000,
        NoExecute = 0x10000000,
        Protection = 0x08000000,
        DirectStore = 0x04000000
    };

    struct Translation {
        uint32_t physical;
        uint32_t wimg;
        Fault fault;
    };

private:
    static constexpr uint32_t REFERENCED = 0x100;
    static constexpr uint32_t CHANGED = 0x80;
    static constexpr uint32_t WIMG = 0x78;
    static constexpr uint32_t GUARDED = 0x08;

    // BAT protection is equivalent to page protection with the key set.
    static Fault protection(Access access, uint32_t entry, bool key)
    {
        if (access == Access::Fetch && (entry & GUARDED)) {
            return Fault::NoExecute;
        }

        unsigned pp = entry & 3;
        if (key && !pp) {
            return Fault::Protection;
        }
        if (access == Access::Store && (key ? pp != 2 : pp == 3)) {
            return Fault::Protection;
        }
        return Fault::None;
    }

    static Translation page(uint32_t address, uint32_t entry, Fault fault)
    {
        return { (entry & 0xfffff000) | (address & 0xfff), entry & WIMG, fault };
    }

    // Resolve a group using guest physical memory, never through MSR[DR].
    // The caller supplies access to eight aligned, big-endian PTEs.
    template<typename MapGroup>
    static __attribute__((noinline)) Translation walk(PPCState& ctx, Access access, uint32_t address, uint32_t vsid, bool key,
                            MapGroup mapGroup)
    {
        uint32_t sdr1 = BE32(ctx.SDR1);
        uint32_t mask = ((sdr1 & 0x1ff) << 10) | 0x3ff;
        uint32_t hash = vsid ^ ((address >> 12) & 0xffff);
        uint32_t tag = 0x80000000 | (vsid << 7) | ((address >> 22) & 0x3f);

        for (unsigned secondary = 0; secondary < 2; ++secondary) {
            uint32_t base = (sdr1 & 0xffff0000) | ((hash & mask) << 6);
            uint64_t* group = mapGroup(base);

            for (unsigned i = 0; i < 8; ++i) {
                uint64_t pair = __atomic_load_n(group + i, __ATOMIC_ACQUIRE);
                while (BE32(uint32_t(pair)) == tag) {
                    uint32_t entry = BE32(uint32_t(pair >> 32));
                    Fault fault = protection(access, entry, key);
                    if (fault == Fault::NoExecute) {
                        return { 0, 0, fault };
                    }

                    uint32_t bits = REFERENCED;
                    if (access == Access::Store && fault == Fault::None) {
                        bits |= CHANGED;
                    }

                    // Recheck both halves if another processor replaced the
                    // mapping while we were setting the reference/change bits.
                    if ((entry & bits) != bits) {
                        uint64_t updated = pair | (uint64_t(BE32(bits)) << 32);
                        if (!__atomic_compare_exchange_n(group + i, &pair, updated, false,
                                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                            continue;
                        }
                        entry |= bits;
                    }

                    ctx.tlb.insert(access == Access::Fetch, vsid, address, entry);
                    return page(address, entry, fault);
                }
            }

            hash = ~hash;
            tag |= 0x40;
        }
        return { 0, 0, Fault::Page };
    }

public:
    template<typename MapGroup>
    static __attribute__((always_inline)) Translation translate(PPCState& ctx, Access access, uint32_t address, MapGroup mapGroup)
    {
        bool fetch = access == Access::Fetch;
        uint32_t msr = BE32(ctx.MSR);
        if (!(msr & (fetch ? MSR_IR : MSR_DR))) {
            // Real mode uses coherent, guarded memory on the 750. The
            // guarded-fetch restriction only applies with relocation on.
            return { address, 0x18, Fault::None };
        }

        bool user = msr & MSR_PR;
        const uint32_t* bat = fetch ? ctx.IBAT : ctx.DBAT;
        // Even a maximum-size BAT cannot cross a 256 MiB segment.
        // Test the segment and validity in guest byte order before decoding BL.
        uint32_t valid = user ? 1 : 2;
        uint32_t tag = BE32((address & 0xf0000000) | valid);
        uint32_t match = BE32(0xf0000000 | valid);
#pragma GCC unroll 4
        for (unsigned i = 0; i < 8; i += 2) {
            if ((bat[i] & match) != tag) {
                continue;
            }

            uint32_t upper = BE32(bat[i]);
            uint32_t mask = 0xfffe0000 & ~((upper & 0x1ffc) << 15);
            if (!((upper ^ address) & mask)) {
                uint32_t lower = BE32(bat[i + 1]);
                return { (lower & mask) | (address & ~mask), lower & WIMG, protection(access, lower, true) };
            }
        }

        uint32_t segment = BE32(ctx.SR[address >> 28]);
        if (fetch && (segment & 0x90000000)) {
            return { 0, 0, Fault::NoExecute };
        }
        if (segment & 0x80000000) {
            return { 0, 0, Fault::DirectStore };
        }

        uint32_t vsid = segment & 0x00ffffff;
        bool key = segment & (user ? 0x20000000 : 0x40000000);
        if (auto* hit = ctx.tlb.lookup(fetch, vsid, address)) {
            Fault fault = protection(access, hit->pte, key);
            // A first permitted write to a clean page must find the PTE
            // again to set C in physical memory before the store executes.
            if (fault != Fault::None || access != Access::Store || (hit->pte & CHANGED)) {
                return page(address, hit->pte, fault);
            }
        }
        return walk(ctx, access, address, vsid, key, mapGroup);
    }

    static __attribute__((always_inline)) Translation translate(PPCState& ctx, Access access, uint32_t address)
    {
        return translate(ctx, access, address, [](uint32_t group) {
            return reinterpret_cast<uint64_t*>(uintptr_t(group));
        });
    }

    static __attribute__((noinline)) uint32_t storageException(PPCState& ctx, Access access, Fault fault, uint32_t pc, uint32_t address)
    {
        bool fetch = access == Access::Fetch;
        uint32_t msr = BE32(ctx.MSR);
        uint32_t saved = msr & 0x87c0ffff;
        if (fetch) {
            saved |= uint32_t(fault);
        } else {
            ctx.DAR = BE32(address);
            ctx.DSISR = BE32(uint32_t(fault) | (access == Access::Store ? 0x02000000 : 0));
        }

        ctx.SRR0 = BE32(fetch ? address : pc);
        ctx.SRR1 = BE32(saved);
        ctx.MSR = BE32((msr & (MSR_IP | MSR_ILE | MSR_ME)) | ((msr & MSR_ILE) ? MSR_LE : 0));
        return ((msr & MSR_IP) ? 0xfff00000 : 0) | (fetch ? 0x400 : 0x300);
    }
};

} // namespace Emu68::PPC
