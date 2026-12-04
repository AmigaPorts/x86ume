/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct PcAcpiHpet;

// Initialize once on the BSP with interrupts masked, before starting the other
// CPUs. The caller maps the HPET register block (0x500 bytes) as uncached device
// memory at mapped_base. The mapping must remain valid on every CPU. Return
// NULL on success, a diagnostic on failure. A 64-bit main counter is required.
// Preserve its existing count, disable firmware comparator interrupts and
// legacy replacement routing, then enable the shared free-running counter.
const char* pcTimerInit(const struct PcAcpiHpet* hpet, uintptr_t mapped_base);

// Valid after successful initialization. These provide the physical counter
// and frequency used by both original guest interfaces (CNTVAL/TB and CNTFRQ).
// No locks or floating-point state are used; reads may run in an interrupt.
// The mapped main counter is fixed before guest code is translated.
uintptr_t pcTimerCounterAddress(void);
uint64_t pcTimerCount(void);
uint32_t pcTimerFrequency(void);

// Native firmware timestamp since successful pcTimerInit, at HPET resolution.
// Requires initialization and an uninterrupted hardware timebase. Convert the
// exact period, not rounded CNTFRQ; a counter wrap is handled by subtraction.
// Does not reset the counter or change either original guest timer interface.
uint64_t pcTimerNanoseconds(void);

// Convert a delay into counter ticks, rounded up with one extra tick for the
// unknown phase of the first sample. Zero returns zero. Requires initialization;
// use unsigned pcTimerCount() - start >= ticks for a rollover-safe deadline.
uint64_t pcTimerDelayTicks(uint32_t microseconds);

// Wait at least the requested number of microseconds without depending on IRQ
// delivery. Uses the hardware period, including when Hz is not an integer.
void pcTimerDelay(uint32_t microseconds);

#ifdef __cplusplus
}
#endif
