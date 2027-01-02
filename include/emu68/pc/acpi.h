/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Fixed consumer MMIO from the active namespace, owned by its snapshot.
struct PcAcpiRegister {
    const struct PcAcpiRegister* next;
    uint32_t address;
    uint32_t size;
};

struct PcAcpi {
    uintptr_t physical_window;
    uint64_t window_size;
    uint64_t rsdp_address;
    const uint8_t* root;
    uint32_t root_size;
    uint32_t entry_size;
};

struct PcAcpiMadt {
    const uint8_t* table;
    uint32_t size;
    uint32_t cpu_count;
    uint32_t io_apic_count;
    uint32_t override_count;
    uint32_t nmi_source_count;
    uint32_t local_nmi_count;
    uint64_t local_apic_address;
    uint32_t flags;
};

struct PcAcpiCpu {
    uint32_t apic_id;
    uint32_t uid;
};

struct PcAcpiIoApic {
    uint32_t address;
    uint32_t gsi_base;
    uint8_t id;
};

struct PcAcpiOverride {
    uint32_t gsi;
    uint16_t flags;
    uint8_t source; // ISA IRQ; the MADT only permits bus zero (ISA).
};

struct PcAcpiNmiSource {
    uint32_t gsi;
    uint16_t flags;
};

struct PcAcpiLocalNmi {
    uint32_t uid; // ACPI processor UID, not APIC ID.
    uint16_t flags;
    uint8_t lint;
    uint8_t all_cpus;
    uint8_t x2apic;
};

struct PcAcpiCpuNmi {
    uint8_t inputs; // Bits 0 and 1 select LINT0 and LINT1.
    uint8_t active_low;
};

struct PcAcpiSci {
    uint32_t gsi;
    uint16_t source;
    uint8_t active_low;
    uint8_t level_triggered;
};

struct PcAcpiTimer {
    uint64_t address;
    uint32_t mask;
    uint8_t address_space; // 0: system memory, 1: system I/O; 32-bit reads.
};

struct PcAcpiHpet {
    uint64_t address;
    uint32_t block_id;
    uint16_t minimum_tick;
    uint8_t number;
    uint8_t page_protection;
};

struct PcAcpiMcfg {
    const uint8_t* table;
    uint32_t count;
};

struct PcAcpiConfig {
    uint64_t address; // ECAM base relative to bus zero, not start_bus.
    uint16_t segment;
    uint8_t start_bus, end_bus;
};

// A missing MCFG is successful with count zero (legacy PCI config only).
// Validate all ranges before exposing them; retain firmware table storage.
const char* pcReadAcpiMcfg(const struct PcAcpi* acpi, struct PcAcpiMcfg* result);
int pcAcpiConfig(const struct PcAcpiMcfg* mcfg, uint32_t index, struct PcAcpiConfig* result);

// Check DMAR/IVRS memory reservations and IOMMU register windows separately.
// MMIO may occupy a firmware map hole. Reserved RAM requires explicit coverage.
// Bounds are inclusive physical addresses. Checks must have no side effects
// since a later record may still invalidate the table. Both tables are optional.
// A NULL memory callback visits only registers and still validates all records.
typedef const char* (*PcDmaRangeCheck)(const void* context, uint64_t first, uint64_t last);
const char* pcVisitAcpiDmaRanges(const struct PcAcpi* acpi, PcDmaRangeCheck memory,
    PcDmaRangeCheck registers, const void* context);

// Visit the same validated hardware definitions in firmware order. The index
// counts all structures in the table, including reserved memory records.
// The callback may collect descriptions, but must not install mappings until
// the entire visit succeeds. Multiple IVHDs may describe the same unit.
typedef const char* (*PcIommuVisitor)(void* context, const uint8_t* table, uint32_t index,
    uint64_t base, uint32_t size);
const char* pcVisitAcpiIommus(const struct PcAcpi* acpi, PcIommuVisitor visit, void* context);

// For mappings that must avoid both kinds of reservation.
const char* pcVisitAcpiDmaReservations(const struct PcAcpi* acpi, PcDmaRangeCheck check,
    const void* context);

// No allocation or hardware writes. The caller maps firmware memory and keeps
// it intact while these views are in use. All reads are bounded by that window.
// A zero RSDP address requests the IA-PC EBDA/BIOS search. A nonzero address is
// a loader-supplied RSDP (also usable with a future UEFI handoff).
// Functions returning const char* return NULL on success, an error otherwise.
const char* pcReadAcpi(uintptr_t physical_window, uint64_t window_size,
    uint64_t rsdp_address, struct PcAcpi* result);

// Find a unique table by its four-byte signature. A missing table is successful
// with *table == NULL and *size == 0; invalid or duplicate tables are errors.
// All readers below require acpi from a successful pcReadAcpi call.
const char* pcFindAcpiTable(const struct PcAcpi* acpi, const char* signature,
    const uint8_t** table, uint32_t* size);
const char* pcReadAcpiMadt(const struct PcAcpi* acpi, struct PcAcpiMadt* result);

// Enumerate enabled processors in firmware order; no assumption about APIC IDs
// or the BSP's position. Return one for a valid index, zero beyond cpu_count.
// The MADT must come from a successful pcReadAcpiMadt call.
int pcAcpiCpu(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiCpu* result);

// Enumerate interrupt wiring in firmware order. As with pcAcpiCpu, the MADT
// must be validated and remain intact; out-of-range indexes leave result alone.
// Flags retain the ACPI polarity/trigger fields, including bus-conforming zero.
// The I/O APIC's actual pin count must be read from hardware before routing GSIs.
// These readers neither access controllers nor enable interrupt delivery.
int pcAcpiIoApic(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiIoApic* result);
int pcAcpiOverride(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiOverride* result);
int pcAcpiNmiSource(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiNmiSource* result);
int pcAcpiLocalNmi(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiLocalNmi* result);

// Resolve local NMI wiring for an enabled processor (same index as pcAcpiCpu).
// Both record formats match by UID; global entries apply to every processor.
// Bus-conforming polarity uses the PC active-high NMI default. Local APIC NMI
// delivery is always edge-triggered, regardless of the firmware trigger field.
// Consistent overlapping entries are accepted; contradictory polarities or an
// invalid CPU index return an error, leaving result unchanged. No entries is
// successful with both inputs masked. Firmware views must remain intact.
const char* pcAcpiCpuNmi(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiCpuNmi* result);

// Resolve the FADT SCI through MADT interrupt overrides. SCI defaults to
// active-low, level-triggered; explicit override flags take precedence. Reject
// hardware-reduced firmware and an SCI that collides with an NMI source.
// Leave result unchanged on error. No controller accesses or mode changes.
const char* pcReadAcpiSci(const struct PcAcpi* acpi, struct PcAcpiSci* result);

// Describe the FADT power-management timer for host clock calibration. This
// does not enable interrupts, enter ACPI mode, or implement the runtime timer.
const char* pcReadAcpiTimer(const struct PcAcpi* acpi, struct PcAcpiTimer* result);

// Read the first HPET block advertised by firmware. Multiple HPET tables are
// permitted; the table number identifies the block independently of its order.
// The result describes hardware, and does not access its MMIO registers.
// Require an advertised CMOS RTC and a valid century index for full date range.
const char* pcReadAcpiRtc(const struct PcAcpi* acpi, uint8_t* century);
const char* pcReadAcpiHpet(const struct PcAcpi* acpi, struct PcAcpiHpet* result);

#ifdef __cplusplus
}
#endif
