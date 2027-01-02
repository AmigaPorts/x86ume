/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "support.h"
#include "spinlock.h"
#pragma GCC push_options
#pragma GCC target("general-regs-only")

#define COM1 0x3f8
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
    out8(COM1 + 3, 0x80);
    out8(COM1, 1);
    out8(COM1 + 1, 0);
    out8(COM1 + 3, 3);
    out8(COM1 + 2, 0xc7);
    out8(COM1 + 4, 3);
    serial_up = 1;
    unlockSerial(flags);
}

static inline void waitSerOUT(void)
{
    while (!(in8(COM1 + 5) & 0x20)) {
        __asm__ volatile("pause");
    }
}

#pragma GCC pop_options

static void putByte(void* data, char value)
{
    (void)data;
    if (serial_up && value) {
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
    if (value) {
        ++*(size_t*)data;
        putByte(NULL, value);
    }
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
