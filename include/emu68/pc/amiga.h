/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct M68KState;

#if defined(AMIGA_MEMORY_LAYOUT) || defined(FORCE_ROM_BOOT)
// Internal platform address-space policy, not a guest library interface.
// Activate only after the Amiga motherboard window has been unmapped.
void pcInitAmigaAbsent(void);
void pcRefreshIPL(void);
int pcIsAmigaAbsentAccess(uint64_t address, unsigned size);
int pcReadAmigaAbsent(uint64_t* value, uint64_t* second, uint64_t address, unsigned size);
int pcWriteAmigaAbsent(uint64_t value, uint64_t second, uint64_t address, unsigned size);
// Native notification follows the original PiStorm INTENA/EXTER handshake.
// Controller ownership and acknowledgement remain with the guest library.
int pcReportAmigaInterrupt(struct M68KState* context);
int pcAmigaPortsEnabled(void);
#else
static inline int pcAmigaPortsEnabled(void)
{
    return 1;
}
static inline int pcReportAmigaInterrupt(struct M68KState* context)
{
    (void)context;
    return 0;
}
static inline int pcWriteAmigaAbsent(uint64_t value, uint64_t second, uint64_t address, unsigned size)
{
    (void)value;
    (void)second;
    (void)address;
    (void)size;
    return 0;
}
static inline int pcIsAmigaAbsentAccess(uint64_t address, unsigned size)
{
    (void)address;
    (void)size;
    return 0;
}
static inline int pcReadAmigaAbsent(uint64_t* value, uint64_t* second, uint64_t address, unsigned size)
{
    (void)value;
    (void)second;
    (void)address;
    (void)size;
    return 0;
}
#endif

#ifdef __cplusplus
}
#endif
