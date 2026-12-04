/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Select an unused 64 KiB guest peripheral window after PCI mappings have been
// installed, before secondary/guest startup. No physical RAM backs this window.
const char* pcInitIoPorts(void);
uint32_t pcIoPortBase(void);
// Platform layout owns placement; reject replacement of a live translation.
const char* pcSetIoPortWindow(uint32_t address);
int pcIoPortAddress(uint64_t port, uint64_t size, uint32_t* address);
// Detect overlap as well as contained accesses, so invalid transactions cannot
// escape into the physical-memory fault fallback. Transport uses native bytes.
int pcIsIoPortAccess(uint64_t address, unsigned size);
int pcReadIoPort(uint64_t* value, unsigned size, uint64_t address);
int pcWriteIoPort(uint64_t value, unsigned size, uint64_t address);

#ifdef __cplusplus
}
#endif
