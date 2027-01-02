/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>
#include <stddef.h>

#define X86_PHYS_WINDOW_SIZE (UINT64_C(320) << 30)
#define X86_PHYS_VIRT_OFFSET UINT64_C(0xffffff9000000000)
#define X86_APIC_VIRT_BASE UINT64_C(0xffffff8040000000)

#define X86_PAGE_PRESENT UINT64_C(0x001)
#define X86_PAGE_WRITE UINT64_C(0x002)
#define X86_PAGE_USER UINT64_C(0x004)
#define X86_PAGE_PWT UINT64_C(0x008)
#define X86_PAGE_PCD UINT64_C(0x010)
#define X86_PAGE_LARGE UINT64_C(0x080)
#define X86_PAGE_GLOBAL UINT64_C(0x100)
// Retain a translation with ARM's access flag clear, while making accesses fault.
#define X86_PAGE_MAPPED UINT64_C(0x200)
#define X86_PAGE_NX UINT64_C(0x8000000000000000)
#define X86_PAGE_ADDRESS UINT64_C(0x000ffffffffff000)

// Startup supplies four-level paging and the direct physical window, enables
// CR0.WP/EFER.NXE, and installs PAT entries 0=WB, 1=WT, 3=UC on every CPU.
// mmu_init completes the original 320-GiB physical window before reserving
// page-table/JIT memory. Bootstrap mappings must cover the resident kernel
// and the loader metadata used before that call.

#ifdef __cplusplus
extern "C" {
#endif

struct MmuPage {
    union {
        struct MmuPage* mp_next;
        uint64_t mp_entries[512];
    };
};

extern struct MmuPage mmu_root;
extern struct MmuPage mmu_user_L1;
extern struct MmuPage mmu_kernel_L1;
extern struct MmuPage mmu_kernel_L2;

// Install this entry at IDT vector 2 before registering a CPU. NMI delivery
// allows a mapping change to complete even when a remote CPU has IRQs masked.
// Call cpuInitInterrupts before mmuCpuInit on every CPU.
void mmuTlbInterrupt(void);
void mmuCpuInit(unsigned cpu_index);
void mmuInvalidateTlb(void);

// True only on the BSP before any secondary CPU registers for TLB shootdowns.
// Boot callers must also prevent secondary startup for the whole operation.
int mmuIsBootstrapOnly(void);

// Fix the copied kernel's paging hierarchy and return its new CR3. Called by
// the relocation sequence after copying KERNEL_SYS_PAGES of 2 MiB each. The
// old/new physical ranges must be disjoint and 2-MiB aligned; CR3 and bootstrap
// tables reside in that kernel range. Kernel leaves are 2 MiB or 4 KiB and map
// its contiguous physical range at 0xffffff8000000000, without sharing those
// leaves with other mappings. mmu_init has separated the physical window.
// Only the BSP runs, with interrupts masked. The caller must use a stack
// outside the old image (e.g. the copied stack's physical
// alias), load the returned CR3, flush global translations, then resume using
// the unchanged kernel virtual addresses. No allocation or TLB shootdown here.
uintptr_t mmuRelocateTables(uintptr_t from, uintptr_t to);

// Accessible prefix of a stable mapping under the kernel's paging contract:
// four levels, CR0.WP enabled, SMEP/SMAP/PKE disabled. Unlike virt2phys, a
// mapped page with MMU_ACCESS clear is inaccessible. Does not touch the data
// or change mappings. Used to bound instruction reads and fault recovery.
size_t mmuAccessibleSize(uintptr_t address, size_t size, int write);

// Describe one present leaf under the same stable-mapping contract as above.
// Physical is the translated address; size is the remaining bytes in that leaf.
// Permissions include every ancestor. pat_index selects IA32_PAT, not the final
// memory type: callers must also account for MTRRs before choosing alias types.
// No target data is read and no mappings are changed. Returns zero for absent
// or noncanonical addresses or a null result, leaving the result unchanged.
struct MmuMapping {
    uintptr_t physical;
    size_t size;
    uint8_t pat_index;
    uint8_t writable;
    uint8_t user;
    uint8_t executable;
    uint8_t global;
    uint8_t user_parent; // Every ancestor permits user access; the leaf may still deny it.
};

int mmuReadMapping(uintptr_t address, struct MmuMapping* result);

struct CpuMemoryTypes;

// Check a proposed 4-KiB-page mapping against every present physical alias in
// the active root. The physical base and size must be page aligned and nonzero
// in size. pat_index is the proposed PAT selector. Every overlapping existing
// leaf must have one defined cache type across its entire extent, matching the
// proposed type in the overlap. Read-only and supervisor aliases count too.
// Requires stable mappings and a stable current-CPU cache snapshot; this does
// not lock mappings, establish cross-CPU consistency, map pages or read data.
// Returns zero for invalid ranges, undecodable types or conflicting aliases.
int mmuCheckCacheAliases(const struct CpuMemoryTypes* state, uintptr_t physical,
    size_t size, unsigned pat_index);

// Prepare existing aliases of a page-aligned firmware range during single-CPU
// boot, after mmu_init and final kernel relocation. PAT 0 preserves existing
// types (all target aliases must already agree); PAT 3 makes every target alias
// UC. PAT 1 permits WB to WT for caller-identified write-through memory; it does
// not relax an existing UC/WC/WP policy. Effective MTRR/PAT types govern checks.
// Retain wholly covered large leaves with a uniform resulting type; split at
// request/type boundaries before changing attributes. Preserve frames and
// permissions. This prepares aliases only; the caller still installs mappings.
// Keep the cache snapshot/settings stable, prevent secondary startup and access
// to the target while this runs. Cache fills are disabled during the transition;
// caches and all local TLB entries are flushed. No MTRR/PAT MSR or CR0.WP changes.
// Refuse active reservations, invalid types/ranges or insufficient table pages
// before changing mappings. Allocated tables remain owned by the native MMU.
int mmuPrepareFirmwareMapping(const struct CpuMemoryTypes* state, uintptr_t physical,
    size_t size, unsigned pat_index);

// PPC reservation helpers return/store native byte order. The sole PPC CPU
// owns the monitor; writes through any alias must invalidate its reservation.
void mmuClearReservation(void);
uintptr_t mmuReservationFlagAddress(void);
uint32_t mmuLoadReserve(uintptr_t address);
int mmuStoreConditional(uintptr_t address, uint32_t value);
int mmuReservationFault(uintptr_t address, int write);

#ifdef __cplusplus
}
#endif
