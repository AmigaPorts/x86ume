/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/pci.h"
#include "emu68/pc/acpi.h"
#include "emu68/x86_64/mmu.h"
#include "mmu.h"
#include "spinlock.h"
#include "support.h"
#pragma GCC target("general-regs-only")

// One segment's 256-MiB ECAM window, separate from kernel RAM and APIC/HPET.
#define PC_CONFIG_VIRT_BASE (X86_APIC_VIRT_BASE + UINT64_C(0x10000000))
static uint8_t ecam_bus[256];
static int initialized;
static spinlock_t config_lock;

const char* pcInitPci(void)
{
    if (initialized) { return NULL; }
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    if (flags & (1u << 9)) { return "PCI initialization requires IRQs masked"; }
    struct PcAcpi acpi;
    struct PcAcpiMcfg mcfg;
    const char* error = pcReadAcpi(X86_PHYS_VIRT_OFFSET, UINT64_C(0x100000000), 0, &acpi);
    if (error) { return error; }
    error = pcReadAcpiMcfg(&acpi, &mcfg);
    if (error) { return error; }
    // Check every range before installing any ECAM mappings.
    for (unsigned i = 0; i < mcfg.count; ++i) {
        struct PcAcpiConfig config;
        pcAcpiConfig(&mcfg, i, &config);
        if (!config.segment && config.address + (((uint64_t)config.end_bus + 1) << 20) >
            X86_PAGE_ADDRESS + 4096) { return "PCI ECAM exceeds the physical address range"; }
    }
    for (unsigned i = 0; i < mcfg.count; ++i) {
        struct PcAcpiConfig config;
        pcAcpiConfig(&mcfg, i, &config);
        if (config.segment) { continue; }
        uintptr_t first = (uintptr_t)config.start_bus << 20;
        uintptr_t size = ((uintptr_t)config.end_bus - config.start_bus + 1) << 20;
        mmu_map(config.address + first, PC_CONFIG_VIRT_BASE + first, size,
            MMU_ACCESS | MMU_ATTR_DEVICE, 0);
        for (unsigned bus = config.start_bus; bus <= config.end_bus; ++bus) { ecam_bus[bus] = 1; }
    }
    spinlock_init(&config_lock);
    initialized = 1;
    return NULL;
}

unsigned pcPciConfigSize(uint32_t device)
{
    if (!initialized || device > 0xffff) { return 0; }
    return ecam_bus[device >> 8] ? 4096 : 256;
}

static int validAccess(uint32_t device, uint32_t offset, unsigned size)
{
    unsigned limit = pcPciConfigSize(device);
    return (size == 1 || size == 2 || size == 4) && limit && offset < limit &&
        size <= limit - offset && !(offset & (size - 1));
}

static uintptr_t lockConfig(void)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    spinlock_acquire(&config_lock);
    return flags;
}

static void unlockConfig(uintptr_t flags)
{
    spinlock_release(&config_lock);
    __asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");
}

static uint32_t selectConfig(uint32_t device, uint32_t offset)
{
    uint32_t previous;
    __asm__ volatile("inl %1, %0" : "=a"(previous) : "Nd"((uint16_t)0xcf8));
    uint32_t address = 0x80000000 | (device << 8) | (offset & 0xfc);
    __asm__ volatile("outl %0, %1" : : "a"(address), "Nd"((uint16_t)0xcf8) : "memory");
    return previous;
}

static void restoreConfig(uint32_t address)
{
    __asm__ volatile("outl %0, %1" : : "a"(address), "Nd"((uint16_t)0xcf8) : "memory");
}

int pcPciReadConfig(uint32_t device, uint32_t offset, unsigned size, uint32_t* value)
{
    if (!value || !validAccess(device, offset, size)) { return 0; }
    uintptr_t flags = lockConfig();
    uint32_t result;
    if (ecam_bus[device >> 8]) {
        uintptr_t address = PC_CONFIG_VIRT_BASE + ((uintptr_t)device << 12) + offset;
        result = size == 1 ? rd8(address) : size == 2 ? rd16le(address) : rd32le(address);
    } else {
        uint32_t previous = selectConfig(device, offset);
        uint16_t port = 0xcfc + (offset & 3);
        if (size == 1) {
            uint8_t byte;
            __asm__ volatile("inb %1, %0" : "=a"(byte) : "Nd"(port) : "memory");
            result = byte;
        } else if (size == 2) {
            uint16_t word;
            __asm__ volatile("inw %1, %0" : "=a"(word) : "Nd"(port) : "memory");
            result = word;
        } else {
            __asm__ volatile("inl %1, %0" : "=a"(result) : "Nd"(port) : "memory");
        }
        restoreConfig(previous);
    }
    unlockConfig(flags);
    *value = result;
    return 1;
}

int pcPciWriteConfig(uint32_t device, uint32_t offset, unsigned size, uint32_t value)
{
    if (!validAccess(device, offset, size)) { return 0; }
    uintptr_t flags = lockConfig();
    if (ecam_bus[device >> 8]) {
        uintptr_t address = PC_CONFIG_VIRT_BASE + ((uintptr_t)device << 12) + offset;
        if (size == 1) { wr8(address, value); }
        else if (size == 2) { wr16le(address, value); }
        else { wr32le(address, value); }
    } else {
        uint32_t previous = selectConfig(device, offset);
        uint16_t port = 0xcfc + (offset & 3);
        if (size == 1) {
            __asm__ volatile("outb %0, %1" : : "a"((uint8_t)value), "Nd"(port) : "memory");
        } else if (size == 2) {
            __asm__ volatile("outw %0, %1" : : "a"((uint16_t)value), "Nd"(port) : "memory");
        } else {
            __asm__ volatile("outl %0, %1" : : "a"(value), "Nd"(port) : "memory");
        }
        restoreConfig(previous);
    }
    unlockConfig(flags);
    return 1;
}
