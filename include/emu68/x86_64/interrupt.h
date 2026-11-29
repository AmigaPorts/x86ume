/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Call once per CPU with IRQs masked, after installing the IDT and before TLB
// registration or starting a timer. The BSP must finish before secondary CPUs.
// physical_address and apic_id come from firmware. Enable the APIC globally
// if necessary, preserving its xAPIC/x2APIC mode. The BSP establishes the
// shared uncached xAPIC mapping using the original MMU interface.
// Bits 0/1 of nmi_inputs select LINT0/1; active_low selects their polarity.
// Only firmware-described NMI inputs are enabled. All other local sources are
// masked, the timer stopped, task priority cleared, and EOI broadcast enabled.
// Quiesce external sources and IPIs before calling. Pending/in-service IRQs
// are rejected after masking local sources, without acknowledging them.
const char* cpuInitInterrupts(uint64_t physical_address, uint32_t apic_id,
    uint8_t nmi_inputs, uint8_t active_low);

// Send INIT and two startup IPIs to one firmware-described secondary CPU.
// Call on the BSP with IRQs masked, after cpuInitInterrupts and pcTimerInit,
// before guest execution. No interrupt handler may use the BSP's ICR during
// this operation. physical_entry is a 4-KiB-aligned real-mode entry below 1 MiB;
// the caller reserves that RAM and publishes the bootstrap and its data first.
// Preserve the original boot_lock/stack handoff: NULL means the IPIs were sent,
// not that the secondary has reached its entry or released boot_lock. Wait for
// that acknowledgment before changing shared bootstrap data or starting another
// CPU. Return a diagnostic on invalid arguments or an APIC delivery error.
const char* cpuStartSecondary(uint32_t apic_id, uintptr_t physical_entry);

// Install at vector 255 on every CPU before cpuInitInterrupts. A true spurious
// interrupt sets no in-service bit and must return without a local APIC EOI.
void cpuSpuriousInterrupt(void);

// Only the native arrival path may acknowledge a live device interrupt.
void cpuEndInterrupt(void);

// CPU-1 native UART service; install at PC_SERIAL_VECTOR before pcInitSerial.
void cpuSerialInterrupt(void);

#ifdef __cplusplus
}
#endif
