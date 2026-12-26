/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>
#include "emu68/pc/display.h"

#ifdef __cplusplus
extern "C" {
#endif

struct PcBootInfo {
    uintptr_t physical_window;
    uint64_t window_size;
    const char* command_line;
    uint32_t command_line_size;
    uint32_t memory_map;
    uint32_t memory_map_size;
    uint32_t modules;
    uint32_t module_count;
    uint32_t image_start;
    uint32_t image_end;
    const void* device_tree;
    uint32_t device_tree_size;
    struct PcFramebuffer framebuffer;
};

// Decode the Multiboot v1 handoff without an allocator. The physical window
// must cover boot-loader metadata and modules; it need not cover all RAM.
// Returned pointers remain owned by the loader until the tree/image is copied.
// The first non-DTB module is the guest executable; later files are runtime inputs.
// One compiled DTB may appear anywhere in the module list. Extra inputs use the
// /chosen multiboot,module binding, with reg and the loader-supplied bootargs.
// Apply configuration overlays to that DTB before handing it to the loader.
const char* pcReadBootInfo(uint32_t magic, uint32_t address, uintptr_t physical_window,
    uint64_t window_size, struct PcBootInfo* result);

// Before choosing boot storage, verify all ACPI DMA reservations against
// the original Multiboot map, kernel heap and loader modules. Requires a
// successful pcReadBootInfo and a physical window covering BIOS ACPI tables.
// No allocations or writes. DMAR and IVRS are optional.
const char* pcCheckBootDmaReservations(const struct PcBootInfo* info, uint64_t kernel_start, uint64_t kernel_size);

// Produce the platform's initial tree for the existing boot(void *dtree).
// info must come from a successful pcReadBootInfo call, with its input intact.
// Output must be 8-byte aligned and separate from the input data. On failure
// it is not a usable DTB. The original startup still owns image preservation,
// configuration, memory reservations, loading and execution.
// Supplied root address/size cell counts are retained if they can represent RAM.
// /chosen/emu68,multiboot-memory-map retains the validated, complete memory-map
// bytes (Multiboot v1 little-endian records, including each size prefix and any
// extension bytes). Loader data replaces a supplied copy of this property, as
// for memory/reg and initrd addresses. It is a description, not a RAM allocation
// or cache policy: unknown/reserved types and overlaps remain uninterpreted.
// Firmware supplies memory/reg and initrd addresses; a loader command line,
// when present, replaces /chosen/bootargs. Other properties are retained.
const char* pcBuildDeviceTree(const struct PcBootInfo* info, void* buffer, uint32_t capacity);

// Prepare boot()'s tree in mapped firmware RAM outside the complete initial
// kernel reservation (including its future TLSF heap) and live loader inputs.
// The loader must also place the guest image outside that kernel reservation;
// boot() remains responsible for preserving the image. info and result must
// themselves reside inside the kernel reservation or outside available RAM.
// No allocation or persistent reservation is made. The tree remains valid until
// dt_parse() copies it in boot(), before mmu_init() reuses available RAM.
// On success result is an 8-byte-aligned pointer in info's physical window;
// on failure it is NULL. info has the same prerequisites as pcBuildDeviceTree.
const char* pcPrepareDeviceTree(const struct PcBootInfo* info, uint64_t kernel_start,
    uint64_t kernel_size, void** result);

// Release only Multiboot module reservations after all input files have been copied.
void pcReleaseBootModules(void* fdt);

// Locate two contiguous 4-KiB pages below 1 MiB for the secondary entry and
// temporary CR3. Excludes the first firmware page, kernel reservation, live
// loader inputs, firmware holes and supplied tree reservations. Does not write
// or allocate memory; result is a physical address, or zero on failure.
// Call before discarding loader inputs, with pcBuildDeviceTree's prerequisites.
// Startup owns the selected pages until all secondaries have acknowledged;
// retain them for that interval. The original RAM tree excludes all low memory,
// keeping these pages out of TLSF/MMU reservations and allocator-supplied guest RAM.
const char* pcFindSecondaryMemory(const struct PcBootInfo* info, uint64_t kernel_start,
    uint64_t kernel_size, uintptr_t* result);

#ifdef __cplusplus
}
#endif
