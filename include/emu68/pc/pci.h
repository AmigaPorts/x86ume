/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Native configuration transport for firmware discovery and the boot display.
// Amiga libraries use devicetree.resource and hardware access, not this API.
// The Amiga ABI uses an 8-bit bus number; this transport selects segment zero.
// Initialize on the BSP with interrupts masked, before other PCI users run.
const char* pcInitPci(void);

// BDF = bus << 8 | device << 3 | function. Report 256 bytes for legacy
// configuration or 4096 for a firmware-advertised ECAM bus, zero if unavailable.
unsigned pcPciConfigSize(uint32_t device);

// Native integer byte order, aligned 1/2/4-byte transactions. Bad BDF, size or
// offset returns zero without hardware access or changing the read output.
// Reads of absent functions succeed with the hardware's all-ones response.
// Transfers preserve IF and serialize the shared CF8/CFC address/data pair.
// No read/modify/write widening of byte/word writes (PCI status is W1C).
// Callable with interrupts masked; NMI handlers must not access PCI config.
int pcPciReadConfig(uint32_t device, uint32_t offset, unsigned size, uint32_t* value);
int pcPciWriteConfig(uint32_t device, uint32_t offset, unsigned size, uint32_t value);

#ifdef __cplusplus
}
#endif
