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
#include "emu68/x86_64/M68k_ExecutionLoop.h"
#include "emu68/x86_64/M68k_LRU.h"
#include "emu68/pc/amiga.h"
#include "emu68/pc/autoconfig.h"

extern struct M68KState* __m68k_state;
extern struct List ICache[EMU68_HASHSIZE];

void PPC_PauseForReset(void);
void PPC_ResumeAfterReset(void);

// The PPC is paused and interrupts are masked. Guest drivers own device shutdown.
void reset_hardware(void)
{
    struct M68KState* ctx = __m68k_state;

#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
    pcResetAutoConfig();
    pcInitAmigaAbsent();
    ctx->INTF.IPL = 0;
#endif
    ctx->INTF.ARM = 0;
    ctx->INTF.ARM_err = 0;
    ctx->INTF.NMI = 0;
}

void do_reset(void)
{
    kprintf("[JIT] RESET instruction\n");
    PPC_PauseForReset();

    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    reset_hardware();
    PPC_ResumeAfterReset();
    __asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");
}

// The dispatcher keeps the guest PC, D0, A0 and A7 live between native units.
// Retain the original Load/SaveContext stack-bank boundaries.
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

static void saveResidentRegisters(struct M68KState* ctx, uint32_t d0, uint32_t a0, uint32_t a7)
{
    ctx->D[0].u32 = BE32(d0);
    ctx->A[0].u32 = BE32(a0);
    ctx->A[7].u32 = BE32(a7);
}

static uint32_t* FindUnitQuick(uint32_t pc)
{
#if EMU68_USE_LRU
    uint32_t* code = findCachedBlock(pc);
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
            __builtin_prefetch(unit->mt_HostEntryPoint, 0, 3);
#if EMU68_USE_LRU
            LRU_InsertBlock(unit);
#endif
            return unit->mt_HostEntryPoint;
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
    // A failed translation must never execute a translated prefix
    // or return to startup as if the guest had completed normally.
    kprintf("[JIT] Unable to translate M68k unit at %08x\n", pc);
    __builtin_trap();
}

static void* validateCode(void* code)
{
    // Original SYSValidateUnit path. Resolve the LRU verification tag before
    // the call: x86 has no AArch64 tagged instruction-abort address contract.
    uintptr_t entry = (uintptr_t)code & ~LRU_VERIFY_TAG;
    uintptr_t address = (entry & ~M68K_JIT_EXEC_ALIAS) - offsetof(struct M68KTranslationUnit, mt_HostCode);
    struct M68KTranslationUnit* unit = (void*)address;
    uint32_t pc = unit->mt_M68kAddress;
    unit = M68K_VerifyUnit(unit);
    if (unit) { unit->mt_HostEntryPoint = (void*)entry; }
    else {
        // Verification freed the unit. Variable-length replacement code may
        // occupy a different allocation; never retain the tagged old pointer.
        LRU_InvalidateByARMAddress(code);
        unit = M68K_GetTranslationUnit((void*)(uintptr_t)pc);
        if (!unit) { translationFailed(pc); }
        m68k_last_pc = UINT32_MAX;
    }
    return unit->mt_HostEntryPoint;
}

static __attribute__((noinline, cold)) void* findOrTranslateCode(struct M68KState* ctx, uint32_t pc)
{
    bool cache_enabled = (ctx->CACR & BE32(CACR_IE)) != 0;
    if (!cache_enabled) { m68k_last_pc = UINT32_MAX; }
    saveContext(ctx, pc);
    struct M68KTranslationUnit* unit = FindUnitNoLRU(pc);
    if (unit) {
        unit = cache_enabled ? M68K_VerifyUnit(unit) : M68K_VerifyUnitCRC32(unit);
    }
    if (!unit) { unit = M68K_GetTranslationUnit((void*)(uintptr_t)pc); }
    if (!unit) { translationFailed(pc); }
#if EMU68_USE_LRU
    if (cache_enabled) { LRU_InsertBlock(unit); }
#endif
    return unit->mt_HostEntryPoint;
}

void MainLoop(void)
{
    struct M68KState* ctx = __m68k_state;
    LRU_InvalidateAll();
    ++ctx->JIT_EPOCH;
    uintptr_t returned_slot = 0;
    uint32_t pc = loadContext(ctx);
    register uint32_t d0 __asm__(M68K_NATIVE_REGISTER_NAME(M68K_NATIVE_D0_NUMBER)) = BE32(ctx->D[0].u32);
    register uint32_t a0 __asm__(M68K_NATIVE_REGISTER_NAME(M68K_NATIVE_A0_NUMBER)) = BE32(ctx->A[0].u32);
    register uint32_t a7 __asm__(M68K_NATIVE_A7_NAME) = BE32(ctx->A[7].u32);

    for (;;) {
        if (unlikely(pc == 0)) {
            saveResidentRegisters(ctx, d0, a0, a7);
            saveContext(ctx, pc);
            return;
        }
        if (unlikely(ctx->INT64 != 0)) {
            int level = 0;
            if (ctx->INTF.ARM_err || ctx->INTF.NMI) {
                ctx->INTF.NMI = 0;
                level = 7;
                ctx->INTF.ARM_err = 0;
            } else if (ctx->INTF.ARM) { level = 6; }
            // Keep the PPC request pending until Exec can service PORTS.
            else if (ctx->INTF.PPC && pcAmigaPortsEnabled()) { level = 2; }
#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
            if (ctx->INTF.IPL != 7 && ctx->INTF.IPL > level) {
                level = ctx->INTF.IPL;
            }
#endif
            uint32_t sr = BE16(ctx->SR);
            int mask = (sr & SR_IPL) >> SRB_IPL;
            if (level == 7 || level > mask) {
                saveResidentRegisters(ctx, d0, a0, a7);
                uint32_t sp = a7;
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
                a7 = sp;
                ctx->A[7].u32 = BE32(sp);
                sr = (sr | SR_S) & ~(SR_T0 | SR_T1 | SR_IPL);
                ctx->SR = BE16(sr | (level << SRB_IPL));
                uint32_t vbr = BE32(ctx->VBR);
                pc = BE32(*(volatile uint32_t*)(uintptr_t)(vbr + vector));
                // The handler came from the vector table, independently of the exit.
                returned_slot = 0;
            }
        }

        void* code = (ctx->CACR & BE32(CACR_IE)) ? FindUnitQuick(pc) : NULL;
        if (unlikely(code == NULL || ((uintptr_t)code & LRU_VERIFY_TAG))) {
            saveResidentRegisters(ctx, d0, a0, a7);
            if (code == NULL) {
                code = findOrTranslateCode(ctx, pc);
                pc = loadContext(ctx);
            }
            if ((uintptr_t)code & LRU_VERIFY_TAG) { code = validateCode(code); }
            d0 = BE32(ctx->D[0].u32);
            a0 = BE32(ctx->A[0].u32);
            a7 = BE32(ctx->A[7].u32);
        } else if (returned_slot) {
            // Only link directly to an already verified unit. The slow path
            // can evict the previous unit and invalidate its slot.
            struct ChainSlot* slot = (void*)(returned_slot & ~M68K_JIT_EXEC_ALIAS);

            // A shared RTS can change targets on every call. Rewriting the
            // slot beside the executing code forces instruction refetches.
            // Keep the first verified target until the next invalidation.
            if (slot->cs_Epoch != ctx->JIT_EPOCH) {
                slot->cs_HostEntry = (uintptr_t)code;
                slot->cs_M68kAddress = pc;
                slot->cs_Epoch = ctx->JIT_EPOCH;
            }
        }

        register uint32_t native_pc __asm__("r14") = pc;
        register struct M68KState* native_ctx __asm__("r15") = ctx;
        // The JIT keeps its guest register bank live and uses the SysV stack
        // alignment so translated code can call native helpers.
        __asm__ volatile("call *%[entry]"
            : "+r"(native_pc), "+r"(d0), "+r"(a0), "+r"(a7), [entry] "+b"(code),
              "=a"(returned_slot)
            : "r"(native_ctx)
            : "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11",
              "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
              "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc", "memory");
        pc = native_pc;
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
