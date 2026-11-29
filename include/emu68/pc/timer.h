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
uint64_t pcTimerCount(void);
uint32_t pcTimerFrequency(void);

// Native firmware timestamp since successful pcTimerInit, at HPET resolution.
// Requires initialization and an uninterrupted hardware timebase. Convert the
// exact period, not rounded CNTFRQ; a counter wrap is handled by subtraction.
// Does not reset the counter or change either original guest timer interface.
uint64_t pcTimerNanoseconds(void);

#define PC_SYSTEM_TIMER_BASE UINT32_C(0xf2003000)

// Original standalone system-counter register addresses. Keep this guest
// device page separate from the PC physical window, including unsupported
// register accesses; it must never fall through to unrelated PCI memory.
static inline int pcIsSystemTimerAccess(uintptr_t address, unsigned size)
{
    return size && address <= (PC_SYSTEM_TIMER_BASE + 4095) &&
        (address >= PC_SYSTEM_TIMER_BASE || PC_SYSTEM_TIMER_BASE - address < size);
}

// Read the little-endian CLO/CHI counter bytes at guest addresses f2003004..b.
// Convert the real HPET period to microseconds without rounding the frequency.
// Return zero before initialization or for unsupported sizes/registers, leaving
// value unchanged. This is counter access, not the timer's comparator/IRQ block.
int pcReadSystemTimer(uint64_t* value, unsigned size, uintptr_t address);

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
