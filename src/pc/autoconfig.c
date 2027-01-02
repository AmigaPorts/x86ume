/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.

    AutoConfig board enumeration from src/aarch64/vectors.c. The host fault
    interface uses native memory bytes, so multi-byte writes need conversion.
*/
#include "globals.h"
#include "emu68/pc/autoconfig.h"
#include "boards.h"
#include "cmdline.h"
#include "support.h"

static struct ExpansionBoard** boards;
static unsigned board_idx;

void pcInitAutoConfig(struct ExpansionBoard** list)
{
    boards = list;
    board_idx = 0;
}

__attribute__((target("general-regs-only")))
void pcResetAutoConfig(void)
{
    // The original PiStorm ps_send_reset restarts board enumeration too.
    // Existing mappings remain until the normal board assignment callback.
    board_idx = 0;
}

int pcIsAutoConfigAccess(uint64_t address, unsigned size)
{
    return boards && !globals.zorro_disable && size && address >= 0xe80000 &&
        address < 0xe90000 && size <= 0xe90000 - address;
}

int pcReadAutoConfig(uint64_t* value, unsigned size, uint64_t address)
{
    if (!value || size != 1 || !pcIsAutoConfigAccess(address, size)) {
        return 0;
    }

    while (boards[board_idx] && !boards[board_idx]->enabled) {
        ++board_idx;
    }

    if (!boards[board_idx]) {
        return 0;
    }

    const struct ExpansionBoard* board = boards[board_idx];

    // A read outside the supplied ROM has no device backing.
    if (address - 0xe80000 >= board->rom_size) {
        return 0;
    }

    *value = ((const uint8_t*)board->rom_file)[address - 0xe80000];

    return 1;
}

int pcWriteAutoConfig(uint64_t value, unsigned size, uint64_t address)
{
    if (!pcIsAutoConfigAccess(address, size) || !boards[board_idx]) {
        return 0;
    }

    struct ExpansionBoard* board = boards[board_idx];

    if (size == 2) {
        value = BE16(value);
    }
    else if (size == 4) {
        value = BE32(value);
    }
    else if (size == 8) {
        value = BE64(value);
    }

    if (address == (board->is_z3 ? 0xe80044 : 0xe80048)) {
        board->map_base = (value & (board->is_z3 ? 0xffff : 0xff)) << 16;
        board->map(board);
        ++board_idx;
    }

    if (address == 0xe8004c || address == 0xe8004e) {
        ++board_idx;
    }

    return 1;
}
