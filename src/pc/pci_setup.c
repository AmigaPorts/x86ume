/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/pci_setup.h"

#include <uacpi/namespace.h>
#include "emu68/pc/acpi_interpreter.h"
#include "emu68/pc/acpi_devicetree.h"
#include "emu68/pc/acpi_interrupt.h"
#include "emu68/pc/acpi_work.h"
#include "emu68/pc/devicetree.h"
#include "emu68/pc/pci_host.h"
#include "emu68/pc/pci_mapping.h"
#include "emu68/pc/pci_bars.h"
#include "emu68/pc/io_ports.h"
#include "emu68/pc/intc.h"
#include "emu68/pc/io_apic.h"
#include "emu68/x86_64/mmu.h"
#include "address_space.h"
#include "devicetree.h"
#include "support.h"
#include "tlsf.h"

static const char* selectConfig(const struct PcPciRoots* roots, struct PcPciConfigMapping* configs)
{
    for (uint32_t i = 0; i < roots->count; ++i) {
        configs[i].config = roots->entries[i].config;
        uint64_t physical = configs[i].config.address + ((uint64_t)configs[i].config.start_bus << 20);
        if (physical <= UINT32_MAX) {
            configs[i].address = physical;
            if (!pcCheckPciConfig(configs, i + 1)) { continue; }
        }
        // Prefer identity; otherwise select a whole ECAM aperture from unused
        // guest MMIO space. Preflight excludes RAM, fault pages and prior hosts.
        uint64_t size = ((uint64_t)configs[i].config.end_bus - configs[i].config.start_bus + 1) << 20;
        int found = 0;
        for (uint64_t address = 0x1000000; address + size <= UINT64_C(0xff000000); address += 0x100000) {
            configs[i].address = address;
            if (!pcCheckPciConfig(configs, i + 1)) { found = 1; break; }
        }
        if (!found) { return "No guest MMIO space for PCI configuration"; }
    }
    return NULL;
}

/* PC windows already have guest addresses. Track only the part of each
   validated mapping inside the allocator's upper half of the address space. */
static void reserveWindow(uint32_t address, uint64_t size, const char* name)
{
    uint64_t end = address + size;

    if (address < AS_BASE) {
        address = AS_BASE;
    }

    if (end > address) {
        addressSpaceAllocFixed(address, end - address, name);
    }
}

const char* pcSetupPci(void)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    if ((flags & 512) || !mmuIsBootstrapOnly()) { return "PCI setup requires exclusive bootstrap with IRQs masked"; }
    struct PcPciTree tree = {0};
    const char* error = pcReadPciTree(&tree);
    if (error) { return error; }
    struct PcAcpi acpi;
    struct PcAcpiMcfg mcfg;
    struct PcAcpiMadt madt;
    error = pcReadAcpi(X86_PHYS_VIRT_OFFSET, UINT64_C(0x100000000), 0, &acpi);
    if (!error) { error = pcReadAcpiMcfg(&acpi, &mcfg); }
    if (!error) { error = pcReadAcpiMadt(&acpi, &madt); }
    uint32_t* counts = NULL;
    if (!error && madt.io_apic_count) {
        if (madt.io_apic_count > UINT32_MAX / sizeof(*counts)) { error = "Too many PCI interrupt domains"; }
        else {
            counts = tlsf_malloc(tlsf, madt.io_apic_count * sizeof(*counts));
            if (!counts) { error = "Cannot allocate PCI interrupt extents"; }
        }
    }
    for (uint32_t i = 0; !error && i < madt.io_apic_count; ++i) {
        struct PcAcpiIoApic firmware;
        if (!pcAcpiIoApic(&madt, i, &firmware)) { error = "Invalid PCI interrupt domain"; break; }
        struct PcIoApic* controller = pcIoApicForGsi(firmware.gsi_base);
        if (!controller || controller->gsi_base != firmware.gsi_base) { error = "PCI interrupt domain is not initialized"; }
        else { counts[i] = controller->input_count; }
    }
    struct PcPciRoots roots = {0};
    struct PcAcpiTree devices = {0};
    if (!error) {
        error = pcAcpiInitialize(&acpi);
        if (error && (pcAcpiWorkActive() || pcAcpiInterruptsActive())) { return error; }
        if (!error) {
            error = pcReadAcpiTree(&devices);
            // A supplied tree may disable all PCI hosts. Still export every
            // ACPI device, without enabling or mapping those disabled hosts.
            if (!error && (!tree.present || tree.count)) {
                error = pcReadPciRoots(uacpi_namespace_root(), &mcfg, &madt, counts, &roots);
            }
            const char* shutdown = pcAcpiShutdown();
            // A failed teardown can leave callbacks active. Their owner must
            // stop boot; do not touch the shared heap while IRQ work may use it.
            if (shutdown) { return shutdown; }
        }
    }
    struct PcPciConfigMapping* configs = NULL;
    struct PcPciHost* hosts = NULL;
    struct PcPciMemoryLayout memory = {0};
    uint32_t count = tree.present ? tree.count : roots.count;
    if (!error && count) {
        if (count > UINT32_MAX / sizeof(*configs) || count > UINT32_MAX / sizeof(*hosts)) {
            error = "Too many PCI host mappings";
        } else {
            configs = tlsf_malloc(tlsf, count * sizeof(*configs));
            if (!configs) { error = "Cannot allocate PCI configuration layout"; }
        }
    }
    if (!error && tree.present) {
        error = pcPlanPciTreeMemory(&roots, &tree, configs, &memory);
        if (!error) { error = pcCheckPciConfig(configs, count); }
    } else if (!error) {
        of_node_t* emu = dt_find_node("/emu68");
        of_property_t* property = dt_find_property(emu, "pcie-window-size");
        if (property && property->op_length != sizeof(uint32_t)) {
            error = "Invalid PCIe window size";
        } else {
            uint32_t size = pcPciWindowSize(dt_get_property_value_u32(emu, "pcie-window-size", 0, 0));
            uint32_t cell = BE32(size);
            if (property) {
                *(uint32_t*)property->op_value = cell;
            } else {
                dt_add_property(emu, "pcie-window-size", &cell, sizeof(cell));
            }
            for (uint32_t i = 0; i < count; ++i) {
                roots.entries[i].window_size = size;
            }
            error = selectConfig(&roots, configs);
        }
        if (!error) {
            error = pcCheckPciMemoryWindows(&roots, configs);
        }
        if (!error) {
            error = pcVisitAcpiDmaReservations(&acpi, pcCheckPciSpareReservation, &roots);
        }
        if (!error) { error = pcMapPciConfig(configs, count); }
        if (!error) { error = pcReadPciAssignedMemory(&roots, configs, &acpi); }
        if (!error) { error = pcPlanPciMemory(&roots, configs, devices.registers, &memory); }
        if (!error && count) {
            hosts = tlsf_malloc(tlsf, count * sizeof(*hosts));
            if (!hosts) { error = "Cannot allocate PCI publication descriptions"; }
            else {
                for (uint32_t i = 0; i < count; ++i) {
                    hosts[i] = (struct PcPciHost){roots.entries[i].config, memory.ranges[i].entries,
                        memory.ranges[i].count, roots.entries[i].interrupts.entries,
                        roots.entries[i].interrupts.count, configs[i].address};
                }
            }
        }
    }
    if (!error) {
        error = pcVisitAcpiDmaRanges(&acpi, pcCheckPciDmaReservation, pcCheckPciMappingReservation, &memory);
    }
    if (!error) { error = pcMapPciMemory(memory.mappings, memory.mapping_count); }
    // Generated roots already installed UC ECAM for the BAR sizing pass.
    if (!error && tree.present) { error = pcMapPciConfig(configs, count); }
    if (!error && !tree.present) { error = pcDescribePci(hosts, count); }
    if (!error) { error = pcInitIoPorts(); }
    if (!error) {
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t buses = configs[i].config.end_bus - configs[i].config.start_bus + 1;
            reserveWindow(configs[i].address, buses << 20, "PCIe ECAM");
        }

        for (uint32_t i = 0; i < memory.mapping_count; ++i) {
            reserveWindow(memory.mappings[i].address, memory.mappings[i].size, "PCIe MMIO");
        }

        reserveWindow(pcIoPortBase(), 65536, "PCI I/O");

        error = pcMapAcpiIommus(&devices, &acpi);
    }
    if (!error) { error = pcPublishAcpiTree(&devices, memory.mappings, memory.mapping_count, &madt, counts); }
    if (!error) {
        kprintf("[PCIE] %u firmware host(s), %u guest memory window(s), %s device tree\n",
            count, memory.mapping_count, tree.present ? "supplied" : "published");
    }
    if (counts) { tlsf_free(tlsf, counts); }
    if (hosts) { tlsf_free(tlsf, hosts); }
    if (configs) { tlsf_free(tlsf, configs); }
    pcFreeAcpiTree(&devices);
    pcFreePciMemoryLayout(&memory);
    pcFreePciRoots(&roots);
    pcFreePciTree(&tree);
    return error;
}
