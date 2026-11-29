/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PC_SERIAL_BASE UINT32_C(0xf2201000)

// The original standalone UART page must not alias unrelated PC physical RAM.
static inline int pcIsSerialAccess(uintptr_t address, unsigned size)
{
    return size && address <= (PC_SERIAL_BASE + 4095) &&
        (address >= PC_SERIAL_BASE || PC_SERIAL_BASE - address < size);
}

// Install the UART service on CPU 1 after its IDT and local APIC are ready,
// with IRQs masked. That CPU must subsequently accept interrupts independently
// of the guest CPU. ISA IRQ 4 is resolved through firmware; no fixed GSI is
// assumed. The service owns native FIFO configuration and IER after success.
#define PC_SERIAL_VECTOR 0x41
const char* pcInitSerial(void);
void pcServiceSerial(void);

// Original standalone data, receive-status/error-clear and flag registers.
// Values describe little-endian device bytes. Guest writes are raw, without
// CR/LF conversion. The original setup uses 16-entry FIFOs and 8N1 at 115200.
// Reads and error-clear require the interrupt service; early console output
// remains synchronous before it is installed. Unsupported accesses return zero.
// All hardware accesses share ownership with host logging and preserve IF.
int pcWriteSerial(uint64_t value, unsigned size, uintptr_t address);
int pcReadSerial(uint64_t* value, unsigned size, uintptr_t address);

#ifdef __cplusplus
}
#endif
