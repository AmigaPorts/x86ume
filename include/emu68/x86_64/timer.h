/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Keep the decrementer above all guest device priority classes so it can
// expire while a device vector is still in service.
#define PPC_TIMER_VECTOR 0x40

// Called once on the PPC CPU (original CPU role 3), with IRQs masked, after
// pcTimerInit and mmuCpuInit. Install ppcTimerInterrupt at vector first. The
// caller supplies an enabled local APIC and a vector permitted by its priority
// threshold. Returns NULL on success, a diagnostic otherwise.
const char* ppcTimerInit(unsigned vector);

// Stop the local one-shot on a PPC warm reset. Called with IRQs masked.
void ppcStopDecrementer(void);

// The PPC JIT's native counterparts of CNTP_TVAL_EL0 reads/writes. Call only
// on the PPC CPU after initialization. Writes preserve the caller's IRQ mask,
// interpret the low 32 bits as signed, and rearm interrupt delivery. Reads
// continue counting after expiry and after its interrupt has been reported.
void ppcWriteDecrementer(uint32_t value);
uint32_t ppcReadDecrementer(void);

// Stable address for translated reads of the PPC CPU's live compare value.
uintptr_t ppcTimerCompareAddress(void);

// IDT interrupt-gate entry. Preserves GPRs, flags and x87/SSE/AVX state, masks
// an expired timer and calls the original PPCReportInterrupt(0x900) interface.
void ppcTimerInterrupt(void);

// Report an external interrupt. The guest controller owns the local EOI.
void ppcExternalInterrupt(void);

// Complete unexpected local IRQs. The spurious vector has its own entry.
void ppcUnexpectedInterrupt(void);

#ifdef __cplusplus
}
#endif
