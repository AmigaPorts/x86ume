/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#ifndef _EMU_LOGO_H
#define _EMU_LOGO_H

#include <stdint.h>

struct EmuLogo {
    uint16_t el_Width;
    uint16_t el_Height;
    uint8_t  *el_Data;
};

enum LogoTheme {
    GRAY = 0,
    BLACK,
    PURPLE,
    CLAY,
    REGAL,
    REEF,
    ORCHID,
    DUNE,
    EMBER,
    MOSS,
    BONE,
    WB13,
    WB20,
    WB20i
};

#ifdef __cplusplus
extern "C" {
#endif

extern struct EmuLogo EmuLogo;
uint16_t map_color(uint8_t gray);
void put_char(uint8_t c);
struct EmuLogo *rle_decode(uint8_t *logo_rle, uint32_t length);
void draw_logo(struct EmuLogo *logo, uint32_t start_x, uint32_t start_y);
void display_logo(void);

#ifdef __cplusplus
}
#endif

#endif /* _EMU_LOGO_H */
