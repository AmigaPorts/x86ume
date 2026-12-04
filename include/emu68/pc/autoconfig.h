/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
struct ExpansionBoard;
void pcInitAutoConfig(struct ExpansionBoard** boards);
void pcResetAutoConfig(void);
int pcIsAutoConfigAccess(uint64_t address, unsigned size);
int pcReadAutoConfig(uint64_t* value, unsigned size, uint64_t address);
int pcWriteAutoConfig(uint64_t value, unsigned size, uint64_t address);
#else
static inline int pcIsAutoConfigAccess(uint64_t address, unsigned size)
{ (void)address; (void)size; return 0; }
static inline int pcReadAutoConfig(uint64_t* value, unsigned size, uint64_t address)
{ (void)value; (void)size; (void)address; return 0; }
static inline int pcWriteAutoConfig(uint64_t value, unsigned size, uint64_t address)
{ (void)value; (void)size; (void)address; return 0; }
#endif

#ifdef __cplusplus
}
#endif
