/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include <stdarg.h>
#include <stdint.h>
#include "config.h"
#include "support.h"
#include "tlsf.h"
#include "devicetree.h"
#include "display.h"
#include "EmuLogo.h"
#include "version.h"
#include "logo/logo_emu68.h"
#include "logo/logo_ppc.h"
#include "logo/logo_pistorm.h"
#ifdef PISTORM_ANY_MODEL
#include "ps_protocol.h"
#endif

void *framebuffer;
uint32_t pitch;
uint32_t fb_width;
uint32_t fb_height;

extern const uint32_t topaz8_charloc[];
extern const uint8_t topaz8_chardata[];

extern void *firmware_file;
extern uint32_t firmware_size;

uint32_t text_x = 0;
uint32_t text_y = 0;
const int modulo = 192;
enum LogoTheme theme = GRAY;

uint16_t map_color(uint8_t gray)
{
    if (theme == CLAY) {
        gray = 240 - gray;
        int r=-385,g=-171,b=-71;
        r += (gray * 902) >> 8;
        g += (gray * 434) >> 8;
        b += (gray * 211) >> 8;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == REGAL) {
        gray = 240 - gray;
        int r=-456,g=-271,b=69;
        r += (gray * 1030) >> 8;
        g += (gray * 668) >> 8;
        b += (gray * 11) >> 8;
        if (r<0) {r=0;} if (g<0) {g=0;} if (b<0) {b=0;}
        if (r>255) {r=255;} if (g>255) {g=255;} if (b>255) {b=255;}
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == REEF) {
        gray = 240 - gray;
        int r=-540,g=-97,b=-18;
        r += (gray * 1191) >> 8;
        g += (gray * 334) >> 8;
        b += (gray * 167) >> 8;
        if (r<0) {r=0;} if (g<0) {g=0;} if (b<0) {b=0;}
        if (r>255) {r=255;} if (g>255) {g=255;} if (b>255) {b=255;}
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == ORCHID) {
        gray = 240 - gray;
        int r=-229,g=-473,b=-302;
        r += (gray * 584) >> 8;
        g += (gray * 1069) >> 8;
        b += (gray * 768) >> 8;
        if (r<0) {r=0;} if (g<0) {g=0;} if (b<0) {b=0;}
        if (r>255) {r=255;} if (g>255) {g=255;} if (b>255) {b=255;}
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == DUNE) {
        gray = 240 - gray;
        int r=-426,g=-315,b=-173;
        r += (gray * 1007) >> 8;
        g += (gray * 796) >> 8;
        b += (gray * 518) >> 8;
        if (r<0) { r=0; } if (g<0) { g=0; } if (b<0) { b=0; }
        if (r>255) { r=255; } if (g>255) { g=255; } if (b>255) { b=255; }
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == EMBER) {
        gray = 240 - gray;
        int r=-432,g=-239,b=-239;
        r += (gray * 996) >> 8;
        g += (gray * 584) >> 8;
        b += (gray * 584) >> 8;
        if (r<0) { r=0; } if (g<0) { g=0; } if (b<0) { b=0; }
        if (r>255) { r=255; } if (g>255) { g=255; } if (b>255) { b=255; }
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == MOSS) {
        gray = 240 - gray;
        int r=806,g=684,b=708;
        r += (gray * -1197) / 256;
        g += (gray * -941) / 256;
        b += (gray * -1002) / 256;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == BONE) { 
        gray = 240 - gray;
        int r=-510,g=-492,b=-439;
        r += (gray * 1152) >> 8;
        g += (gray * 1113) >> 8;
        b += (gray * 1007) >> 8;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == PURPLE) {
        gray = 240 - gray;
        int r=-330,g=-343,b=-91;
        r += (gray * 848) >> 8;
        g += (gray * 768) >> 8;
        b += (gray * 341) >> 8;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == WB13) {
        gray = 240 - gray;
        int r=-665,g=-48,b=613;
        r += (gray * 1419) >> 8;
        g += (gray * 284) >> 8;
        b += (gray * -946) / 256;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == WB20i) {
        gray = 240 - gray;
        int r=-75,g=47,b=232;
        r += (gray * 378) >> 8;
        g += (gray * 189) >> 8;
        b += (gray * -95) / 256;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == WB20) {
        gray = 240 - gray;
        int r=347,g=259,b=126;
        r += (gray * -378) / 256;
        g += (gray * -189) / 256;
        b += (gray * 95) >> 8;

        if (r < 0) r = 0;
        if (g < 0) g = 0;
        if (b < 0) b = 0;
        if (r > 255) r = 255;
        if (g > 255) g = 255;
        if (b > 255) b = 255;
        return (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
    } else if (theme == BLACK) {
        int g = ((120 - (int)gray) * 5) / 4;
        if (g < 0)
            g = 0;
        if (g > 255)
            g = 255;
        return (g >> 3) | ((g >> 2) << 5) | ((g >> 3) << 11);
    } else {
        return (gray >> 3) | ((gray >> 2) << 5) | ((gray >> 3) << 11);
    }
}

void put_char(uint8_t c)
{
    if (framebuffer && pitch)
    {
        if (c == 10) {
            text_x = 0;
            text_y++;
        }
        else if (c >= 32) {
            /* The complete doubled glyph must fit, including the text margins. */
            uintptr_t row = (uintptr_t)text_y * 16 + 5;
            uintptr_t column = (uintptr_t)text_x * 8 + 4;

            if (row + 16 > fb_height || column + 8 > fb_width) {
                return;
            }

            uint16_t *pos_in_image = (uint16_t *)((uintptr_t)framebuffer + row * pitch) + column;
            uint32_t loc = (topaz8_charloc[c - 32] >> 16) >> 3;
            const uint8_t *data = &topaz8_chardata[loc];

            for (int y = 0; y < 16; y++) {
                const uint8_t byte = *data;
                const uint16_t color = LE16(map_color(40));

                for (int x=0; x < 8; x++) {
                    if (byte & (0x80 >> x)) {
                        pos_in_image[x] = color;
                    }
                }

                if (y & 1)
                    data += modulo;
                pos_in_image += pitch / 2;
            }
            text_x++;
        }
    }
}

static void __putc(void *data, char c)
{
    (void)data;
    if (c != 0) {
        put_char(c);
    }
}

static void puts(const char *c)
{
    if (c)
    {
        while (*c)
        {
            __putc(NULL, *c++);
        }
    }
}

struct EmuLogo *rle_decode(uint8_t *logo_rle, uint32_t length)
{
    uint8_t *end = logo_rle + length;
    uint32_t w = 0;
    uint32_t h = 0;

    while (1) {
        w = (w << 7) | (*logo_rle & 0x7f);
        if ((*logo_rle++ & 0x80) == 0)
            break;
    }

    while (1) {
        h = (h << 7) | (*logo_rle & 0x7f);
        if ((*logo_rle++ & 0x80) == 0)
            break;
    }

    struct EmuLogo *logo = (struct EmuLogo *)tlsf_malloc(tlsf, sizeof(struct EmuLogo) + w * h);
    logo->el_Width = w;
    logo->el_Height = h;
    logo->el_Data = (uint8_t *)((uintptr_t)logo + sizeof(struct EmuLogo));

    uint32_t pos = 0;
    uint32_t outpos = 0;
    while(logo_rle + pos < end) {
        int count = 0;
        int diff = 0;
        unsigned char c = logo_rle[pos++];
        if (c & 0x40) diff = 1;
        count = c & 0x3f;
        while (c & 0x80) {
            count <<= 7;
            c = logo_rle[pos++];
            count |= c & 0x7f;
        }
        if (diff) {
            for (int i = 0; i < count; i++) {
                logo->el_Data[outpos] = logo_rle[pos++];
                outpos++;
            }
        } else {
            uint8_t pix = logo_rle[pos++];

            for (int i=0; i < count; i++) {
                logo->el_Data[outpos] = pix;
                outpos++;
            }
        }
    }

    return logo;
}


void draw_logo(struct EmuLogo *logo, uint32_t start_x, uint32_t start_y)
{
    uint32_t pix_cnt = logo->el_Width * logo->el_Height;
    uint32_t x = 0;
    uint8_t *data = logo->el_Data;
    uint16_t *buff = (uint16_t *)((uintptr_t)framebuffer + pitch*start_y);
    buff += start_x;

    while(pix_cnt > 0) {
        uint8_t gray = *data++;
        uint16_t color = map_color(gray);

        pix_cnt--;
        buff[x++] = LE16(color);
        /* If new line, advance the buffer by pitch and reset x counter */
        if (x >= logo->el_Width) {
            buff += pitch / 2;
            x = 0;
        }
    }
}

void display_logo()
{
    uint16_t *fb;
    struct Size sz = get_display_size();
    uint32_t start_x, start_y;
    of_node_t *e = NULL;

    e = dt_find_node("/emu68");
    if (e)
    {
        of_property_t * prop = dt_find_property(e, "logo-color");
        if (prop)
        {
            theme = (enum LogoTheme)BE32(*(uint32_t*)prop->op_value);
        }
    }

    kprintf("[BOOT] Display size is %dx%d\n", sz.width, sz.height);
    fb_width = sz.width;
    fb_height = sz.height;
    init_display(sz, (void**)&framebuffer, &pitch);
    kprintf("[BOOT] Framebuffer @ %08x\n", framebuffer);
    fb = framebuffer;

    struct EmuLogo *emu68logo = rle_decode(logo_emu68, logo_emu68_len);
    uint8_t *data = emu68logo->el_Data;
    start_x = (sz.width - emu68logo->el_Width) / 2;
    start_y = (sz.height - emu68logo->el_Height) / 2;

    kprintf("[BOOT] Logo start coordinate: %dx%d, size: %dx%d\n", start_x, start_y, emu68logo->el_Width, emu68logo->el_Height);

    /* Calculate text coordinate for version string */
    text_y = (fb_height - 16 - 5) / 16;
    text_x = (fb_width - strlen(&VERSION_STRING[6]) * 8 - 1) / 8;

#if defined(PISTORM_ANY_MODEL)
    struct EmuLogo *pistormlogo = rle_decode(logo_pistorm, logo_pistorm_len);
    start_y -= (pistormlogo->el_Height + 10) / 2;
#if defined(PISTORM)
    const uint8_t pistorm_model = pistorm_get_model();
    switch(pistorm_model)
    {
        case PISTORM_MODEL_16:
            text_x -= strlen("PiStorm16, ");
            break;
        case PISTORM_MODEL_32:
            text_x -= strlen("PiStorm32lite, ");
            break;
    }
#elif defined(PISTORM_CLASSIC)
    text_x -= strlen("PiStorm Classic, ");
#endif
#endif

    /* First clear the screen. Use color in top left corner of RLE image for that */
    {
        uint8_t gray = data[0];
        uint16_t color = map_color(gray);

        for (int i=0; i < sz.width * sz.height; i++)
            fb[i] = LE16(color);
    }

    /* Then draw logos according to current settings */
    draw_logo(emu68logo, start_x, start_y);

    if (dt_find_property(dt_find_node("/emu68"), "enable-ppc"))
    {
        struct EmuLogo *ppclogo = rle_decode(logo_ppc, logo_ppc_len);
        draw_logo(ppclogo, start_x + emu68logo->el_Width, start_y + 49);
        tlsf_free(tlsf, ppclogo);
    }
    start_y += emu68logo->el_Height + 10;
    tlsf_free(tlsf, emu68logo);

#if defined(PISTORM_ANY_MODEL)
    draw_logo(pistormlogo, (sz.width - pistormlogo->el_Width) / 2, start_y);
    tlsf_free(tlsf, pistormlogo);
#if defined(PISTORM)
    switch(pistorm_model)
    {
        case PISTORM_MODEL_16:
            puts("PiStorm16, ");
            break;
        case PISTORM_MODEL_32:
            puts("PiStorm32lite, ");
            break;
    }
#elif defined(PISTORM_CLASSIC)
    puts("PiStorm Classic, ");
#endif
#endif
    /* Print EMu68 version number and git sha. */
    puts(&VERSION_STRING[6]);
    
    /* Reset test coordinates for further text printing (e.g. buptest) */
    text_x = 0;
    text_y = 0;

    #if 0
extern unsigned char pistorm_get_model();
    kprintf_pc(__putc, NULL, "PiStorm model: %d\n", pistorm_get_model());
    kprintf_pc(__putc, NULL, "Firmware file: %p\n", firmware_file);
    kprintf_pc(__putc, NULL, "Firmware size: %d\n", firmware_size);
    #endif
}
