/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/x86_64/mmu.h"

#include "mmu.h"
#include "spinlock.h"
#include "support.h"

static spinlock_t tlb_lock;
static unsigned online_cpus;
static unsigned pending_cpus;
static uint32_t apic_ids[4];

static __attribute__((target("general-regs-only"))) uint64_t readMsr(uint32_t index)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(index));
    return ((uint64_t)high << 32) | low;
}

static void writeMsr(uint32_t index, uint64_t value)
{
    __asm__ volatile("wrmsr" : : "c"(index), "a"((uint32_t)value), "d"((uint32_t)(value >> 32)) : "memory");
}

static __attribute__((target("general-regs-only"))) void invalidateLocal(void)
{
    uintptr_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    // A PGE transition flushes global entries as well as ordinary translations.
    __asm__ volatile("mov %0, %%cr4; mov %1, %%cr4" : : "r"(cr4 ^ 0x80), "r"(cr4) : "memory");
}

static __attribute__((target("general-regs-only"))) uint32_t apicId(void)
{
    if (readMsr(0x1b) & (1u << 10)) {
        return readMsr(0x802);
    }
    return rd32le(X86_APIC_VIRT_BASE + 0x20) >> 24;
}

static void sendNmi(uint32_t destination)
{
    if (readMsr(0x1b) & (1u << 10)) {
        // x2APIC WRMSR is not serializing: publish page-table changes and the
        // pending mask before the target can receive its invalidation NMI.
        __asm__ volatile("mfence; lfence" : : : "memory");
        writeMsr(0x830, ((uint64_t)destination << 32) | 0x400);
    } else {
        while (rd32le(X86_APIC_VIRT_BASE + 0x300) & 0x1000) {
            __asm__ volatile("pause");
        }
        wr32le(X86_APIC_VIRT_BASE + 0x310, destination << 24);
        wr32le(X86_APIC_VIRT_BASE + 0x300, 0x400);
        while (rd32le(X86_APIC_VIRT_BASE + 0x300) & 0x1000) {
            __asm__ volatile("pause");
        }
    }
}

void mmuCpuInit(unsigned cpu_index)
{
    if (cpu_index >= 4) {
        kprintf("[MMU] Invalid CPU index %d\n", cpu_index);
        for (;;) {
            cpu_wait();
        }
    }
    uint64_t apic = readMsr(0x1b);
    // cpuInitInterrupts establishes the mapping, masks local sources and
    // selects the spurious vector before this CPU can receive TLB requests.
    uint32_t svr = 0;
    if (apic & (1u << 11)) {
        svr = apic & (1u << 10) ? readMsr(0x80f) : rd32le(X86_APIC_VIRT_BASE + 0xf0);
    }
    if (!(apic & (1u << 11)) || !(svr & (1u << 8))) {
        kprintf("[MMU] Local APIC is not initialized\n");
        for (;;) {
            cpu_wait();
        }
    }
    spinlock_acquire(&tlb_lock);
    apic_ids[cpu_index] = apicId();
    invalidateLocal();
    __atomic_fetch_or(&online_cpus, 1u << cpu_index, __ATOMIC_RELEASE);
    spinlock_release(&tlb_lock);
}

int mmuIsBootstrapOnly(void)
{
    return (readMsr(0x1b) & (1U << 8)) && __atomic_load_n(&online_cpus, __ATOMIC_ACQUIRE) <= 1;
}

void mmuInvalidateTlb(void)
{
    spinlock_acquire(&tlb_lock);
    unsigned targets = __atomic_load_n(&online_cpus, __ATOMIC_ACQUIRE);
    if (targets) {
        uint32_t self = apicId();
        for (unsigned i = 0; i < 4; ++i) {
            if (apic_ids[i] == self) {
                targets &= ~(1u << i);
            }
        }
    }
    __atomic_store_n(&pending_cpus, targets, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 4; ++i) {
        if (targets & (1u << i)) {
            sendNmi(apic_ids[i]);
        }
    }
    invalidateLocal();
    while (__atomic_load_n(&pending_cpus, __ATOMIC_ACQUIRE)) {
        __asm__ volatile("pause");
    }
    spinlock_release(&tlb_lock);
}

static void mmuAcknowledgeTlb(void) __attribute__((used, target("general-regs-only")));
static void mmuAcknowledgeTlb(void)
{
    // No locks or FP/vector instructions: this can interrupt a mapper waiting
    // for another CPU. The assembly entry preserves every general register.
    uint32_t self = apicId();
    for (unsigned i = 0; i < 4; ++i) {
        unsigned bit = 1u << i;
        if (apic_ids[i] == self && (__atomic_load_n(&pending_cpus, __ATOMIC_ACQUIRE) & bit)) {
            invalidateLocal();
            __atomic_fetch_and(&pending_cpus, ~bit, __ATOMIC_RELEASE);
            return;
        }
    }
    // No TLB request owns this NMI; do not silently consume an unexpected NMI.
    __asm__ volatile("cli");
    for (;;) {
        __asm__ volatile("hlt");
    }
}

__asm__(
".text\n"
".global mmuTlbInterrupt\n"
".type mmuTlbInterrupt, @function\n"
"mmuTlbInterrupt:\n"
"    push %rax\n    push %rbx\n    push %rcx\n    push %rdx\n"
"    push %rsi\n    push %rdi\n    push %rbp\n"
"    push %r8\n    push %r9\n    push %r10\n    push %r11\n"
"    push %r12\n    push %r13\n    push %r14\n    push %r15\n"
"    cld\n    call mmuAcknowledgeTlb\n"
"    pop %r15\n    pop %r14\n    pop %r13\n    pop %r12\n"
"    pop %r11\n    pop %r10\n    pop %r9\n    pop %r8\n"
"    pop %rbp\n    pop %rdi\n    pop %rsi\n"
"    pop %rdx\n    pop %rcx\n    pop %rbx\n    pop %rax\n"
"    iretq\n"
".size mmuTlbInterrupt, .-mmuTlbInterrupt\n"
);
