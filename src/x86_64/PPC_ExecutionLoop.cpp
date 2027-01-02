/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#define restrict __restrict__

#include <emu68/List>
#include <emu68/LRUCache>
#include <cpuid.h>

#include "PPC.h"
#include <emu68/x86_64/PPC_MMU.hpp>
#include "config.h"
#include "support.h"
#include <emu68/ppc/PPCFirmware.hpp>
#include "emu68/jit_control.h"
#include "emu68/pc/amiga.h"
#include "tlsf.h"
#include "spinlock.h"
#include "mmu.h"
#include "emu68/x86_64/mmu.h"
#include "emu68/x86_64/timer.h"
#include "emu68/pc/timer.h"

namespace Emu68::PPC {

LRUCache __used__ cache __attribute__((aligned(64)));
#if EMU68_PPC_CHAINING
JumpCache jump_cache;
#endif
__attribute__((aligned(4096))) uint8_t ppc_tmp_stack[65536];
__attribute__((aligned(4096))) uint8_t ppc_vectors[PPC_VECTOR_SIZE];
__attribute__((aligned(4096)))
#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
#include <ppc_rom.h>
#else
#include "../boards/ppc_rom.h"
#endif

List<PPCTranslationUnit> ICache[EMU68_HASHSIZE] __attribute__((aligned(256)));
List<TranslationUnitLRU> LRU;
extern TLSF jit_ppc;
extern PPCTranslatorContext local_translator;
extern PPCLocalState* local_state;

PPCTranslationUnit* ppcVerifyUnit(PPCTranslationUnit* unit);
PPCTranslationUnit* PPC_GetTranslationUnit(uint32_t* ppccodeptr);

// Native units keep PC in R14D and flush their guest register caches on exit.
// Host-only cache/context state replaces the resident ARM SIMD lanes.
uint32_t ppc_last_pc = UINT32_MAX;
PPCState* ppc_context;
static void* native_code;
uint64_t native_counter_start;

static bool matchesPage(const PPCTranslationUnit* unit, uint32_t physical)
{
    return unit->ptu_DataRelocated == bool(GET_HOST_CTX()->MSR & BE32(MSR_DR)) && (unit->ptu_PPCLow ^ physical) < TranslationLookasideBuffer::PAGE_BYTES;
}

static uint32_t* FindUnitQuick(uint32_t pc, uint32_t physical)
{
#if EMU68_USE_LRU
    // The address-only cache cannot distinguish two mappings of the same PC.
    if (likely(!(GET_HOST_CTX()->MSR & BE32(MSR_IR | MSR_DR)))) {
        uint32_t* code = cache.findBlock(pc);
        if (likely(code != nullptr)) { return code; }
    }
#endif
    union {
        struct { uint32_t epoch, address; } parts;
        uint64_t key;
    } key = { .parts = { GET_EPOCH(), PowerPCMMU::unitKey(*GET_HOST_CTX(), pc) } };

    uint32_t hash = (pc >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
    for (auto node : ICache[hash]) {
        if (node->ptu_Key == key.key && matchesPage(node, physical)) {
            __builtin_prefetch(node->ptu_HostEntryPoint, 0, 3);
#if EMU68_USE_LRU
            if (!(GET_HOST_CTX()->MSR & BE32(MSR_IR | MSR_DR))) { cache.insertBlock(pc, (uint32_t*)node->ptu_HostEntryPoint); }
#endif
            return (uint32_t*)node->ptu_HostEntryPoint;
        }
    }
    return nullptr;
}

static __attribute__((noreturn)) void translationFailed(uint32_t pc)
{
    kprintf("[PPC] Unable to translate unit at %08x\n", pc);
    __builtin_trap();
}

static __attribute__((always_inline)) inline uint32_t executeCode(void* code, PPCState* ctx, uint32_t pc, uintptr_t& slot)
{
    register uint32_t native_pc __asm__("r14") = pc;
    register PPCState* native_ctx __asm__("r15") = ctx;
    // As in the M68k loop, save the C caller's registers once at loop entry.
    // The JIT may change every other GPR/XMM register, including SysV callee
    // saves. Build with no red zone and an omitted frame pointer.
    __asm__ volatile("call *%3"
        : "+r"(native_pc), "=a"(slot)
        : "r"(native_ctx), "m"(code)
        : "rcx", "rdx", "rbx", "rbp", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "r13",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7",
          "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15", "cc", "memory");
    return native_pc;
}

void PPCMainLoop()
{
    PPCState* ctx = GET_HOST_CTX();
    cache.invalidateAll();
#if EMU68_PPC_CHAINING
    jump_cache.invalidateAll();
#endif
    uint32_t pc = BE32(ctx->PC);
    ppc_mmu_regs seen = {};
    uintptr_t slot = 0;
#if EMU68_PPC_CHAINING
    uint64_t slot_epoch = 0;
#endif

    for (;;) {
        uint32_t last_pc = ppc_last_pc;
        if (unlikely(pc == 0)) {
            ctx->PC = BE32(pc);
            return;
        }

        if (unlikely(ctx->INT64)) {
            if (unlikely(ctx->INT.RESET)) {
                mmuClearReservation();
                ctx->INT64 = 0;
                ctx->PC = BE32(pc);
                return;
            }

            if (ctx->INT.MMU && PowerPCMMU::synchronize(*ctx, seen)) {
                ctx->JIT_EPOCH = JIT_EPOCH_NEXT_UNITS(ctx->JIT_EPOCH);
                cache.invalidateAll();
                slot = 0;
                last_pc = UINT32_MAX;
            }

            uint32_t vector = 0;
            uint32_t msr = BE32(ctx->MSR);
            // Preserve the original priority: a pending external interrupt
            // prevents checking DEC even when EE masks both sources.
            const uint8_t ext = ctx->INT.EXT;
            if (ext || ctx->INT.IPL) {
                if (msr & MSR_EE) {
                    // Only the doorbell clears on delivery. IPL is a level.
                    if (ext) {
                        ctx->INT.EXT = 0;
                    }
                    vector = 0x500;
                }
            } else if (ctx->INT.DEC) {
                if (msr & MSR_EE) {
                    ctx->INT.DEC = 0;
                    vector = 0x900;
                }
            }
            if (vector) {
                slot = 0;
                // A task entered through the interrupt must not inherit LWARX.
                mmuClearReservation();
                ctx->SRR0 = BE32(pc);
                ctx->SRR1 = ctx->MSR;
                if (msr & MSR_IP) { vector |= 0xfff00000; }
                ctx->MSR = BE32(msr & (MSR_IP | MSR_ILE));
                last_pc = UINT32_MAX;
                pc = vector;
            }
        }

        uint32_t physical = pc;
        if (ctx->MSR & BE32(MSR_IR)) {
            auto fetch = PowerPCMMU::translate(*ctx, PowerPCMMU::Access::Fetch, pc);
            if (unlikely(fetch.fault != PowerPCMMU::Fault::None)) {
                slot = 0;
                pc = PowerPCMMU::storageException(*ctx, PowerPCMMU::Access::Fetch, fetch.fault, pc, pc);
                physical = pc;
            } else {
                physical = fetch.physical;
            }
            last_pc = UINT32_MAX;
        }

        if (last_pc != pc || (ctx->MSR & BE32(MSR_DR))) {
            uint32_t* code = FindUnitQuick(pc, physical);
            if (likely(code != nullptr)) {
                ppc_last_pc = pc;
                native_code = code;
            } else {
                ctx->PC = BE32(pc);
                uint32_t copy_pc = BE32(GET_HOST_CTX()->PC);
                PPCTranslationUnit* node = nullptr;
                uint32_t hash = (copy_pc >> EMU68_HASHSHIFT) & EMU68_HASHMASK;
                for (auto candidate : ICache[hash]) {
                    if (candidate->ptu_PPCAddress == PowerPCMMU::unitKey(*ctx, copy_pc) && matchesPage(candidate, physical)) {
                        node = ppcVerifyUnit(candidate);
                        break;
                    }
                }
                if (!node) { node = PPC_GetTranslationUnit((uint32_t*)(uintptr_t)copy_pc); }
                // A failed native translation must not execute a prefix or
                // look like a normal standalone return.
                if (!node) { translationFailed(copy_pc); }
#if EMU68_USE_LRU
                if (!(GET_HOST_CTX()->MSR & BE32(MSR_IR | MSR_DR))) { cache.insertBlock(pc, (uint32_t*)node->ptu_HostEntryPoint); }
#endif
                ctx = GET_HOST_CTX();
                pc = BE32(ctx->PC);
                ppc_last_pc = pc;
                native_code = node->ptu_HostEntryPoint;
            }
        }
        if (ctx->MSR & BE32(MSR_IR | MSR_DR)) { ppc_last_pc = UINT32_MAX; }
#if EMU68_PPC_CHAINING
        // Translation may have evicted the originating unit. Check its
        // generation before dereferencing even the guest address in the slot.
        if (slot && slot_epoch == ctx->JIT_EPOCH) {
            auto* writable = reinterpret_cast<uint8_t*>(slot & ~UINT64_C(0x0000001000000000));
            // x86 instructions are variable-length, so the slot can be unaligned.
            uint32_t target;
            __builtin_memcpy(&target, writable + offsetof(ChainSlot, cs_PPCAddress), sizeof(target));
            if (target == pc) {
                ChainSlot link = {uintptr_t(native_code), slot_epoch, target};
                __builtin_memcpy(writable, &link, offsetof(ChainSlot, cs_PPCAddress));
            }
        } else if (!slot && !(ctx->MSR & BE32(MSR_IR | MSR_DR))) {
            // The key has no physical page or data relocation mode.
            jump_cache.insert(ctx->JIT_EPOCH, pc, static_cast<uint32_t*>(native_code));
        }
#endif
        pc = executeCode(native_code, ctx, pc, slot);
#if EMU68_PPC_CHAINING
        slot_epoch = ctx->JIT_EPOCH;
#endif
    }
}

} // namespace Emu68::PPC

spinlock_t PPCStart;
uint32_t ppc_boot_addr;
extern struct M68KState* volatile __m68k_state;

static __attribute__((noreturn)) void startupFailure(const char* reason)
{
    kprintf("[PPC] Startup failed: %s\n", reason);
    for (;;) { cpu_wait(); }
}

extern "C" void InitPPC()
{
    // Initialize before the secondary signals that it is ready.
    PPCStart.lock = 1;

    kprintf("[PPC] InitPPC()\n");
    kprintf("[PPC] Setting up LRU\n");
    kprintf("[PPC] LRU Cache @ %p\n", &Emu68::PPC::cache);
    kprintf("[PPC] Setting up ICache\n");

    constexpr size_t code_size = (JCCB_INSN_DEPTH_MASK + 1) * 16 * 64;
    auto* code = (uint8_t*)tlsf_malloc_aligned(tlsf, code_size, 64);
    if (!code) { startupFailure("Unable to allocate translation buffer"); }
    Emu68::PPC::local_translator.reset(code, code_size);
    // Detect once on the CPU that runs the PPC translator. Unit resets keep this setting.
    unsigned eax, ebx, ecx, edx;
    __cpuid(1, eax, ebx, ecx, edx);
    Emu68::PPC::local_translator.setMovbe((ecx & bit_MOVBE) != 0);

    kprintf("[PPC] Temporary code at %p\n", code);
    Emu68::PPC::local_state = (Emu68::PPC::PPCLocalState*)tlsf_malloc(tlsf,
        sizeof(Emu68::PPC::PPCLocalState) * (JCCB_INSN_DEPTH_MASK + 1) * 2);
    if (!Emu68::PPC::local_state) { startupFailure("Unable to allocate local state"); }
    kprintf("[PPC] ICache array at %p\n", Emu68::PPC::ICache);

    Emu68::PPC::mapPPCFirmware(Emu68::PPC::ppc_rom_img);
    kprintf("[PPC] Mapping PPC boot stack at 0x%08x - 0x%08x\n",
        0xfff00000 - sizeof(Emu68::PPC::ppc_tmp_stack), 0xfff00000 - 1);
    mmu_map(mmu_virt2phys((uintptr_t)Emu68::PPC::ppc_tmp_stack),
        0xfff00000 - sizeof(Emu68::PPC::ppc_tmp_stack), sizeof(Emu68::PPC::ppc_tmp_stack),
        MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_CACHED, 0);
}

/*
    Handshake between the core resetting the Amiga and the PPC core. g_ppc_hold is written by the
    resetting core only, g_ppc_run_state by the PPC core only. Each side writes its own variable
    first and reads the other one afterwards (both sequentially consistent), so a reset arriving
    while the PPC is starting up is always seen by at least one of them: either the PPC does not
    enter its main loop, or the resetting core sees it running and stops it with INT.RESET.
    The three flags used before skipped the pause between a resume and the PPC entering its main
    loop, and could leave the PPC parked for good after a pause timeout.
*/
enum { PPC_PARKED = 0, PPC_RUNNING = 1 };
static uint32_t g_ppc_run_state = PPC_PARKED;
static uint32_t g_ppc_hold = 0u;

extern "C" void PPC_PauseForReset(void)
{
    // Give the interrupt lines back to the 68k before rebooting.
    if (__m68k_state) {
        __m68k_state->JIT_CONTROL2 &= ~BE32(JC2F_DISOWN_IPL);
    }

    /* From now on the PPC core will not enter its main loop */
    __atomic_store_n(&g_ppc_hold, 1u, __ATOMIC_SEQ_CST);

    /* Not started yet, or parked already */
    if (__atomic_load_n(&g_ppc_run_state, __ATOMIC_SEQ_CST) != PPC_RUNNING || !Emu68::PPC::ppc_context) {
        return;
    }

    Emu68::PPC::ppc_context->INT.RESET = 1u;

    const uint64_t start = pcTimerCount();
    const uint64_t limit = pcTimerDelayTicks(200000);

    while (__atomic_load_n(&g_ppc_run_state, __ATOMIC_ACQUIRE) == PPC_RUNNING) {
        if (pcTimerCount() - start >= limit) {
            kprintf("[PPC] WARNING: PauseForReset timeout!\n");
            break;
        }
        __asm__ volatile("pause");
    }
}

/* After PPC_PauseForReset(): nonzero if the PPC did not stop in time */
extern "C" int PPC_IsRunning(void)
{
    return __atomic_load_n(&g_ppc_run_state, __ATOMIC_ACQUIRE) == PPC_RUNNING;
}

extern "C" void PPC_ResumeAfterReset(void)
{
    /*
        Drop a PPC request still pending from before the reset. Only the interrupt server of
        powerpc.library clears it, and that one does not exist yet in the rebooting system.
        There is no M68k state yet when the Amiga is reset during early boot.
    */
    if (__m68k_state) {
        __m68k_state->INTF.PPC = 0;
    }

    /* Unconditional: also after a pause that timed out, or one that found the PPC not running */
    __atomic_store_n(&g_ppc_hold, 0u, __ATOMIC_RELEASE);
}

/* Wait until no Amiga reset is in progress, then mark the PPC as running */
static void PPC_EnterRunning(void)
{
    for (;;) {
        while (__atomic_load_n(&g_ppc_hold, __ATOMIC_ACQUIRE)) {
            __asm__ volatile("pause");
        }

        __atomic_store_n(&g_ppc_run_state, PPC_RUNNING, __ATOMIC_SEQ_CST);

        if (!__atomic_load_n(&g_ppc_hold, __ATOMIC_SEQ_CST)) {
            return;
        }

        /* A reset has started in the meantime, step back */
        __atomic_store_n(&g_ppc_run_state, PPC_PARKED, __ATOMIC_RELEASE);
    }
}

extern "C" void StartupPPC()
{
    static Emu68::PPC::PPCState ppc;
    extern uint16_t* framebuffer;
    extern uint32_t pitch;
    extern uint32_t fb_width;
    extern uint32_t fb_height;
    uint64_t next_epoch = 0;
    bool first_boot = true;

    Emu68::PPC::ppc_context = &ppc;

    for (;;) {
        Emu68::PPC::InitContext(&ppc);

        // FPSCR is clear. Restore round-to-nearest on the host as well.
        const uint32_t mxcsr = 0x1f80;
        __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");

        ppc.JIT_EPOCH = next_epoch;
#if EMU68_PPC_CHAINING
        ppc.JUMP_CACHE = Emu68::PPC::jump_cache.getTargets();
#endif
        Emu68::PPC::ppc_last_pc = UINT32_MAX;

        if (first_boot) {
            kprintf("[PPC] Waiting for startup\n");
            spinlock_acquire(&PPCStart);
            kprintf("[PPC] Starting up!\n");
        } else {
            kprintf("[PPC] Restarting after Amiga reset...\n");
        }

        PPC_EnterRunning();

        ppc.GPR[3] = BE32((uint32_t)(uintptr_t)framebuffer);
        ppc.GPR[4] = BE32(fb_width);
        ppc.GPR[5] = BE32(fb_height);
        ppc.GPR[6] = BE32(pitch);
        ppc.CTR = BE32(ppc_boot_addr);

        if (first_boot) {
            Emu68::PPC::PrintContext(&ppc);

            const char* error = ppcTimerInit(PPC_TIMER_VECTOR);
            if (error) {
                startupFailure(error);
            }

            uint32_t low, high;
            __asm__ volatile("lfence; rdtsc" : "=a"(low), "=d"(high) : : "memory");
            Emu68::PPC::native_counter_start = ((uint64_t)high << 32) | low;
            first_boot = false;
        }

        if (__m68k_state) {
            __m68k_state->PPC_EE_FLAG = &ppc.INT.EXT;
            __m68k_state->PPC_IPL_FLAG = &ppc.INT.IPL;
            ppc.M68K_FLAG = &__m68k_state->INTF.PPC;
#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
            // Ownership may have changed before the PPC was started.
            if (BE32(__m68k_state->JIT_CONTROL2) & JC2F_DISOWN_IPL) {
                pcRefreshIPL();
            }
#endif
        }

        __asm__ volatile("sti" : : : "memory");
        Emu68::PPC::PPCMainLoop();
        __asm__ volatile("cli" : : : "memory");

        ppcStopDecrementer();

        // A standalone PPC executable returns through PC zero, without a 68k RESET.
        if (ppc_boot_addr && !ppc.PC) {
            __atomic_store_n(&g_ppc_run_state, PPC_PARKED, __ATOMIC_RELEASE);
            Emu68::PPC::PrintContext(&ppc);
            return;
        }

        next_epoch = ppc.JIT_EPOCH + 1;
        Emu68::PPC::jit_ppc.reset();
        Emu68::PPC::LRU.clear();
        for (auto& bucket : Emu68::PPC::ICache) {
            bucket.clear();
        }

        // Discard any powerpc.library base left in the boot stack before parking.
        bzero(Emu68::PPC::ppc_tmp_stack, sizeof(Emu68::PPC::ppc_tmp_stack));

        // Restore the firmware vectors before the next PPC boot.
        Emu68::PPC::reloadPPCVectors(Emu68::PPC::ppc_rom_img);

        __atomic_store_n(&g_ppc_run_state, PPC_PARKED, __ATOMIC_RELEASE);
    }
}

extern "C" void PPCReportInterrupt(int interrupt)
{
    Emu68::PPC::PPCState* ctx = Emu68::PPC::GET_HOST_CTX();
    switch (interrupt) {
        case 0x900:
            ctx->INT.DEC = 1;
            break;
        case 0x500:
            ctx->INT.EXT = 1;
            break;
    }
}

uint32_t powerpc_rom_size = sizeof(Emu68::PPC::ppc_rom_img);
uint32_t powerpc_stack_size = sizeof(Emu68::PPC::ppc_tmp_stack);
