/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/io_ports.h"
#pragma GCC target("general-regs-only")

static uint32_t io_base;

uint32_t pcIoPortBase(void)
{
    return io_base;
}

const char* pcSetIoPortWindow(uint32_t address)
{
    if (!address || (address & 65535) || address > UINT32_MAX - 65535) {
        return "Invalid guest port-I/O window";
    }
    if (io_base && io_base != address) { return "Guest port-I/O window is already installed"; }
    io_base = address;
    return 0;
}

int pcIoPortAddress(uint64_t port, uint64_t size, uint32_t* address)
{
    if (!io_base || !address || port >= 65536 || !size || size > 65536 - port) { return 0; }
    *address = io_base + port;
    return 1;
}

int pcIsIoPortAccess(uint64_t address, unsigned size)
{
    if (!io_base || !size) { return 0; }
    if (address >= io_base) { return address - io_base < 65536; }
    return io_base - address < size;
}

static int portNumber(uint64_t address, unsigned size, uint16_t* port)
{
    if (!io_base || address < io_base || (size != 1 && size != 2 && size != 4)) { return 0; }
    uint64_t offset = address - io_base;
    if (offset >= 65536 || size > 65536 - offset) { return 0; }
    *port = offset;
    return 1;
}

int pcReadIoPort(uint64_t* value, unsigned size, uint64_t address)
{
    uint16_t port;
    if (!value || !portNumber(address, size, &port)) { return 0; }
    if (size == 1) {
        uint8_t result;
        __asm__ volatile("inb %w1, %0" : "=a"(result) : "d"(port) : "memory");
        *value = result;
    } else if (size == 2) {
        uint16_t result;
        __asm__ volatile("inw %w1, %0" : "=a"(result) : "d"(port) : "memory");
        *value = result;
    } else {
        uint32_t result;
        __asm__ volatile("inl %w1, %0" : "=a"(result) : "d"(port) : "memory");
        *value = result;
    }
    return 1;
}

int pcWriteIoPort(uint64_t value, unsigned size, uint64_t address)
{
    uint16_t port;
    if (!portNumber(address, size, &port)) { return 0; }
    if (size == 1) { __asm__ volatile("outb %b0, %w1" : : "a"((uint8_t)value), "d"(port) : "memory"); }
    else if (size == 2) { __asm__ volatile("outw %w0, %w1" : : "a"((uint16_t)value), "d"(port) : "memory"); }
    else { __asm__ volatile("outl %k0, %w1" : : "a"((uint32_t)value), "d"(port) : "memory"); }
    return 1;
}
