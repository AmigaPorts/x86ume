/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/x86_64/acpi_work.h"
#pragma GCC target("general-regs-only")

uintptr_t cpuPrepareAcpiWork(uintptr_t top, void (*entry)(void))
{
    uintptr_t* frame = (uintptr_t*)(top - 64);
    for (unsigned i = 0; i < 6; ++i) { frame[i] = 0; }
    frame[6] = (uintptr_t)entry;
    frame[7] = 0; // Entry cannot return; keep SysV RSP alignment at its first call.
    return (uintptr_t)frame;
}

__asm__(
".text\n.global cpuSwitchAcpiWork\n.type cpuSwitchAcpiWork, @function\n"
"cpuSwitchAcpiWork:\n"
"    push %rbx\n    push %rbp\n    push %r12\n    push %r13\n    push %r14\n    push %r15\n"
"    mov %rsp, (%rdi)\n    mov %rsi, %rsp\n"
"    pop %r15\n    pop %r14\n    pop %r13\n    pop %r12\n    pop %rbp\n    pop %rbx\n    ret\n"
".size cpuSwitchAcpiWork, .-cpuSwitchAcpiWork\n"
);
