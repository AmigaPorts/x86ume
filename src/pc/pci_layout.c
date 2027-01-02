/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/pci_mapping.h"

#include "emu68/pc/pci_host.h"
#include "emu68/pc/memory.h"
#include "emu68/pc/rom.h"
#include "emu68/pc/io_ports.h"
#include "emu68/x86_64/mmu.h"
#include "address_space.h"
#include "mmu.h"
#include "support.h"
#include "tlsf.h"

struct LayoutRange {
    struct LayoutRange* next;
    struct PcPciRange range;
    uint32_t host;
};

struct LayoutMap {
    struct LayoutMap* next;
    struct PcPciMemoryMapping mapping;
};

struct PciLayout {
    struct LayoutRange* first;
    struct LayoutRange** tail;
    struct LayoutMap* maps;
    const struct PcPciConfigMapping* configs;
    uint32_t host_count, range_count, map_count;
};

static const struct {
    uint64_t address, size;
} reservations[] = {
    {0, 0x1000000},
    {0xff000000, 0x1000000},
    {PC_ROM_BOARD_ADDRESS, PC_ROM_BOARD_SIZE},
    {0xdeadb000, 4096},
};

static uint64_t minimum(uint64_t first, uint64_t second)
{
    return first < second ? first : second;
}

static int overlap(uint64_t first, uint64_t size, uint64_t second, uint64_t length)
{
    return first < second + length && second < first + size;
}

struct SpareWindows {
    uint64_t low_size;
    uint64_t high_start, high_size;
};

// These parts of a producer are always relocated. Identity windows can
// have holes and individual BARs may extend past the high spare window.
static struct SpareWindows spareWindows(const struct PcPciRoot* root, const struct PcPciRange* range)
{
    struct SpareWindows windows = {0};
    uint64_t start = range->cpu_address;
    uint64_t end = start + range->size;

    if (start < 0x1000000) {
        windows.low_size = minimum(end, 0x1000000) - start;
    }

    if (end > UINT64_C(0x100000000)) {
        uint64_t high = start > UINT64_C(0x100000000) ? start : UINT64_C(0x100000000);
        windows.high_start = high;
        windows.high_size = minimum(end - high, pcPciWindowSize(root->window_size) - (high & 4095));
    }

    return windows;
}

const char* pcCheckPciSpareReservation(const void* context, uint64_t first, uint64_t last)
{
    const struct PcPciRoots* roots = context;
    uint64_t size = last - first + 1;

    // ACPI supplies whole pages. Check physical bytes before any BAR
    // sizing, even when the conflicting producer belongs to a later root.
    for (uint32_t i = 0; i < roots->count; ++i) {
        const struct PcPciRoot* root = &roots->entries[i];

        for (uint32_t j = 0; j < root->ranges.count; ++j) {
            const struct PcPciRange* range = &root->ranges.entries[j];
            struct SpareWindows windows = spareWindows(root, range);

            if ((windows.low_size && overlap(first, size, range->cpu_address, windows.low_size)) ||
                (windows.high_size && overlap(first, size, windows.high_start, windows.high_size))) {
                return "PCI MMIO overlaps DMA reserved memory";
            }
        }
    }

    return NULL;
}

const char* pcCheckPciMappingReservation(const void* context, uint64_t first, uint64_t last)
{
    const struct PcPciMemoryLayout* layout = context;

    // Both firmware and the PCI planner can use type 2 ranges. Compare the
    // physical pages actually selected, including relocated and assigned BARs.
    for (uint32_t i = 0; i < layout->mapping_count; ++i) {
        const struct PcPciMemoryMapping* mapping = &layout->mappings[i];

        if (overlap(first, last - first + 1, mapping->physical, mapping->size)) {
            return "PCI MMIO overlaps DMA reserved memory";
        }
    }

    return NULL;
}

const char* pcCheckPciDmaReservation(const void* context, uint64_t first, uint64_t last)
{
    const char* conflict = pcCheckPciMappingReservation(context, first, last);
    if (conflict) {
        return conflict;
    }

    uint64_t size = last - first + 1;

    // Unlike ordinary MMIO, reserved DMA buffers require explicit coverage
    // in the firmware map. A hole cannot establish that the pages are reserved.
    while (size) {
        struct PcFirmwareMemoryRange range;
        const char* error = pcReadFirmwareMemory(first, size, &range);

        if (error) {
            return error;
        }
        if (!range.described || range.type != 2) {
            return "DMA memory is not reserved by firmware";
        }

        first += range.size;
        size -= range.size;
    }

    return NULL;
}

// Classify a whole exposed page span, not merely the bytes in a descriptor.
static const char* checkPhysical(uint64_t address, uint64_t size)
{
    if (!size || address >= X86_PHYS_WINDOW_SIZE || size > X86_PHYS_WINDOW_SIZE - address) {
        return "PCI memory exceeds the native physical window";
    }
    uint64_t end = (address + size + 4095) & ~UINT64_C(4095);
    address &= ~UINT64_C(4095);
    while (address < end) {
        struct PcFirmwareMemoryRange range;
        const char* error = pcReadFirmwareMemory(address, end - address, &range);
        if (error) { return error; }
        if (range.described && range.type != 2) { return "PCI memory overlaps firmware memory"; }
        address += range.size;
    }
    return NULL;
}

static const char* checkBarReservation(const void* context, uint64_t first, uint64_t last)
{
    const struct PcPciMemoryMapping* bar = context;

    if (overlap(first, last - first + 1, bar->physical, bar->size)) {
        return "PCI MMIO overlaps DMA reserved memory";
    }

    return NULL;
}

const char* pcCheckPciBarMemory(const struct PcAcpi* acpi, uint64_t address, uint64_t size)
{
    const char* error = checkPhysical(address, size);
    if (error) {
        return error;
    }

    // Both reserved memory and register windows arrive as whole physical pages.
    struct PcPciMemoryMapping bar = {.physical = address, .size = size};
    return pcVisitAcpiDmaReservations(acpi, checkBarReservation, &bar);
}

static void clipReservation(uint64_t address, uint64_t base, uint64_t size, uint64_t* end, int* blocked)
{
    if (address >= base && address - base < size) {
        *blocked = 1;
        *end = minimum(*end, base + size);
    } else if (address < base) { *end = minimum(*end, base); }
}

// Return the next boundary and whether this part of guest space is reserved.
// A live identity mapping may be kept for an identity PCI window, including
// the framebuffer. Relocation requires an unoccupied address range instead.
static uint64_t guestSpan(const struct PciLayout* layout, uint64_t address, uint64_t end,
    int identity, int* blocked)
{
    *blocked = 0;
    if (pcIoPortBase()) { clipReservation(address, pcIoPortBase(), 65536, &end, blocked); }
    for (unsigned i = 0; i < sizeof(reservations) / sizeof(reservations[0]); ++i) {
        clipReservation(address, reservations[i].address, reservations[i].size, &end, blocked);
    }
    for (uint32_t i = 0; i < layout->host_count; ++i) {
        const struct PcPciConfigMapping* config = &layout->configs[i];
        uint64_t size = ((uint64_t)config->config.end_bus - config->config.start_bus + 1) << 20;
        clipReservation(address, config->address, size, &end, blocked);
    }
    for (const struct LayoutMap* map = layout->maps; map; map = map->next) {
        // Identity requests may share identity windows from other hosts/widths.
        if (identity && map->mapping.physical == map->mapping.address) { continue; }
        clipReservation(address, map->mapping.address, map->mapping.size, &end, blocked);
    }
    struct MmuMapping current;
    if (mmuReadMapping(address, &current)) {
        if (!identity || current.physical != address) { *blocked = 1; }
        end = minimum(end, address + current.size);
    } else {
        if (mmu_virt2phys(address) != UINTPTR_MAX) { *blocked = 1; }
        end = minimum(end, (address + 4096) & ~UINT64_C(4095));
    }
    return end;
}

struct LowBarReservation {
    struct PciLayout layout;
    uint64_t address, end;
};

static const char* checkLowReservation(const void* context, uint64_t first, uint64_t last)
{
    const struct LowBarReservation* bar = context;
    if (first >= bar->end || last < bar->address) {
        return NULL;
    }

    // The base is assigned even if its guest address is occupied.
    if (first <= bar->address) {
        return "PCI MMIO overlaps DMA reserved memory";
    }

    // Below AS_BASE the allocator cannot place relocated windows. Above
    // it reserveOccupied excludes the low BAR's alignment bound. In both
    // cases identityRange will publish every otherwise available byte.
    uint64_t end = minimum(last + 1, bar->end);
    while (first < end) {
        int blocked;
        first = guestSpan(&bar->layout, first, end, 1, &blocked);
        if (!blocked) {
            return "PCI MMIO overlaps DMA reserved memory";
        }
    }

    return NULL;
}

const char* pcCheckPciLowBarMemory(const struct PcAcpi* acpi, const struct PcPciConfigMapping* configs,
    uint32_t count, uint64_t address, uint64_t bound)
{
    const char* error = checkPhysical(address, 1);
    if (error) {
        return error;
    }

    const struct LowBarReservation bar = {
        .layout = {.configs = configs, .host_count = count},
        .address = address, .end = address + bound
    };
    return pcVisitAcpiDmaReservations(acpi, checkLowReservation, &bar);
}

const char* pcInitIoPorts(void)
{
    if (pcIoPortBase()) { return NULL; }
    if (!mmuIsBootstrapOnly()) { return "Port-I/O layout requires exclusive bootstrap"; }
    struct PciLayout layout = {0};
    // Use the same reserved regions and installed mapping checks as other PC
    // peripherals. The chosen address is exported, never assumed by drivers.
    for (uint64_t base = 0xf2000000; base + 65536 <= UINT64_C(0xff000000); base += 65536) {
        uint64_t cursor = base;
        int blocked = 0;
        while (cursor < base + 65536) {
            cursor = guestSpan(&layout, cursor, base + 65536, 0, &blocked);
            if (blocked) { break; }
        }
        if (!blocked) { return pcSetIoPortWindow(base); }
    }
    return "No guest peripheral space for port I/O";
}

static const char* appendMapping(struct PciLayout* layout, uint64_t physical, uint64_t address, uint64_t size)
{
    uint64_t offset = physical & 4095;
    physical -= offset;
    address -= offset;
    size = (size + offset + 4095) & ~UINT64_C(4095);
    // Keep mappings ordered by guest address and merge matching translations.
    // Different hosts and BAR widths can describe the same physical aperture.
    struct LayoutMap** position = &layout->maps;
    while (*position) {
        const struct PcPciMemoryMapping* previous = &(*position)->mapping;
        uint64_t previous_end = (uint64_t)previous->address + previous->size;
        if (previous_end > address || (previous_end == address &&
            previous->physical - previous->address == physical - address)) { break; }
        position = &(*position)->next;
    }
    struct LayoutMap* map = *position;
    uint64_t end = address + size;
    if (map && map->mapping.address <= end &&
        map->mapping.physical - map->mapping.address == physical - address) {
        uint64_t old_end = (uint64_t)map->mapping.address + map->mapping.size;
        if (map->mapping.address < address) {
            physical -= address - map->mapping.address;
            address = map->mapping.address;
        }
        if (old_end > end) { end = old_end; }
    } else {
        if (map && overlap(address, size, map->mapping.address, map->mapping.size)) {
            return "PCI memory translations overlap in guest space";
        }
        if (layout->map_count == UINT32_MAX / sizeof(struct PcPciMemoryMapping)) {
            return "Too many PCI memory mappings";
        }
        map = tlsf_malloc(tlsf, sizeof(*map));
        if (!map) { return "Cannot allocate PCI memory mapping"; }
        map->next = *position;
        *position = map;
        ++layout->map_count;
    }
    while (map->next && map->next->mapping.address <= end) {
        struct LayoutMap* next = map->next;
        if (next->mapping.physical - next->mapping.address != physical - address) {
            if (next->mapping.address < end) { return "PCI memory translations overlap in guest space"; }
            break;
        }
        uint64_t next_end = (uint64_t)next->mapping.address + next->mapping.size;
        if (next_end > end) { end = next_end; }
        map->next = next->next;
        tlsf_free(tlsf, next);
        --layout->map_count;
    }
    map->mapping = (struct PcPciMemoryMapping){physical, address, end - address};
    return NULL;
}

static const char* appendRangePart(struct PciLayout* layout, uint32_t host, const struct PcPciRange* source,
    uint64_t physical, uint64_t address, uint64_t size)
{
    if (!size) { return NULL; }
    if (layout->range_count == UINT32_MAX / sizeof(struct PcPciRange)) { return "Too many PCI memory ranges"; }
    struct LayoutRange* entry = tlsf_malloc(tlsf, sizeof(*entry));
    if (!entry) { return "Cannot allocate PCI memory range"; }
    *entry = (struct LayoutRange){.host = host, .range = {
        source->pci_address + (physical - source->cpu_address), address, size, source->flags}};
    *layout->tail = entry;
    layout->tail = &entry->next;
    ++layout->range_count;
    return appendMapping(layout, physical, address, size);
}

// A BAR and the spare aperture can describe the same PCI bytes. Publish
// each byte once per address space; PCI ranges lookup must stay unambiguous.
static const char* appendRange(struct PciLayout* layout, uint32_t host, const struct PcPciRange* source,
    uint64_t physical, uint64_t address, uint64_t size)
{
    while (size) {
        uint64_t bus = source->pci_address + physical - source->cpu_address;
        uint64_t part = size, covered = 0;
        for (const struct LayoutRange* entry = layout->first; entry; entry = entry->next) {
            const struct PcPciRange* range = &entry->range;
            if (entry->host != host || ((source->flags ^ range->flags) & UINT32_C(0x03000000))) { continue; }
            if (bus >= range->pci_address && bus - range->pci_address < range->size) {
                uint64_t offset = bus - range->pci_address;
                if (address != range->cpu_address + offset) { return "Ambiguous PCI memory translation"; }
                covered = minimum(size, range->size - offset);
                break;
            }
            if (bus < range->pci_address) { part = minimum(part, range->pci_address - bus); }
        }
        if (!covered) {
            const char* error = appendRangePart(layout, host, source, physical, address, part);
            if (error) { return error; }
            covered = part;
        }
        physical += covered;
        address += covered;
        size -= covered;
    }
    return NULL;
}

static const char* relocateRange(struct PciLayout* layout, uint32_t host, const struct PcPciRange* source,
    uint64_t physical, uint64_t size)
{
    uint64_t offset = physical & 4095;
    uint64_t mapped = (size + offset + 4095) & ~UINT64_C(4095);
    for (struct LayoutMap* map = layout->maps; map; map = map->next) {
        if (physical >= map->mapping.physical && physical - map->mapping.physical < map->mapping.size &&
            size <= map->mapping.size - (physical - map->mapping.physical)) {
            uint64_t address = map->mapping.address + (physical - map->mapping.physical);
            return appendRange(layout, host, source, physical, address, size);
        }
    }
    for (const struct LayoutMap* map = layout->maps; map; map = map->next) {
        if (overlap(physical - offset, mapped, map->mapping.physical, map->mapping.size)) {
            return "Assigned PCI memory spans overlap partially";
        }
    }
    // Keep the offset within a large page for unaligned bridge windows.
    uint64_t padding = mapped >= 0x200000 ? (physical - offset) & 0x1fffff : 0;
    if (mapped > AS_SIZE - padding) {
        return "PCI memory aperture exceeds guest address space";
    }

    uint32_t base = addressSpaceAlloc(mapped + padding, "PCIe MMIO");
    if (base == AS_INVALID) {
        return "No guest peripheral space for PCI memory aperture";
    }
    return appendRange(layout, host, source, physical, base + padding + offset, size);
}

// A spare allocation window may intersect an already mapped assigned BAR.
// Split only the spare window so the complete BAR keeps one CPU translation.
static const char* relocateSpare(struct PciLayout* layout, uint32_t host, const struct PcPciRange* source,
    uint64_t physical, uint64_t size)
{
    uint64_t end = physical + size;
    while (physical < end) {
        uint64_t next = end;
        for (const struct LayoutMap* map = layout->maps; map; map = map->next) {
            uint64_t base = map->mapping.physical;
            if (physical >= base && physical - base < map->mapping.size) {
                next = minimum(next, base + map->mapping.size);
            } else if (physical < base) {
                next = minimum(next, base);
            }
        }
        const char* error = relocateRange(layout, host, source, physical, next - physical);
        if (error) { return error; }
        physical = next;
    }
    return NULL;
}

// A BAR may narrow the producer's prefetch permission, never add it.
// The same restriction applies when reusing the resulting device tree.
static int compatibleFlags(uint32_t flags, uint32_t producer)
{
    return flags == producer || flags == (producer & ~UINT32_C(0x40000000));
}

static const char* checkAssigned(const struct PcPciRoot* root)
{
    if (root->assigned.count && !root->assigned.entries) { return "Missing assigned PCI memory spans"; }
    for (uint32_t i = 0; i < root->assigned.count; ++i) {
        const struct PcPciRange* assigned = &root->assigned.entries[i];
        if (!assigned->size || assigned->size > UINT64_MAX - assigned->cpu_address ||
            assigned->size > UINT64_MAX - assigned->pci_address) { return "Invalid assigned PCI memory span"; }
        int found = 0;
        for (uint32_t j = 0; j < root->ranges.count; ++j) {
            const struct PcPciRange* range = &root->ranges.entries[j];
            if (compatibleFlags(assigned->flags, range->flags) &&
                assigned->pci_address >= range->pci_address &&
                assigned->pci_address - range->pci_address < range->size &&
                assigned->size <= range->size - (assigned->pci_address - range->pci_address) &&
                assigned->cpu_address == range->cpu_address + assigned->pci_address - range->pci_address) {
                found = 1;
            }
        }
        if (!found) { return "Assigned PCI memory is outside firmware apertures"; }
        const char* error = checkPhysical(assigned->cpu_address, assigned->size);
        if (error) { return error; }
    }
    return NULL;
}

static const char* identityRange(struct PciLayout* layout, uint32_t host, const struct PcPciRange* source,
    uint64_t start, uint64_t end)
{
    uint64_t first = start;
    while (start < end) {
        int blocked;
        uint64_t next = guestSpan(layout, start, end, 1, &blocked);
        if (blocked) {
            const char* error = appendRange(layout, host, source, first, first, start - first);
            if (error) { return error; }
            first = next;
        }
        start = next;
    }
    return appendRange(layout, host, source, first, first, end - first);
}

void pcFreePciMemoryLayout(struct PcPciMemoryLayout* layout)
{
    if (!layout) { return; }
    for (uint32_t i = 0; i < layout->host_count; ++i) { pcFreePciRanges(&layout->ranges[i]); }
    if (layout->ranges) { tlsf_free(tlsf, layout->ranges); }
    if (layout->mappings) { tlsf_free(tlsf, layout->mappings); }
    *layout = (struct PcPciMemoryLayout){0};
}

// The PC discovers PCI after installing RAM and the firmware framebuffer.
// Exclude those mappings and live low BARs before allocating high windows.
// The ROM and debug page were already reserved at startup.
static const char* reserveOccupied(const struct PciLayout* layout, const struct PcPciRoots* roots,
    const struct PcAcpiRegister* registers)
{
    uint64_t start = AS_BASE;
    uint64_t reserved = 0;
    uint64_t firmware_end = 0;
    int firmware_ram = 0;
    uint64_t register_end = 0;
    int device = 0;

    while (start < 0xff000000) {
        int blocked;
        uint64_t end = guestSpan(layout, start, 0xff000000, 0, &blocked);

        for (uint32_t i = 0; i < roots->count; ++i) {
            const struct PcPciRanges* bars = &roots->entries[i].assigned;
            for (uint32_t j = 0; j < bars->count; ++j) {
                const struct PcPciRange* bar = &bars->entries[j];
                if (bar->cpu_address <= UINT32_MAX) {
                    // The scan advances to the next page. Include the
                    // first page even when the entire BAR fits inside it.
                    uint64_t offset = bar->cpu_address & (AS_PAGE_SIZE - 1);
                    clipReservation(start, bar->cpu_address - offset, bar->size + offset, &end, &blocked);
                }
            }
        }

        // A fixed ACPI consumer can share a host aperture without being a BAR.
        // Protect its pages from relocation only. The normal mapping checks
        // still decide which identity ranges the guest can actually access.
        if (start >= register_end) {
            register_end = 0xff000000;
            device = 0;
            for (const struct PcAcpiRegister* reg = registers; reg; reg = reg->next) {
                uint64_t offset = reg->address & (AS_PAGE_SIZE - 1);
                uint64_t length = (offset + reg->size + AS_PAGE_SIZE - 1) & ~(uint64_t)(AS_PAGE_SIZE - 1);
                clipReservation(start, reg->address - offset, length, &register_end, &device);
            }
        }
        blocked |= device;
        end = minimum(end, register_end);

        if (start < 0xf2000000) {
            if (start >= firmware_end) {
                struct PcFirmwareMemoryRange range;
                const char* error = pcReadFirmwareMemory(start, 0xf2000000 - start, &range);
                if (error) {
                    return error;
                }
                firmware_end = start + range.size;
                firmware_ram = range.described && range.type != 2;
            }
            blocked |= firmware_ram;
            end = minimum(end, firmware_end);
        }

        if (start == PC_ROM_BOARD_ADDRESS || start == 0xdeadb000) {
            blocked = 0;
            end = start + (start == PC_ROM_BOARD_ADDRESS ? PC_ROM_BOARD_SIZE : AS_PAGE_SIZE);
        }

        if (blocked && !reserved) {
            reserved = start;
        } else if (!blocked && reserved) {
            if (!addressSpaceAllocFixed(reserved, start - reserved, "PC memory")) {
                return "Cannot reserve existing PC mappings";
            }
            reserved = 0;
        }
        start = (end + AS_PAGE_SIZE - 1) & ~(AS_PAGE_SIZE - 1);
    }
    if (reserved && !addressSpaceAllocFixed(reserved, start - reserved, "PC memory")) {
        return "Cannot reserve existing PC mappings";
    }
    return NULL;
}

const char* pcCheckPciMemoryWindows(const struct PcPciRoots* roots, const struct PcPciConfigMapping* configs)
{
    if (!roots || (roots->count && (!roots->entries || !configs)) ||
        roots->count > UINT32_MAX / sizeof(struct PcPciRanges)) {
        return "Invalid PCI memory layout request";
    }

    const char* error = NULL;

    for (uint32_t i = 0; i < roots->count; ++i) {
        const struct PcPciRoot* root = &roots->entries[i];
        const struct PcAcpiConfig* config = &root->config;
        uint64_t config_offset = (uint64_t)config->start_bus << 20;
        uint64_t config_size = ((uint64_t)config->end_bus - config->start_bus + 1) << 20;
        if (!config->address || (config->address & 0xfffff) || config->start_bus > config->end_bus ||
            config_offset > UINT64_MAX - config->address ||
            config_size > UINT64_MAX - config->address - config_offset ||
            configs[i].config.address != config->address ||
            configs[i].config.start_bus != config->start_bus || configs[i].config.end_bus != config->end_bus ||
            configs[i].config.segment != config->segment || (configs[i].address & 0xfffff) ||
            configs[i].address < 0x1000000 || configs[i].address >= 0xff000000 ||
            (((uint64_t)config->end_bus - config->start_bus + 1) << 20) > UINT64_C(0xff000000) - configs[i].address ||
            (root->ranges.count && !root->ranges.entries)) { return "Invalid PCI configuration layout"; }
        for (unsigned j = 0; j < sizeof(reservations) / sizeof(reservations[0]); ++j) {
            if (overlap(configs[i].address, config_size, reservations[j].address, reservations[j].size)) {
                return "PCI configuration overlaps reserved guest addresses";
            }
        }
        for (uint32_t j = 0; j < i; ++j) {
            const struct PcAcpiConfig* other = &configs[j].config;
            uint64_t size = ((uint64_t)other->end_bus - other->start_bus + 1) << 20;
            if (overlap(configs[i].address, config_size, configs[j].address, size) ||
                overlap(config->address + config_offset, config_size,
                    other->address + ((uint64_t)other->start_bus << 20), size) ||
                (config->segment == other->segment && config->start_bus <= other->end_bus &&
                    other->start_bus <= config->end_bus)) {
                return "PCI configuration windows overlap";
            }
        }
        for (uint32_t j = 0; j < root->ranges.count; ++j) {
            const struct PcPciRange* range = &root->ranges.entries[j];
            unsigned space = (range->flags >> 24) & 3;
            if (!space || (range->flags & ~UINT32_C(0xc3000000)) || !range->size ||
                range->size > UINT64_MAX - range->pci_address ||
                (space != 3 && range->pci_address + range->size > UINT64_C(0x100000000))) {
                return "Invalid PCI memory range";
            }
            if (range->size > UINT64_MAX - range->cpu_address) { return "PCI physical aperture overflows"; }
            uint64_t end = range->cpu_address + range->size;
            if (range->cpu_address < UINT64_C(0x100000000)) {
                error = checkPhysical(range->cpu_address, minimum(end, UINT64_C(0x100000000)) - range->cpu_address);
            }
            struct SpareWindows windows = spareWindows(root, range);
            if (!error && windows.high_size) {
                error = checkPhysical(windows.high_start, windows.high_size);
            }
            if (error) { return error; }
            for (uint32_t k = 0; k < roots->count; ++k) {
                const struct PcAcpiConfig* other = &roots->entries[k].config;
                uint64_t offset = (uint64_t)other->start_bus << 20;
                uint64_t size = ((uint64_t)other->end_bus - other->start_bus + 1) << 20;
                if (!other->address || other->start_bus > other->end_bus || offset > UINT64_MAX - other->address ||
                    size > UINT64_MAX - other->address - offset) { return "Invalid physical PCI configuration window"; }
                if (overlap(range->cpu_address, range->size, other->address + offset, size)) {
                    return "PCI memory aperture overlaps configuration registers";
                }
            }
        }
    }

    return NULL;
}

const char* pcPlanPciMemory(const struct PcPciRoots* roots, const struct PcPciConfigMapping* configs,
    const struct PcAcpiRegister* registers, struct PcPciMemoryLayout* result)
{
    if (!result || result->ranges || result->host_count || result->mappings || result->mapping_count) {
        return "Invalid PCI memory layout request";
    }

    const char* error = pcCheckPciMemoryWindows(roots, configs);
    if (error) {
        return error;
    }

    struct PciLayout layout = {.configs = configs, .host_count = roots->count};
    layout.tail = &layout.first;

    for (uint32_t i = 0; i < roots->count; ++i) {
        error = checkAssigned(&roots->entries[i]);
        if (error) { return error; }
    }
    error = reserveOccupied(&layout, roots, registers);
    if (error) {
        return error;
    }

    // Map high BARs before the spare aperture so each device gets one
    // contiguous translation, even when it straddles the aperture boundary.
    for (uint32_t i = 0; i < roots->count && !error; ++i) {
        const struct PcPciRanges* assigned = &roots->entries[i].assigned;
        for (uint32_t j = 0; j < assigned->count && !error; ++j) {
            const struct PcPciRange* range = &assigned->entries[j];
            if (range->cpu_address > UINT32_MAX) {
                error = relocateRange(&layout, i, range, range->cpu_address, range->size);
            }
        }
    }
    // Allocate relocated windows first, so subsequent identity ranges leave
    // their guest addresses available. Both BAR widths reuse the same mapping.
    for (uint32_t i = 0; i < roots->count && !error; ++i) {
        const struct PcPciRanges* ranges = &roots->entries[i].ranges;
        for (uint32_t j = 0; j < ranges->count && !error; ++j) {
            const struct PcPciRange* range = &ranges->entries[j];
            struct SpareWindows windows = spareWindows(&roots->entries[i], range);

            if (windows.low_size) {
                error = relocateSpare(&layout, i, range, range->cpu_address, windows.low_size);
            }
            if (!error && windows.high_size) {
                error = relocateSpare(&layout, i, range, windows.high_start, windows.high_size);
            }
        }
    }
    for (uint32_t i = 0; i < roots->count && !error; ++i) {
        const struct PcPciRanges* ranges = &roots->entries[i].ranges;
        for (uint32_t j = 0; j < ranges->count && !error; ++j) {
            const struct PcPciRange* range = &ranges->entries[j];
            uint64_t start = range->cpu_address > 0x1000000 ? range->cpu_address : 0x1000000;
            uint64_t end = minimum(range->cpu_address + range->size, 0xff000000);
            if (start < end) { error = identityRange(&layout, i, range, start, end); }
        }
    }
    struct PcPciMemoryLayout pending = {0};
    if (!error && roots->count) {
        pending.ranges = tlsf_malloc(tlsf, roots->count * sizeof(*pending.ranges));
        if (!pending.ranges) { error = "Cannot allocate PCI host ranges"; }
        else {
            pending.host_count = roots->count;
            bzero(pending.ranges, roots->count * sizeof(*pending.ranges));
            for (struct LayoutRange* range = layout.first; range; range = range->next) { ++pending.ranges[range->host].count; }
            for (uint32_t i = 0; i < roots->count && !error; ++i) {
                struct PcPciRanges* ranges = &pending.ranges[i];
                if (!ranges->count) { continue; }
                ranges->entries = tlsf_malloc(tlsf, ranges->count * sizeof(*ranges->entries));
                if (!ranges->entries) { error = "Cannot allocate PCI host memory translations"; }
                ranges->count = 0;
            }
        }
    }
    if (!error && layout.map_count) {
        pending.mappings = tlsf_malloc(tlsf, layout.map_count * sizeof(*pending.mappings));
        if (!pending.mappings) { error = "Cannot allocate PCI mapping layout"; }
    }
    while (layout.first) {
        struct LayoutRange* entry = layout.first;
        layout.first = entry->next;
        if (!error) {
            struct PcPciRanges* ranges = &pending.ranges[entry->host];
            ranges->entries[ranges->count++] = entry->range;
        }
        tlsf_free(tlsf, entry);
    }
    while (layout.maps) {
        struct LayoutMap* entry = layout.maps;
        layout.maps = entry->next;
        if (!error) { pending.mappings[pending.mapping_count++] = entry->mapping; }
        tlsf_free(tlsf, entry);
    }
    if (error) { pcFreePciMemoryLayout(&pending); }
    else { *result = pending; }
    return error;
}

const char* pcPlanPciTreeMemory(const struct PcPciRoots* roots, const struct PcPciTree* tree,
    struct PcPciConfigMapping* configs, struct PcPciMemoryLayout* result)
{
    if (!roots || !tree || !result || (roots->count && !roots->entries) ||
        (tree->count && (!tree->hosts || !configs)) || result->ranges || result->host_count ||
        result->mappings || result->mapping_count) { return "Invalid supplied PCI layout request"; }
    struct PciLayout layout = {0};
    const char* error = NULL;
    for (uint32_t i = 0; i < tree->count && !error; ++i) {
        const struct PcPciTreeHost* host = &tree->hosts[i];
        const struct PcPciRoot* root = NULL;
        for (uint32_t j = 0; j < roots->count; ++j) {
            const struct PcPciRoot* candidate = &roots->entries[j];
            if (candidate->config.segment == host->segment && candidate->config.start_bus <= host->first_bus &&
                candidate->config.end_bus >= host->last_bus) {
                if (root) { error = "Ambiguous firmware ownership of supplied PCI buses"; break; }
                root = candidate;
            }
        }
        if (error) { break; }
        if (!root || host->first_bus > host->last_bus || host->address > UINT32_MAX ||
            (host->range_count && !host->ranges)) { error = "Supplied PCI host does not match firmware"; break; }
        configs[i] = (struct PcPciConfigMapping){root->config, host->address};
        configs[i].config.start_bus = host->first_bus;
        configs[i].config.end_bus = host->last_bus;
        for (uint32_t j = 0; j < host->range_count && !error; ++j) {
            const struct PcPciRange* range = &host->ranges[j];
            const struct PcPciRange* source = NULL;
            for (uint32_t k = 0; k < root->ranges.count; ++k) {
                const struct PcPciRange* candidate = &root->ranges.entries[k];
                if (!compatibleFlags(range->flags & 0x43000000, candidate->flags & 0x43000000) ||
                    range->pci_address < candidate->pci_address || range->size > candidate->size ||
                    range->pci_address - candidate->pci_address > candidate->size - range->size) { continue; }
                if (source) { error = "Ambiguous supplied PCI memory translation"; break; }
                source = candidate;
            }
            if (error) { break; }
            if (!source || !range->size || range->cpu_address > UINT32_MAX ||
                range->size > UINT64_C(0x100000000) - range->cpu_address) {
                error = "Supplied PCI memory is outside firmware windows or guest space"; break;
            }
            uint64_t physical = source->cpu_address + range->pci_address - source->pci_address;
            if ((physical ^ range->cpu_address) & 4095) { error = "Unaligned supplied PCI translation"; break; }
            error = checkPhysical(physical, range->size);
            if (!error) { error = appendMapping(&layout, physical, range->cpu_address, range->size); }
        }
    }
    for (struct LayoutMap* map = layout.maps; map && !error; map = map->next) {
        if (pcIoPortBase() && overlap(map->mapping.address, map->mapping.size, pcIoPortBase(), 65536)) {
            error = "Supplied PCI memory overlaps guest port I/O"; break;
        }
        for (unsigned i = 0; i < sizeof(reservations) / sizeof(reservations[0]); ++i) {
            if (overlap(map->mapping.address, map->mapping.size, reservations[i].address, reservations[i].size)) {
                error = "Supplied PCI memory overlaps reserved guest addresses"; break;
            }
        }
        for (uint32_t i = 0; i < tree->count && !error; ++i) {
            uint64_t size = ((uint64_t)configs[i].config.end_bus - configs[i].config.start_bus + 1) << 20;
            if (overlap(map->mapping.address, map->mapping.size, configs[i].address, size)) {
                error = "Supplied PCI memory overlaps guest configuration registers";
            }
        }
        for (uint32_t i = 0; i < roots->count && !error; ++i) {
            const struct PcAcpiConfig* config = &roots->entries[i].config;
            uint64_t size = ((uint64_t)config->end_bus - config->start_bus + 1) << 20;
            if (overlap(map->mapping.physical, map->mapping.size,
                config->address + ((uint64_t)config->start_bus << 20), size)) {
                error = "Supplied PCI memory overlaps physical configuration registers";
            }
        }
    }
    struct PcPciMemoryLayout pending = {0};
    if (!error && layout.map_count) {
        pending.mappings = tlsf_malloc(tlsf, layout.map_count * sizeof(*pending.mappings));
        if (!pending.mappings) { error = "Cannot allocate supplied PCI mapping layout"; }
    }
    while (layout.maps) {
        struct LayoutMap* map = layout.maps;
        layout.maps = map->next;
        if (!error) { pending.mappings[pending.mapping_count++] = map->mapping; }
        tlsf_free(tlsf, map);
    }
    if (!error) { *result = pending; }
    else { pcFreePciMemoryLayout(&pending); }
    return error;
}
