/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include "emu68/x86_64/M68k_TranslatorContext.hpp"

#include "emu68/x86_64/M68k_CC.hpp"
#include "RegisterAllocator.h"
#include "cache.h"

using Emu68::M68k::M68kTranslatorContext;
using namespace Emu68::X86_64;

static void illegalMove(M68kTranslatorContext& tc, uint16_t opcode, const uint16_t* source)
{
    // Unlike the table dispatchers, the original MOVE diagnostics are unconditional.
    EMIT_FlushPC(&tc);
    EMIT_InjectDebugString(&tc, "[JIT] opcode %04x at %08x not implemented\n", opcode, source);
    EMIT_InjectRegisterDump(&tc, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tc.tc_M68kCodePtr - 8)), 48);
    EMIT_Exception(&tc, VECTOR_ILLEGAL_INSTRUCTION, 0);
    tc.stop_translation = true;
}

static void immediateFlags(M68kTranslatorContext& tc, uint8_t mask, uint8_t set)
{
    if (!mask) { return; }
    Register cc = static_cast<Register>(RA_ModifyCC(&tc));
    tc.native().arithmeticImmediate(Arithmetic::AND, Width::LONG, cc, ~uint32_t(mask));
    if (set) { tc.native().arithmeticImmediate(Arithmetic::OR, Width::LONG, cc, set); }
    host_flags = 0;
}

static void moveFlags(M68kTranslatorContext& tc, uint8_t mask, unsigned size, Register value)
{
    Emu68::M68k::FlagUpdate flags(tc, mask, mask & SR_NZ);
    if (mask & SR_NZ) { tc.native().test(static_cast<Width>(size), value, value); }
    flags.finish();
}

// With dead flags a memory-to-memory MOVE can keep the bytes in guest order.
// Update each An after its access so the destination sees any source update.
static void copyIndirect(M68kTranslatorContext& tc, int size, uint8_t source_ea, uint8_t dest_ea)
{
    auto& e = tc.native();
    Width width = static_cast<Width>(size);
    Register value = tc.gpr.allocGPR();
    unsigned src = 8 + (source_ea & 7);
    unsigned dst = 8 + (dest_ea & 7);
    unsigned src_mode = source_ea >> 3;
    unsigned dst_mode = dest_ea >> 3;

    auto operand = [&](Register base, unsigned mode) {
        if (mode == 5) {
            // Consume source then destination extensions in instruction order.
            uintptr_t extension = reinterpret_cast<uintptr_t>(tc.tc_M68kCodePtr++);
            int16_t offset = static_cast<int16_t>(cache_read_16(ICACHE, extension));
            return Emu68::M68k::guestMemoryAddress(Address(base, offset), size, true);
        }
        return Address(base, mode == 4 ? -size : 0);
    };

    Register from = tc.gpr.mapGPRForRead(src);
    e.load(width, value, operand(from, src_mode));
    if (src_mode == 3 || src_mode == 4) {
        tc.gpr.setDirtyGPR(src);
        e.address(Width::QUAD, from, Address(from, src_mode == 4 ? -size : size));
    }

    Register to = tc.gpr.mapGPRForRead(dst);
    e.store(width, value, operand(to, dst_mode));
    if (dst_mode == 3 || dst_mode == 4) {
        tc.gpr.setDirtyGPR(dst);
        e.address(Width::QUAD, to, Address(to, dst_mode == 4 ? -size : size));
    }
    tc.gpr.freeGPR(value);
}

uint32_t EMIT_moveq(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr);
    uint16_t opcode = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    int32_t value = static_cast<int8_t>(opcode);
    if (opcode & 0x100) {
        illegalMove(tc, opcode, ctx->tc_M68kCodePtr - 1);
        return 1;
    }
    Register dest = tc.gpr.mapGPRForWrite((opcode >> 9) & 7);
    ++ctx->tc_M68kCodePtr;
    if (!value) {
        e.arithmetic(Arithmetic::XOR, Width::LONG, dest, dest);
        host_flags = 0;
    } else { e.mov32(dest, static_cast<uint32_t>(value)); }
    tc.gpr.noteZeroExtended(dest);
    // The original sets N or Z whenever any result flags are live, including
    // when that particular flag was removed by the look-ahead scanner.
    immediateFlags(tc, mask, value < 0 ? SR_N : value == 0 ? SR_Z : 0);
    EMIT_AdvancePC(ctx, 2);
    return 1;
}

uint32_t EMIT_move(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    auto& e = tc.native();
    uint8_t mask = M68K_GetSRMask(ctx->tc_M68kCodePtr);
    uint16_t opcode = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
    int length = M68K_GetINSNLength(ctx->tc_M68kCodePtr);
    unsigned size = (opcode & 0x3000) == 0x1000 ? 1 : (opcode & 0x3000) == 0x2000 ? 4 : 2;
    uint8_t source_ea = opcode & 0x3f;
    uint8_t dest_ea = ((opcode >> 3) & 0x38) | ((opcode >> 9) & 7);
    bool movea = (dest_ea & 0x38) == 8;
    if ((size == 1 && (movea || (source_ea & 0x38) == 8)) || source_ea > 0x3c) {
        illegalMove(tc, opcode, ctx->tc_M68kCodePtr);
        return 1;
    }
    if (dest_ea > 0x39) {
        illegalMove(tc, opcode, ctx->tc_M68kCodePtr - 1);
        return 1;
    }

    // Keep the original paired-transfer recognition and alias restrictions.
    // Two scalar accesses retain guest byte order without a vector temporary.
    if (size == 4) {
        uint16_t second = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + 1));
        bool storing = (opcode & 0x01f0) == 0x0100 || (opcode & 0x01f0) == 0x00c0;
        bool loading = (opcode & 0x01b8) == 0x0018 || (opcode & 0x01b8) == 0x0020;
        bool pair = (second & 0xf000) == 0x2000 &&
            ((storing && (second & 0x0ff0) == (opcode & 0x0ff0)) ||
             (loading && (second & 0x01bf) == (opcode & 0x01bf) &&
                (second & 0x0e40) != (opcode & 0x0e40)));
        unsigned address_guest = 8 + (storing ? (opcode >> 9) & 7 : opcode & 7);
        unsigned first_guest = storing ? opcode & 15 : ((opcode >> 9) & 7) + ((opcode >> 3) & 8);
        unsigned second_guest = storing ? second & 15 : ((second >> 9) & 7) + ((second >> 3) & 8);
        if (pair && first_guest != address_guest && second_guest != address_guest) {
            Register base = static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, address_guest));
            Register first = storing ? static_cast<Register>(RA_MapM68kRegister(ctx, first_guest)) :
                tc.gpr.mapGPRForWrite(first_guest);
            Register last = storing ? static_cast<Register>(RA_MapM68kRegister(ctx, second_guest)) :
                tc.gpr.mapGPRForWrite(second_guest);
            bool predecrement = storing ? (opcode & 0x01f0) == 0x0100 : (opcode & 0x01b8) == 0x0020;
            int32_t first_offset = predecrement ? 4 : 0;
            int32_t last_offset = predecrement ? 0 : 4;
            if (predecrement) { e.address(Width::LONG, base, Address(base, -8)); }
            if (storing) {
                if (tc.gpr.useMovbe()) {
                    e.storeBE32(first, base, first_offset);
                    e.storeBE32(last, base, last_offset);
                } else {
                    Register temporary = tc.gpr.allocGPR();
                    e.mov32(temporary, first);
                    e.swap32(temporary);
                    e.store32(temporary, base, first_offset);
                    e.mov32(temporary, last);
                    e.swap32(temporary);
                    e.store32(temporary, base, last_offset);
                    tc.gpr.freeGPR(temporary);
                }
            } else {
                if (tc.gpr.useMovbe()) {
                    e.loadBE32(first, base, first_offset);
                    e.loadBE32(last, base, last_offset);
                } else {
                    e.load32(first, base, first_offset);
                    e.swap32(first);
                    e.load32(last, base, last_offset);
                    e.swap32(last);
                }
                tc.gpr.noteZeroExtended(first);
                tc.gpr.noteZeroExtended(last);
            }
            if (!predecrement) { e.address(Width::LONG, base, Address(base, 8)); }
            tc.gpr.noteZeroExtended(base);
            Register flags_value = last;
            if (storing || second_guest < 8) { mask = M68K_GetSRMask(ctx->tc_M68kCodePtr + 1); }
            else if (first_guest < 8) { flags_value = first; }
            else { mask = 0; }
            moveFlags(tc, mask, 4, flags_value);
            ctx->tc_M68kCodePtr += 2;
            EMIT_AdvancePC(ctx, 4);
            return 2;
        }
    }

    unsigned fused = 0;
    if (dest_ea < 8 && size < 4) {
        uint16_t second = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + length));
        if ((size == 1 && second == (0x49c0 | dest_ea)) ||
            (size == 2 && second == (0x48c0 | dest_ea))) { fused = 1; }
        else if (size == 1 && second == (0x4880 | dest_ea) &&
            cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr + length + 1)) ==
                (0x48c0 | dest_ea)) { fused = 2; }
    }
    ++ctx->tc_M68kCodePtr;
    if (!mask && size != 1 && source_ea >= 16 && source_ea < 48 && dest_ea >= 16 && dest_ea < 48) {
        copyIndirect(tc, size, source_ea, dest_ea);
        EMIT_AdvancePC(ctx, 2 * length);
        return 1;
    }

    uint8_t extensions = 0;
    bool sign = fused || (movea && size == 2);
    unsigned result_size = sign ? 4 : size;
    bool immediate = source_ea == 0x3c;
    bool immediate_store = immediate && dest_ea >= 16 && dest_ea < 40;
    uint32_t immediate_value = 0;
    Register value = NO_REGISTER;
    bool loaded_in_dest = false;
    if (immediate) {
        immediate_value = size == 4 ? cache_read_32(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr)) :
            cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
        if (size == 1) { immediate_value &= 0xff; }
    }
    if (immediate_store) {
        // Encode the constant in the store, without a native value register.
        extensions = size == 4 ? 2 : 1;
    } else if (dest_ea < 16 && (source_ea < 16 || immediate)) {
        Register source = NO_REGISTER;
        if (!immediate) { source = static_cast<Register>(RA_MapM68kRegister(ctx, source_ea)); }
        value = result_size == 4 ? tc.gpr.mapGPRForWrite(dest_ea) :
            static_cast<Register>(RA_MapM68kRegisterForWrite(ctx, dest_ea));
        if (immediate) {
            uint32_t input = sign ? (size == 1 ? uint32_t(int32_t(int8_t(immediate_value))) :
                uint32_t(int32_t(int16_t(immediate_value)))) : immediate_value;
            if (result_size == 1) { e.mov8(value, input); }
            else if (result_size == 2) { e.mov16(value, input); }
            else { e.mov32(value, input); }
            extensions = size == 4 ? 2 : 1;
        } else if (sign) { e.extend(static_cast<Width>(size), Width::LONG, value, source, true); }
        else if (value != source) { e.mov(static_cast<Width>(size), value, source); }
        if (result_size == 4 && (sign || value != source)) {
            tc.gpr.noteZeroExtended(value);
        }
        loaded_in_dest = true;
    } else if (dest_ea < 8 && result_size < 4 && source_ea >= 16 && source_ea < 48) {
        value = tc.gpr.mapGPRForReadAndWrite(dest_ea);
        tc.loadPartialEA(size, value, source_ea, &extensions);
        loaded_in_dest = true;
    } else {
        uint8_t reg = 0xff;
        // Full results can load directly into their guest destination. A word
        // MOVEA using its own pre/postincrement base must finish that update
        // before replacing An with the sign-extended result.
        bool alias_update = movea && size == 2 && (dest_ea & 7) == (source_ea & 7) &&
            ((source_ea & 0x38) == 0x18 || (source_ea & 0x38) == 0x20);
        if (dest_ea < 16 && result_size == 4 && !alias_update) {
            // Retain the old destination only when it supplies an actual
            // base or index input. Suppressed inputs do not need a load.
            bool address_uses_dest = source_ea < 56 && dest_ea == 8 + (source_ea & 7);
            if ((source_ea >> 3) == 6 || source_ea == 59) {
                uint16_t extension = cache_read_16(ICACHE, reinterpret_cast<uintptr_t>(ctx->tc_M68kCodePtr));
                bool full = extension & 0x0100;
                address_uses_dest &= !full || !(extension & 0x0080);
                address_uses_dest |= (extension >> 12) == dest_ea && (!full || !(extension & 0x0040));
            }
            reg = address_uses_dest ? RA_MapM68kRegisterForWrite(ctx, dest_ea) :
                tc.changed(tc.gpr.mapGPRForWrite(dest_ea));
            loaded_in_dest = true;
        }
        EMIT_LoadFromEffectiveAddress(ctx, size | (sign ? 0x80 : 0), &reg, source_ea, &extensions, 1, nullptr);
        value = static_cast<Register>(reg);
        if (loaded_in_dest) { tc.gpr.noteZeroExtended(value); }
    }
    if (fused) { mask = M68K_GetSRMask(ctx->tc_M68kCodePtr + extensions + fused - 1); }
    if (loaded_in_dest && !movea && !immediate && !fused && (mask == SR_Z || mask == SR_N)) {
        uint16_t branch = tc.followingFlagBranch(extensions, mask);
        if (branch) {
            RA_ModifyCC(ctx);
            e.test(static_cast<Width>(result_size), value, value);
            RA_FreeARMRegister(ctx, value);
            return tc.branchOnFlag(branch, extensions, mask);
        }
    }
    if (!movea) {
        if (immediate) {
            int32_t flag_value = size == 1 ? int8_t(immediate_value) :
                size == 2 ? int16_t(immediate_value) : int32_t(immediate_value);
            immediateFlags(tc, mask, mask & (flag_value < 0 ? SR_N : flag_value == 0 ? SR_Z : 0));
        } else { moveFlags(tc, mask, result_size, value); }
    }
    if (immediate_store) {
        unsigned mode = dest_ea >> 3, guest = dest_ea & 7;
        Register base = tc.gpr.mapGPRForRead(8 + guest);
        int step = size == 1 && guest == 7 ? 2 : size;
        uint32_t encoded = size == 4 ? BE32(immediate_value) : size == 2 ? BE16(immediate_value) : immediate_value;
        e.storeImmediate(static_cast<Width>(size), Address(base, mode == 4 ? -step : 0), encoded);
        // Match the EA store's native pointer and update An after the access.
        if (mode != 2) {
            tc.gpr.setDirtyGPR(8 + guest);
            e.address(Width::QUAD, base, Address(base, mode == 4 ? -step : step));
        }
    } else if (!loaded_in_dest) {
        uint8_t reg = value;
        EMIT_StoreToEffectiveAddress(ctx, result_size, &reg, dest_ea, &extensions, 0);
    }
    RA_FreeARMRegister(ctx, value);
    ctx->tc_M68kCodePtr += extensions + fused;
    EMIT_AdvancePC(ctx, 2 * (1 + extensions + fused));
    return 1 + fused;
}
