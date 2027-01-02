/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include "emu68/x86_64/M68k_TranslatorContext.hpp"

#include "RegisterAllocator.h"
#include "cache.h"

using Emu68::M68k::M68kTranslatorContext;
using namespace Emu68::X86_64;

#define M68K_EA_BS 0x0080
#define M68K_EA_IS 0x0040
#define M68K_EA_BD_SIZE 0x0030

static uint16_t extensionWord(M68kTranslatorContext& tc, uint8_t* ext_words)
{
    return cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(&tc.tc_M68kCodePtr[(*ext_words)++]));
}

static uint32_t extensionLong(M68kTranslatorContext& tc, uint8_t* ext_words)
{
    uint32_t high = extensionWord(tc, ext_words);
    return (high << 16) | extensionWord(tc, ext_words);
}

static void address(M68kTranslatorContext& tc, Register dest, const Address& operand)
{
    auto& e = tc.native();
    if (operand.base == NO_REGISTER && operand.index == NO_REGISTER) {
        e.mov32(dest, static_cast<uint32_t>(operand.displacement));
    } else if (operand.index == NO_REGISTER && operand.displacement == 0) {
        if (dest != operand.base) { e.mov32(dest, operand.base); }
    } else {
        // Guest address arithmetic wraps at 32 bits, including scaled indices.
        e.address(Width::LONG, dest, operand);
    }
}

static void swapWord(M68kTranslatorContext& tc, Register reg)
{
    tc.native().shift(Shift::ROR, Width::WORD, reg, 8);
    host_flags &= ~(SR_C | SR_V | FP_FLAGS);
}

// The original displacement modes use a native pointer for these offsets.
// Larger or unaligned displacements are explicitly added at guest width.
// Indexed modes perform their own 32-bit address arithmetic instead.
static bool directOffset(uint8_t size, int32_t offset)
{
    return (offset > -256 && offset < 256) ||
        (offset >= 0 && offset < 4096 * size && (offset & (size - 1)) == 0);
}

Address Emu68::M68k::guestMemoryAddress(Address operand, uint8_t size, bool displacement_mode)
{
    if (operand.base == NO_REGISTER || operand.index != NO_REGISTER ||
        (operand.displacement != 0 && !(displacement_mode && directOffset(size, operand.displacement)))) {
        // The address-size prefix retains guest wraparound.
        operand.address32 = true;
    }
    return operand;
}

static void load(M68kTranslatorContext& tc, uint8_t size, Register dest, const Address& operand, bool sign,
    bool displacement_mode = false, bool partial = false)
{
    if (!size) { address(tc, dest, operand); return; }
    auto& e = tc.native();
    Address memory = Emu68::M68k::guestMemoryAddress(operand, size, displacement_mode);
    if (size == 4 && tc.gpr.useMovbe()) {
        e.loadBE32(dest, memory);
        return;
    }
    if (size == 2 && (sign || partial) && tc.gpr.useMovbe()) {
        e.loadBE16(dest, memory);
        if (sign) { e.extend(Width::WORD, Width::LONG, dest, dest, true); }
        return;
    }

    if (partial) { e.loadPartial(static_cast<Width>(size), dest, memory); }
    else if (size == 1 && sign) { e.loadSigned(Width::BYTE, Width::LONG, dest, memory); }
    else { e.load(static_cast<Width>(size), dest, memory); }
    if (size == 4) { e.swap32(dest); }
    if (size == 2) {
        swapWord(tc, dest);
        if (sign) { e.extend(Width::WORD, Width::LONG, dest, dest, true); }
    }
}

static void store(M68kTranslatorContext& tc, uint8_t size, Register source, const Address& operand,
    bool displacement_mode = false)
{
    if (!size) { address(tc, source, operand); return; }
    auto& e = tc.native();
    Address memory = Emu68::M68k::guestMemoryAddress(operand, size, displacement_mode);

    if (tc.gpr.useMovbe()) {
        if (size == 4) {
            e.storeBE32(source, memory);
            return;
        }
        if (size == 2) {
            e.storeBE16(source, memory);
            return;
        }
    }

    Register value = source;
    if (size != 1) {
        value = tc.gpr.allocGPR();
        e.mov32(value, source);
        if (size == 4) { e.swap32(value); }
        else { swapWord(tc, value); }
    }
    e.store(static_cast<Width>(size), value, memory);
    if (value != source) { tc.gpr.freeGPR(value); }
}

static void access(M68kTranslatorContext& tc, uint8_t size, Register reg, const Address& operand,
    bool writing, bool sign)
{
    if (writing) { store(tc, size, reg, operand); }
    else { load(tc, size, reg, operand, sign); }
}

static int8_t pcOffset(M68kTranslatorContext& tc, unsigned ext_words)
{
    int8_t offset = 2 + 2 * ext_words;
    EMIT_GetOffsetPC(&tc, &offset);
    return offset;
}

static Register indexRegister(M68kTranslatorContext& tc, uint16_t extension)
{
    Register index = tc.gpr.mapGPRForRead(extension >> 12);
    if (!(extension & 0x0800)) {
        Register temporary = tc.gpr.allocGPR();
        tc.native().extend(Width::WORD, Width::LONG, temporary, index, true);
        index = temporary;
    }
    return index;
}

static void indexed(M68kTranslatorContext& tc, uint8_t size, Register reg, unsigned guest,
    uint8_t* ext_words, bool pc, bool writing, bool sign)
{
    unsigned extension_index = *ext_words;
    uint16_t extension = extensionWord(tc, ext_words);
    unsigned scale = (extension >> 9) & 3;
    Register base = NO_REGISTER, index = NO_REGISTER;
    int32_t displacement = 0;

    if (!(extension & 0x0100)) {
        base = pc ? M68kTranslatorContext::NATIVE_PC : tc.gpr.mapGPRForRead(8 + guest);
        displacement = static_cast<int8_t>(extension);
        if (pc) { displacement += pcOffset(tc, writing ? 0 : extension_index); }
        index = indexRegister(tc, extension);
        access(tc, size, reg, Address(base, index, scale, displacement), writing, sign);
        if (!(extension & 0x0800)) { tc.gpr.freeGPR(index); }
        return;
    }

    if (!(extension & M68K_EA_BS)) {
        if (pc) {
            base = tc.gpr.allocGPR();
            int8_t offset = pcOffset(tc, writing ? 0 : extension_index);
            address(tc, base, Address(M68kTranslatorContext::NATIVE_PC, offset));
        } else { base = tc.gpr.mapGPRForRead(8 + guest); }
    }
    if (!(extension & M68K_EA_IS)) { index = indexRegister(tc, extension); }

    Register base_displacement = NO_REGISTER, outer_displacement = NO_REGISTER;
    int32_t outer = 0;
    unsigned base_size = (extension & M68K_EA_BD_SIZE) >> 4;
    unsigned outer_size = extension & 3;
    if (pc && !writing) {
        // The original PC full-format load fetches these words at execution
        // time. Keep that distinction from An forms and the store interface.
        int8_t offset = pcOffset(tc, *ext_words);
        if (base_size >= 2) {
            base_displacement = tc.gpr.allocGPR();
            load(tc, base_size == 2 ? 2 : 4, base_displacement,
                Address(M68kTranslatorContext::NATIVE_PC, offset), true, true);
            *ext_words += base_size == 2 ? 1 : 2;
        }
        offset = pcOffset(tc, *ext_words);
        if (outer_size >= 2) {
            outer_displacement = tc.gpr.allocGPR();
            load(tc, outer_size == 2 ? 2 : 4, outer_displacement,
                Address(M68kTranslatorContext::NATIVE_PC, offset), true, true);
            *ext_words += outer_size == 2 ? 1 : 2;
        }
    } else {
        if (base_size == 2) { displacement = static_cast<int16_t>(extensionWord(tc, ext_words)); }
        if (base_size == 3) { displacement = static_cast<int32_t>(extensionLong(tc, ext_words)); }
        if (outer_size == 2) { outer = static_cast<int16_t>(extensionWord(tc, ext_words)); }
        if (outer_size == 3) { outer = static_cast<int32_t>(extensionLong(tc, ext_words)); }
    }

    Register saved_base = base;
    Register effective = NO_REGISTER;
    if (base_displacement != NO_REGISTER) {
        effective = base_displacement;
        address(tc, effective, Address(base, base_displacement, 0));
        base = effective;
    }
    if ((extension & 0x0f) == 0) {
        access(tc, size, reg, Address(base, index, scale, displacement), writing, sign);
    } else {
        if (effective == NO_REGISTER) { effective = tc.gpr.allocGPR(); }
        // Preindex before reading the indirect pointer; postindex afterwards.
        load(tc, 4, effective, Address(base, extension & 4 ? NO_REGISTER : index, scale, displacement), false);
        if (outer_displacement != NO_REGISTER) {
            address(tc, effective, Address(effective, outer_displacement, 0));
        }
        access(tc, size, reg, Address(effective, extension & 4 ? index : NO_REGISTER, scale, outer),
            writing, sign);
    }

    if (effective != NO_REGISTER && effective != base_displacement) { tc.gpr.freeGPR(effective); }
    if (outer_displacement != NO_REGISTER) { tc.gpr.freeGPR(outer_displacement); }
    if (base_displacement != NO_REGISTER) { tc.gpr.freeGPR(base_displacement); }
    if (pc && saved_base != NO_REGISTER) { tc.gpr.freeGPR(saved_base); }
    if (index != NO_REGISTER && !(extension & 0x0800)) { tc.gpr.freeGPR(index); }
}

static void loadFromEffectiveAddress(struct TranslatorContext* ctx, uint8_t size, uint8_t* arm_reg,
    uint8_t ea, uint8_t* ext_words, uint8_t read_only, int32_t* imm_offset, bool partial,
    uint32_t* jump_target = nullptr)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    bool sign = size & 0x80;
    size &= 0x7f;
    unsigned mode = ea >> 3, guest = ea & 7;
    if (imm_offset) { *imm_offset = 0; }
    if ((size != 0 && size != 1 && size != 2 && size != 4) || ea > 60 ||
        (mode < 2 && (!size || (mode == 1 && size == 1)))) {
        e.invalidate();
        return;
    }
    if (mode < 2) {
        guest += 8 * mode;
        if (sign && size < 4) {
            if (*arm_reg == 0xff) { *arm_reg = RA_AllocARMRegister(ctx); }
            Register source = tc.gpr.mapGPRForRead(guest);
            e.extend(static_cast<Width>(size), Width::LONG, static_cast<Register>(*arm_reg), source, true);
        } else {
            *arm_reg = read_only ? RA_MapM68kRegister(ctx, guest) : RA_CopyFromM68kRegister(ctx, guest);
        }
        return;
    }
    if (*arm_reg == 0xff) { *arm_reg = RA_AllocARMRegister(ctx); }
    Register dest = static_cast<Register>(*arm_reg);
    if (mode <= 4) {
        Register base = tc.gpr.mapGPRForRead(8 + guest);
        if (!size && (read_only || mode != 2)) {
            RA_FreeARMRegister(ctx, *arm_reg);
            *arm_reg = base;
            return;
        }
        int step = size == 1 && guest == 7 ? 2 : size;
        load(tc, size, dest, Address(base, mode == 4 ? -step : 0), sign, true, partial);
        if (size && mode != 2) {
            tc.gpr.setDirtyGPR(8 + guest);
            // MOVEA.L (An)+,An / -(An),An retains only the loaded value.
            if (size != 4 || base != dest) {
                e.address(Width::QUAD, base, Address(base, mode == 4 ? -step : step));
            }
        }
    } else if (mode == 5) {
        Register base = tc.gpr.mapGPRForRead(8 + guest);
        int32_t offset = static_cast<int16_t>(extensionWord(tc, ext_words));
        if (imm_offset && !size && read_only) {
            RA_FreeARMRegister(ctx, *arm_reg);
            *arm_reg = base;
            *imm_offset = offset;
        } else { load(tc, size, dest, Address(base, offset), sign, true, partial); }
    } else if (mode == 6 || guest == 3) {
        indexed(tc, size, dest, guest, ext_words, mode == 7, false, sign);
    } else if (guest == 2) {
        int32_t offset = pcOffset(tc, *ext_words);
        uint32_t extension_pc = reinterpret_cast<uintptr_t>(tc.tc_M68kCodePtr + *ext_words);
        int32_t displacement = static_cast<int16_t>(extensionWord(tc, ext_words));
        offset += displacement;
        if (jump_target) { *jump_target = extension_pc + displacement; }
        if (imm_offset && !size && read_only) {
            RA_FreeARMRegister(ctx, *arm_reg);
            *arm_reg = M68kTranslatorContext::NATIVE_PC;
            *imm_offset = offset;
        } else { load(tc, size, dest, Address(M68kTranslatorContext::NATIVE_PC, offset), sign, true); }
    } else if (guest < 2) {
        int32_t absolute = guest ? static_cast<int32_t>(extensionLong(tc, ext_words)) :
            static_cast<int16_t>(extensionWord(tc, ext_words));
        if (jump_target) { *jump_target = absolute; }
        load(tc, size, dest, Address(NO_REGISTER, absolute), sign);
    } else if (!size) {
        address(tc, dest, Address(M68kTranslatorContext::NATIVE_PC, pcOffset(tc, *ext_words)));
    } else {
        uint32_t immediate = size == 4 ? extensionLong(tc, ext_words) : extensionWord(tc, ext_words);
        if (size == 1) { immediate = sign ? static_cast<int8_t>(immediate) : immediate & 0xff; }
        if (size == 2 && sign) { immediate = static_cast<int16_t>(immediate); }
        e.mov32(dest, immediate);
    }
}

void EMIT_LoadFromEffectiveAddress(struct TranslatorContext* ctx, uint8_t size, uint8_t* arm_reg,
    uint8_t ea, uint8_t* ext_words, uint8_t read_only, int32_t* imm_offset)
{
    loadFromEffectiveAddress(ctx, size, arm_reg, ea, ext_words, read_only, imm_offset, false);
}

void M68kTranslatorContext::loadJumpAddress(uint8_t ea, uint8_t* reg, uint8_t* ext_words,
    bool read_only, int32_t* displacement)
{
    stop_target = 0;
    loadFromEffectiveAddress(this, 0, reg, ea, ext_words, read_only, displacement, false, &stop_target);
}

void M68kTranslatorContext::loadPartialEA(uint8_t size, Register dest, uint8_t ea, uint8_t* ext_words)
{
    uint8_t reg = dest;
    loadFromEffectiveAddress(this, size, &reg, ea, ext_words, 1, nullptr, true);
}

void EMIT_StoreToEffectiveAddress(struct TranslatorContext* ctx, uint8_t size, uint8_t* arm_reg,
    uint8_t ea, uint8_t* ext_words, int sign_extend)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    unsigned mode = ea >> 3, guest = ea & 7;
    if ((size != 0 && size != 1 && size != 2 && size != 4) || ea > 59 ||
        (mode < 2 && (!size || (mode == 1 && size == 1)))) {
        e.invalidate();
        return;
    }
    if (!size) { *arm_reg = RA_AllocARMRegister(ctx); }
    Register source = static_cast<Register>(*arm_reg);
    if (mode < 2) {
        Register dest = tc.gpr.mapGPRForReadAndWrite(guest + mode * 8);
        if (sign_extend && size < 4) { e.extend(static_cast<Width>(size), Width::LONG, dest, source, true); }
        else if (dest != source) { e.mov(static_cast<Width>(size), dest, source); }
    } else if (mode <= 4) {
        Register base = tc.gpr.mapGPRForRead(8 + guest);
        if (!size && mode != 2) {
            RA_FreeARMRegister(ctx, *arm_reg);
            *arm_reg = base;
            return;
        }
        int step = size == 1 && guest == 7 ? 2 : size;
        store(tc, size, source, Address(base, mode == 4 ? -step : 0), true);
        if (size && mode != 2) {
            tc.gpr.setDirtyGPR(8 + guest);
            e.address(Width::QUAD, base, Address(base, mode == 4 ? -step : step));
        }
    } else if (mode == 5) {
        Register base = tc.gpr.mapGPRForRead(8 + guest);
        int32_t offset = static_cast<int16_t>(extensionWord(tc, ext_words));
        store(tc, size, source, Address(base, offset), true);
    } else if (mode == 6 || guest == 3) {
        indexed(tc, size, source, guest, ext_words, mode == 7, true, false);
    } else if (guest == 2) {
        int32_t offset = static_cast<int16_t>(extensionWord(tc, ext_words));
        offset += pcOffset(tc, 0);
        store(tc, size, source, Address(M68kTranslatorContext::NATIVE_PC, offset), true);
    } else {
        int32_t absolute = guest ? static_cast<int32_t>(extensionLong(tc, ext_words)) :
            static_cast<int16_t>(extensionWord(tc, ext_words));
        store(tc, size, source, Address(NO_REGISTER, absolute));
    }
}
