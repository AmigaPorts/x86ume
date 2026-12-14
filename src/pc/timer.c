/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/timer.h"

#include "emu68/pc/acpi.h"
#include "support.h"

// Host timing helpers may be called with live guest floating-point registers.
#pragma GCC target("general-regs-only")

#define HPET_CAPABILITIES 0x000
#define HPET_PERIOD       0x004
#define HPET_CONFIG       0x010
#define HPET_STATUS       0x020
#define HPET_COUNTER      0x0f0
#define HPET_TIMER(n)     (0x100 + 0x20 * (n))

static uintptr_t hpet_base;
static uint32_t counter_period;
static uint32_t counter_frequency;
static uint64_t counter_start;
static uint32_t counter_high;

const char* pcTimerInit(const struct PcAcpiHpet* hpet, uintptr_t mapped_base)
{
    if (hpet_base) {
        return "PC timer is already initialized";
    }
    if (!mapped_base || (mapped_base & 1023) || mapped_base > UINTPTR_MAX - 0x4ff) {
        return "Invalid HPET mapping";
    }
    uint32_t capabilities = rd32le(mapped_base + HPET_CAPABILITIES);
    uint32_t period = rd32le(mapped_base + HPET_PERIOD);
    // Firmware can describe fewer comparators than the hardware implements
    // (R230: ACPI 8086a201, hardware 8086a701). Use NUM_TIM_CAP below so every
    // implemented timer is masked. Keep the remaining identity/capability checks.
    if (!(capabilities & 255) || ((capabilities ^ hpet->block_id) & 0xffffa0ff)) {
        return "HPET hardware does not match firmware";
    }
    if (!(capabilities & (1u << 13))) {
        return "A 64-bit HPET counter is required";
    }
    if (!period || period > 100000000) {
        return "Invalid HPET counter period";
    }
    // The original guest-visible frequency is a 32-bit integer in Hz. Keep
    // the hardware period separately for delays, avoiding cumulative rounding.
    uint64_t frequency = (UINT64_C(1000000000000000) + period / 2) / period;
    if (frequency > UINT32_MAX) {
        return "HPET frequency does not fit CNTFRQ";
    }
    unsigned timers = ((capabilities >> 8) & 31) + 1;
    uint32_t pending = 0;
    for (unsigned i = 0; i < timers; ++i) {
        uint32_t config = rd32le(mapped_base + HPET_TIMER(i));
        // Mask interrupt delivery without writing comparators or resetting the
        // main count. Preserve capabilities, routing fields and reserved bits.
        wr32le(mapped_base + HPET_TIMER(i), config & ~((1u << 2) | (1u << 14)));
        if (config & (1u << 1)) {
            pending |= 1u << i;
        }
    }
    wr32le(mapped_base + HPET_STATUS, pending);
    uint32_t config = rd32le(mapped_base + HPET_CONFIG);
    wr32le(mapped_base + HPET_CONFIG, (config & ~2u) | 1u);
    if (!(rd32le(mapped_base + HPET_CONFIG) & 1)) {
        return "HPET counter could not be enabled";
    }
    counter_period = period;
    counter_frequency = frequency;
    hpet_base = mapped_base;
    counter_high = rd32le(hpet_base + HPET_COUNTER + 4);
    counter_start = pcTimerCount();
    return NULL;
}

uintptr_t pcTimerCounterAddress(void)
{
    return hpet_base + HPET_COUNTER;
}

uint64_t pcTimerCount(void)
{
    // The free-running counter is never reset. A previous high word can
    // start the high-low-high check, even if another CPU sampled it.
    uint32_t high = __atomic_load_n(&counter_high, __ATOMIC_ACQUIRE);
    for (;;) {
        uint32_t low = rd32le(hpet_base + HPET_COUNTER);
        uint32_t next = rd32le(hpet_base + HPET_COUNTER + 4);
        if (high == next) {
            return ((uint64_t)high << 32) | low;
        }

        // A stale observation only costs a retry. Avoid shared writes
        // between rollovers, including when interrupted during a sample.
        high = next;
        __atomic_store_n(&counter_high, high, __ATOMIC_RELEASE);
    }
}

uint32_t pcTimerFrequency(void)
{
    return counter_frequency;
}

uint64_t pcTimerNanoseconds(void)
{
    uint64_t count = pcTimerCount() - counter_start;
    // Preserve the femtosecond period, including fractional nanoseconds. Split
    // before multiplication; the remainder product fits in 64 bits. The final
    // timestamp has the ordinary unsigned 64-bit nanosecond rollover.
    return (count / 1000000) * counter_period + ((count % 1000000) * counter_period) / 1000000;
}

uint64_t pcTimerDelayTicks(uint32_t microseconds)
{
    if (!microseconds) { return 0; }
    // Include the unknown fraction of the first tick to avoid short waits.
    return ((uint64_t)microseconds * 1000000000 + counter_period - 1) / counter_period + 1;
}

void pcTimerDelay(uint32_t microseconds)
{
    if (microseconds) {
        uint64_t ticks = pcTimerDelayTicks(microseconds);
        uint64_t start = pcTimerCount();
        while (pcTimerCount() - start < ticks) {
            __asm__ volatile("pause");
        }
    }
}
