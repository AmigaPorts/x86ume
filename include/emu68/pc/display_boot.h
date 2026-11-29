/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <stdint.h>

// Immutable mode/timing snapshot at ROM startup, in big-endian 32-bit words.
// PCI devices, BARs and framebuffer access belong to pcie.library; this page
// grants no hardware access and is not an active scanout interface.
#define PC_BOOT_DISPLAY_ADDRESS 0xf2007000u
#define PC_BOOT_DISPLAY_MAGIC 0x50434449u // PCDI
#define PC_BOOT_DISPLAY_VERSION 1u

enum PcBootDisplayFlags {
    PC_BOOT_DISPLAY_MODE = 1u << 0,
    PC_BOOT_DISPLAY_TIMING = 1u << 1
};
enum PcBootPixelFormat { PC_BOOT_RGB565_LE = 1 };

struct PcBootDisplay {
    uint32_t magic, version, size, flags;
    uint32_t pitch, width, height, pixel_format;
    // Preferred EDID timing is separate from the boot framebuffer dimensions.
    // It is not measured VSync, beam position or the current refresh rate.
    uint32_t pixel_clock, preferred_width, preferred_height;
    uint32_t horizontal_total, vertical_total;
    uint32_t horizontal_sync_start, horizontal_sync_end;
    uint32_t vertical_sync_start, vertical_sync_end;
    uint32_t horizontal_border, vertical_border, timing_flags;
};

#ifdef __cplusplus
extern "C" {
#endif
struct PcDisplayInfo;
// Use the validated native snapshot from pcGetDisplayInfo. NULL publishes an
// unavailable descriptor, with no invented mode or timing.
void pcBuildBootDisplay(struct PcBootDisplay* output, const struct PcDisplayInfo* display);
#ifdef __cplusplus
}
#endif
