/* SPDX-License-Identifier: MPL-2.0 */
#include <uacpi/kernel_api.h>

#include "emu68/pc/pci.h"
#include "support.h"
#pragma GCC target("general-regs-only")

// Firmware interpreter transports, not an interface for Amiga drivers. PCI
// initialization and TLSF must be ready before opening a handle. The interpreter
// owns handle lifetimes; closing requires all operations on that handle to end.
struct AcpiPciDevice {
    uint32_t device;
    unsigned size;
};

struct AcpiIoRange {
    uint32_t base;
    uint32_t length;
};

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address, uacpi_handle* out_handle)
{
    if (!out_handle || address.device > 31 || address.function > 7) {
        return UACPI_STATUS_INVALID_ARGUMENT;
    }
    // The native transport currently supports segment zero. Do not turn an
    // unsupported segment into NOT_FOUND: uACPI would install a dummy device.
    if (address.segment) { return UACPI_STATUS_UNIMPLEMENTED; }
    uint32_t device = ((uint32_t)address.bus << 8) | (address.device << 3) | address.function;
    unsigned size = pcPciConfigSize(device);
    if (!size) { return UACPI_STATUS_INIT_LEVEL_MISMATCH; }
    struct AcpiPciDevice* handle = uacpi_kernel_alloc(sizeof(*handle));
    if (!handle) { return UACPI_STATUS_OUT_OF_MEMORY; }
    *handle = (struct AcpiPciDevice) {.device = device, .size = size};
    *out_handle = handle;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle)
{
    if (handle) { uacpi_kernel_free(handle); }
}

static int validPciAccess(const struct AcpiPciDevice* handle, uacpi_size offset, unsigned size)
{
    return handle && offset < handle->size && size <= handle->size - offset && !(offset & (size - 1));
}

static uacpi_status readPci(uacpi_handle opaque, uacpi_size offset, unsigned size, uint32_t* value)
{
    const struct AcpiPciDevice* handle = opaque;
    if (!value || !validPciAccess(handle, offset, size)) { return UACPI_STATUS_INVALID_ARGUMENT; }
    return pcPciReadConfig(handle->device, offset, size, value) ?
        UACPI_STATUS_OK : UACPI_STATUS_INTERNAL_ERROR;
}

static uacpi_status writePci(uacpi_handle opaque, uacpi_size offset, unsigned size, uint32_t value)
{
    const struct AcpiPciDevice* handle = opaque;
    if (!validPciAccess(handle, offset, size)) { return UACPI_STATUS_INVALID_ARGUMENT; }
    return pcPciWriteConfig(handle->device, offset, size, value) ?
        UACPI_STATUS_OK : UACPI_STATUS_INTERNAL_ERROR;
}

#define PCI_ACCESS(bits) \
uacpi_status uacpi_kernel_pci_read##bits(uacpi_handle handle, uacpi_size offset, uacpi_u##bits* value) \
{ \
    if (!value) { return UACPI_STATUS_INVALID_ARGUMENT; } \
    uint32_t pending; \
    uacpi_status status = readPci(handle, offset, bits / 8, &pending); \
    if (status == UACPI_STATUS_OK) { *value = pending; } \
    return status; \
} \
uacpi_status uacpi_kernel_pci_write##bits(uacpi_handle handle, uacpi_size offset, uacpi_u##bits value) \
{ \
    return writePci(handle, offset, bits / 8, value); \
}

PCI_ACCESS(8)
PCI_ACCESS(16)
PCI_ACCESS(32)
#undef PCI_ACCESS

uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size length, uacpi_handle* out_handle)
{
    if (!out_handle || !length || base > UINT16_MAX || length > UINT32_C(0x10000) - base) {
        return UACPI_STATUS_INVALID_ARGUMENT;
    }
    struct AcpiIoRange* handle = uacpi_kernel_alloc(sizeof(*handle));
    if (!handle) { return UACPI_STATUS_OUT_OF_MEMORY; }
    *handle = (struct AcpiIoRange) {.base = base, .length = length};
    *out_handle = handle;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle)
{
    if (handle) { uacpi_kernel_free(handle); }
}

static int validIoAccess(const struct AcpiIoRange* handle, uacpi_size offset, unsigned size)
{
    return handle && offset < handle->length && size <= handle->length - offset;
}

// x86 port I/O permits unaligned accesses. Preserve the requested width, even
// at an odd port: splitting a word/dword can trigger different device actions.
// A mapping describes a range, not exclusive ownership. AML's field/mutex rules
// must serialize compound accesses; these instructions leave IF unchanged.
#define IO_ACCESS(bits, suffix) \
uacpi_status uacpi_kernel_io_read##bits(uacpi_handle opaque, uacpi_size offset, uacpi_u##bits* value) \
{ \
    const struct AcpiIoRange* handle = opaque; \
    if (!value || !validIoAccess(handle, offset, bits / 8)) { return UACPI_STATUS_INVALID_ARGUMENT; } \
    uint16_t port = handle->base + offset; \
    uacpi_u##bits pending; \
    __asm__ volatile("in" suffix " %1, %0" : "=a"(pending) : "Nd"(port) : "memory"); \
    *value = pending; \
    return UACPI_STATUS_OK; \
} \
uacpi_status uacpi_kernel_io_write##bits(uacpi_handle opaque, uacpi_size offset, uacpi_u##bits value) \
{ \
    const struct AcpiIoRange* handle = opaque; \
    if (!validIoAccess(handle, offset, bits / 8)) { return UACPI_STATUS_INVALID_ARGUMENT; } \
    uint16_t port = handle->base + offset; \
    __asm__ volatile("out" suffix " %0, %1" : : "a"(value), "Nd"(port) : "memory"); \
    return UACPI_STATUS_OK; \
}

IO_ACCESS(8, "b")
IO_ACCESS(16, "w")
IO_ACCESS(32, "l")
#undef IO_ACCESS
