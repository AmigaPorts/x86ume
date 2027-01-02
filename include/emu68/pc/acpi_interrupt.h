/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct PcAcpi;
struct PcAcpiSci;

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

// Borrowed only between successful Begin and End. Copy before shutdown.
const struct PcAcpiSci* pcAcpiCurrentSci(void);

// Native entry only. Firmware callbacks run with IRQs masked on the BSP.
void pcServiceAcpiInterrupt(void);

#ifdef __cplusplus
}
#endif
