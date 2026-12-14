/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <stdint.h>
#include "emu68/pc/devicetree.h"

#ifdef __cplusplus
extern "C" {
#endif

struct uacpi_resources;
struct uacpi_resource;

struct PcAcpiIrq {
    uint32_t number; // GSI when evaluated in the APIC interrupt model.
    uint8_t sense; // I/O APIC binding: high-edge, low-level, high-level, low-edge.
    uint8_t shared, wake_capable;
    uint8_t legacy; // Small IRQ descriptor; retain its PC-AT encoding restrictions.
};

// Decode one assigned IRQ descriptor from uACPI, retaining polarity, trigger,
// sharing and wake attributes. Require a single assignment and no named source.
// The caller decides whether a producer descriptor is meaningful in its context.
// No hardware access; output remains unchanged on failure.
const char* pcReadAcpiIrq(const struct uacpi_resource* resource, struct PcAcpiIrq* result);

// Decode the _PRT SourceIndex-th descriptor of an evaluated link _CRS.
// SourceIndex counts all descriptors, not just interrupts. Require one current
// assignment; disabled, ambiguous or unresolved named sources are errors.
// Validate the whole list, leave output unchanged on failure, allocate nothing.
const char* pcReadPciLinkResource(const struct uacpi_resources* resources,
    uint32_t source_index, struct PcAcpiIrq* result);

enum PcPciWindowKind { PC_PCI_MEMORY, PC_PCI_IO_PORT, PC_PCI_IO_MEMORY, PC_PCI_BUS };

struct PcPciWindow {
    uint64_t address, cpu_address, size;
    uint64_t attributes; // Extended descriptor UEFI memory attributes, preserved verbatim.
    enum PcPciWindowKind kind;
    uint8_t subtractive;
    uint8_t extended_attributes; // Use attributes, not legacy caching, when set.
    uint8_t caching, writable, memory_type;
    uint8_t io_range_type;
};

struct PcPciResources {
    struct PcPciWindow* windows;
    uint32_t count;
};

// Convert an evaluated _CRS resource list returned by uACPI. Only producer
// address descriptors are bridge windows; legacy and explicit consumer resources
// remain the bridge's own resources. Preserve memory, port and bus spaces.
// Do not publish port numbers as CPU memory addresses. Sparse I/O translations
// and named resource sources require separate resolution and are rejected.
// Require fixed, complete current assignments, not alternatives from _PRS.
// No AML evaluation, hardware access, allocation of PCI resources or tree changes.
// TLSF must be initialized. Exclude local interrupts when firmware callbacks
// can allocate from that heap, including during free. Keep input immutable.
// Start with an empty result; on failure, free pending storage and leave the result unchanged.
const char* pcReadPciResources(const struct uacpi_resources* resources, struct PcPciResources* result);
void pcFreePciResources(struct PcPciResources* resources);

struct PcPciRanges {
    struct PcPciRange* entries;
    uint32_t count;
};

// Convert validated producer windows into CPU-memory translations. Port I/O
// remains in PcPciResources and is never given a fictitious memory alias.
// Describe memory for both BAR widths, clipping the 32-bit view at 4 GiB.
// Dense I/O-to-memory ISA/non-ISA windows retain their address selection.
// Allocation/free require the same TLSF interrupt exclusion as resource decoding.
const char* pcPciMemoryRanges(const struct PcPciResources* resources, struct PcPciRanges* result);
void pcFreePciRanges(struct PcPciRanges* ranges);

// Match a root's validated _CRS bus windows and _SEG/_BBN to validated MCFG.
// All buses must have ECAM coverage with one bus-zero-relative base. Adjacent
// allocations may describe the same continuous window; holes or a change of
// base cannot be represented by one generic ECAM host. Do not infer ownership
// from MCFG alone. No allocation; failure leaves result unchanged.
const char* pcPciConfigWindow(const struct PcAcpiMcfg* mcfg, unsigned segment, unsigned base_bus,
    const struct PcPciResources* resources, struct PcAcpiConfig* result);

#ifdef __cplusplus
}
#endif
