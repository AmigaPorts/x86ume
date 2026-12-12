/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/display.h"

// Independently decoded EDID base-block detailed timing fields. This describes
// the monitor's preferred mode; it does not synthesize scanout position or VSync.
int pcDecodeDisplayTiming(const uint8_t* edid, unsigned length, struct PcDisplayTiming* timing)
{
    static const uint8_t header[8] = {0, 255, 255, 255, 255, 255, 255, 0};
    if (!edid || !timing || length < 128) { return 0; }
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; ++i) {
        sum += edid[i];
        if (i < sizeof(header) && edid[i] != header[i]) { return 0; }
    }
    if (sum || edid[18] != 1 || edid[19] < 3 || edid[19] > 4 || !(edid[24] & 2)) { return 0; }
    const uint8_t* detail = edid + 54;
    struct PcDisplayTiming result = {0};
    result.pixel_clock = (detail[0] | ((uint32_t)detail[1] << 8)) * 10000;
    result.width = detail[2] | ((uint16_t)(detail[4] & 0xf0) << 4);
    result.height = detail[5] | ((uint16_t)(detail[7] & 0xf0) << 4);
    unsigned horizontal_blank = detail[3] | ((unsigned)(detail[4] & 15) << 8);
    unsigned vertical_blank = detail[6] | ((unsigned)(detail[7] & 15) << 8);
    unsigned horizontal_front = detail[8] | ((unsigned)(detail[11] & 0xc0) << 2);
    unsigned horizontal_sync = detail[9] | ((unsigned)(detail[11] & 0x30) << 4);
    unsigned vertical_front = (detail[10] >> 4) | ((unsigned)(detail[11] & 12) << 2);
    unsigned vertical_sync = (detail[10] & 15) | ((unsigned)(detail[11] & 3) << 4);
    result.horizontal_border = detail[15];
    result.vertical_border = detail[16];
    result.flags = detail[17];
    if (!result.pixel_clock || !result.width || !result.height || (result.flags & 0x80) ||
        !horizontal_blank || !vertical_blank || !horizontal_sync || !vertical_sync ||
        horizontal_front + horizontal_sync > horizontal_blank ||
        vertical_front + vertical_sync > vertical_blank) { return 0; }
    result.horizontal_total = result.width + 2u * result.horizontal_border + horizontal_blank;
    result.vertical_total = result.height + 2u * result.vertical_border + vertical_blank;
    result.horizontal_sync_start = result.width + 2u * result.horizontal_border + horizontal_front;
    result.horizontal_sync_end = result.horizontal_sync_start + horizontal_sync;
    result.vertical_sync_start = result.height + 2u * result.vertical_border + vertical_front;
    result.vertical_sync_end = result.vertical_sync_start + vertical_sync;
    *timing = result;
    return 1;
}
