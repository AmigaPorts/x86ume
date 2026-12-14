/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "emu68/pc/pci_resources.h"

#ifdef __cplusplus
extern "C" {
#endif

struct uacpi_namespace_node;

struct PcPciRoute {
    uint16_t device; // Bus/device/function; ACPI function wildcards are expanded.
    uint8_t pin; // PCI INTA..INTD = 1..4.
    struct PcAcpiIrq irq;
};

struct PcPciRouting {
    struct PcPciRoute* routes;
    uint32_t count;
    uint8_t present; // Distinguish an absent _PRT from an explicitly empty table.
};

// Evaluate one PCI bus's _PRT in its firmware namespace, after _PIC selection.
// The caller supplies the validated bus number; this does not enumerate PCI
// devices, resolve parent swizzles, claim interrupts or program link assignments.
// Require enabled interrupt links with a singular current allocation. Retain
// IRQ descriptor attributes; controller/GSI validation precedes publication.
// Start with an empty result. No namespace pointers escape into the result.
// Uses the temporary native interpreter lifetime with IRQs enabled on its BSP.
const char* pcReadPciRouting(struct uacpi_namespace_node* node, unsigned bus, struct PcPciRouting* result);
void pcFreePciRouting(struct PcPciRouting* routing);

// Collect explicit _PRT tables throughout a root's firmware-described PCI
// hierarchy. Resolve _ADR against the immediate PCI parent, and read configured
// bridge bus numbers through the native interpreter transport. Do not scan for
// devices absent from AML, program bridges, or synthesize parent swizzles.
// Root presence is retained in result->present; child tables use their actual
// secondary bus. Only owned scalar routes escape the interpreter lifetime.
const char* pcReadPciTreeRouting(struct uacpi_namespace_node* node, const struct PcAcpiConfig* config,
    struct PcPciRouting* result);

#ifdef __cplusplus
}
#endif
