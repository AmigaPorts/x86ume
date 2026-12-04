/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <display.h>

#ifdef __cplusplus
extern "C" {
#endif

struct PcFramebuffer {
    uint64_t address;
    uint32_t pitch;
    struct Size dimensions;
};

// Preferred EDID timing, not a measurement of the active scanout or beam.
// Refresh is pixel_clock / (horizontal_total * vertical_total), in Hz.
struct PcDisplayTiming {
    uint32_t pixel_clock;
    uint16_t width, height;
    uint16_t horizontal_total, vertical_total;
    uint16_t horizontal_sync_start, horizontal_sync_end;
    uint16_t vertical_sync_start, vertical_sync_end;
    uint8_t horizontal_border, vertical_border, flags;
};

enum PcDisplayFlags {
    PC_DISPLAY_PCI = 1u << 0,
    PC_DISPLAY_PREFERRED_TIMING = 1u << 1
};

// A snapshot of the current RGB565 little-endian framebuffer and the resources
// retained during native initialization. Firmware-only modes have no PCI or
// preferred-timing flags; do not infer a refresh rate for them.
struct PcDisplayInfo {
    struct PcFramebuffer framebuffer;
    uint32_t memory_size;
    uint32_t flags;
    uint64_t registers;
    uint32_t register_size;
    uint16_t pci_device; // Segment zero: bus << 8 | device << 3 | function.
    struct PcDisplayTiming preferred;
};

// Physical extents retained by native display initialization, independent of
// whether a scanout mode has been adopted. No PCI enumeration or BAR probing.
struct PcDisplayMemory {
    uint64_t framebuffer;
    uint32_t framebuffer_size;
    uint64_t registers;
    uint32_t register_size;
};

// Available after pcInitDisplay, including before mode activation. This lets
// platform mapping preserve the existing framebuffer policy during discovery.
// Zero means unavailable/invalid output; failure leaves output unchanged.
int pcGetDisplayMemory(struct PcDisplayMemory* memory);

// Decode the first progressive preferred detailed timing from EDID 1.3/1.4.
// Return zero without modifying output for invalid/unsupported data.
int pcDecodeDisplayTiming(const uint8_t* edid, unsigned length, struct PcDisplayTiming* timing);

// Return zero if no current framebuffer is known. No hardware/configuration
// writes or BAR probes; initialization and mode changes are BSP operations.
int pcGetDisplayInfo(struct PcDisplayInfo* info);

// Publish the active mode as /chosen/framebuffer@... for public guest resource
// discovery. This only describes the existing hardware; no mode-setting API.
const char* pcDescribeFramebuffer(const struct PcDisplayInfo* display);

// Copy the validated loader RGB565 mode before boot() reuses loader memory.
// Contains physical values only, so it survives the original kernel relocation.
void pcSetBootDisplay(const struct PcFramebuffer* framebuffer);

// Use the loader RGB565 framebuffer, or discover QEMU Standard VGA resources,
// and map them through
// the original MMU interface. Call on the BSP with IRQs masked, after mmu_init
// and before other CPUs or PCI users run. Does not set the display mode.
// NULL means success. The original display entry points require success here.
const char* pcInitDisplay(void);

#ifdef __cplusplus
}
#endif
