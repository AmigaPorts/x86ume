/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/pci_mapping.h"

#include "emu68/pc/memory.h"
#include "emu68/pc/display.h"
#include "emu68/pc/rom.h"
#include "emu68/pc/io_ports.h"
#include "emu68/x86_64/mmu.h"
#include "emu68/x86_64/memory_type.h"
#include "mmu.h"
#include "address_space.h"

static int overlaps(uint64_t first, uint64_t size, uint64_t second, uint64_t length)
{
    return first < second + length && second < first + size;
}

static uint64_t configPhysical(const struct PcPciConfigMapping* mapping)
{
    return mapping->config.address + ((uint64_t)mapping->config.start_bus << 20);
}

static uint64_t configSize(const struct PcPciConfigMapping* mapping)
{
    return ((uint64_t)mapping->config.end_bus - mapping->config.start_bus + 1) << 20;
}

static const char* checkFirmware(uint64_t address, uint64_t size, const char* conflict)
{
    while (size) {
        struct PcFirmwareMemoryRange range;
        const char* error = pcReadFirmwareMemory(address, size, &range);
        if (error) { return error; }
        // An explicit reserved range or an unlisted MMIO hole may contain ECAM.
        // RAM, firmware tables, bad memory and unknown explicit types may not.
        if (range.described && range.type != 2) {
            return conflict;
        }
        address += range.size;
        size -= range.size;
    }
    return NULL;
}

static const char* checkWindow(const struct PcPciConfigMapping* mapping)
{
    const struct PcAcpiConfig* config = &mapping->config;
    uint64_t offset = (uint64_t)config->start_bus << 20;
    if (!config->address || (config->address & 0xfffff) || config->start_bus > config->end_bus ||
        offset > UINT64_MAX - config->address || (mapping->address & 0xfffff)) {
        return "Invalid PCI configuration mapping";
    }
    uint64_t physical = configPhysical(mapping), size = configSize(mapping);
    if (physical >= X86_PHYS_WINDOW_SIZE || size > X86_PHYS_WINDOW_SIZE - physical) {
        return "PCI configuration exceeds the native physical window";
    }
    // Preserve the original low Amiga memory and top-of-space configuration
    // regions, plus the PC extension-ROM handoff and deliberate debug fault.
    if (mapping->address < 0x1000000 || mapping->address >= 0xff000000 ||
        size > UINT64_C(0xff000000) - mapping->address ||
        (pcIoPortBase() && overlaps(mapping->address, size, pcIoPortBase(), 65536)) ||
        overlaps(mapping->address, size, PC_ROM_BOARD_ADDRESS, PC_ROM_BOARD_SIZE) ||
        overlaps(mapping->address, size, UINT64_C(0xdeadb000), 4096)) {
        return "PCI configuration overlaps reserved guest addresses";
    }
    const char* error = checkFirmware(physical, size, "PCI configuration overlaps firmware memory");
    if (error) { return error; }
    // Below the original peripheral area, even currently unmapped RAM may be
    // installed by later boot stages. Above it, RAM is never guest-allocatable.
    if (mapping->address < 0xf2000000) {
        uint64_t checked = UINT64_C(0xf2000000) - mapping->address;
        if (checked > size) { checked = size; }
        error = checkFirmware(mapping->address, checked, "PCI configuration guest address overlaps firmware memory");
        if (error) { return error; }
    }
    for (uint64_t done = 0; done < size;) {
        struct MmuMapping current;
        uint64_t step = 4096;
        if (mmuReadMapping(mapping->address + done, &current)) {
            // Existing guest ECAM mappings may be reused. Do not replace a
            // framebuffer, supervisor-only mapping or a different physical page.
            if (current.physical != physical + done || !current.user || !current.writable || current.pat_index != 3) {
                return "PCI configuration conflicts with an existing guest mapping";
            }
            step = current.size;
        } else if (mmu_virt2phys(mapping->address + done) != UINTPTR_MAX) {
            return "PCI configuration conflicts with a retained inaccessible mapping";
        }
        if (step > size - done) { step = size - done; }
        done += step;
    }
    return NULL;
}

const char* pcCheckPciConfig(const struct PcPciConfigMapping* mappings, uint32_t count)
{
    if (count && !mappings) { return "Missing PCI configuration mappings"; }
    for (uint32_t i = 0; i < count; ++i) {
        const char* error = checkWindow(&mappings[i]);
        if (error) { return error; }
        for (uint32_t j = 0; j < i; ++j) {
            if (overlaps(mappings[i].address, configSize(&mappings[i]), mappings[j].address, configSize(&mappings[j])) ||
                overlaps(configPhysical(&mappings[i]), configSize(&mappings[i]),
                    configPhysical(&mappings[j]), configSize(&mappings[j]))) {
                return "Overlapping PCI configuration mappings";
            }
        }
    }
    return NULL;
}

const char* pcMapPciConfig(const struct PcPciConfigMapping* mappings, uint32_t count)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    if ((count && !mappings) || (flags & 512) || !mmuIsBootstrapOnly()) {
        return "PCI guest mapping requires exclusive bootstrap setup with IRQs masked";
    }
    const char* error = pcCheckPciConfig(mappings, count);
    if (error) { return error; }
    if (!count) { return NULL; }
    struct CpuMemoryTypes types;
    if (!cpuReadMemoryTypes(&types)) { return "Cannot read PCI configuration cache policy"; }
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t physical = configPhysical(&mappings[i]), size = configSize(&mappings[i]);
        if (!mmuPrepareFirmwareMapping(&types, physical, size, 3) ||
            !mmuCheckCacheAliases(&types, physical, size, 3)) {
            return "Cannot prepare PCI configuration cache aliases";
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t physical = configPhysical(&mappings[i]), size = configSize(&mappings[i]);
        uintptr_t address = mappings[i].address;
        for (uint64_t done = 0; done < size;) {
            struct MmuMapping current;
            if (mmuReadMapping(address + done, &current)) {
                // The preflight validated this existing mapping. Retain its
                // execute/global attributes as well as its frame and permissions.
                done += current.size < size - done ? current.size : size - done;
                continue;
            }
            uint64_t end = done + 4096;
            while (end < size && mmu_virt2phys(address + end) == UINTPTR_MAX) { end += 4096; }
            // The original mapper uses large pages when the virtual address
            // permits. Incongruent offsets need small-page runs instead.
            while (done < end) {
                uint64_t run = end - done;
                if (((physical ^ address) & 0x1fffff) && run > 0x100000) { run = 0x100000; }
                mmu_map(physical + done, address + done, run, MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
                done += run;
            }
        }
    }
    return NULL;
}

// Split on the retained framebuffer boundaries, including any partial boundary
// pages from a firmware scanout. This is physical policy, shared by every alias.
static unsigned memorySpan(const struct PcDisplayMemory* display, uint64_t physical, uint64_t* size)
{
    if (display->framebuffer_size) {
        uint64_t start = display->framebuffer & ~UINT64_C(4095);
        uint64_t end = (display->framebuffer + display->framebuffer_size + 4095) & ~UINT64_C(4095);
        if (physical >= start && physical < end) {
            if (*size > end - physical) { *size = end - physical; }
            return 1;
        }
        if (physical < start && *size > start - physical) { *size = start - physical; }
    }
    return 3;
}

static const char* checkMemoryWindow(const struct PcPciMemoryMapping* mapping, const struct PcDisplayMemory* display)
{
    uint64_t physical = mapping->physical, size = mapping->size;
    if (!size || ((physical | mapping->address | size) & 4095) || physical >= X86_PHYS_WINDOW_SIZE ||
        size > X86_PHYS_WINDOW_SIZE - physical) { return "Invalid PCI memory mapping"; }
    if (mapping->address < 0x1000000 || mapping->address >= 0xff000000 ||
        size > UINT64_C(0xff000000) - mapping->address ||
        (pcIoPortBase() && overlaps(mapping->address, size, pcIoPortBase(), 65536)) ||
        overlaps(mapping->address, size, PC_ROM_BOARD_ADDRESS, PC_ROM_BOARD_SIZE) ||
        overlaps(mapping->address, size, UINT64_C(0xdeadb000), 4096)) {
        return "PCI memory overlaps reserved guest addresses";
    }
    const char* error = checkFirmware(physical, size, "PCI memory overlaps firmware memory");
    if (error) { return error; }
    if (mapping->address < 0xf2000000) {
        uint64_t checked = UINT64_C(0xf2000000) - mapping->address;
        if (checked > size) { checked = size; }
        error = checkFirmware(mapping->address, checked, "PCI memory guest address overlaps firmware memory");
        if (error) { return error; }
    }
    for (uint64_t done = 0; done < size;) {
        uint64_t step = size - done;
        unsigned pat = memorySpan(display, physical + done, &step);
        struct MmuMapping current;
        if (mmuReadMapping(mapping->address + done, &current)) {
            if (current.physical != physical + done || !current.writable || !current.user_parent ||
                (current.pat_index != pat && current.pat_index != 0)) {
                return "PCI memory conflicts with an existing guest mapping";
            }
            if (step > current.size) { step = current.size; }
        } else {
            if (mmu_virt2phys(mapping->address + done) != UINTPTR_MAX) {
                return "PCI memory conflicts with a retained inaccessible mapping";
            }
            step = 4096;
        }
        done += step;
    }
    return NULL;
}

const char* pcMapPciMemory(const struct PcPciMemoryMapping* mappings, uint32_t count)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    if ((count && !mappings) || (flags & 512) || !mmuIsBootstrapOnly()) {
        return "PCI guest mapping requires exclusive bootstrap setup with IRQs masked";
    }
    if (!count) { return NULL; }
    struct PcDisplayMemory display = {0};
    pcGetDisplayMemory(&display);
    if (display.framebuffer_size && (display.framebuffer >= X86_PHYS_WINDOW_SIZE ||
        display.framebuffer_size > X86_PHYS_WINDOW_SIZE - display.framebuffer)) {
        return "Native framebuffer exceeds the physical window";
    }
    for (uint32_t i = 0; i < count; ++i) {
        const char* error = checkMemoryWindow(&mappings[i], &display);
        if (error) { return error; }
        if (i && mappings[i].address < (uint64_t)mappings[i - 1].address + mappings[i - 1].size) {
            return "PCI memory mappings are unordered or overlapping";
        }
    }
    struct CpuMemoryTypes types;
    if (!cpuReadMemoryTypes(&types)) { return "Cannot read PCI memory cache policy"; }
    for (uint32_t i = 0; i < count; ++i) {
        for (uint64_t done = 0; done < mappings[i].size;) {
            uint64_t size = mappings[i].size - done, physical = mappings[i].physical + done;
            unsigned pat = memorySpan(&display, physical, &size);
            if (!mmuPrepareFirmwareMapping(&types, physical, size, pat) ||
                !mmuCheckCacheAliases(&types, physical, size, pat)) {
                return "Cannot prepare PCI memory cache aliases";
            }
            done += size;
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t physical = mappings[i].physical, address = mappings[i].address;
        for (uint64_t done = 0; done < mappings[i].size;) {
            uint64_t size = mappings[i].size - done;
            unsigned pat = memorySpan(&display, physical + done, &size);
            uint32_t attr = MMU_ACCESS | MMU_ALLOW_EL0 |
                (pat == 1 ? MMU_ATTR_WRITETHROUGH : MMU_ATTR_DEVICE);
            uint32_t high = 0;
            struct MmuMapping current;
            if (mmuReadMapping(address + done, &current)) {
                if (size > current.size) { size = current.size; }
                if (current.user) { done += size; continue; }
                // Expose only the selected PCI pages. Retain execute/global
                // policy when promoting a native supervisor MMIO mapping.
                if (!current.global) { attr |= MMU_NG; }
                // Original attr_high convention: bit 6 for 4-KiB user pages,
                // bit 2 for 2-MiB user pages; mmu_map may use either leaf size.
                if (!current.executable) { high = (1u << 6) | (1u << 2); }
            } else {
                uint64_t end = done + 4096;
                while (end < done + size && mmu_virt2phys(address + end) == UINTPTR_MAX) { end += 4096; }
                size = end - done;
            }
            uint64_t end = done + size;
            while (done < end) {
                uint64_t run = end - done;
                if (((physical ^ address) & 0x1fffff) && run > 0x100000) { run = 0x100000; }
                mmu_map(physical + done, address + done, run, attr, high);
                done += run;
            }
        }
    }
    return NULL;
}

// A repeated PCI setup must retain the original addresses and page policy.
// Discovery needs only register reads. It does not own remapping hardware.
static int checkIommuWindow(const struct PcIommuWindow* window, uint32_t size)
{
    for (uint32_t offset = 0; offset < size; offset += 4096) {
        struct MmuMapping leaf;
        if (!mmuReadMapping(window->address + offset, &leaf) || leaf.physical != window->physical + offset ||
            leaf.writable || !leaf.user || leaf.executable || leaf.pat_index != 3) {
            return 0;
        }
    }
    return 1;
}

void pcReleaseIommuWindows(struct PcIommuWindow* windows)
{
    for (; windows; windows = windows->next) {
        if (windows->mapping_size) {
            addressSpaceFree(windows->address);
            windows->mapping_size = 0;
        }
    }
}

const char* pcPrepareIommuWindows(struct PcIommuWindow* windows, const struct PcIommuWindow* previous)
{
    if (!mmuIsBootstrapOnly()) {
        return "IOMMU mapping requires exclusive bootstrap";
    }

    if (previous) {
        for (; previous && windows; previous = previous->next, windows = windows->next) {
            if (previous->physical != windows->physical || previous->size != windows->size ||
                !checkIommuWindow(previous, previous->size)) {
                return "Changed IOMMU mapping";
            }
            windows->address = previous->address;
        }
        return previous || windows ? "Changed IOMMU inventory" : NULL;
    }

    struct CpuMemoryTypes types;
    if (!cpuReadMemoryTypes(&types) || ((types.pat >> 24) & 255) != CPU_MEMORY_UC) {
        return "Cannot determine IOMMU register cache policy";
    }

    const char* error = NULL;
    for (struct PcIommuWindow* w = windows; w && !error; w = w->next) {
        if (w->address) {
            continue;
        }
        uint32_t size = w->size;
        for (struct PcIommuWindow* other = w->next; other; other = other->next) {
            if (other->physical == w->physical && other->size > size) {
                size = other->size;
            }
        }

        if (w->physical >= X86_PHYS_WINDOW_SIZE || size > X86_PHYS_WINDOW_SIZE - w->physical ||
            !mmuPrepareFirmwareMapping(&types, w->physical, size, 3) ||
            !mmuCheckCacheAliases(&types, w->physical, size, 3)) {
            error = "Cannot prepare IOMMU register mappings";
            break;
        }
        w->address = addressSpaceAlloc(size, "IOMMU registers");
        if (!w->address) {
            error = "No guest space for IOMMU registers";
            break;
        }
        w->mapping_size = size;
        if ((uint64_t)w->address + size > 0xff000000) {
            error = "IOMMU window overlaps guest configuration space";
            break;
        }
        for (uint32_t offset = 0; offset < size; offset += 4096) {
            if (mmu_virt2phys(w->address + offset) != UINTPTR_MAX) {
                error = "Occupied guest IOMMU window";
                break;
            }
        }
        for (struct PcIommuWindow* other = w->next; other; other = other->next) {
            if (other->physical == w->physical) {
                other->address = w->address;
            }
        }
    }
    if (error) {
        pcReleaseIommuWindows(windows);
    }
    return error;
}

const char* pcInstallIommuWindows(const struct PcIommuWindow* windows)
{
    for (; windows; windows = windows->next) {
        if (windows->mapping_size) {
            mmu_map(windows->physical, windows->address, windows->mapping_size,
                MMU_ACCESS | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_DEVICE, (1u << 6) | (1u << 2));
            if (!checkIommuWindow(windows, windows->mapping_size)) {
                return "Invalid IOMMU register mapping";
            }
        }
    }
    return NULL;
}
