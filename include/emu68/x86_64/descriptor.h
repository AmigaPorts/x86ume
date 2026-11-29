/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X86_KERNEL_DATA 0x10
#define X86_KERNEL_CODE 0x18
#define X86_USER_DATA 0x23
#define X86_USER_CODE 0x2b
#define X86_TASK_STATE 0x30

struct CpuVector {
    void (*handler)(void);
    uint8_t privilege;
};

struct CpuTaskState {
    uint32_t reserved0;
    uint64_t rsp[3];
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t io_bitmap;
} __attribute__((packed));

struct CpuTables {
    uint64_t gdt[8];
    uint64_t idt[256][2];
    struct CpuTaskState tss;
} __attribute__((aligned(16)));

// Prepare private, inactive tables for one CPU. The caller owns their lifetime
// and supplies every handler. All gates mask IRQs; NMI uses IST1 and double
// fault uses IST2. Other vectors use the current stack or RSP0 on entry from
// user mode. Stacks and tables must remain resident in supervisor mappings.
// Stack tops are 16-byte aligned; the three stacks must have separate storage.
const char* cpuInitTables(struct CpuTables* tables, const struct CpuVector vectors[256],
    uintptr_t kernel_stack, uintptr_t nmi_stack, uintptr_t fault_stack);

// Install once on the owning CPU, in long mode with IRQs masked, before APIC
// registration. Tables must have been prepared by cpuInitTables and must not
// be moved or modified while active. Leaves FS/GS and their bases unchanged.
const char* cpuLoadTables(struct CpuTables* tables);

#ifdef __cplusplus
}
#endif
