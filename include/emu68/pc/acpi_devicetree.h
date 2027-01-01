/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>
#include <devicetree.h>

#ifdef __cplusplus
extern "C" {
#endif

struct PcAcpiTree {
    of_node_t* root;
    void* allocations;
    uint32_t devices;
    const struct PcAcpiRegister* registers;
    struct PcIommuWindow* iommus;
    const struct PcAcpiSci* sci;
};

// Snapshot every Device, Processor, ThermalZone and PowerResource in the live
// namespace, including absent devices and their children. Own all returned data;
// retain installed firmware tables as owned byte copies under /acpi/tables.
// No interpreter pointers survive shutdown. Failure leaves result empty.
const char* pcReadAcpiTree(struct PcAcpiTree* result);
void pcFreeAcpiTree(struct PcAcpiTree* tree);

struct PcAcpi;

// After PCI mapping and before guest startup, make the validated DMAR and
// IVRS register banks readable through their firmware nodes. No device I/O.
const char* pcMapAcpiIommus(struct PcAcpiTree* tree, const struct PcAcpi* acpi);

struct PcPciMemoryMapping;
struct PcAcpiMadt;

// Publish the complete snapshot at /acpi, transferring ownership on success.
// A repeated publication replaces our previous snapshot atomically. A supplied
// /acpi is not silently overwritten. Normalize fixed memory resources against
// installed guest mappings, using the selected PCI aliases when supplied.
// IRQ resources and the shared SCI on /acpi use the validated MADT and
// probed I/O APIC extents. The SCI route says nothing about event enables.
// This installs no mappings and programs no interrupts. Call before guest/secondary CPU startup.
const char* pcPublishAcpiTree(struct PcAcpiTree* tree,
    const struct PcPciMemoryMapping* mappings, uint32_t count,
    const struct PcAcpiMadt* madt, const uint32_t* input_counts);

#ifdef __cplusplus
}
#endif
