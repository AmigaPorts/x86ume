/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "emu68/pc/acpi.h"

#ifdef __cplusplus
extern "C" {
#endif

// One entry per firmware record. AMD permits several descriptions of the
// same register bank. They share the largest required mapping.
struct PcIommuWindow {
    struct PcIommuWindow* next;
    struct of_node* node;
    uint64_t physical;
    uint32_t index, size, address;
    uint32_t mapping_size; // Zero on duplicate or retained banks.
};

// Called only during exclusive PCI setup with interrupts masked. Prepare all
// aliases before mapping. A failed tree build releases pending reservations.
// Installed banks live until reboot. Failure during installation stops boot.
const char* pcPrepareIommuWindows(struct PcIommuWindow* windows, const struct PcIommuWindow* previous);
void pcReleaseIommuWindows(struct PcIommuWindow* windows);
const char* pcInstallIommuWindows(const struct PcIommuWindow* windows);

struct PcPciConfigMapping {
    struct PcAcpiConfig config; // Validated root bus ownership and physical MCFG base.
    uint32_t address; // Guest address of the first bus, not the bus-zero base.
};

// Install ECAM windows selected by the platform's address layout. Accept
// independent physical and guest addresses, including physical ECAM above 4 GiB.
// No enumeration, configuration writes, address selection or tree publication.
// Run after final relocation and AML teardown, with IRQs masked and no secondary
// CPUs. The retained firmware memory map and mappings must remain stable.
// Validate all ranges and conflicts before preparing cache aliases. A cache
// preparation failure can retain already prepared aliases, but installs no guest
// windows; the caller must stop startup. Mapping storage uses the original MMU
// pool and its fatal exhaustion policy. NULL means success.
const char* pcMapPciConfig(const struct PcPciConfigMapping* mappings, uint32_t count);

struct PcPciRoots;
struct PcPciRanges;
struct PcPciTree;

struct PcPciMemoryMapping {
    uint64_t physical;
    uint32_t address;
    uint64_t size;
};

struct PcPciMemoryLayout {
    struct PcPciRanges* ranges; // Guest-accessible CPU addresses, one array per root.
    uint32_t host_count;
    struct PcPciMemoryMapping* mappings; // Page-aligned, sorted by guest address.
    uint32_t mapping_count;
};

// Check firmware windows and selected ECAM placements before mapping ECAM
// or sizing BARs. No allocations or device access. Assigned spans are
// checked separately by the planner once their sizes are known.
const char* pcCheckPciMemoryWindows(const struct PcPciRoots* roots, const struct PcPciConfigMapping* configs);

// Check the physical pages needed for an assigned BAR outside the spare window.
const char* pcCheckPciBarMemory(const struct PcAcpi* acpi, uint64_t address, uint64_t size);

// Check the assigned base and the identity mappings that cannot be displaced
// by relocation within the low BAR's reservation. The bound is not a BAR size.
const char* pcCheckPciLowBarMemory(const struct PcAcpi* acpi, const struct PcPciConfigMapping* configs,
    uint32_t count, uint64_t address, uint64_t bound);

// Plan the memory views of validated firmware roots, with one selected ECAM
// placement per root. Keep usable low identity windows; relocate low Amiga-memory
// conflicts and high windows into the original peripheral area. A relocated
// spare aperture follows /emu68/pcie-window-size (default 64 MiB). Exact
// firmware-assigned BAR spans are additionally mapped in full without moving BARs.
// Retain bus addresses and flags while reporting only accessible guest ranges.
// All physical pages must be firmware MMIO holes/reserved memory. Existing
// identity mappings (including framebuffer policy) are retained for installation;
// occupied aliases, config windows, ROM handoff and debug addresses are excluded.
// Requires stable mappings and exclusive TLSF access after firmware discovery.
// Uses the startup address space allocator. A failure stops startup.
// No mapping, register writes, BAR assignment or publication. Input is immutable;
// start with an empty result. Every error frees temporary allocations.
const char* pcPlanPciMemory(const struct PcPciRoots* roots, const struct PcPciConfigMapping* configs,
    const struct PcAcpiRegister* registers, struct PcPciMemoryLayout* result);
void pcFreePciMemoryLayout(struct PcPciMemoryLayout* layout);

// Check the mandatory relocated windows of validated PcPciRoots before
// probing BARs. Check the completed layout again for all selected pages.
const char* pcCheckPciSpareReservation(const void* context, uint64_t first, uint64_t last);
const char* pcCheckPciMappingReservation(const void* context, uint64_t first, uint64_t last);
const char* pcCheckPciDmaReservation(const void* context, uint64_t first, uint64_t last);
// Map immutable supplied CPU windows back to their firmware PCI bus windows.
// Fill one ECAM placement per enabled supplied host. No address relocation or
// tree edits: an unsupported supplied description is an error, never a fallback.
const char* pcPlanPciTreeMemory(const struct PcPciRoots* roots, const struct PcPciTree* tree,
    struct PcPciConfigMapping* configs, struct PcPciMemoryLayout* result);

// Read-only ECAM batch preflight, also used during guest address selection.
const char* pcCheckPciConfig(const struct PcPciConfigMapping* mappings, uint32_t count);


// Install the disjoint, page-aligned windows selected by pcPlanPciMemory.
// Same bootstrap/IRQ exclusion and failure policy as pcMapPciConfig. Validate
// the whole batch before any cache preparation. Use the native display's retained
// framebuffer extent for WT; all other PCI memory is UC. Prepare every physical
// alias before installing windows. Preserve existing writable same-frame mappings'
// execute/global attributes, granting user access to supervisor PCI pages.
// Reject read-only, inaccessible and conflicting-frame mappings. No PCI register
// access, BAR assignment, tree publication or guest library services.
const char* pcMapPciMemory(const struct PcPciMemoryMapping* mappings, uint32_t count);


#ifdef __cplusplus
}
#endif
