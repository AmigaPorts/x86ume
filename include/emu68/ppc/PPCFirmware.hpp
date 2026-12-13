/*
    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <cstddef>
#include <cstdint>

#include "mmu.h"
#include "support.h"

namespace Emu68::PPC {

constexpr uint32_t PPC_ROM_BASE = 0xfff00000;
constexpr uint32_t PPC_VECTOR_SIZE = 0x2000;
extern unsigned int ppc_rom_img_len;

inline bool isFirmwareROM(uint32_t low, uint32_t high)
{
    // The entire translated range must be immutable. The exclusive end can wrap.
    return low >= PPC_ROM_BASE + PPC_VECTOR_SIZE && high > low &&
        high - PPC_ROM_BASE <= ppc_rom_img_len;
}

template<size_t Size>
inline void mapPPCFirmware(const uint8_t (&image)[Size])
{
    static_assert(Size > PPC_VECTOR_SIZE && Size % 4096 == 0);
    constexpr uint32_t attributes = MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED;

    // Start with the firmware handlers, but let the guest install its own high vectors.
    alignas(4096) static uint8_t vectors[PPC_VECTOR_SIZE];
    memcpy(vectors, image, sizeof(vectors));

    kprintf("[PPC] Mapping PPC vectors at 0x%08x - 0x%08x\n", PPC_ROM_BASE, PPC_ROM_BASE + PPC_VECTOR_SIZE - 1);
    mmu_map(mmu_virt2phys((uintptr_t)vectors), PPC_ROM_BASE, sizeof(vectors), attributes, 0);

    kprintf("[PPC] Mapping PPC ROM at 0x%08x - 0x%08x\n", PPC_ROM_BASE + PPC_VECTOR_SIZE, PPC_ROM_BASE + (uint32_t)Size - 1);
    mmu_map(mmu_virt2phys((uintptr_t)(image + PPC_VECTOR_SIZE)), PPC_ROM_BASE + PPC_VECTOR_SIZE,
        Size - PPC_VECTOR_SIZE, attributes | MMU_READ_ONLY, 0);
}

} // namespace Emu68::PPC
