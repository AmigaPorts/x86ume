/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Temporary native execution contexts for firmware discovery, on the BSP only.
// Begin after pcAcpiBeginInterrupts, before entering uACPI. Begin/end require
// IRQs masked. End requires all work completed and IRQ handlers uninstalled;
// call before pcAcpiEndInterrupts and before starting secondary CPUs.
const char* pcAcpiBeginWork(void);
const char* pcAcpiEndWork(void);
int pcAcpiWorkActive(void);

// Cooperatively resume another firmware context at a native wait/poll point.
// Never switch with IF=0 or from an IRQ. Outside the discovery lifetime this
// is an ordinary PAUSE. Mutex/event waits, sleep and AML clock polls use it.
void pcAcpiYield(void);

#ifdef __cplusplus
}
#endif
