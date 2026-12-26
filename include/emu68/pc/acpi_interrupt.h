/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct PcAcpi;

// Native firmware discovery only, after final relocation and intc_global_init,
// before secondary startup. Begin/end on the BSP with IRQs masked and sources
// quiescent. The firmware views must remain resident until End succeeds.
// A temporary IDT isolates these interrupts from guest delivery; End restores
// the original IDT and releases masked I/O APIC inputs. No guest service.
const char* pcAcpiBeginInterrupts(const struct PcAcpi* acpi);
const char* pcAcpiEndInterrupts(void);

// Native discovery context queries. Neither starts or stops interrupt delivery.
int pcAcpiInterruptsActive(void);
int pcAcpiInInterrupt(void);
int pcAcpiHasInterruptHandlers(void);

// Native entry only. Firmware callbacks run with IRQs masked on the BSP.
void pcServiceAcpiInterrupt(void);

#ifdef __cplusplus
}
#endif
