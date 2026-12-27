/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/pci_bars.h"

#include "emu68/pc/pci_mapping.h"
#include "emu68/x86_64/mmu.h"
#include "address_space.h"
#include "support.h"
#include "tlsf.h"

struct ConfigAccess {
    uintptr_t address;
    uint32_t size;
    struct AssignedCollection* collection;
};

struct AssignedSpan {
    struct AssignedSpan* next;
    struct PcPciRange range;
};

struct BridgeWindow {
    uint64_t first, last;
};

struct PendingProbe {
    struct PendingProbe* next;
    const struct PcPciRoot* root;
    struct PcPciProbeState state;
};

struct ProbeList {
    struct PendingProbe* first;
    struct PendingProbe* last;
};

struct AssignedCollection {
    const struct PcAcpi* acpi;
    const struct PcPciConfigMapping* configs;
    uint32_t host_count;
    const struct PcPciRoot* root;
    int* needs_sizing;
    struct ProbeList* probes;
    struct AssignedSpan* spans;
    uint32_t count;
    const char* error;
    uint32_t parents[256];
    unsigned bus;
    struct BridgeWindow windows[2];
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

// Only use ordinary positive-decode bridges. Enhanced Allocation and other
// unfamiliar capabilities may supply additional forwarding windows.
static int standardBridge(struct ConfigAccess* config, uint32_t slot)
{
    uint32_t class_revision, status, next;
    if (!readConfig(config, slot + 8, 4, &class_revision) || (class_revision >> 8) != 0x060400 ||
        !readConfig(config, slot + 4, 4, &status) || !(status & 2)) {
        return 0;
    }

    if (!(status & 0x100000)) {
        return 1;
    }
    if (!readConfig(config, slot + 0x34, 1, &next) || !next) {
        return 0;
    }

    uint64_t seen = 0;
    while (next) {
        uint32_t capability;
        if (next < 0x40 || (next & 3) || (seen & (UINT64_C(1) << (next >> 2))) ||
            !readConfig(config, slot + next, 2, &capability)) {
            return 0;
        }

        seen |= UINT64_C(1) << (next >> 2);
        switch (capability & 255) {
            case 0x01: // Power management
            case 0x05: // MSI
            case 0x0d: // Subsystem IDs
            case 0x10: // PCI Express
            case 0x11: // MSI-X
                break;
            default:
                return 0;
        }
        next = capability >> 8;
    }
    return 1;
}

static void selectFunction(void* context, uint32_t slot, uint32_t header)
{
    struct ConfigAccess* config = context;
    struct AssignedCollection* collection = config->collection;
    unsigned bus = collection->root->config.start_bus + (slot >> 20);

    // The scan visits each primary bus before its secondary buses. Keep
    // the bridge's own BARs on its upstream bus, just like any endpoint.
    if ((header & 127) == 1) {
        uint32_t numbers;
        if (readConfig(config, slot + 0x18, 4, &numbers)) {
            unsigned secondary = (numbers >> 8) & 255;
            unsigned end = (numbers >> 16) & 255;
            if (secondary > bus) {
                uint32_t* parent = &collection->parents[secondary];
                if (*parent || (numbers & 255) != bus || end < secondary || end > collection->root->config.end_bus) {
                    *parent = UINT32_MAX;
                } else {
                    *parent = slot + 1;
                }
            }
        }
    }

    if (collection->bus == bus) {
        return;
    }

    collection->bus = bus;
    struct BridgeWindow* windows = collection->windows;
    windows[0] = windows[1] = (struct BridgeWindow){1, 0};
    uint32_t parent = collection->parents[bus];
    if (!parent || parent == UINT32_MAX || !standardBridge(config, parent - 1)) {
        return;
    }

    uint32_t memory, pref, first = 0, last = 0;
    uint32_t bridge = parent - 1;
    if (!readConfig(config, bridge + 0x20, 4, &memory) || (memory & 0x000f000f) ||
        !readConfig(config, bridge + 0x24, 4, &pref) || (pref & 15) > 1 ||
        (pref & 15) != ((pref >> 16) & 15)) {
        return;
    }
    if ((pref & 1) && (!readConfig(config, bridge + 0x28, 4, &first) ||
        !readConfig(config, bridge + 0x2c, 4, &last))) {
        return;
    }

    windows[0].first = (memory & 0xfff0) << 16;
    windows[0].last = (memory & 0xfff00000) | 0xfffff;
    windows[1].first = ((uint64_t)first << 32) | ((pref & 0xfff0) << 16);
    windows[1].last = ((uint64_t)last << 32) | (pref & 0xfff00000) | 0xfffff;
}

// A reservation need only protect the contiguous bytes forwarded by the
// parent. Neither window describes an individual BAR's size or attributes.
static uint64_t limitReservation(const struct BridgeWindow* windows, uint64_t address, uint64_t bound)
{
    for (unsigned i = 0; i < 2; ++i) {
        if (address < windows[i].first || address > windows[i].last) {
            continue;
        }

        uint64_t last = windows[i].last;
        const struct BridgeWindow* other = &windows[1 - i];
        if (other->last > last && other->first <= last + 1) {
            last = other->last;
        }
        if (last - address < bound - 1) {
            return last - address + 1;
        }
    }
    return bound;
}

static const char* collectSpan(void* context, uint64_t address, uint64_t size, uint32_t flags);

static int fitsPhysicalWindow(uint64_t base, uint64_t offset, uint64_t size)
{
    return base < X86_PHYS_WINDOW_SIZE && offset < X86_PHYS_WINDOW_SIZE - base &&
        size <= X86_PHYS_WINDOW_SIZE - base - offset;
}

static uint64_t spareEnd(const struct PcPciRoot* root, const struct PcPciRange* range)
{
    uint64_t start = range->cpu_address > UINT64_C(0x100000000) ?
        range->cpu_address : UINT64_C(0x100000000);

    return (start & ~UINT64_C(4095)) + pcPciWindowSize(root->window_size);
}

// The alignment of a nonzero PCI base bounds its naturally aligned size.
// Low BARs only exclude space from the relocation allocator. For high BARs
// the complete device must fit in one guest translation.
static int selectSpan(void* context, uint64_t address, uint32_t flags)
{
    struct AssignedCollection* collection = ((const struct ConfigAccess*)context)->collection;
    const struct PcPciRoot* root = collection->root;

    for (uint32_t i = 0; i < root->ranges.count; ++i) {
        const struct PcPciRange* range = &root->ranges.entries[i];
        if (((flags ^ range->flags) & UINT32_C(0x03000000)) ||
            address < range->pci_address || address - range->pci_address >= range->size) { continue; }
        // Firmware may describe more space than the native window covers.
        // Check the base even when we have no size yet.
        uint64_t delta = address - range->pci_address;
        if (!fitsPhysicalWindow(range->cpu_address, delta, 1)) {
            collection->error = "PCI memory exceeds the native physical window";
            return -1;
        }

        uint64_t physical = range->cpu_address + delta;
        uint64_t bound = address & -address;
        if (physical <= UINT32_MAX) {
            uint64_t available = range->size - delta;
            if (bound > available) {
                bound = available;
            }

            bound = limitReservation(collection->windows, address, bound);
            if (bound > UINT64_C(0x100000000) - physical) {
                // This BAR needs an exact size before we can reserve space.
                collection->error = pcCheckPciBarMemory(collection->acpi, physical, 1);
                return collection->error ? -1 : 1;
            }

            collection->error = pcCheckPciLowBarMemory(collection->acpi, collection->configs,
                collection->host_count, physical, bound);
            if (collection->error) {
                return -1;
            }

            // Translation can move a naturally aligned BAR across the
            // allocator boundary even when its first byte lies below it.
            if (physical < AS_BASE && bound <= AS_BASE - physical) {
                return 0;
            }
            if (collection->needs_sizing && *collection->needs_sizing) {
                return 0;
            }

            collection->error = collectSpan(collection, address, bound, flags);
            return collection->error ? -1 : 0;
        }

        uint64_t end = spareEnd(root, range);
        if (physical >= end) {
            // Even before sizing, the first page must be usable as MMIO.
            collection->error = pcCheckPciBarMemory(collection->acpi, physical, 1);
            return collection->error ? -1 : 1;
        }

        if (range->size <= end - range->cpu_address) {
            return 0;
        }

        // The spare window already maps this part of a larger producer.
        // Keep exact mappings for narrower prefetch permissions and where
        // translation changes page offsets. Do not truncate a high BAR's
        // bound at a bridge limit or export the bound as a resource size.
        if ((range->flags & ~flags & UINT32_C(0x40000000)) || ((physical ^ address) & 4095)) {
            return 1;
        }

        return bound > end - physical;
    }
    // Leave unrelated low firmware assignments under the existing policy.
    return address < UINT64_C(0x100000000) ? 0 : -1;
}

static const char* translateSpan(const struct AssignedCollection* collection, uint64_t address,
    uint64_t size, uint32_t flags, struct PcPciRange* result)
{
    const struct PcPciRoot* root = collection->root;
    const struct PcPciRange* selected = NULL;
    uint64_t physical = 0;

    for (uint32_t i = 0; i < root->ranges.count; ++i) {
        const struct PcPciRange* range = &root->ranges.entries[i];
        if (((flags ^ range->flags) & UINT32_C(0x03000000)) ||
            address < range->pci_address || address - range->pci_address >= range->size ||
            size > range->size - (address - range->pci_address)) { continue; }
        uint64_t delta = address - range->pci_address;
        if (!fitsPhysicalWindow(range->cpu_address, delta, size)) {
            return "PCI memory exceeds the native physical window";
        }

        uint64_t candidate = range->cpu_address + delta;
        if (selected && physical != candidate) { return "Ambiguous assigned PCI BAR translation"; }
        selected = range;
        physical = candidate;
    }
    if (!selected) { return "Assigned PCI BAR is outside firmware apertures"; }

    if (physical > UINT32_MAX && physical + size > spareEnd(root, selected)) {
        const char* error = pcCheckPciBarMemory(collection->acpi, physical, size);
        if (error) {
            return error;
        }
    }

    // Firmware can place register BARs in a prefetchable host aperture.
    // Report prefetch only when both the aperture and the BAR allow it.
    uint32_t attributes = selected->flags & (flags | ~UINT32_C(0x40000000));
    *result = (struct PcPciRange){address, physical, size, attributes};
    return NULL;
}

static const char* checkKnownSpan(void* context, uint64_t address, uint64_t size, uint32_t flags)
{
    const struct ConfigAccess* config = context;
    struct PcPciRange range;

    return translateSpan(config->collection, address, size, flags, &range);
}

static const char* collectSpan(void* context, uint64_t address, uint64_t size, uint32_t flags)
{
    struct AssignedCollection* collection = context;
    struct PcPciRange range;
    const char* error = translateSpan(collection, address, size, flags, &range);
    if (error) {
        return error;
    }

    if (collection->count == UINT32_MAX / sizeof(struct PcPciRange)) { return "Too many assigned PCI BARs"; }
    struct AssignedSpan* entry = tlsf_malloc(tlsf, sizeof(*entry));
    if (!entry) { return "Cannot allocate assigned PCI BAR span"; }
    entry->range = range;
    // Large BARs go first, before small register blocks can fragment guest space.
    struct AssignedSpan** position = &collection->spans;
    while (*position && (*position)->range.size >= size) { position = &(*position)->next; }
    entry->next = *position;
    *position = entry;
    ++collection->count;
    return NULL;
}

// An active function may still be using its BARs. Map a window large enough
// for every naturally aligned size at this base, without changing decode.
// The bound describes host coverage only. Never clip it to a bridge or
// producer limit, or use it as the device's resource length.
static const char* coverWindow(void* context, uint64_t address)
{
    struct AssignedCollection* collection = ((const struct ConfigAccess*)context)->collection;
    const struct PcPciRoot* root = collection->root;
    const struct PcPciRange* producer = NULL;
    uint64_t bound = address & -address;

    // A sub-page BAR fits entirely in the page containing its base.
    // Require one producer for the whole mapping, including the bytes
    // outside the BAR. Keep only the original bound in the PCI ranges.
    uint64_t first = address & ~UINT64_C(4095);
    uint64_t size = bound < 4096 ? 4096 : bound;

    if (!bound || size > pcPciWindowSize(root->window_size) || size > UINT64_MAX - first) {
        return "Cannot bound PCI bus master window";
    }

    uint64_t end = first + size;

    for (uint32_t i = 0; i < root->ranges.count; ++i) {
        const struct PcPciRange* range = &root->ranges.entries[i];
        if ((range->flags & UINT32_C(0x03000000)) != UINT32_C(0x03000000) ||
            range->pci_address >= end || range->pci_address + range->size <= first) {
            continue;
        }

        if (producer || first < range->pci_address || end > range->pci_address + range->size) {
            return "PCI bus master window requires a single firmware aperture";
        }
        producer = range;
    }

    if (!producer) {
        return "PCI bus master window is outside firmware apertures";
    }

    uint64_t physical = producer->cpu_address + (first - producer->pci_address);
    uint64_t spare_end = spareEnd(root, producer);

    // A non-prefetchable register BAR can lie inside the prefetchable
    // spare window. Map its whole bound first, then split the spare
    // around it. Never extend a partial bound across the spare boundary.
    if ((physical & 4095) || physical <= UINT32_MAX ||
        (physical < spare_end && size > spare_end - physical)) {
        return "Invalid PCI bus master window placement";
    }

    // Even a prefetchable BAR can share this bound with other devices'
    // registers. Keep the entire window non-prefetchable.
    uint32_t flags = producer->flags & ~UINT32_C(0x40000000);
    if (collection->needs_sizing) {
        return checkKnownSpan(context, address, bound, flags);
    }
    return collectSpan(collection, address, bound, flags);
}

static int checkSpan(void* context, uint64_t address, uint32_t flags)
{
    const struct ConfigAccess* config = context;
    int selected = selectSpan(context, address, flags);

    if (selected > 0) {
        *config->collection->needs_sizing = 1;
    }

    return selected;
}

static int sameProbe(const struct PcPciProbeState* saved, const struct PcPciProbeState* current)
{
    if (saved->slot != current->slot || saved->identity != current->identity ||
        saved->header != current->header || saved->command != current->command ||
        saved->rom != current->rom || saved->selected != current->selected ||
        saved->bridge_routing != current->bridge_routing ||
        saved->device_status != current->device_status || saved->power_control != current->power_control ||
        saved->power_state != current->power_state || saved->msi != current->msi || saved->msix != current->msix) {
        return 0;
    }

    for (unsigned i = 0; i < 6; ++i) {
        if (saved->bars[i] != current->bars[i] || saved->sizes[i] != current->sizes[i]) {
            return 0;
        }
    }
    for (unsigned i = 0; i < 7; ++i) {
        if (saved->forwarding[i] != current->forwarding[i]) {
            return 0;
        }
    }

    return 1;
}

// Both scans walk the same roots and slots in order. A fresh, internally
// consistent snapshot alone cannot establish that we checked this device.
static const char* prepareProbe(void* context, const struct PcPciProbeState* state)
{
    const struct AssignedCollection* collection = ((const struct ConfigAccess*)context)->collection;
    struct ProbeList* probes = collection->probes;

    if (collection->needs_sizing) {
        struct PendingProbe* entry = tlsf_malloc(tlsf, sizeof(*entry));
        if (!entry) {
            return "Cannot allocate PCI sizing state";
        }

        entry->root = collection->root;
        entry->state = *state;
        entry->next = NULL;
        if (probes->last) {
            probes->last->next = entry;
        } else {
            probes->first = entry;
        }
        probes->last = entry;
        return NULL;
    }

    struct PendingProbe* entry = probes->first;
    if (!entry || entry->root != collection->root || !sameProbe(&entry->state, state)) {
        return "PCI configuration changed since sizing preflight";
    }

    probes->first = entry->next;
    if (!probes->first) {
        probes->last = NULL;
    }
    tlsf_free(tlsf, entry);
    return NULL;
}

static const char* scanRoot(struct AssignedCollection* collection, uintptr_t address)
{
    const struct PcAcpiConfig* host = &collection->root->config;
    struct ConfigAccess config = {address,
        ((uint32_t)host->end_bus - host->start_bus + 1) << 20, collection};
    struct PcPciBarAccess access = {
        .context = &config, .read = readConfig, .select = selectSpan,
        .function = selectFunction, .check = checkKnownSpan, .prepare = prepareProbe,
        .cover = coverWindow
    };

    if (collection->needs_sizing) {
        access.select = checkSpan;
        return pcCheckPciMemoryBars(host, &access);
    }

    access.write = writeConfig;
    const char* error = pcVisitPciMemoryBars(host, &access, collectSpan, collection);
    const struct PendingProbe* pending = collection->probes->first;
    if (!error && pending && pending->root == collection->root) {
        return "Missing PCI function or BAR since sizing preflight";
    }
    return error;
}

static const char* collectRoots(struct PcPciRoots* roots,
    const struct PcPciConfigMapping* configs, const struct PcAcpi* acpi, int* needs_sizing,
    struct ProbeList* probes);

const char* pcReadPciAssignedMemory(struct PcPciRoots* roots,
    const struct PcPciConfigMapping* configs, const struct PcAcpi* acpi)
{
    if (!acpi || !roots || (roots->count && (!roots->entries || !configs))) { return "Invalid assigned PCI memory request"; }
    int relocate = 0;
    for (uint32_t i = 0; i < roots->count; ++i) {
        struct PcPciRoot* root = &roots->entries[i];
        if (root->assigned.entries || root->assigned.count ||
            root->config.address != configs[i].config.address ||
            root->config.start_bus != configs[i].config.start_bus ||
            root->config.end_bus != configs[i].config.end_bus ||
            root->config.segment != configs[i].config.segment) { return "Invalid assigned PCI host"; }
        for (uint32_t j = 0; j < root->ranges.count; ++j) {
            const struct PcPciRange* range = &root->ranges.entries[j];
            if (((range->flags >> 24) & 3) >= 2 &&
                (range->cpu_address < 0x1000000 || range->cpu_address + range->size > UINT64_C(0x100000000))) {
                relocate = 1;
            }
        }
    }

    // All roots share one guest address space, including roots without
    // high ranges of their own.
    if (!relocate) {
        return NULL;
    }

    // Check every root before touching the first device's decode bits.
    // When all high assignments are already covered, the low reservations
    // from this pass are the complete plan. Otherwise start again with
    // fresh assignments on every host before collecting high windows.
    int needs_sizing = 0;
    struct ProbeList probes = {0};
    const char* error = collectRoots(roots, configs, acpi, &needs_sizing, &probes);
    if (!error && needs_sizing) {
        error = collectRoots(roots, configs, acpi, NULL, &probes);
    }

    while (probes.first) {
        struct PendingProbe* entry = probes.first;
        probes.first = entry->next;
        tlsf_free(tlsf, entry);
    }
    return error;
}

static const char* collectRoots(struct PcPciRoots* roots,
    const struct PcPciConfigMapping* configs, const struct PcAcpi* acpi, int* needs_sizing,
    struct ProbeList* probes)
{
    const char* error = NULL;

    for (uint32_t i = 0; i < roots->count; ++i) {
        struct PcPciRoot* root = &roots->entries[i];
        struct AssignedCollection collection = {
            .acpi = acpi, .configs = configs, .host_count = roots->count,
            .root = root, .needs_sizing = needs_sizing, .probes = probes
        };
        error = scanRoot(&collection, configs[i].address);
        if (collection.error) {
            error = collection.error;
        }

        struct PcPciRanges pending = {0};
        int discard = needs_sizing && *needs_sizing;
        if (!error && !discard && collection.count) {
            pending.entries = tlsf_malloc(tlsf, collection.count * sizeof(*pending.entries));
            if (!pending.entries) { error = "Cannot allocate assigned PCI memory spans"; }
        }
        while (collection.spans) {
            struct AssignedSpan* entry = collection.spans;
            collection.spans = entry->next;
            if (!error && !discard) {
                pending.entries[pending.count++] = entry->range;
            }
            tlsf_free(tlsf, entry);
        }
        if (error) {
            break;
        }
        root->assigned = pending;
    }

    if (error || (needs_sizing && *needs_sizing)) {
        for (uint32_t i = 0; i < roots->count; ++i) {
            pcFreePciRanges(&roots->entries[i].assigned);
        }
    }
    return error;
}
