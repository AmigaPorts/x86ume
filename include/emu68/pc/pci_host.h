/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "emu68/pc/pci_resources.h"

#ifdef __cplusplus
extern "C" {
#endif

struct uacpi_namespace_node;

#define PC_PCI_DEFAULT_WINDOW 0x04000000u

struct PcPciRoot {
    struct PcAcpiConfig config;
    struct PcPciResources resources; // Retain original spaces/attributes for mapping policy.
    struct PcPciRanges ranges;
    struct PcPciRanges assigned; // Low reservations and exact high BAR spans for the PC MMU layout only.
    struct PcPciInterrupts interrupts; // Explicit _PRT routes from the root and described bridges.
    uint32_t window_size; // Spare high MMIO per producer, in bytes. Zero selects the default.
    uint8_t routing_present; // Root _PRT presence, independent of downstream tables.
};

// Match /emu68/pcie-window-size. Small values are MiB, larger ones
// are byte counts. Round to a 2 MiB page without overflowing the cell.
static inline uint32_t pcPciWindowSize(uint32_t value)
{
    if (value <= 1024) {
        value <<= 20;
    }
    if (value < PC_PCI_DEFAULT_WINDOW) {
        return PC_PCI_DEFAULT_WINDOW;
    }
    if (value > 0x40000000) {
        return 0x40000000;
    }
    return (value + 0x001fffff) & ~0x001fffffu;
}

// Read a PCI root found through PNP0A03/PNP0A08 in the initialized APIC-model
// namespace. Evaluate _SEG, _BBN, _CRS and the hierarchy's _PRT, match MCFG coverage,
// and resolve GSIs against existing controller nodes and actual input counts.
// Keep IRQs enabled for AML. The function excludes IRQs only for native heap
// operations. Result owns no interpreter objects and survives interpreter reset.
// No config/BAR writes, guest mappings or publication. Parent swizzling for
// buses without firmware routes belongs to the guest PCI library.
// Start with an empty result; all failure paths release pending allocations.
const char* pcReadPciRoot(struct uacpi_namespace_node* node, const struct PcAcpiMcfg* mcfg,
    const struct PcAcpiMadt* madt, const uint32_t* input_counts, struct PcPciRoot* result);
void pcFreePciRoot(struct PcPciRoot* root);

struct PcPciRoots {
    struct PcPciRoot* entries;
    uint32_t count;
};

// Collect every enabled PNP0A03/PNP0A08 root below scope, matching _HID or
// _CID once per node. Validate the complete set before returning: bus/ECAM
// ownership must not overlap and shared controller inputs must agree on sense.
// Propagate evaluation failures instead of silently dropping possible roots.
// No namespace objects escape. An error leaves the empty result unchanged.
const char* pcReadPciRoots(struct uacpi_namespace_node* scope, const struct PcAcpiMcfg* mcfg,
    const struct PcAcpiMadt* madt, const uint32_t* input_counts, struct PcPciRoots* result);
void pcFreePciRoots(struct PcPciRoots* roots);

#ifdef __cplusplus
}
#endif
