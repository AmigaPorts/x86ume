/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "emu68/pc/pci_host.h"

#ifdef __cplusplus
extern "C" {
#endif

struct PcPciConfigMapping;
struct PcDisplayMemory;

// Stable configuration of a function that requires sizing writes. Exclude
// volatile status bits and retain only the power state from PMCSR.
struct PcPciProbeState {
    uint32_t slot, identity, header, command, rom;
    uint32_t bars[6], forwarding[7], bridge_routing;
    uint64_t sizes[6];
    unsigned device_status, power_control, power_state, msi, msix, selected;
};

struct PcPciBarAccess {
    void* context;
    int (*read)(void* context, uint32_t offset, unsigned width, uint32_t* value);
    int (*write)(void* context, uint32_t offset, unsigned width, uint32_t value);
    // Optional native layout selection: positive probes, zero preserves the
    // existing mapping, negative rejects an invalid firmware assignment.
    int (*select)(void* context, uint64_t address, uint32_t flags);
    // Optional notification before examining any BARs on this function.
    void (*function)(void* context, uint32_t slot, uint32_t header);
    // Validate known sizes in both passes and newly measured spans before
    // probing another BAR or ROM. Memory decoding may be disabled here.
    // Do not access the device or publish the provisional span.
    const char* (*check)(void* context, uint64_t address, uint64_t size, uint32_t flags);
    // Record during read-only preflight and compare before sizing writes.
    const char* (*prepare)(void* context, const struct PcPciProbeState* state);
    // Optional non-prefetchable coverage for a 64-bit BAR without a reported
    // size when the function or a downstream bus master is active. Validate
    // in both passes. A covered BAR is never passed to the sized BAR visitor.
    const char* (*cover)(void* context, uint64_t address);
};

// Check the selected functions without sizing writes or publishing spans.
// Run across all roots before the first sizing pass. The actual probe must
// still recheck the device because firmware can change the configuration.
const char* pcCheckPciMemoryBars(const struct PcAcpiConfig* config, const struct PcPciBarAccess* access);

// The early Standard VGA fallback supplies access relative to one function.
// Check both 32-bit assignments before probing BAR0 and BAR2. Preserve I/O
// decoding and return the original command and sizes only after restoration.
const char* pcReadVgaBars(const struct PcPciBarAccess* access, uint32_t identity,
    uint16_t* command, struct PcDisplayMemory* memory);

// Size assigned memory BARs without changing their assignments. The caller
// owns the entire host during this bootstrap operation. Use stable PCIe
// Resizable BAR sizes where available. Recheck the status register locations
// used by the probe and the full set of reported sizes before disabling
// decoding and before each sizing write, including the upper
// half of a 64-bit BAR. Bus masters and functions with MSI or MSI-X
// enabled require read-only sizes or complete window coverage.
// Disable only memory decoding for sizing writes.
// Preserve I/O decoding and forwarding. Check PCIe Transactions Pending before
// disabling decoding and before sizing writes. Check PMCSR PowerState
// across the probe and command restoration. Leave bridge forwarding
// intact if a downstream function can master the bus, has message
// interrupts enabled or reports outstanding requests. Reject a secondary
// bus in reset. Verify bus numbers, forwarding
// windows and ISA/VGA routing before restoring bridge decode. These checks
// cannot establish exclusive ownership.
// Restore and verify configuration before visiting any resource.
// A failed restoration is fatal to bootstrap.
// Config offsets are relative to the root's first bus, as in its ECAM mapping.
const char* pcVisitPciMemoryBars(const struct PcAcpiConfig* config,
    const struct PcPciBarAccess* access,
    const char* (*visit)(void* context, uint64_t address, uint64_t size, uint32_t flags), void* context);

// Collect the assigned spans used solely by the PC MMU layout. ECAM mappings
// must already be installed UC, and guests/secondary CPUs must not be running.
// Check high assignments against the boot memory map and DMA reservations
// before sizing. The mandatory spare windows must already be validated.
// No BAR assignment, driver ownership, device-tree inventory or guest service.
const char* pcReadPciAssignedMemory(struct PcPciRoots* roots,
    const struct PcPciConfigMapping* configs, const struct PcAcpi* acpi);

#ifdef __cplusplus
}
#endif
