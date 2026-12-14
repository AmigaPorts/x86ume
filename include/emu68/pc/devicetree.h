/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "emu68/pc/acpi.h"

#ifdef __cplusplus
extern "C" {
#endif

// PCI windows and firmware INTx routes. Firmware readers report CPU physical
// addresses; guest layout/publication uses guest-accessible CPU addresses.
// Neither representation uses I/O-port numbers as CPU memory addresses.
struct PcPciRange {
    uint64_t pci_address, cpu_address, size;
    uint32_t flags; // PCI ranges phys.hi: n, p and ss only.
};

struct PcPciInterrupt {
    uint16_t device; // bus << 8 | slot << 3 | function; expand ACPI wildcards.
    uint8_t pin; // PCI INTA..INTD = 1..4.
    uint8_t sense; // I/O APIC binding: 0 high-edge, 1 low-level, 2 high-level, 3 low-edge.
    uint32_t controller; // Existing device-tree I/O APIC phandle.
    uint32_t input; // Controller-local pin, resolved from firmware GSI and probed extent.
};

struct PcPciRouting;

struct PcPciInterrupts {
    struct PcPciInterrupt* entries;
    uint32_t count;
};

struct PcInterruptDomain {
    uint32_t base, count, phandle;
};

// Validate the tree's I/O APIC identities against MADT and probed pin extents.
// Caller supplies madt->io_apic_count entries; use them only after success.
// No allocation, controller access, route programming or tree modification.
const char* pcReadInterruptDomains(const struct PcAcpiMadt* madt, const uint32_t* input_counts,
    struct PcInterruptDomain* domains);

// Resolve one APIC-model GSI using the validated domains above. Reject NMI
// sources and unassigned inputs; do not apply ISA overrides a second time.
// No hardware access. Failure preserves both output values.
const char* pcResolveInterrupt(const struct PcAcpiMadt* madt, const struct PcInterruptDomain* domains,
    uint32_t gsi, uint32_t* controller, uint32_t* input);

// Resolve APIC-model firmware GSIs to the existing tree's controller phandles.
// Pass a validated MADT and the probed extent of each I/O APIC in MADT order
// through input_counts. AML must already use the APIC interrupt model.
// Validate controller identity, translated registers and the complete routing
// set before returning owned storage. No MMIO, route programming or tree edits.
// TLSF must be initialized; exclude interrupts while firmware callbacks use it.
// Start with an empty result; failure leaves it unchanged.
const char* pcResolvePciInterrupts(const struct PcAcpiMadt* madt, const uint32_t* input_counts,
    const struct PcPciRouting* routing, struct PcPciInterrupts* result);
void pcFreePciInterrupts(struct PcPciInterrupts* interrupts);

struct PcPciHost {
    struct PcAcpiConfig config; // Validated MCFG allocation; base is relative to bus zero.
    const struct PcPciRange* ranges;
    uint32_t range_count;
    const struct PcPciInterrupt* interrupts;
    uint32_t interrupt_count;
    uint64_t config_address; // CPU address of the first bus, independent of the physical MCFG base.
};

// Publish complete host descriptions at the root, after interrupt controllers
// exist. Input windows/routing must describe firmware configuration, with no
// inferred BAR assignments, IRQs or I/O-port-to-memory aliases. config_address
// and ranges use the CPU view being published (guest addresses after mapping). Explicit empty
// ranges/maps mean no resources/routes; missing arrays with nonzero counts fail.
// Validate the whole set and allocate detached nodes before publication. Failure
// leaves the tree unchanged. A supplied PCI tree (even disabled) is authoritative.
// This only describes hardware: it does not map registers or program devices.
const char* pcDescribePci(const struct PcPciHost* hosts, uint32_t count);

struct PcPciTreeHost {
    uint64_t address; // Translated CPU address of the first ECAM bus.
    uint16_t segment;
    uint8_t first_bus, last_bus;
    struct PcPciRange* ranges;
    uint32_t range_count;
};
struct PcPciTree {
    struct PcPciTreeHost* hosts;
    uint32_t count;
    int present; // Includes disabled/unsupported supplied hosts; never generate over them.
};
// Read enabled supplied ECAM hosts and translated CPU windows. Disabled hosts
// are authoritative but require no mappings. Never edit nodes or interrupt maps.
// Owned arrays contain no tree pointers. Start empty; errors free pending storage.
const char* pcReadPciTree(struct PcPciTree* result);
void pcFreePciTree(struct PcPciTree* tree);


// Add firmware APIC register descriptions to the parsed platform tree before
// the extension ROM copies it. Requires a validated MADT and initialized TLSF.
// A supplied tree containing APIC descriptions remains authoritative. This
// describes physical registers and firmware GSI bases only: it neither maps
// them into the guest nor transfers ownership, assigns vectors or changes
// controller programming.
const char* pcDescribeInterrupts(const struct PcAcpiMadt* madt);

// Describe the firmware HPET address and probed hardware comparator extent.
// The count comes from hardware: ACPI can underreport it (e.g. the R230).
// Existing nodes, including disabled ones, remain authoritative. No comparator is allocated
// or programmed here; drivers discover the device through devicetree.resource.
const char* pcDescribeInterruptWiring(const struct PcAcpiMadt* madt);
const char* pcDescribeHpet(const struct PcAcpiHpet* hpet, unsigned comparator_count);

// Publish the actual selected CPU roles after native topology initialization.
// Entries are physical APIC IDs in role order, not firmware enumeration order.
// Validate an existing property against the selection; never silently replace it.
const char* pcDescribeCpuRoles(const uint32_t* apic_ids, unsigned count);

struct PcCpuCache {
    uint32_t apic_id;
    uint32_t block_size;
};

// Describe the running CPUs with their individually probed cache-maintenance
// blocks. Called by the BSP after secondary startup has joined. An existing
// /cpus subtree remains authoritative. Detached allocation keeps failures from
// publishing incomplete nodes; no cache geometry or offline-CPU data is guessed.
const char* pcDescribeCpuCaches(const struct PcCpuCache* cpus, unsigned count);

// Publish the installed guest-delivery vectors for each selected CPU role.
// Each row is a 256-bit bitmap. Call after CPU tables and role metadata exist,
// before extension-ROM serialization. This describes delivery entries only;
// it does not grant controller ownership or change any vector or route.
const char* pcDescribeInterruptVectors(const uint32_t vectors[][8], unsigned count);

#ifdef __cplusplus
}
#endif
