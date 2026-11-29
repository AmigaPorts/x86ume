/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Native C call boundary, with IRQs excluded by the caller. Save/restore the
// SysV callee-saved GPRs and the stack. The caller separately owns FP state,
// execution identity and IRQ restoration. No CR3/FS/GS or guest state change.
void cpuSwitchAcpiWork(uintptr_t* previous_stack, uintptr_t next_stack);

// Prepare a first call on resident storage ending at a 16-byte-aligned top.
// The supplied entry must not return. At least 64 writable bytes are required.
uintptr_t cpuPrepareAcpiWork(uintptr_t top, void (*entry)(void));

#ifdef __cplusplus
}
#endif
