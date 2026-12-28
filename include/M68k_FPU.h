/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#pragma once

#include <emu68/m68k/fpu.h>

#ifdef __cplusplus
extern "C" {
#endif

double TrimDoubleRange(double value);
const double *FPU_GetConstants(void);
extern uint8_t FPUDataSize[8];

#ifdef __cplusplus
}
#endif
