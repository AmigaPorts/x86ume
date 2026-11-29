/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "support.h"
#include "spinlock.h"
#include "emu68/pc/serial.h"
#include "emu68/pc/acpi.h"
#include "emu68/pc/intc.h"
#include "emu68/pc/io_apic.h"
#include "emu68/x86_64/mmu.h"

#pragma GCC push_options
#pragma GCC target("general-regs-only")

#define COM1 0x3f8
#define SERIAL_CAPACITY 16

static unsigned serial_ready;
static const char serial_irq_owner;
static uint8_t tx_data[SERIAL_CAPACITY], tx_head, tx_count;
static uint16_t rx_data[SERIAL_CAPACITY];
static uint8_t rx_head, rx_count, rx_status, rx_overrun;

static int serial_up = 0;
static spinlock_t serial_lock;
volatile unsigned char print_lock = 0;

static inline void out8(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t in8(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

// Keep the status check and data write under one owner, including guest MMIO
// and host logging. Mask local interrupts before taking the hardware lock so
// an interrupt cannot wait on an operation it has interrupted.
static uintptr_t lockSerial(void)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    spinlock_acquire(&serial_lock);
    return flags;
}

static void unlockSerial(uintptr_t flags)
{
    spinlock_release(&serial_lock);
    __asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");
}

void setup_serial()
{
    uintptr_t flags = lockSerial();
    out8(COM1 + 1, 0);
    serial_ready = 0;
    tx_head = tx_count = rx_head = rx_count = rx_status = rx_overrun = 0;
    out8(COM1 + 3, 0x80);
    out8(COM1, 1);
    out8(COM1 + 1, 0);
    out8(COM1 + 3, 3);
    out8(COM1 + 2, 0xc7);
    out8(COM1 + 4, 3);
    serial_up = 1;
    unlockSerial(flags);
}

// Submit at most one byte to the native transmit FIFO at a time. THRE then
// describes zero or one holding byte; together with our queue it gives FIFO
// occupancy without guessing from elapsed time. Keep native receive buffering.
static uint8_t serviceSerial(void)
{
    uint8_t status;
    unsigned hardware_overrun = 0;
    for (;;) {
        status = in8(COM1 + 5);
        if (status & 2) { hardware_overrun = rx_overrun = 1; rx_status |= 8; }
        if (status & 1) {
            uint16_t value = in8(COM1);
            value |= ((status & 8) << 5) | ((status & 4) << 7) | ((status & 16) << 6);
            if (rx_count == SERIAL_CAPACITY) {
                rx_overrun = 1;
                rx_status |= 8;
            } else {
                // The pending overrun belongs to the next accepted character,
                // not to every character already queued. Bytes retained in a
                // hardware FIFO that just overran predate that overrun.
                if (!hardware_overrun) {
                    value |= rx_overrun ? 0x800 : 0;
                    rx_overrun = 0;
                    rx_status &= ~8u;
                }
                rx_data[(rx_head + rx_count) & (SERIAL_CAPACITY - 1)] = value;
                ++rx_count;
            }
            continue;
        }
        if (tx_count && (status & 0x20)) {
            out8(COM1, tx_data[tx_head]);
            tx_head = (tx_head + 1) & (SERIAL_CAPACITY - 1);
            --tx_count;
            continue;
        }
        break;
    }
    if (serial_ready) { out8(COM1 + 1, tx_count ? 7 : 5); } // Receive/line status; THRE only with queued data.
    return status;
}

static inline uint8_t serialStatus(void)
{
    return serviceSerial();
}

static inline void waitSerOUT(void)
{
    while (!(serialStatus() & 0x20) || tx_count) { __asm__ volatile("pause"); }
}

void pcServiceSerial(void)
{
    uintptr_t flags = lockSerial();
    if (serial_ready) {
        do { serviceSerial(); } while (!(in8(COM1 + 2) & 1));
    }
    unlockSerial(flags);
}

const char* pcInitSerial(void)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    uint32_t destination = pcCpuId(1);
    if (!serial_up || serial_ready || (flags & (1u << 9)) || destination >= 255 || (b >> 24) != destination) {
        return "UART service requires CPU 1 with IRQs masked after console and interrupt initialization";
    }
    struct PcAcpi acpi;
    struct PcAcpiMadt madt;
    const char* error = pcReadAcpi(X86_PHYS_VIRT_OFFSET, UINT64_C(0x100000000), 0, &acpi);
    if (error) { return error; }
    error = pcReadAcpiMadt(&acpi, &madt);
    if (error) { return error; }
    uint32_t gsi = 4;
    struct PcIoApicRoute route = { .destination = destination, .vector = PC_SERIAL_VECTOR };
    for (uint32_t i = 0; i < madt.override_count; ++i) {
        struct PcAcpiOverride entry;
        pcAcpiOverride(&madt, i, &entry);
        if (entry.source == 4) {
            gsi = entry.gsi;
            route.active_low = (entry.flags & 3) == 3;
            route.level_triggered = ((entry.flags >> 2) & 3) == 3;
        }
    }
    for (uint32_t i = 0; i < madt.nmi_source_count; ++i) {
        struct PcAcpiNmiSource entry;
        pcAcpiNmiSource(&madt, i, &entry);
        if (entry.gsi == gsi) { return "UART interrupt conflicts with a firmware NMI source"; }
    }
    struct PcIoApic* io = pcIoApicForGsi(gsi);
    if (!io) { return "UART interrupt has no I/O APIC input"; }
    error = pcIoApicClaim(io, gsi, &serial_irq_owner);
    if (error) { return error; }
    error = pcIoApicRoute(io, gsi, &serial_irq_owner, &route);
    if (error) {
        pcIoApicRelease(io, gsi, &serial_irq_owner);
        return error;
    }
    flags = lockSerial();
    while (!(serviceSerial() & 0x40)) { __asm__ volatile("pause"); }
    // Preserve already-received bytes before changing the hardware FIFO mode.
    serviceSerial();
    out8(COM1 + 1, 0);
    out8(COM1 + 2, 1); // Keep both native FIFOs; receive interrupt at one byte.
    serial_ready = 1;
    out8(COM1 + 4, in8(COM1 + 4) | 8);
    serviceSerial();
    unlockSerial(flags);
    error = pcIoApicMask(io, gsi, &serial_irq_owner, 0);
    if (error) {
        flags = lockSerial();
        out8(COM1 + 1, 0);
        serial_ready = 0;
        unlockSerial(flags);
        pcIoApicRelease(io, gsi, &serial_irq_owner);
    }
    return error;
}

int pcWriteSerial(uint64_t value, unsigned size, uintptr_t address)
{
    if (!serial_up || (size != 1 && size != 2 && size != 4) ||
        (address != UINT32_C(0xf2201000) && address != UINT32_C(0xf2201004))) { return 0; }
    uintptr_t flags = lockSerial();
    if (address == UINT32_C(0xf2201004)) {
        if (!serial_ready) { unlockSerial(flags); return 0; }
        serviceSerial();
        rx_status = rx_overrun = 0;
    } else if (serial_ready) {
        uint8_t status = serviceSerial();
        if (tx_count + !(status & 0x20) < SERIAL_CAPACITY) {
            tx_data[(tx_head + tx_count) & (SERIAL_CAPACITY - 1)] = value;
            ++tx_count;
            serviceSerial();
        }
    } else {
        waitSerOUT();
        out8(COM1, (uint8_t)value);
    }
    unlockSerial(flags);
    return 1;
}

int pcReadSerial(uint64_t* value, unsigned size, uintptr_t address)
{
    if (!value || (size != 1 && size != 2 && size != 4) ||
        (address != UINT32_C(0xf2201000) && address != UINT32_C(0xf2201004) &&
         address != UINT32_C(0xf2201018))) { return 0; }
    uintptr_t flags = lockSerial();
    if (!serial_ready) { unlockSerial(flags); return 0; }
    uint8_t status = serviceSerial();
    uint32_t result;
    if (address == UINT32_C(0xf2201018)) {
        unsigned occupied = tx_count + !(status & 0x20);
        result = (occupied == 0 ? 0x80 : 0) | (occupied == SERIAL_CAPACITY ? 0x20 : 0) |
            (rx_count == SERIAL_CAPACITY ? 0x40 : 0) | (rx_count == 0 ? 0x10 : 0) |
            (tx_count || !(status & 0x40) ? 8 : 0) | ((in8(COM1 + 6) >> 4) & 1);
    } else if (address == UINT32_C(0xf2201004)) {
        result = rx_status;
    } else {
        result = 0;
        if (rx_count) {
            result |= rx_data[rx_head];
            rx_head = (rx_head + 1) & (SERIAL_CAPACITY - 1);
            --rx_count;
        }
        rx_status = (result >> 8) | (rx_overrun ? 8 : 0);
    }
    *value = result & (UINT32_MAX >> (32 - size * 8));
    unlockSerial(flags);
    return 1;
}

#pragma GCC pop_options

static void putByte(void* data, char value)
{
    (void)data;
    if (serial_up) {
        uintptr_t flags = lockSerial();
        waitSerOUT();
        if (value == '\n') {
            out8(COM1, '\r');
            waitSerOUT();
        }
        out8(COM1, value);
        waitSerOUT();
        unlockSerial(flags);
    }
}

void vkprintf(const char* restrict format, va_list args)
{
    while (__atomic_test_and_set(&print_lock, __ATOMIC_ACQUIRE)) {
        __asm__ volatile("pause");
    }
    vkprintf_pc(putByte, NULL, format, args);
    __atomic_clear(&print_lock, __ATOMIC_RELEASE);
}

void __printf_chk(int, const char* restrict format, ...)
{
    va_list args;
    va_start(args, format);
    vkprintf(format, args);
    va_end(args);
}

void kprintf(const char* restrict format, ...)
{
    va_list args;
    va_start(args, format);
    vkprintf(format, args);
    va_end(args);
}

// Native toolchains also call the unfortified interface from Capstone.
// Keep the original formatter, serial gate and whole-call locking.
static void putCountedByte(void* data, char value)
{
    ++*(size_t*)data;
    putByte(NULL, value);
}

int printf(const char* restrict format, ...)
{
    size_t count = 0;
    va_list args;
    va_start(args, format);
    while (__atomic_test_and_set(&print_lock, __ATOMIC_ACQUIRE)) {
        __asm__ volatile("pause");
    }
    vkprintf_pc(putCountedByte, &count, format, args);
    __atomic_clear(&print_lock, __ATOMIC_RELEASE);
    va_end(args);
    return count <= INT32_MAX ? (int)count : -1;
}
