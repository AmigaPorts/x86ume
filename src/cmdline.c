/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "cmdline.h"
#include "config.h"
#include "support.h"
#ifdef PISTORM_ANY_MODEL
#include "ps_protocol.h"
#endif

int enable_cache = 0;
int limit_2g = 0;
int zorro_disable = 0;
int ppc_enable = 0;
int chip_slowdown;
int dbf_slowdown;
int debug_not_implemented = 0;
int emu68_icnt = EMU68_M68K_INSN_DEPTH;
int emu68_ccrd = EMU68_CCR_SCAN_DEPTH;
int emu68_irng = EMU68_BRANCH_INLINE_DISTANCE;

#ifdef PISTORM_ANY_MODEL
int blitwait;
int membench = 0;
#endif

uint32_t cs_dist = 1;
uint32_t vid_memory = 16;
#ifdef PISTORM_ANY_MODEL
int rom_copy = 0;
int recalc_checksum = 0;
int buptest = 0;
int bupiter = 5;
int fast_page0 = 0;
#endif

uint8_t slot_set = 0;

void force_pistorm_model(uint8_t model);

void parse_cmdline(const char *cmdline)
{
    const char *tok;

    debug_not_implemented = !!find_token(cmdline, "debug_not_implemented");
    ppc_enable = !!find_token(cmdline, "ppc_enable");
    enable_cache = !!find_token(cmdline, "enable_cache");
    limit_2g = !!find_token(cmdline, "limit_2g");

#ifdef PISTORM_ANY_MODEL
    int force_ps16 = !!find_token(cmdline, "ps16");
    int force_ps32 = !!find_token(cmdline, "ps32");

    if (force_ps16) force_pistorm_model(PISTORM_MODEL_16);
    else if (force_ps32) force_pistorm_model(PISTORM_MODEL_32);
#endif

    extern int disasm;
    extern int debug;
    extern int DisableFPU;

    DisableFPU = !!find_token(cmdline, "nofpu");
    debug = !!find_token(cmdline, "debug");
    disasm = !!find_token(cmdline, "disassemble");

    if ((tok = find_token(cmdline, "ICNT=")))
    {
        uint32_t val = 0;
        const char *c = &tok[5];

        for (int i = 0; i < 4; i++)
        {
            if (c[i] < '0' || c[i] > '9')
                break;

            val = val * 10 + c[i] - '0';
        }

        if (val == 0)
            val = 1;
        if (val > 256)
            val = 256;

        emu68_icnt = val;
    }
    if ((tok = find_token(cmdline, "CCRD=")))
    {
        uint32_t val = 0;
        const char *c = &tok[5];

        for (int i = 0; i < 4; i++)
        {
            if (c[i] < '0' || c[i] > '9')
                break;

            val = val * 10 + c[i] - '0';
        }

        if (val > 31)
            val = 31;

        emu68_ccrd = val;
    }
    if ((tok = find_token(cmdline, "IRNG=")))
    {
        uint32_t val = 0;
        const char *c = &tok[5];

        for (int i = 0; i < 7; i++)
        {
            if (c[i] < '0' || c[i] > '9')
                break;

            val = val * 10 + c[i] - '0';
        }

        if (val > 65535)
            val = 65535;

        emu68_irng = val;
    }

    if ((tok = find_token(cmdline, "cs_dist=")) || (tok = find_token(cmdline, "SCS=")))
    {
        uint32_t cs = 0;

        for (int i = 0; i < 4; i++)
        {
            if (tok[8 + i] < '0' || tok[8 + i] > '9')
                break;

            cs = cs * 10 + tok[8 + i] - '0';
        }

        if (cs == 0)
            cs = 1;

        if (cs > 8)
        {
            cs = 8;
        }

        cs_dist = cs;
    }

#ifdef PISTORM_ANY_MODEL

#if !defined(PISTORM_CLASSIC)
    if (find_token(cmdline, "two_slot"))
    {
        extern uint32_t use_2slot;
        use_2slot = 1;
        slot_set = 1;
    }
    else if (find_token(cmdline, "one_slot"))
    {
        extern uint32_t use_2slot;
        use_2slot = 0;
        slot_set = 1;
    }
#endif

    fast_page0 = !!find_token(cmdline, "fast_page_zero");

    zorro_disable = !!find_token(cmdline, "z3_disable");

    chip_slowdown = find_token(cmdline, "chip_slowdown") || find_token(cmdline, "SC");

    dbf_slowdown = find_token(cmdline, "dbf_slowdown") || find_token(cmdline, "DBF");

    blitwait = find_token(cmdline, "blitwait") || find_token(cmdline, "BW");

    if ((tok = find_token(cmdline, "membench=")))
    {
        uint32_t bench = 0;
        for (int i = 0; i < 4; i++)
        {
            if (tok[9 + i] < '0' || tok[9 + i] > '9')
                break;

            bench = bench * 10 + tok[9 + i] - '0';
        }

        if (bench > 2047)
        {
            bench = 2047;
        }

        membench = bench;
    }
    if ((tok = find_token(cmdline, "buptest=")))
    {
        uint32_t bup = 0;

        for (int i = 0; i < 4; i++)
        {
            if (tok[8 + i] < '0' || tok[8 + i] > '9')
                break;

            bup = bup * 10 + tok[8 + i] - '0';
        }

        if (bup > 2048)
        {
            bup = 2048;
        }

        buptest = bup;
    }
    if ((tok = find_token(cmdline, "bupiter=")))
    {
        uint32_t iter = 0;

        for (int i = 0; i < 2; i++)
        {
            if (tok[8 + i] < '0' || tok[8 + i] > '9')
                break;

            iter = iter * 10 + tok[8 + i] - '0';
        }

        if (iter > 9)
        {
            iter = 9;
        }

        bupiter = iter;
    }
    if ((tok = find_token(cmdline, "vc4.mem=")))
    {
        uint32_t vmem = 0;

        for (int i = 0; i < 3; i++)
        {
            if (tok[8 + i] < '0' || tok[8 + i] > '9')
                break;

            vmem = vmem * 10 + tok[8 + i] - '0';
        }

        if (vmem <= 256)
        {
            vid_memory = vmem & ~1;
        }
    }
    if ((tok = find_token(cmdline, "checksum_rom")))
    {
        recalc_checksum = 1;
    }
    if ((tok = find_token(cmdline, "copy_rom=")))
    {
        tok += 9;
        int c = 0;

        for (int i = 0; i < 4; i++)
        {
            if (tok[i] < '0' || tok[i] > '9')
                break;

            c = c * 10 + tok[i] - '0';
        }

        switch (c)
        {
            case 256:
                rom_copy = 256;
                break;
            case 512:
                rom_copy = 512;
                break;
            case 1024:
                rom_copy = 1024;
                break;
            case 2048:
                rom_copy = 2048;
                break;
            default:
                break;
        }
    }
#endif
}
