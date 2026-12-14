/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "emu68/pc/pci_host.h"

#ifdef __cplusplus
extern "C" {
#endif

struct PcPciConfigMapping;

struct PcPciBarAccess {
    void* context;
    int (*read)(void* context, uint32_t offset, unsigned width, uint32_t* value);
    int (*write)(void* context, uint32_t offset, unsigned width, uint32_t value);
    // Optional native layout selection: positive probes, zero preserves the
    // existing mapping, negative rejects an invalid firmware assignment.
    int (*select)(void* context, uint64_t address, uint32_t flags);
};

// Size assigned memory BARs without changing their assignments. The caller
// owns the entire host during this bootstrap operation. Decoding is excluded
// while sizing; bus mastering is preserved. Restore and verify configuration
// before visiting any resource. A failed restoration is fatal to bootstrap.
// Config offsets are relative to the root's first bus, as in its ECAM mapping.
const char* pcVisitPciMemoryBars(const struct PcAcpiConfig* config,
    const struct PcPciBarAccess* access,
    const char* (*visit)(void* context, uint64_t address, uint64_t size, uint32_t flags), void* context);

// Collect the assigned spans used solely by the PC MMU layout. ECAM mappings
// must already be installed UC, and guests/secondary CPUs must not be running.
// No BAR assignment, driver ownership, device-tree inventory or guest service.
const char* pcReadPciAssignedMemory(struct PcPciRoots* roots,
    const struct PcPciConfigMapping* configs);

#ifdef __cplusplus
}
#endif
