/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/x86_64/descriptor.h"

#include <stddef.h>

#pragma GCC target("general-regs-only")

_Static_assert(sizeof(struct CpuTaskState) == 104, "64-bit TSS size");
_Static_assert(offsetof(struct CpuTaskState, rsp) == 4, "64-bit TSS RSP offset");
_Static_assert(offsetof(struct CpuTaskState, ist) == 36, "64-bit TSS IST offset");
_Static_assert(offsetof(struct CpuTaskState, io_bitmap) == 102, "64-bit TSS I/O bitmap offset");

static int validAddress(uintptr_t address)
{
    return address && (address >> 47 == 0 || address >> 47 == 0x1ffff);
}

const char* cpuInitTables(struct CpuTables* tables, const struct CpuVector vectors[256],
    uintptr_t kernel_stack, uintptr_t nmi_stack, uintptr_t fault_stack)
{
    if (!tables || ((uintptr_t)tables & 15) || !vectors) {
        return "CPU descriptor tables require aligned storage and explicit vectors";
    }
    if (!validAddress(kernel_stack) || !validAddress(nmi_stack) || !validAddress(fault_stack) ||
        ((kernel_stack | nmi_stack | fault_stack) & 15) || kernel_stack == nmi_stack ||
        kernel_stack == fault_stack || nmi_stack == fault_stack) {
        return "CPU descriptor tables require separate, aligned stack tops";
    }
    for (unsigned i = 0; i < 256; ++i) {
        if (!validAddress((uintptr_t)vectors[i].handler) || vectors[i].privilege > 3) {
            return "CPU descriptor tables require valid handlers and gate privileges";
        }
    }

    tables->gdt[0] = 0;
    tables->gdt[1] = UINT64_C(0x00cf9b000000ffff); // Bootstrap compatibility code.
    tables->gdt[2] = UINT64_C(0x00cf93000000ffff); // Kernel data.
    tables->gdt[3] = UINT64_C(0x00af9b000000ffff); // 64-bit kernel code.
    tables->gdt[4] = UINT64_C(0x00cff3000000ffff); // User data.
    tables->gdt[5] = UINT64_C(0x00affb000000ffff); // 64-bit user code.
    uintptr_t tss = (uintptr_t)&tables->tss;
    tables->gdt[6] = (sizeof(tables->tss) - 1) | ((tss & 0xffffff) << 16) |
        UINT64_C(0x890000000000) | ((tss & 0xff000000) << 32);
    tables->gdt[7] = tss >> 32;

    uint8_t* bytes = (uint8_t*)&tables->tss;
    for (unsigned i = 0; i < sizeof(tables->tss); ++i) {
        bytes[i] = 0;
    }
    tables->tss.rsp[0] = kernel_stack;
    tables->tss.ist[0] = nmi_stack;
    tables->tss.ist[1] = fault_stack;
    // An offset beyond the TSS limit denies user-mode port access.
    tables->tss.io_bitmap = sizeof(tables->tss);
    for (unsigned i = 0; i < 256; ++i) {
        uintptr_t address = (uintptr_t)vectors[i].handler;
        unsigned ist = i == 2 ? 1 : i == 8 ? 2 : 0;
        tables->idt[i][0] = (address & 0xffff) | ((uint64_t)X86_KERNEL_CODE << 16) |
            ((uint64_t)ist << 32) | UINT64_C(0x8e0000000000) |
            ((uint64_t)vectors[i].privilege << 45) | ((address & 0xffff0000) << 32);
        tables->idt[i][1] = address >> 32;
    }
    return NULL;
}

const char* cpuLoadTables(struct CpuTables* tables)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    if (flags & (1u << 9)) {
        return "CPU descriptor installation requires IRQs masked";
    }
    if (!tables || ((uintptr_t)tables & 15) || ((tables->gdt[6] >> 40) & 0xff) != 0x89) {
        return "CPU descriptor installation requires an inactive task state";
    }
    struct {
        uint16_t limit;
        uintptr_t address;
    } __attribute__((packed)) gdtr = { sizeof(tables->gdt) - 1, (uintptr_t)tables->gdt },
        idtr = { sizeof(tables->idt) - 1, (uintptr_t)tables->idt };

    __asm__ volatile(
        "lgdt %0\n"
        "pushq %2; lea 1f(%%rip), %%rax; push %%rax; lretq\n"
        "1: mov %3, %%eax; mov %%ax, %%ds; mov %%ax, %%es; mov %%ax, %%ss\n"
        "mov %4, %%eax; ltr %%ax\n"
        "lidt %1\n"
        : : "m"(gdtr), "m"(idtr), "i"(X86_KERNEL_CODE), "i"(X86_KERNEL_DATA), "i"(X86_TASK_STATE)
        : "rax", "memory");
    return NULL;
}
