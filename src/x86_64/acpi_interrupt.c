/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/x86_64/acpi_interrupt.h"
#include "emu68/x86_64/descriptor.h"
#include "emu68/x86_64/mmu.h"
#include "emu68/pc/acpi_interrupt.h"
#include "support.h"
#pragma GCC target("general-regs-only")

struct AcpiIdtr {
    uint16_t limit;
    uintptr_t address;
} __attribute__((packed));

static uint64_t firmware_idt[256][2] __attribute__((aligned(16)));
static struct AcpiIdtr previous_idt;
static int installed;
void cpuAcpiInterrupt(void);

static uint32_t readApic(unsigned offset)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(0x1b));
    if (low & (1u << 10)) {
        __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(0x800 + offset / 16));
        return low;
    }
    return rd32le(X86_APIC_VIRT_BASE + offset);
}

int cpuAcpiInterruptPending(void)
{
    unsigned bank = (X86_ACPI_VECTOR / 32) * 16;
    return !!((readApic(0x100 + bank) | readApic(0x200 + bank)) &
        (1u << (X86_ACPI_VECTOR & 31)));
}

static int interruptsMasked(void)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    return !(flags & 512);
}

const char* cpuBeginAcpiInterrupts(void)
{
    if (installed || !interruptsMasked()) { return "ACPI IDT requires masked IRQs and inactive ownership"; }
    for (unsigned bank = 0; bank < 8; ++bank) {
        if (readApic(0x100 + 16 * bank)) { return "ACPI IDT cannot replace an active interrupt entry"; }
    }
    if (cpuAcpiInterruptPending()) { return "ACPI vector has an outstanding interrupt"; }
    struct AcpiIdtr original;
    __asm__ volatile("sidt %0" : "=m"(original));
    if (original.limit != sizeof(firmware_idt) - 1 || !original.address) {
        return "ACPI IDT requires all 256 existing entries";
    }
    const uint64_t (*entries)[2] = (const void*)original.address;
    for (unsigned i = 0; i < 256; ++i) {
        firmware_idt[i][0] = entries[i][0];
        firmware_idt[i][1] = entries[i][1];
    }
    uintptr_t address = (uintptr_t)cpuAcpiInterrupt;
    firmware_idt[X86_ACPI_VECTOR][0] = (address & 65535) | ((uint64_t)X86_KERNEL_CODE << 16) |
        UINT64_C(0x8e0000000000) | ((address & UINT64_C(0xffff0000)) << 32);
    firmware_idt[X86_ACPI_VECTOR][1] = address >> 32;
    previous_idt = original;
    struct AcpiIdtr replacement = {sizeof(firmware_idt) - 1, (uintptr_t)firmware_idt};
    __asm__ volatile("lidt %0" : : "m"(replacement) : "memory");
    installed = 1;
    return NULL;
}

const char* cpuEndAcpiInterrupts(void)
{
    if (!installed || !interruptsMasked()) { return "ACPI IDT teardown requires masked IRQs and ownership"; }
    struct AcpiIdtr current;
    __asm__ volatile("sidt %0" : "=m"(current));
    if (current.address != (uintptr_t)firmware_idt || current.limit != sizeof(firmware_idt) - 1) {
        return "ACPI IDT ownership changed";
    }
    if (cpuAcpiInterruptPending()) { return "ACPI vector still has an outstanding interrupt"; }
    __asm__ volatile("lidt %0" : : "m"(previous_idt) : "memory");
    installed = 0;
    return NULL;
}

__asm__(
".pushsection .vectors, \"ax\", @progbits\n"
".global cpuAcpiInterrupt\n.type cpuAcpiInterrupt, @function\n"
"cpuAcpiInterrupt:\n"
"    push %rax\n    push %rbx\n    push %rcx\n    push %rdx\n"
"    push %rsi\n    push %rdi\n    push %rbp\n"
"    push %r8\n    push %r9\n    push %r10\n    push %r11\n"
"    push %r12\n    push %r13\n    push %r14\n    push %r15\n"
"    cld\n    mov %rsp, %rbp\n    sub $832, %rsp\n    and $-64, %rsp\n"
"    mov %rsp, %rdi\n    call cpuSaveFpState\n"
"    fninit\n    ldmxcsr .LacpiMxcsr(%rip)\n"
"    call pcServiceAcpiInterrupt\n"
"    mov %rsp, %rdi\n    call cpuRestoreFpState\n    mov %rbp, %rsp\n"
"    pop %r15\n    pop %r14\n    pop %r13\n    pop %r12\n"
"    pop %r11\n    pop %r10\n    pop %r9\n    pop %r8\n"
"    pop %rbp\n    pop %rdi\n    pop %rsi\n"
"    pop %rdx\n    pop %rcx\n    pop %rbx\n    pop %rax\n    iretq\n"
".size cpuAcpiInterrupt, .-cpuAcpiInterrupt\n.popsection\n"
".pushsection .rodata\n.balign 4\n.LacpiMxcsr: .long 0x1f80\n.popsection\n"
);
