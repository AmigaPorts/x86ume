/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct PcAcpi;

// Native firmware discovery after relocation and global interrupt setup,
// before secondary CPUs start. Initialize requires IF=0; success returns with
// IF=1 for AML waits/SCI delivery. Initialization errors are unwound; a cleanup
// error requires stopping boot, as described for Shutdown below.
// The firmware view and native heap must remain valid throughout this lifetime.
// No guest services or dynamic GPE blocks may be installed here. GPE runtime
// enablement remains the caller's responsibility after device/wake discovery.
const char* pcAcpiInitialize(const struct PcAcpi* acpi);

// Call on the initializing BSP with IF=1, after releasing all evaluation
// results. Hard-mask the FADT GPEs, drain work, reset uACPI, release native
// ownership and return with IF=0. On error the lifetime may remain active;
// callers must stop boot rather than start guests or secondary CPUs.
const char* pcAcpiShutdown(void);

#ifdef __cplusplus
}
#endif
