/*
    Copyright © 2020 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#include "emu68/pc/intc.h"

#include "emu68/pc/acpi.h"
#include "emu68/pc/devicetree.h"
#include "emu68/pc/io_apic.h"
#include "emu68/x86_64/interrupt.h"
#include "emu68/x86_64/mmu.h"
#include "intc.h"
#include "mmu.h"
#include "support.h"
#include "tlsf.h"

#define PC_IO_APIC_BASE (X86_APIC_VIRT_BASE + 0x4000)
#define PC_IO_APIC_COUNT_MAX ((UINT64_C(0x40000000) - 0x4000) / 8192)

static struct PcAcpiCpu cpus[4];
static struct PcAcpiCpuNmi nmi_inputs[4];
static struct PcIoApic* controllers;
static uint32_t controller_count;
static uint64_t local_apic_address;
static unsigned topology_ready, online_cpus;

static uint32_t currentCpuId(void)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(0x1b));
    if (low & (1u << 10)) {
        __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(0x802));
        return low;
    }
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    return b >> 24;
}

uint32_t pcCpuId(unsigned cpu_index)
{
    if (cpu_index >= 4 || !__atomic_load_n(&topology_ready, __ATOMIC_ACQUIRE)) { return UINT32_MAX; }
    return cpus[cpu_index].apic_id;
}

struct PcIoApic* pcIoApicForGsi(uint32_t gsi)
{
    if (!__atomic_load_n(&topology_ready, __ATOMIC_ACQUIRE)) { return NULL; }
    for (uint32_t i = 0; i < controller_count; ++i) {
        if (gsi >= controllers[i].gsi_base && gsi - controllers[i].gsi_base < controllers[i].input_count) {
            return &controllers[i];
        }
    }
    return NULL;
}

const char* pcInitCpuInterrupts(unsigned cpu_index)
{
    if (cpu_index >= 4 || !__atomic_load_n(&topology_ready, __ATOMIC_ACQUIRE)) {
        return "PC interrupt topology is unavailable or CPU role is invalid";
    }
    if (currentCpuId() != cpus[cpu_index].apic_id) { return "CPU does not match its assigned role"; }
    if (__atomic_load_n(&online_cpus, __ATOMIC_ACQUIRE) & (1u << cpu_index)) {
        return "CPU interrupt controller is already initialized";
    }
    const char* error = cpuInitInterrupts(local_apic_address, cpus[cpu_index].apic_id,
        nmi_inputs[cpu_index].inputs, nmi_inputs[cpu_index].active_low);
    if (error) { return error; }
    mmuCpuInit(cpu_index);
    __atomic_fetch_or(&online_cpus, 1u << cpu_index, __ATOMIC_RELEASE);
    return NULL;
}

static __attribute__((noreturn)) void interruptFailure(const char* error)
{
    kprintf("[INTC] %s\n", error);
    for (;;) { cpu_wait(); }
}

void intc_global_init(void)
{
    uintptr_t flags;
    uint32_t low, high;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(0x1b));
    if ((flags & (1u << 9)) || !(low & (1u << 8)) || topology_ready) {
        interruptFailure("Global interrupt initialization requires the BSP with IRQs masked, once");
    }

    struct PcAcpi acpi;
    struct PcAcpiMadt madt;
    const char* error = pcReadAcpi(X86_PHYS_VIRT_OFFSET, UINT64_C(0x100000000), 0, &acpi);
    if (error) { interruptFailure(error); }
    error = pcReadAcpiMadt(&acpi, &madt);
    if (error) { interruptFailure(error); }
    if (madt.cpu_count < 4) { interruptFailure("The original four CPU roles require four enabled processors"); }
    uint32_t bsp = currentCpuId();
    unsigned next = 1, found_bsp = 0;
    for (uint32_t i = 0; i < madt.cpu_count; ++i) {
        struct PcAcpiCpu cpu;
        pcAcpiCpu(&madt, i, &cpu);
        unsigned slot;
        if (cpu.apic_id == bsp) { slot = 0; found_bsp = 1; }
        else if (next < 4) { slot = next++; }
        else { continue; }
        cpus[slot] = cpu;
        error = pcAcpiCpuNmi(&madt, i, &nmi_inputs[slot]);
        if (error) { interruptFailure(error); }
    }
    if (!found_bsp) { interruptFailure("The BSP is missing from the enabled firmware processors"); }
    local_apic_address = madt.local_apic_address;

    // As with the original distributor setup, device owners enable their own
    // sources. Quiesce the PC's legacy and external inputs before local setup.
    if (madt.flags & 1) {
        __asm__ volatile("outb %0, $0x21; outb %0, $0xa1" : : "a"((uint8_t)255) : "memory");
    }
    if (madt.io_apic_count > PC_IO_APIC_COUNT_MAX) { interruptFailure("Too many I/O APIC mappings"); }
    if (madt.io_apic_count) {
        controllers = tlsf_malloc(tlsf, madt.io_apic_count * sizeof(*controllers));
        if (!controllers) { interruptFailure("Cannot allocate I/O APIC controller storage"); }
        memset(controllers, 0, madt.io_apic_count * sizeof(*controllers));
    }
    for (uint32_t i = 0; i < madt.io_apic_count; ++i) {
        struct PcAcpiIoApic firmware;
        pcAcpiIoApic(&madt, i, &firmware);
        uintptr_t address = PC_IO_APIC_BASE + (uintptr_t)i * 8192;
        mmu_map(firmware.address & ~UINT64_C(4095), address, 8192, MMU_ACCESS | MMU_ATTR_DEVICE, 0);
        error = pcIoApicInit(&controllers[i], &firmware, address + (firmware.address & 4095));
        if (error) { interruptFailure(error); }
        // Match the firmware window published in the device tree. Mapping it
        // does not transfer indexed-controller ownership or enable any input.
        if (firmware.address <= UINT32_MAX - 0x1f) {
            uintptr_t page = firmware.address & ~UINT64_C(4095);
            unsigned size = ((firmware.address & 4095) + 0x20 + 4095) & ~4095u;
            mmu_map(page, page, size, MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
        }
        for (uint32_t j = 0; j < i; ++j) {
            if ((uint64_t)controllers[i].gsi_base < (uint64_t)controllers[j].gsi_base + controllers[j].input_count &&
                (uint64_t)controllers[j].gsi_base < (uint64_t)controllers[i].gsi_base + controllers[i].input_count) {
                interruptFailure("I/O APIC input ranges overlap");
            }
        }
    }
    controller_count = madt.io_apic_count;
    uint32_t apic_ids[4];
    for (unsigned i = 0; i < 4; ++i) { apic_ids[i] = cpus[i].apic_id; }
    error = pcDescribeInterruptWiring(&madt);
    if (error) { interruptFailure(error); }
    error = pcDescribeCpuRoles(apic_ids, 4);
    if (error) { interruptFailure(error); }
    __atomic_store_n(&topology_ready, 1, __ATOMIC_RELEASE);
    error = pcInitCpuInterrupts(0);
    if (error) { interruptFailure(error); }
    for (unsigned i = 0; i < 4; ++i) {
        kprintf("[INTC] CPU%u: APIC %u, firmware UID %u\n", i, cpus[i].apic_id, cpus[i].uid);
    }
}
