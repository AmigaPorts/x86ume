/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Private, temporary firmware-discovery vector, never a guest ABI assignment.
#define X86_ACPI_VECTOR 0x42

// Caller holds IRQs masked, owns the BSP during discovery and quiesces all
// other sources. Preserve the installed table; restore it only after draining
// pending firmware IRQs. Entry preserves GPRs, flags and x87/SSE/AVX state.
const char* cpuBeginAcpiInterrupts(void);
const char* cpuEndAcpiInterrupts(void);
int cpuAcpiInterruptPending(void);

#ifdef __cplusplus
}
#endif
