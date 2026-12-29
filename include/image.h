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

#ifndef PISTORM_ANY_MODEL
// Preserve /chosen multiboot,module inputs before MMU/allocator initialization.
// Like the executable initrd, they must survive reuse of boot-loader RAM.
const char* preserveStandaloneModules(uintptr_t physical_offset);

// Original standalone image preparation, after platform_post_init. The nonempty
// input image belongs to TLSF and is freed here. The caller supplies the mapped
// top of guest RAM and the already-parsed tree used by boot(). Preserve Hunk/ELF
// placement and trim only the copied guest tree; publish its address and the
// remaining top of RAM even when no entry is found. memory_offset receives the
// byte offset of /memory/reg in the guest tree. Return the guest entry or
// NULL, leaving GetELFMachine-based CPU dispatch and execution to startup.
void* loadStandaloneImage(void* initramfs_loc, uintptr_t initramfs_size, uintptr_t* ram_top, void** device_tree,
    uint32_t* memory_offset);
#endif

#ifdef __cplusplus
}
#endif
