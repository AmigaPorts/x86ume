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
    counter_start = pcTimerCount();
    return NULL;
}

uint64_t pcTimerCount(void)
{
    uint32_t high, low, next_high;
    // Even a native 64-bit MMIO load may be split by the chipset. The HPET
    // specification requires checking the high half across a possible rollover.
    do {
        high = rd32le(hpet_base + HPET_COUNTER + 4);
        low = rd32le(hpet_base + HPET_COUNTER);
        next_high = rd32le(hpet_base + HPET_COUNTER + 4);
    } while (high != next_high);
    return ((uint64_t)high << 32) | low;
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

int pcReadSystemTimer(uint64_t* value, unsigned size, uintptr_t address)
{
    uintptr_t offset = address - UINT32_C(0xf2003004);
    if (!hpet_base || !value || (size != 1 && size != 2 && size != 4 && size != 8) ||
        offset >= 8 || size > 8 - offset) {
        return 0;
    }
    uint64_t count = pcTimerCount();
    // HPET periods are in femtoseconds, at most 100000000. Splitting before
    // multiplication keeps both products within 64 bits even at UINT64_MAX.
    uint64_t microseconds = (count / 1000000000) * counter_period +
        ((count % 1000000000) * counter_period) / 1000000000;
    *value = (microseconds >> (8 * offset)) & (UINT64_MAX >> (64 - 8 * size));
    return 1;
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
