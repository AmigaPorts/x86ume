/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/display_boot.h"
#include "emu68/pc/display.h"
#include "support.h"

_Static_assert(sizeof(struct PcBootDisplay) == 80, "Native display boot ABI");

void pcBuildBootDisplay(struct PcBootDisplay* output, const struct PcDisplayInfo* display)
{
    bzero(output, sizeof(*output));
    output->magic = BE32(PC_BOOT_DISPLAY_MAGIC);
    output->version = BE32(PC_BOOT_DISPLAY_VERSION);
    output->size = BE32(sizeof(*output));
    if (!display) { return; }
    uint32_t flags = PC_BOOT_DISPLAY_MODE;
    output->pitch = BE32(display->framebuffer.pitch);
    output->width = BE32(display->framebuffer.dimensions.width);
    output->height = BE32(display->framebuffer.dimensions.height);
    output->pixel_format = BE32(PC_BOOT_RGB565_LE);
    if (display->flags & PC_DISPLAY_PREFERRED_TIMING) {
        flags |= PC_BOOT_DISPLAY_TIMING;
        output->pixel_clock = BE32(display->preferred.pixel_clock);
        output->preferred_width = BE32(display->preferred.width);
        output->preferred_height = BE32(display->preferred.height);
        output->horizontal_total = BE32(display->preferred.horizontal_total);
        output->vertical_total = BE32(display->preferred.vertical_total);
        output->horizontal_sync_start = BE32(display->preferred.horizontal_sync_start);
        output->horizontal_sync_end = BE32(display->preferred.horizontal_sync_end);
        output->vertical_sync_start = BE32(display->preferred.vertical_sync_start);
        output->vertical_sync_end = BE32(display->preferred.vertical_sync_end);
        output->horizontal_border = BE32(display->preferred.horizontal_border);
        output->vertical_border = BE32(display->preferred.vertical_border);
        output->timing_flags = BE32(display->preferred.flags);
    }
    output->flags = BE32(flags);
}
