/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#include "spinlock.h"

#ifdef __cplusplus
extern "C" {
#endif

struct PcAcpiIoApic;

#define PC_IO_APIC_INPUTS_MAX 120

struct PcIoApic {
    uintptr_t base;
    uint32_t gsi_base;
    uint32_t input_count;
    spinlock_t lock;
    const void* owners[PC_IO_APIC_INPUTS_MAX];
};

struct PcIoApicRoute {
    uint32_t destination;
    uint8_t vector;
    uint8_t active_low;
    uint8_t level_triggered;
    uint8_t nmi;
};

struct PcIoApicState {
    uint32_t destination;
    uint8_t vector;
    uint8_t delivery_mode;
    uint8_t logical_destination;
    uint8_t active_low;
    uint8_t level_triggered;
    uint8_t masked;
    uint8_t delivery_pending;
    uint8_t remote_irr;
};

// Read configuration and hardware delivery status without modifying the route
// or acknowledging its interrupt. Serialize against other selector/window users
// and preserve IF. Hardware status can change after the read. Remote IRR tracks
// a level interrupt awaiting APIC EOI; it is not guest callback active state.
// Report all delivery modes, including firmware routes this driver cannot set.
// Leave state untouched on invalid input. May run in an IRQ, never in an NMI.
const char* pcIoApicState(struct PcIoApic* io, uint32_t gsi, struct PcIoApicState* state);

// Initialize zeroed, caller-owned storage once, on the BSP with IRQs masked.
// Map the firmware address as uncached device memory, covering offsets 0x00..0x13.
// All inputs are masked; existing pending interrupts are not acknowledged.
// Each controller needs one shared PcIoApic, resident for its entire lifetime.
const char* pcIoApicInit(struct PcIoApic* io, const struct PcAcpiIoApic* firmware, uintptr_t mapped_base);

// Claim an idle, masked input before routing or enabling it. owner is a unique,
// non-NULL, host-resident identity shared by that device's callers. A second
// claim fails, including by the same owner. Rejection changes neither hardware
// nor ownership. The shared selector lock serializes claims with route/mask calls.
const char* pcIoApicClaim(struct PcIoApic* io, uint32_t gsi, const void* owner);

// Quiesce the device, mask the input, and drain its destination CPU's pending
// and in-service interrupts before releasing it. The I/O APIC cannot detect an
// edge interrupt already queued in a local APIC. A successful release leaves
// the route masked and unchanged. Hardware delivery/remote-IRR still pending,
// an unmasked input, or an ownership mismatch rejects release without changes.
// Keep the owner identity and vector handler alive until draining completes.
const char* pcIoApicRelease(struct PcIoApic* io, uint32_t gsi, const void* owner);

// Configure a physical-destination route and leave it masked. The caller must
// quiesce its source and acknowledge any prior interrupt before reconfiguration.
// A busy input is left masked and otherwise unchanged. Fixed delivery requires
// vector 32..254; NMI requires vector zero and edge triggering. Destination 255 (broadcast) and
// larger x2APIC IDs require a different routing mechanism and are rejected.
// Resolve bus-conforming ACPI flags before supplying polarity/trigger here.
// Only the current owner may change it. An ownership mismatch leaves even the
// mask unchanged; it must not quiesce another device as a side effect.
const char* pcIoApicRoute(struct PcIoApic* io, uint32_t gsi, const void* owner,
    const struct PcIoApicRoute* route);

// Mask/unmask an input after routing it. The caller owns the vector handler and
// local APIC EOI. Masking does not withdraw an interrupt already delivered.
// Both operations serialize the selector/window pair and preserve IRQ state.
// They may run in ordinary interrupt handlers, but never from NMI handlers.
// Only the current owner may change its mask. NULL is never an owner.
const char* pcIoApicMask(struct PcIoApic* io, uint32_t gsi, const void* owner, int masked);

#ifdef __cplusplus
}
#endif
