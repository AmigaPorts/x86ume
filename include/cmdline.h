/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern int enable_cache;
extern int limit_2g;
extern int zorro_disable;
extern int ppc_enable;
extern int chip_slowdown;
extern int dbf_slowdown;
extern int debug_not_implemented;
extern int emu68_icnt;
extern int emu68_ccrd;
extern int emu68_irng;
extern uint32_t cs_dist;
extern uint32_t vid_memory;
extern uint8_t slot_set;

#ifdef PISTORM_ANY_MODEL
extern int blitwait;
extern int membench;
extern int rom_copy;
extern int recalc_checksum;
extern int buptest;
extern int bupiter;
extern int fast_page0;
#endif

void parse_cmdline(const char* cmdline);

#ifdef __cplusplus
}
#endif
