/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/pci_bars.h"

#include "emu68/pc/pci_mapping.h"
#include "support.h"
#include "tlsf.h"

struct ConfigAccess {
    uintptr_t address;
    uint32_t size;
    const struct PcPciRoot* root;
};

struct AssignedSpan {
    struct AssignedSpan* next;
    struct PcPciRange range;
};

struct AssignedCollection {
    const struct PcPciRoot* root;
    struct AssignedSpan* spans;
    uint32_t count;
};

static int validAccess(const struct ConfigAccess* config, uint32_t offset, unsigned width)
{
    return (width == 1 || width == 2 || width == 4) && !(offset & (width - 1)) &&
        offset < config->size && width <= config->size - offset;
}

static int readConfig(void* context, uint32_t offset, unsigned width, uint32_t* value)
{
    const struct ConfigAccess* config = context;
    if (!value || !validAccess(config, offset, width)) { return 0; }
    uintptr_t address = config->address + offset;
    *value = width == 1 ? *(volatile uint8_t*)address : width == 2 ?
        *(volatile uint16_t*)address : *(volatile uint32_t*)address;
    return 1;
}

static int writeConfig(void* context, uint32_t offset, unsigned width, uint32_t value)
{
    const struct ConfigAccess* config = context;
    if (!validAccess(config, offset, width)) { return 0; }
    uintptr_t address = config->address + offset;
    if (width == 1) { *(volatile uint8_t*)address = value; }
    else if (width == 2) { *(volatile uint16_t*)address = value; }
    else { *(volatile uint32_t*)address = value; }
    return 1;
}

// The old planner already exposes complete low producer windows and the
// first 64 MiB of each high window. Probe only BARs in larger high producers;
// their full extent cannot be inferred from the assigned base alone.
static int selectSpan(void* context, uint64_t address, uint32_t flags)
{
    const struct PcPciRoot* root = ((const struct ConfigAccess*)context)->root;
    for (uint32_t i = 0; i < root->ranges.count; ++i) {
        const struct PcPciRange* range = &root->ranges.entries[i];
        if (((flags ^ range->flags) & UINT32_C(0x03000000)) ||
            address < range->pci_address || address - range->pci_address >= range->size) { continue; }
        uint64_t physical = range->cpu_address + address - range->pci_address;
        if (physical < UINT64_C(0x100000000)) { return 0; }
        uint64_t start = range->cpu_address > UINT64_C(0x100000000) ?
            range->cpu_address : UINT64_C(0x100000000);
        return range->cpu_address + range->size - start > UINT64_C(0x04000000) - (start & 4095);
    }
    // Leave unrelated low firmware assignments under the existing policy.
    return address < UINT64_C(0x100000000) ? 0 : -1;
}

static const char* collectSpan(void* context, uint64_t address, uint64_t size, uint32_t flags)
{
    struct AssignedCollection* collection = context;
    const struct PcPciRange* selected = NULL;
    uint64_t physical = 0;
    for (uint32_t i = 0; i < collection->root->ranges.count; ++i) {
        const struct PcPciRange* range = &collection->root->ranges.entries[i];
        if (((flags ^ range->flags) & UINT32_C(0x03000000)) ||
            address < range->pci_address || address - range->pci_address >= range->size ||
            size > range->size - (address - range->pci_address)) { continue; }
        uint64_t candidate = range->cpu_address + address - range->pci_address;
        if (selected && physical != candidate) { return "Ambiguous assigned PCI BAR translation"; }
        selected = range;
        physical = candidate;
    }
    if (!selected) { return "Assigned PCI BAR is outside firmware apertures"; }
    if (collection->count == UINT32_MAX / sizeof(struct PcPciRange)) { return "Too many assigned PCI BARs"; }
    struct AssignedSpan* entry = tlsf_malloc(tlsf, sizeof(*entry));
    if (!entry) { return "Cannot allocate assigned PCI BAR span"; }
    // Firmware can place register BARs in a prefetchable host aperture.
    // Report prefetch only when both the aperture and the BAR allow it.
    uint32_t attributes = selected->flags & (flags | ~UINT32_C(0x40000000));
    entry->range = (struct PcPciRange){address, physical, size, attributes};
    // Large BARs go first, before small register blocks can fragment guest space.
    struct AssignedSpan** position = &collection->spans;
    while (*position && (*position)->range.size >= size) { position = &(*position)->next; }
    entry->next = *position;
    *position = entry;
    ++collection->count;
    return NULL;
}

static int needsAssignedSpans(const struct PcPciRoot* root)
{
    for (uint32_t i = 0; i < root->ranges.count; ++i) {
        const struct PcPciRange* range = &root->ranges.entries[i];
        if (((range->flags >> 24) & 3) < 2) { continue; }
        uint64_t start = range->cpu_address > UINT64_C(0x100000000) ?
            range->cpu_address : UINT64_C(0x100000000);
        uint64_t end = range->cpu_address + range->size;
        if (end > start && end - start > UINT64_C(0x04000000) - (start & 4095)) { return 1; }
    }
    return 0;
}

const char* pcReadPciAssignedMemory(struct PcPciRoots* roots,
    const struct PcPciConfigMapping* configs)
{
    if (!roots || (roots->count && (!roots->entries || !configs))) { return "Invalid assigned PCI memory request"; }
    for (uint32_t i = 0; i < roots->count; ++i) {
        struct PcPciRoot* root = &roots->entries[i];
        if (root->assigned.entries || root->assigned.count ||
            root->config.address != configs[i].config.address ||
            root->config.start_bus != configs[i].config.start_bus ||
            root->config.end_bus != configs[i].config.end_bus ||
            root->config.segment != configs[i].config.segment) { return "Invalid assigned PCI host"; }
    }
    for (uint32_t i = 0; i < roots->count; ++i) {
        struct PcPciRoot* root = &roots->entries[i];
        if (!needsAssignedSpans(root)) { continue; }
        struct ConfigAccess config = {configs[i].address,
            ((uint32_t)root->config.end_bus - root->config.start_bus + 1) << 20, root};
        struct PcPciBarAccess access = {&config, readConfig, writeConfig, selectSpan};
        struct AssignedCollection collection = {.root = root};
        const char* error = pcVisitPciMemoryBars(&root->config, &access, collectSpan, &collection);
        struct PcPciRanges pending = {0};
        if (!error && collection.count) {
            pending.entries = tlsf_malloc(tlsf, collection.count * sizeof(*pending.entries));
            if (!pending.entries) { error = "Cannot allocate assigned PCI memory spans"; }
        }
        while (collection.spans) {
            struct AssignedSpan* entry = collection.spans;
            collection.spans = entry->next;
            if (!error) { pending.entries[pending.count++] = entry->range; }
            tlsf_free(tlsf, entry);
        }
        if (error) {
            pcFreePciRanges(&pending);
            return error;
        }
        root->assigned = pending;
    }
    return NULL;
}
