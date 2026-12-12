/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct PcIoApic;

// intc_global_init() retains the original startup interface (include/intc.h).
// Call once on the BSP with IRQs masked, after MMU/platform initialization and
// after installing its IDT, NMI and spurious entries. Firmware's first 4 GiB
// must remain mapped through the direct window. TLSF owns controller storage.
// It masks legacy PIC/I/O APIC inputs, assigns the original four CPU roles,
// initializes the BSP local APIC and registers it for TLB invalidation.

// Role 0 is the BSP; roles 1..3 are the first other enabled firmware CPUs.
// Additional CPUs are not started. UINT32_MAX means an invalid role or that
// global initialization has not run. Role IDs need not match APIC IDs.
uint32_t pcCpuId(unsigned cpu_index);

// Call on each secondary CPU after installing its private tables/stacks and
// before publishing boot_lock completion. Check the selected hardware identity,
// initialize its local APIC/NMI inputs and register its original CPU role for
// TLB requests. IRQs must be masked. Repeated/invalid calls return a diagnostic.
const char* pcInitCpuInterrupts(unsigned cpu_index);

// Shared controller owning this GSI, or NULL for an unmapped GSI/before init.
// All inputs initially remain masked. Device owners claim an input before
// using the route and mask APIs with this storage. This preserves the shared
// selector lock and prevents one device from changing another device's route.
struct PcIoApic* pcIoApicForGsi(uint32_t gsi);

#ifdef __cplusplus
}
#endif
