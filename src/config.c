/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "globals.h"
#include "config.h"

#include "cmdline.h"
#include "devicetree.h"
#include "sponsoring.h"
#include "support.h"
#include "tlsf.h"
#include "version.h"

extern const char _verstring_object[];
uint32_t _vernumber_object[3] = { VERSION_MAJOR, VERSION_MINOR, VERSION_PATCH };
extern uintptr_t unicam_size;

/* JIT sizes are big-endian MiB cells. Keep the kernel below them 2 MiB aligned. */
static void fix_jit_size(of_property_t *p)
{
    if (p->op_length < sizeof(uint32_t)) {
        return;
    }

    uint32_t *cell = p->op_value;
    uint32_t size = BE32(*cell);

    if (size < 4) {
        size = 4;
    } else if (size != UINT32_MAX) {
        // Leave an overflowing request for pcCheckMemory to reject.
        size = (size + 1) & ~1u;
    }

    *cell = BE32(size);
}

void configureEmu68(void)
{
    of_property_t *p = NULL;
    of_node_t *e = NULL;

    e = dt_find_node("/chosen");
    if (e)
    {
        of_property_t *prop = dt_find_property(e, "bootargs");
        if (prop)
        {
            parse_cmdline(prop->op_value);
        }
    }

    /* If /emu68 node is not existing yet, create it now, otherwise it was there loaded from overlay */
    if ((e = dt_find_node("/emu68")) == NULL)
    {
        e = dt_make_node("emu68");
        dt_add_node(NULL, e);
    }
    else
    {
        /* If /emu68 has args property, parse it as if was a cmdline */
        of_property_t *prop = dt_find_property(e, "args");
        if (prop)
        {
            parse_cmdline(prop->op_value);
        }
    }
    dt_add_property(e, "idstring", &_verstring_object, strlen(_verstring_object) + 1);
    uint32_t version[3] = {
        BE32(_vernumber_object[0]), BE32(_vernumber_object[1]), BE32(_vernumber_object[2])
    };
    dt_add_property(e, "version", version, sizeof(version));
    dt_add_property(e, "git-hash", GIT_SHA, strlen(GIT_SHA) + 1);
    dt_add_property(e, "support", supporters, supporters_size);

    if (!dt_find_property(e, "logo-color"))
    {
        uint32_t color = 0;
        dt_add_property(e, "logo-color", &color, 4);
    }

    if (globals.ppc_enable && !dt_find_property(e, "enable-ppc")) {
        dt_add_property(e, "enable-ppc", NULL, 0);
    }
    globals.ppc_enable = !!dt_find_property(e, "enable-ppc");
    globals.user_cache_ops = true;

    if ((p = dt_find_property(e, "m68k-jit-size")) == NULL)
    {
        uint32_t size = BE32(KERNEL_JIT_PAGES * 2);
        dt_add_property(e, "m68k-jit-size", &size, 4);
    } else {
        fix_jit_size(p);
    }

    if ((p = dt_find_property(e, "ppc-jit-size")) == NULL)
    {
        uint32_t size = BE32(KERNEL_JIT_PAGES * 2);
        dt_add_property(e, "ppc-jit-size", &size, 4);
    } else {
        fix_jit_size(p);
    }

    int is_bcm2711 = !!dt_find_node("/scb");

    /* If /emu68/brcm-emmc does not exist yet (was not loaded from overlay) create it now with sane defaults */
    if ((e = dt_find_node("/emu68/brcm-emmc")) == NULL)
    {
        e = dt_make_node("brcm-emmc");
        dt_add_node(dt_find_node("/emu68"), e);

        uint32_t speed = BE32(50);
        uint32_t access = BE32(1);
        uint32_t verbose = 0;

        /* If not injected by user, make brcm-emmc enabled on bcm2711 (Pi4, CM4, Pi400), disabled otherwise */
        if (is_bcm2711)
        {
            dt_add_property(e, "status", "okay", 5);
        }
        else
        {
            dt_add_property(e, "status", "disabled", 9);
        }

        dt_add_property(e, "hs-clock-mhz", &speed, 4);
        dt_add_property(e, "whole-drive-access", &access, 4);
        dt_add_property(e, "verbose", &verbose, 4);
    }

    /* If /emu68/brcm-sdhc does not exist yet (was not loaded from overlay) create it now with sane defaults */
    if ((e = dt_find_node("/emu68/brcm-sdhc")) == NULL)
    {
        e = dt_make_node("brcm-sdhc");
        dt_add_node(dt_find_node("/emu68"), e);

        uint32_t speed = BE32(50);
        uint32_t access = BE32(1);
        uint32_t verbose = 0;

        /* If not injected by user, make brcm-sdhc disabled on bcm2711 (Pi4, CM4, Pi400), enabled otherwise */
        if (!is_bcm2711)
        {
            dt_add_property(e, "status", "okay", 5);
        }
        else
        {
            dt_add_property(e, "status", "disabled", 9);
        }

        dt_add_property(e, "hs-clock-mhz", &speed, 4);
        dt_add_property(e, "whole-drive-access", &access, 4);
        dt_add_property(e, "verbose", &verbose, 4);
    }

    /* Verify the unicam buffer has necessary size */
    if ((e = dt_find_node("/emu68/unicam")) != NULL)
    {
        of_property_t *sz = dt_find_property(e, "size");
        of_property_t *bp = dt_find_property(e, "bpp");
        uint32_t bpp = BE32(*(uint32_t *)bp->op_value);
        uint32_t val = BE32(*(uint32_t *)sz->op_value);
        uint32_t w = (val >> 16) & 0xffff;
        uint32_t h = val & 0xffff;

        /* Necessary size is width * height * depth, doubled, incase unicam fires DMA at wrong address */
        uint32_t necessary_size = ((bpp * w * h * 2) + 7) / 8;

        /* Roundup size to multiple of 2MB */
        necessary_size = (necessary_size + 2 * 1024 * 1024) & ~(2 * 1024 * 1024 - 1);

        if (unicam_size < necessary_size)
            unicam_size = necessary_size;
    }

    /* Check /emu68/defaults node. If not yet set (through overlay), create it now */
    if ((e = dt_find_node("/emu68/defaults")) == NULL)
    {
        e = dt_make_node("defaults");
        dt_add_node(dt_find_node("/emu68"), e);
    }

    /* Fill in either compile time defaults or overriden parameters */
    if ((p = dt_find_property(e, "insn-count")) == NULL)
    {
        uint32_t value = BE32(emu68_icnt);
        dt_add_property(e, "insn-count", &value, 4);
    }
    else
    {
        /* If value stored is 0xffffffff (uninitialized), put there emu68_icnt, whether it is changed or not */
        if (*(uint32_t *)p->op_value == 0xffffffff)
            *(uint32_t *)p->op_value = BE32(emu68_icnt);
    }

    if ((p = dt_find_property(e, "ccr-scan-depth")) == NULL)
    {
        uint32_t value = BE32(emu68_ccrd);
        dt_add_property(e, "ccr-scan-depth", &value, 4);
    }
    else
    {
        /* If value stored is 0xffffffff (uninitialized), put there emu68_ccrd, whether it is changed or not */
        if (*(uint32_t *)p->op_value == 0xffffffff)
            *(uint32_t *)p->op_value = BE32(emu68_ccrd);
    }
    if ((p = dt_find_property(e, "branch-inline-distance")) == NULL)
    {
        uint32_t value = BE32(emu68_irng);
        dt_add_property(e, "branch-inline-distance", &value, 4);
    }
    else
    {
        /* If value stored is 0xffffffff (uninitialized), put there emu68_ccrd, whether it is changed or not */
        if (*(uint32_t *)p->op_value == 0xffffffff)
            *(uint32_t *)p->op_value = BE32(emu68_irng);
    }

    if ((p = dt_find_property(e, "chip-slowdown-distance")) == NULL)
    {
        uint32_t value = BE32(cs_dist);
        dt_add_property(e, "chip-slowdown-distance", &value, 4);
    }
    else
    {
        /* If value stored is 0xffffffff (uninitialized), put there emu68_ccrd, whether it is changed or not */
        if (*(uint32_t *)p->op_value == 0xffffffff)
            *(uint32_t *)p->op_value = BE32(cs_dist);
    }
#ifdef PISTORM_ANY_MODEL
    if (blitwait && dt_find_property(e, "blitter-wait") == NULL)
    {
        dt_add_property(e, "blitter-wait", NULL, 0);
    }

    if (dbf_slowdown && dt_find_property(e, "dbf-slowdown") == NULL)
    {
        dt_add_property(e, "dbf-slowdown", NULL, 0);
    }

    if (fast_page0 && dt_find_property(e, "fast-page-zero") == NULL)
    {
        dt_add_property(e, "fast-page-zero", NULL, 0);
    }

    if (chip_slowdown && dt_find_property(e, "chip-slowdown") == NULL)
    {
        dt_add_property(e, "chip-slowdown", NULL, 0);
    }

    of_node_t *diag = dt_find_node("/emu68/diag");
    if (diag == NULL)
    {
        diag = dt_make_node("diag");
        dt_add_node(dt_find_node("/emu68"), diag);
    }

    if (buptest)
    {
        of_node_t *bup = dt_find_node("/emu68/diag/buptest");
        if (bup == NULL)
        {
            bup = dt_make_node("buptest");
            dt_add_node(diag, bup);
        }

        if ((p = dt_find_property(bup, "status")) == NULL)
        {
            dt_add_property(bup, "status", "okay", 5);
        }
        else
        {
            tlsf_free(tlsf, p->op_value);
            p->op_value = tlsf_malloc(tlsf, 5);
            p->op_length = 5;
            memcpy(p->op_value, "okay", 5);
        }

        if ((p = dt_find_property(bup, "size")) == NULL)
        {
            uint32_t sz = BE32(buptest * 1024);
            dt_add_property(bup, "size", &sz, 4);
        }
        else
        {
            *(uint32_t *)p->op_value = BE32(buptest * 1024);
        }

        if ((p = dt_find_property(bup, "iterations")) == NULL)
        {
            uint32_t value = BE32(bupiter);
            dt_add_property(bup, "iterations", &value, 4);
        }
        else
        {
            *(uint32_t *)p->op_value = BE32(bupiter);
        }
    }

    if (membench)
    {
        of_node_t *mem = dt_find_node("/emu68/diag/membench");
        if (mem == NULL)
        {
            mem = dt_make_node("membench");
            dt_add_node(diag, mem);
        }

        if ((p = dt_find_property(mem, "status")) == NULL)
        {
            dt_add_property(mem, "status", "okay", 5);
        }
        else
        {
            tlsf_free(tlsf, p->op_value);
            p->op_value = tlsf_malloc(tlsf, 5);
            p->op_length = 5;
            memcpy(p->op_value, "okay", 5);
        }

        if ((p = dt_find_property(mem, "size")) == NULL)
        {
            uint32_t sz = BE32(membench * 1024);
            dt_add_property(mem, "size", &sz, 4);
        }
        else
        {
            *(uint32_t *)p->op_value = BE32(membench * 1024);
        }

        if ((p = dt_find_property(mem, "base")) == NULL)
        {
            uint32_t sz = 0;
            dt_add_property(mem, "base", &sz, 4);
        }
        else
        {
            *(uint32_t *)p->op_value = 0;
        }
    }
#endif
}
