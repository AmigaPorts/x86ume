/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#define restrict __restrict__
#include "RegisterAllocator.h"

#include "emu68/x86_64/M68k_TranslatorContext.hpp"

using Emu68::M68k::M68kTranslatorContext;
using namespace Emu68::X86_64;

uint8_t RA_AllocARMRegister(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    return tc.changed(tc.gpr.allocGPR());
}

void RA_FreeARMRegister(struct TranslatorContext* ctx, uint8_t reg)
{
    auto* tc = ctx ? &M68kTranslatorContext::from(ctx) : M68kTranslatorContext::current();
    // The original accepts 0xff, cached guest registers, and NULL ctx here.
    if (tc && reg < NO_REGISTER && (tc->gpr.getTemporaryMask() & (1u << reg))) {
        tc->gpr.freeGPR(static_cast<Register>(reg));
    }
}

uint8_t RA_MapM68kRegister(struct TranslatorContext* ctx, uint8_t reg)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    return tc.changed(tc.gpr.mapGPRForRead(reg & 15));
}

uint8_t RA_MapM68kRegisterForWrite(struct TranslatorContext* ctx, uint8_t reg)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    // Existing handlers also use this interface for byte/word writes and RMW.
    // Their old value was always present in the original fixed register map.
    return tc.changed(tc.gpr.mapGPRForReadAndWrite(reg & 15));
}

void RA_SetDirtyM68kRegister(struct TranslatorContext* ctx, uint8_t reg)
{
    M68kTranslatorContext::from(ctx).gpr.setDirtyGPR(reg & 15);
}

uint8_t RA_CopyFromM68kRegister(struct TranslatorContext* ctx, uint8_t reg)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    // Pin the source before allocating a temporary that could evict it.
    uint8_t source = RA_MapM68kRegister(ctx, reg);
    uint8_t copy = RA_AllocARMRegister(ctx);
    if (copy != 0xff && source != 0xff) {
        tc.native().mov32(static_cast<Register>(copy), static_cast<Register>(source));
    }
    return copy;
}

int RA_IsM68kRegister(uint8_t reg)
{
    auto* tc = M68kTranslatorContext::current();
    if (!tc || reg >= NO_REGISTER) { return 0; }
    for (unsigned guest = 0; guest < 16; ++guest) {
        if (tc->gpr.tryGetGPR(guest) == reg) { return 1; }
    }
    return 0;
}

void RA_StoreDirtyM68kRegs(struct TranslatorContext* ctx)
{
    M68kTranslatorContext::from(ctx).gpr.storeDirtyGPRs();
}

void RA_FlushM68kRegs(struct TranslatorContext* ctx)
{
    M68kTranslatorContext::from(ctx).gpr.flushAllGPRs();
}

uint16_t RA_GetTempAllocMask()
{
    auto* tc = M68kTranslatorContext::current();
    return tc ? tc->gpr.getTemporaryMask() : 0;
}

uint16_t RA_GetChangedMask()
{
    auto* tc = M68kTranslatorContext::current();
    return tc ? tc->changed_mask : 0;
}

void RA_ClearChangedMask()
{
    if (auto* tc = M68kTranslatorContext::current()) { tc->changed_mask = 0; }
}

void RA_ResetFPUAllocator()
{
    if (auto* tc = M68kTranslatorContext::current()) {
        uint16_t mask = tc->fpr.getTemporaryMask();
        for (unsigned reg = 0; reg < 16; ++reg) {
            if (mask & (1u << reg)) { tc->fpr.freeFPRegister(static_cast<VectorRegister>(reg)); }
        }
    }
}

uint8_t RA_AllocFPURegister(struct TranslatorContext* ctx)
{
    VectorRegister reg = M68kTranslatorContext::from(ctx).fpr.allocFPRegister();
    return reg == NO_VECTOR_REGISTER ? 0xff : reg;
}

void RA_FreeFPURegister(struct TranslatorContext* ctx, uint8_t reg)
{
    auto* tc = ctx ? &M68kTranslatorContext::from(ctx) : M68kTranslatorContext::current();
    if (tc && reg < NO_VECTOR_REGISTER && (tc->fpr.getTemporaryMask() & (1u << reg))) {
        tc->fpr.freeFPRegister(static_cast<VectorRegister>(reg));
    }
}

uint8_t RA_MapFPURegister(struct TranslatorContext* ctx, uint8_t reg)
{
    VectorRegister native = M68kTranslatorContext::from(ctx).fpr.mapFPRForRead(reg & 7);
    return native == NO_VECTOR_REGISTER ? 0xff : native;
}

uint8_t RA_MapFPURegisterForWrite(struct TranslatorContext* ctx, uint8_t reg)
{
    VectorRegister native = M68kTranslatorContext::from(ctx).fpr.mapFPRForReadAndWrite(reg & 7);
    return native == NO_VECTOR_REGISTER ? 0xff : native;
}

void RA_SetDirtyFPURegister(struct TranslatorContext* ctx, uint8_t reg)
{
    M68kTranslatorContext::from(ctx).fpr.setDirtyFPR(reg & 7);
}

void RA_StoreDirtyFPURegs(struct TranslatorContext* ctx)
{
    M68kTranslatorContext::from(ctx).fpr.storeDirtyFPRs();
}

void RA_FlushFPURegs(struct TranslatorContext* ctx)
{
    M68kTranslatorContext::from(ctx).fpr.flushAllFPRs();
}

uint8_t RA_TryCTX(struct TranslatorContext* ctx) { return M68kTranslatorContext::from(ctx).reg_ctx; }
uint8_t RA_GetCTX(struct TranslatorContext* ctx)
{
    return M68kTranslatorContext::from(ctx).reg_ctx = M68kTranslatorContext::NATIVE_CTX;
}
void RA_FlushCTX(struct TranslatorContext* ctx) { M68kTranslatorContext::from(ctx).reg_ctx = 0xff; }

int RA_IsCCLoaded()
{
    auto* tc = M68kTranslatorContext::current();
    return tc && tc->cc.reg != NO_REGISTER;
}
int RA_IsCCModified()
{
    auto* tc = M68kTranslatorContext::current();
    return tc && tc->cc.modified;
}

uint8_t RA_GetCC(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    return tc.getControl(tc.cc);
}
uint8_t RA_ModifyCC(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    uint8_t reg = tc.getControl(tc.cc);
    tc.cc.modified = true;
    return reg;
}
void RA_StoreCC(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    tc.storeControl(tc.cc);
}
void RA_FlushCC(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    tc.flushControl(tc.cc);
}

uint8_t RA_GetFPCR(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    return tc.getControl(tc.fpcr);
}
uint8_t RA_ModifyFPCR(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    uint8_t reg = tc.getControl(tc.fpcr);
    tc.fpcr.modified = true;
    return reg;
}
void RA_StoreFPCR(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    tc.storeControl(tc.fpcr);
}
void RA_FlushFPCR(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    tc.flushControl(tc.fpcr);
}

uint8_t RA_GetFPSR(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    return tc.getControl(tc.fpsr);
}
uint8_t RA_ModifyFPSR(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    uint8_t reg = tc.getControl(tc.fpsr);
    tc.fpsr.modified = true;
    return reg;
}
void RA_StoreFPSR(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    tc.storeControl(tc.fpsr);
}
void RA_FlushFPSR(struct TranslatorContext* ctx)
{
    auto& tc = M68kTranslatorContext::from(ctx);
    tc.flushControl(tc.fpsr);
}

void EMIT_SaveRegFrame(struct TranslatorContext* ctx, uint32_t mask)
{
    M68kTranslatorContext::from(ctx).native().saveRegisterFrame(mask);
}
void EMIT_RestoreRegFrame(struct TranslatorContext* ctx, uint32_t mask)
{
    M68kTranslatorContext::from(ctx).native().restoreRegisterFrame(mask);
}
