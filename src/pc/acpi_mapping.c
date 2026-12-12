/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/acpi_mapping.h"

#include <uacpi/kernel_api.h>

#include "emu68/pc/memory.h"
#include "emu68/x86_64/memory_type.h"
#include "emu68/x86_64/mmu.h"
#include "spinlock.h"
#include "support.h"
#pragma GCC target("general-regs-only")

struct AcpiMapping {
    struct AcpiMapping* next;
    void* address;
    uacpi_size size;
};

static spinlock_t mapping_lock;
static struct CpuMemoryTypes memory_types;
static struct AcpiMapping* mappings;
static uintptr_t mapping_root;
static int mapping_active;

static int isBootstrapCpu(void)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(0x1b));
    return !!(low & (1U << 8));
}

static uintptr_t readRoot(void)
{
    uintptr_t root;
    __asm__ volatile("mov %%cr3, %0" : "=r"(root));
    return root;
}

static const char* checkLifetime(void)
{
    if (!mapping_active) { return "Physical mapping lifetime is not active"; }
    if (!isBootstrapCpu()) { return "Physical mappings require the bootstrap CPU"; }
    if (readRoot() != mapping_root) { return "Physical mapping root changed"; }
    return NULL;
}

const char* pcAcpiBeginMappings(void)
{
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    spinlock_acquire(&mapping_lock);
    const char* error = NULL;
    if (mapping_active) {
        error = "Physical mapping lifetime is already active";
    } else if (!isBootstrapCpu()) {
        error = "Physical mappings require the bootstrap CPU";
    } else if (!cpuReadMemoryTypes(&memory_types) ||
        (memory_types.pat & 255) != CPU_MEMORY_WB || ((memory_types.pat >> 24) & 255) != CPU_MEMORY_UC) {
        error = "Unsupported CPU cache configuration for physical mappings";
    } else {
        mapping_root = readRoot();
        mapping_active = 1;
    }
    spinlock_release(&mapping_lock);
    uacpi_kernel_restore_interrupts(flags);
    return error;
}

const char* pcAcpiEndMappings(void)
{
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    spinlock_acquire(&mapping_lock);
    const char* error = checkLifetime();
    if (!error && mappings) { error = "Physical mappings are still in use"; }
    if (!error) {
        mapping_active = 0;
        mapping_root = 0;
    }
    spinlock_release(&mapping_lock);
    uacpi_kernel_restore_interrupts(flags);
    return error;
}

static const char* pagePolicy(uintptr_t physical, unsigned* pat_index)
{
    // Classify the entire exposed page before any native mapping change.
    // Firmware boundaries inside it must permit one effective cache type.
    uint64_t remaining = 4096;
    enum CpuMemoryType type = CPU_MEMORY_UC;
    unsigned selected = 0;
    while (remaining) {
        struct PcFirmwareMemoryRange firmware;
        const char* error = pcReadFirmwareMemory(physical, remaining, &firmware);
        if (error) { return error; }
        if (firmware.described && firmware.type == 5) { return "Physical mapping intersects bad RAM"; }
        unsigned required_pat = firmware.described &&
            (firmware.type == 1 || firmware.type == 3 || firmware.type == 4) ? 0 : 3;
        struct CpuMemoryRange required;
        if (!cpuResolveMemoryType(&memory_types, physical, required_pat, &required)) {
            return "Physical mapping has an undefined cache type";
        }
        if (remaining != 4096 && required.type != type) { return "Firmware cache policy changes inside a page"; }
        type = required.type;
        selected |= required_pat;
        uint64_t step = firmware.size;
        if (required.size < step) { step = required.size; }
        physical += step;
        remaining -= step;
    }
    *pat_index = selected;
    return NULL;
}

static const char* checkMapping(uacpi_phys_addr address, uacpi_size size, int prepare)
{
    if (!size || address >= X86_PHYS_WINDOW_SIZE || size > X86_PHYS_WINDOW_SIZE - address) {
        return "Physical mapping is outside the native window";
    }
    uintptr_t start = address & ~UINT64_C(4095);
    uintptr_t end = (address + size + 4095) & ~UINT64_C(4095);
    for (; start < end; start += 4096) {
        struct MmuMapping mapping;
        if (!mmuReadMapping(X86_PHYS_VIRT_OFFSET + start, &mapping) || !mapping.writable ||
            mapping.physical != start) {
            return "Physical window does not provide the requested writable mapping";
        }
        unsigned pat_index;
        const char* error = pagePolicy(start, &pat_index);
        if (error) { return error; }
        struct CpuMemoryRange actual, required;
        if (!cpuResolveMemoryType(&memory_types, start, mapping.pat_index, &actual) ||
            !cpuResolveMemoryType(&memory_types, start, pat_index, &required)) {
            return "Physical mapping has an undefined cache type";
        }
        if (!pat_index && actual.type != required.type) {
            return "Physical mapping disagrees with firmware cache policy";
        }
        if (!prepare) { continue; }
        if (actual.type == required.type && mmuCheckCacheAliases(&memory_types, start, 4096, pat_index)) {
            continue;
        }
        if (!mmuPrepareFirmwareMapping(&memory_types, start, 4096, pat_index) ||
            !mmuCheckCacheAliases(&memory_types, start, 4096, pat_index)) {
            return "Cannot prepare compatible physical cache aliases during boot";
        }
    }
    return NULL;
}

void* uacpi_kernel_map(uacpi_phys_addr address, uacpi_size size)
{
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    spinlock_acquire(&mapping_lock);
    void* result = UACPI_MAP_FAILED;
    const char* error = checkLifetime();
    if (!error) { error = checkMapping(address, size, 0); }
    if (!error) {
        struct AcpiMapping* mapping = uacpi_kernel_alloc(sizeof(*mapping));
        if (!mapping) {
            error = "No memory for physical mapping ownership";
        } else {
            error = checkMapping(address, size, 1);
            if (error) {
                uacpi_kernel_free(mapping);
            } else {
                result = (void*)(X86_PHYS_VIRT_OFFSET + address);
                *mapping = (struct AcpiMapping){mappings, result, size};
                mappings = mapping;
            }
        }
    }
    if (error) {
        kprintf("[ACPI] map %016llx/%llu: %s\n", (unsigned long long)address, (unsigned long long)size, error);
    }
    spinlock_release(&mapping_lock);
    uacpi_kernel_restore_interrupts(flags);
    return result;
}

void uacpi_kernel_unmap(void* address, uacpi_size size)
{
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    spinlock_acquire(&mapping_lock);
    const char* error = checkLifetime();
    if (!error) {
        struct AcpiMapping** link = &mappings;
        while (*link && ((*link)->address != address || (*link)->size != size)) { link = &(*link)->next; }
        if (!*link) {
            error = "No matching physical mapping ownership";
        } else {
            // Each successful map owns one record, even for identical ranges.
            // Releasing a borrow leaves the permanent native mapping intact.
            struct AcpiMapping* mapping = *link;
            *link = mapping->next;
            uacpi_kernel_free(mapping);
        }
    }
    if (error) { kprintf("[ACPI] unmap %p/%llu: %s\n", address, (unsigned long long)size, error); }
    spinlock_release(&mapping_lock);
    uacpi_kernel_restore_interrupts(flags);
}
