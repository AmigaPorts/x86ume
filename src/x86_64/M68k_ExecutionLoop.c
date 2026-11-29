/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "M68k.h"
#include "support.h"
#include "config.h"
#include "emu68/x86_64/M68k_Cache.h"
#include "emu68/pc/amiga.h"

extern struct M68KState* __m68k_state;
extern struct List ICache[EMU68_HASHSIZE];

// Native units flush their register caches on return. Only PC remains in a
// host register; retain the original Load/SaveContext stack-bank boundaries.
static uint32_t loadContext(struct M68KState* ctx)
{
    uint16_t sr = BE16(ctx->SR);
    ctx->A[7].u32 = sr & SR_S ? (sr & SR_M ? ctx->MSP.u32 : ctx->ISP.u32) : ctx->USP.u32;
    return BE32(ctx->PC);
}

static void saveContext(struct M68KState* ctx, uint32_t pc)
{
    ctx->PC = BE32(pc);
    uint16_t sr = BE16(ctx->SR);
    if (sr & SR_S) {
        if (sr & SR_M) { ctx->MSP.u32 = ctx->A[7].u32; }
        else { ctx->ISP.u32 = ctx->A[7].u32; }
    } else { ctx->USP.u32 = ctx->A[7].u32; }
}

static uint32_t* FindUnitQuick(uint32_t pc)
{
#if EMU68_USE_LRU
    uint32_t* code = LRU_FindBlock(pc);
    if (likely(code != NULL)) { return code; }
#endif
    union {
        struct { uint32_t epoch, address; } parts;
        uint64_t key;
    } key = {.parts = {EPOCH, pc}};
    uint32_t hash = (pc >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
    struct Node* node;
    ForeachNode(&ICache[hash], node) {
        struct M68KTranslationUnit* unit = (void*)node;
        if (unit->mt_Key == key.key) {
            __builtin_prefetch(unit->mt_ARMEntryPoint, 0, 3);
#if EMU68_USE_LRU
            LRU_InsertBlock(unit);
#endif
            return unit->mt_ARMEntryPoint;
        }
    }
    return NULL;
}

static struct M68KTranslationUnit* FindUnitNoLRU(uint32_t pc)
{
    uint32_t hash = (pc >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
    struct Node* node;
    ForeachNode(&ICache[hash], node) {
        struct M68KTranslationUnit* unit = (void*)node;
        if (unit->mt_M68kAddress == pc) { return unit; }
    }
    return NULL;
}

static __attribute__((noreturn)) void translationFailed(uint32_t pc)
{
    // In particular, the deferred FMOD must never execute a translated prefix
    // or return to startup as if the guest had completed normally.
    kprintf("[JIT] Unable to translate M68k unit at %08x\n", pc);
    __builtin_trap();
}

static void* validateCode(void* code)
{
    // Original SYSValidateUnit path. Resolve the LRU verification tag before
    // the call: x86 has no AArch64 tagged instruction-abort address contract.
    uintptr_t entry = (uintptr_t)((intptr_t)((uintptr_t)code << 8) >> 8);
    uintptr_t address = (entry & ~UINT64_C(0x1000000000)) - offsetof(struct M68KTranslationUnit, mt_ARMCode);
    struct M68KTranslationUnit* unit = (void*)address;
    uint32_t pc = unit->mt_M68kAddress;
    unit = M68K_VerifyUnit(unit);
    if (unit) { unit->mt_ARMEntryPoint = (void*)entry; }
    else {
        // Verification freed the unit. Variable-length replacement code may
        // occupy a different allocation; never retain the tagged old pointer.
        LRU_InvalidateByARMAddress(code);
        unit = M68K_GetTranslationUnit((void*)(uintptr_t)pc);
        if (!unit) { translationFailed(pc); }
        m68k_last_pc = UINT32_MAX;
    }
    return unit->mt_ARMEntryPoint;
}

static __attribute__((always_inline)) inline uint32_t executeCode(void* code, struct M68KState* ctx, uint32_t pc)
{
    if (unlikely((uintptr_t)code >> 56 == 0xaa)) { code = validateCode(code); }
    register uint32_t native_pc __asm__("r14") = pc;
    register struct M68KState* native_ctx __asm__("r15") = ctx;
    // Inline in MainLoop: GCC preserves the caller's callee-saved registers
    // once in the loop prologue, not around every JIT call. The code pointer
    // lives in memory because the JIT may change every other integer register.
    // R15 is an input: units preserve the context pointer across all exits.
    // Compile without the red zone; MainLoop's C calls also require an aligned
    // outgoing stack. The unit enters with the normal SysV stack alignment.
    __asm__ volatile("call *%2"
        : "+r"(native_pc)
        : "r"(native_ctx), "m"(code)
        : "rax", "rcx", "rdx", "rbx", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc", "memory");
    return native_pc;
}

void MainLoop(void)
{
    struct M68KState* ctx = __m68k_state;
    void* code = NULL;
    LRU_InvalidateAll();
    uint32_t pc = loadContext(ctx);

    for (;;) {
        uint32_t last_pc = m68k_last_pc;
        if (unlikely(pc == 0)) {
            saveContext(ctx, pc);
            return;
        }
        if (unlikely(ctx->INT64 != 0)) {
            int level = 0;
            if (ctx->INTF.ARM_err) {
                level = 7;
                ctx->INTF.ARM_err = 0;
            } else if (ctx->INTF.ARM) { level = 6; }
            else if (ctx->INTF.PPC) { level = 2; }
#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
            if (ctx->INTF.IPL > level) {
                level = ctx->INTF.IPL;
            }
#endif
            // The original standalone GetIPLLevel returns zero. Physical
            // PiStorm bus sampling is not part of the Q35 platform.
            uint32_t sr = BE16(ctx->SR);
            int mask = (sr & SR_IPL) >> SRB_IPL;
            if (level == 7 || level > mask) {
                uint32_t sp = BE32(ctx->A[7].u32);
                if (likely(!(sr & SR_S))) {
                    ctx->USP.u32 = BE32(sp);
                    sp = BE32(sr & SR_M ? ctx->MSP.u32 : ctx->ISP.u32);
                }
                uint32_t vector = 0x60 + (level << 2);
                struct InterruptFrame {
                    uint16_t sr;
                    uint32_t pc;
                    uint16_t vector;
                } __attribute__((packed));
                sp -= 8;
                volatile struct InterruptFrame* frame = (void*)(uintptr_t)sp;
                // Native SR already has guest C/V order, unlike ARM's cached SR.
                frame->sr = BE16(sr);
                frame->pc = BE32(pc);
                frame->vector = BE16(vector);
                ctx->A[7].u32 = BE32(sp);
                sr = (sr | SR_S) & ~(SR_T0 | SR_T1 | SR_IPL);
                ctx->SR = BE16(sr | (level << SRB_IPL));
                uint32_t vbr = BE32(ctx->VBR);
                pc = BE32(*(volatile uint32_t*)(uintptr_t)(vbr + vector));
            }
        }

        if (likely(BE32(ctx->CACR) & CACR_IE)) {
            if (last_pc == pc) {
                pc = executeCode(code, ctx, pc);
                continue;
            }
            void* found = FindUnitQuick(pc);
            if (found != NULL) {
                m68k_last_pc = pc;
                code = found;
                pc = executeCode(code, ctx, pc);
                continue;
            }
            saveContext(ctx, pc);
            struct M68KTranslationUnit* unit = FindUnitNoLRU(pc);
            if (unit) { unit = M68K_VerifyUnit(unit); }
            if (!unit) { unit = M68K_GetTranslationUnit((void*)(uintptr_t)pc); }
            if (!unit) { translationFailed(pc); }
#if EMU68_USE_LRU
            LRU_InsertBlock(unit);
#endif
            pc = loadContext(ctx);
            m68k_last_pc = pc;
            code = unit->mt_ARMEntryPoint;
            pc = executeCode(code, ctx, pc);
        } else {
            m68k_last_pc = UINT32_MAX;
            saveContext(ctx, pc);
            struct M68KTranslationUnit* unit = FindUnitNoLRU(pc);
            if (likely(unit != NULL)) { unit = M68K_VerifyUnitCRC32(unit); }
            if (unlikely(unit == NULL)) { unit = M68K_GetTranslationUnit((void*)(uintptr_t)pc); }
            if (!unit) { translationFailed(pc); }
            pc = loadContext(ctx);
            code = unit->mt_ARMEntryPoint;
            pc = executeCode(code, ctx, pc);
        }
    }
}

void M68kReportInterrupt(int irq)
{
    struct M68KState* ctx = __m68k_state;
    if (irq == 1) {
        if (!pcReportAmigaInterrupt(ctx)) {
            ctx->INTF.ARM = 1;
        }
    }
    else if (irq == 2) { ctx->INTF.ARM_err = 1; }
}
