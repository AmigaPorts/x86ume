/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/display.h"
#include "emu68/pc/pci.h"

#include "mmu.h"
#include "support.h"

// QEMU Standard VGA PCI/MMIO protocol and Bochs display interface. These
// register accesses are written for this port; no BIOS/driver code is reused.
static uintptr_t display_registers;
static uintptr_t display_buffer;
static uint32_t display_memory;
static uint32_t display_pitch, display_register_size;
static uint16_t display_device;
static struct PcDisplayTiming display_preferred;
static struct Size display_size;
static struct PcFramebuffer boot_display;

void pcSetBootDisplay(const struct PcFramebuffer* framebuffer)
{
    boot_display = *framebuffer;
}

static uint32_t readConfig(uint32_t device, unsigned offset)
{
    uint32_t value = UINT32_MAX;
    pcPciReadConfig(device, offset, 4, &value);
    return value;
}

static void writeConfig(uint32_t device, unsigned offset, uint32_t value)
{
    pcPciWriteConfig(device, offset, 4, value);
}

static void writeCommand(uint32_t device, uint16_t value)
{
    // A word transaction leaves the adjacent write-one-to-clear status intact.
    pcPciWriteConfig(device, 4, 2, value);
}

static int readBar(uint32_t device, unsigned offset, uint32_t* base, uint32_t* size)
{
    uint32_t original = readConfig(device, offset);
    // This device's framebuffer and MMIO BARs are 32-bit memory resources.
    if ((original & 7) || !(original & 0xfffffff0)) {
        return 0;
    }
    writeConfig(device, offset, UINT32_MAX);
    uint32_t mask = readConfig(device, offset) & 0xfffffff0;
    writeConfig(device, offset, original);
    *base = original & 0xfffffff0;
    *size = ~mask + 1;
    return *size >= 4096 && !(*size & (*size - 1)) && !(*base & (*size - 1)) &&
        (uint64_t)*base + *size <= UINT64_C(0x100000000);
}

static uint16_t readDisplay(unsigned index)
{
    return rd16le(display_registers + 0x500 + 2 * index);
}

static void writeDisplay(unsigned index, uint16_t value)
{
    wr16le(display_registers + 0x500 + 2 * index, value);
}

static int preferredTiming(uintptr_t registers, struct PcDisplayTiming* timing)
{
    uint8_t edid[128];
    for (unsigned i = 0; i < sizeof(edid); ++i) { edid[i] = rd8(registers + i); }
    return pcDecodeDisplayTiming(edid, sizeof(edid), timing);
}

int pcGetDisplayMemory(struct PcDisplayMemory* memory)
{
    if (!memory || !display_buffer || !display_memory) { return 0; }
    *memory = (struct PcDisplayMemory){display_buffer, display_memory, display_registers, display_register_size};
    return 1;
}

int pcGetDisplayInfo(struct PcDisplayInfo* info)
{
    if (!info || !display_buffer || !display_pitch) { return 0; }
    struct PcDisplayInfo result = {0};
    result.framebuffer.address = display_buffer;
    result.framebuffer.pitch = display_pitch;
    result.framebuffer.dimensions = display_size;
    result.memory_size = display_memory;
    if (display_registers) {
        result.flags = PC_DISPLAY_PCI | PC_DISPLAY_PREFERRED_TIMING;
        result.registers = display_registers;
        result.register_size = display_register_size;
        result.pci_device = display_device;
        result.preferred = display_preferred;
    }
    *info = result;
    return 1;
}

const char* pcInitDisplay(void)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    if (flags & (1u << 9)) {
        return "Display initialization requires IRQs masked";
    }
    if (display_buffer) {
        return NULL;
    }
    const char* pci_error = pcInitPci();
    if (pci_error) { return pci_error; }
    if (boot_display.address) {
        uint64_t base = boot_display.address & ~UINT64_C(4095);
        uint64_t size = (uint64_t)boot_display.pitch * boot_display.dimensions.height;
        uint64_t mapped_size = (boot_display.address - base + size + 4095) & ~UINT64_C(4095);
        mmu_map(base, base, mapped_size,
            MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_WRITETHROUGH, 0);
        display_buffer = boot_display.address;
        display_memory = size;
        display_size = boot_display.dimensions;
        display_pitch = boot_display.pitch;
        return NULL;
    }
    uint32_t device = UINT32_MAX;
    for (uint32_t slot = 0; slot < 65536; slot += 8) {
        if ((readConfig(slot, 0) & 0xffff) == 0xffff) {
            continue;
        }
        unsigned functions = readConfig(slot, 12) & 0x800000 ? 8 : 1;
        for (unsigned function = 0; function < functions; ++function) {
            if (readConfig(slot + function, 0) == 0x11111234 &&
                (readConfig(slot + function, 8) >> 8) == 0x030000) {
                device = slot + function;
                break;
            }
        }
        if (device != UINT32_MAX) {
            break;
        }
    }
    if (device == UINT32_MAX) {
        return "QEMU Standard VGA device is missing";
    }
    uint16_t command = readConfig(device, 4);
    writeCommand(device, command & ~2u);
    uint32_t framebuffer, memory, registers, register_size;
    int valid = readBar(device, 16, &framebuffer, &memory) &&
        readBar(device, 24, &registers, &register_size);
    writeCommand(device, command);
    if (!valid) {
        return "Display requires firmware-assigned 32-bit memory BARs";
    }
    if ((uint64_t)framebuffer < (uint64_t)registers + register_size &&
        (uint64_t)registers < (uint64_t)framebuffer + memory) {
        return "Display PCI resources overlap";
    }
    mmu_map(registers, registers, register_size, MMU_ACCESS | MMU_ATTR_DEVICE, 0);
    writeCommand(device, command | 2);
    uint16_t id = rd16le((uintptr_t)registers + 0x500);
    struct PcDisplayTiming timing;
    if (id < 0xb0c2 || id > 0xb0c5 || !preferredTiming(registers, &timing)) {
        writeCommand(device, command);
        return "Display requires a supported Bochs interface and preferred EDID timing";
    }
    struct Size size = {timing.width, timing.height};
    if ((uint64_t)size.width * size.height * 2 > memory) {
        writeCommand(device, command);
        return "Display memory cannot hold the preferred 16-bit mode";
    }
    mmu_map(framebuffer, framebuffer, memory,
        MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_ATTR_WRITETHROUGH, 0);
    if ((readConfig(device, 8) & 255) >= 2 && rd32le((uintptr_t)registers + 0x600) >= 8) {
        wr32le((uintptr_t)registers + 0x604, 0x1e1e1e1e);
    }
    display_buffer = framebuffer;
    display_memory = memory;
    display_size = size;
    display_registers = registers;
    display_register_size = register_size;
    display_device = device;
    display_preferred = timing;
    return NULL;
}

static void displayFailure(const char* reason)
{
    kprintf("[BOOT] %s\n", reason);
    for (;;) {
        cpu_wait();
    }
}

struct Size get_display_size(void)
{
    if (!display_buffer) {
        displayFailure("Display has not been initialized");
    }
    return display_size;
}

void init_display(struct Size dimensions, void** framebuffer, uint32_t* pitch)
{
    if (!display_buffer || !dimensions.width || !dimensions.height ||
        (uint64_t)dimensions.width * dimensions.height * 2 > display_memory) {
        displayFailure("Invalid display dimensions or unavailable framebuffer");
    }
    if (boot_display.address) {
        if (dimensions.width != display_size.width || dimensions.height != display_size.height) {
            displayFailure("Display dimensions differ from the bootloader graphics mode");
        }
        // Mode selection happened in firmware, before entering long mode.
        // The original logo and standalone calls use the reported dimensions.
        memset((void*)display_buffer, 0, display_memory);
        if (framebuffer) { *framebuffer = (void*)display_buffer; }
        if (pitch) { *pitch = boot_display.pitch; }
        return;
    }
    writeDisplay(4, 0);
    writeDisplay(1, dimensions.width);
    writeDisplay(2, dimensions.height);
    writeDisplay(3, 16);
    writeDisplay(5, 0);
    writeDisplay(4, 0x41);
    writeDisplay(6, dimensions.width);
    writeDisplay(8, 0);
    writeDisplay(9, 0);
    uint32_t stride = 2u * readDisplay(6);
    if (readDisplay(1) != dimensions.width || readDisplay(2) != dimensions.height ||
        readDisplay(3) != 16 || !(readDisplay(4) & 1) || stride < 2u * dimensions.width ||
        (uint64_t)stride * dimensions.height > display_memory) {
        displayFailure("Display did not accept the requested 16-bit mode");
    }
    display_size = dimensions;
    display_pitch = stride;
    if (framebuffer) {
        *framebuffer = (void*)display_buffer;
    }
    if (pitch) {
        *pitch = stride;
    }
}
