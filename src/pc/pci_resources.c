/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/pci_resources.h"

#include <stddef.h>
#include <uacpi/resources.h>
#include "support.h"
#include "tlsf.h"

// ACPI 6.6, 6.4.3.5: address-space descriptors describe producer apertures.
// Descriptor width is the encoding width, not the width of a child's PCI BAR.
static const char* readWindow(const uacpi_resource* resource, struct PcPciWindow* result, int* present)
{
    const uacpi_resource_address_common* common;
    const uacpi_resource_source* source = NULL;
    uint64_t minimum, maximum, translation, length, attributes = 0;
    int extended = 0;
    *present = 0;
#define ADDRESS(bits) \
    case UACPI_RESOURCE_TYPE_ADDRESS##bits: \
        if (resource->length < offsetof(uacpi_resource, address##bits) + sizeof(resource->address##bits)) { \
            return "Truncated ACPI PCI address descriptor"; \
        } \
        common = &resource->address##bits.common; \
        source = &resource->address##bits.source; \
        minimum = resource->address##bits.minimum; maximum = resource->address##bits.maximum; \
        translation = resource->address##bits.translation_offset; length = resource->address##bits.address_length; \
        break
    switch (resource->type) {
        ADDRESS(16);
        ADDRESS(32);
        ADDRESS(64);
        case UACPI_RESOURCE_TYPE_ADDRESS64_EXTENDED:
            if (resource->length < offsetof(uacpi_resource, address64_extended) +
                sizeof(resource->address64_extended)) { return "Truncated ACPI PCI extended address descriptor"; }
            if (resource->address64_extended.revision_id != 1) {
                return "Unsupported ACPI PCI extended address revision";
            }
            extended = 1;
            attributes = resource->address64_extended.attributes;
            common = &resource->address64_extended.common;
            minimum = resource->address64_extended.minimum; maximum = resource->address64_extended.maximum;
            translation = resource->address64_extended.translation_offset;
            length = resource->address64_extended.address_length;
            break;
        case UACPI_RESOURCE_TYPE_START_DEPENDENT:
        case UACPI_RESOURCE_TYPE_END_DEPENDENT:
            return "ACPI PCI current resources contain alternatives";
        default:
            // Other standardized _CRS descriptors describe resources consumed
            // by this device, not windows forwarded to devices below the bridge.
            return NULL;
    }
#undef ADDRESS
    if (common->direction > UACPI_CONSUMER || common->decode_type > UACPI_SUBTRACTIVE_DECODE ||
        common->fixed_min_address > UACPI_ADDRESS_FIXED || common->fixed_max_address > UACPI_ADDRESS_FIXED) {
        return "Invalid ACPI PCI resource flags";
    }
    if (common->direction == UACPI_CONSUMER || !length) { return NULL; }
    if (source && (source->length || source->index_present)) {
        return "ACPI PCI resource source needs parent resolution";
    }
    if (!common->fixed_min_address || !common->fixed_max_address || maximum < minimum ||
        length - 1 != maximum - minimum) { return "ACPI PCI window is not a fixed current assignment"; }
    if (translation > UINT64_MAX - minimum || length - 1 > UINT64_MAX - (minimum + translation)) {
        return "ACPI PCI translated window overflows";
    }
    struct PcPciWindow window = {
        .address = minimum, .cpu_address = minimum + translation, .size = length,
        .subtractive = common->decode_type == UACPI_SUBTRACTIVE_DECODE,
    };
    switch (common->type) {
        case UACPI_RANGE_MEMORY:
            if (common->attribute.memory.translation != UACPI_IO_MEM_STATIC) {
                return "ACPI PCI memory-to-I/O translation is not a memory window";
            }
            if (common->attribute.memory.caching > UACPI_PREFETCHABLE ||
                common->attribute.memory.write_status > UACPI_WRITABLE ||
                common->attribute.memory.range_type > UACPI_RANGE_TYPE_NVS) {
                return "Invalid ACPI PCI memory attributes";
            }
            window.kind = PC_PCI_MEMORY;
            window.extended_attributes = extended;
            window.attributes = attributes;
            window.caching = common->attribute.memory.caching;
            window.writable = common->attribute.memory.write_status;
            window.memory_type = common->attribute.memory.range_type;
            break;
        case UACPI_RANGE_IO:
            if (attributes || common->attribute.io.translation > UACPI_IO_MEM_TRANSLATION ||
                common->attribute.io.translation_type != UACPI_TRANSLATION_DENSE ||
                !common->attribute.io.range_type || common->attribute.io.range_type > 3) {
                return "Unsupported ACPI PCI I/O attributes or sparse translation";
            }
            window.kind = common->attribute.io.translation == UACPI_IO_MEM_TRANSLATION ?
                PC_PCI_IO_MEMORY : PC_PCI_IO_PORT;
            window.io_range_type = common->attribute.io.range_type;
            if (maximum > UINT32_MAX || (window.kind == PC_PCI_IO_PORT &&
                (window.cpu_address > UINT16_MAX || length - 1 > UINT16_MAX - window.cpu_address))) {
                return "ACPI PCI I/O window is outside its address space";
            }
            break;
        case UACPI_RANGE_BUS:
            if (attributes || translation || maximum > UINT8_MAX || common->attribute.type_specific) {
                return "Invalid ACPI PCI bus window";
            }
            window.kind = PC_PCI_BUS;
            break;
        default:
            return "Unsupported ACPI PCI producer address space";
    }
    *result = window;
    *present = 1;
    return NULL;
}

static const char* readResources(const uacpi_resources* resources, struct PcPciWindow* windows, uint32_t* count)
{
    const uint8_t* position = (const void*)resources->entries;
    size_t remaining = resources->length;
    uint32_t found = 0;
    while (remaining) {
        if (remaining < offsetof(uacpi_resource, irq) || (uintptr_t)position % _Alignof(uacpi_resource)) {
            return "Truncated or unaligned ACPI PCI resource list";
        }
        const uacpi_resource* resource = (const void*)position;
        if (resource->length < offsetof(uacpi_resource, irq) || resource->length > remaining ||
            resource->type > UACPI_RESOURCE_TYPE_MAX) { return "Invalid ACPI PCI resource list"; }
        if (resource->type == UACPI_RESOURCE_TYPE_END_TAG) {
            if (resource->length != remaining) { return "Data follows ACPI PCI resource end tag"; }
            *count = found;
            return NULL;
        }
        struct PcPciWindow window;
        int present;
        const char* error = readWindow(resource, &window, &present);
        if (error) { return error; }
        if (present) {
            if (found == UINT32_MAX / sizeof(window)) { return "Too many ACPI PCI windows"; }
            if (windows) { windows[found] = window; }
            ++found;
        }
        position += resource->length;
        remaining -= resource->length;
    }
    return "ACPI PCI resources have no end tag";
}

static int windowsOverlap(const struct PcPciWindow* first, const struct PcPciWindow* second)
{
    unsigned space = first->kind == PC_PCI_IO_MEMORY ? PC_PCI_IO_PORT : first->kind;
    unsigned other_space = second->kind == PC_PCI_IO_MEMORY ? PC_PCI_IO_PORT : second->kind;
    if (space != other_space) { return 0; }
    uint64_t start = first->address > second->address ? first->address : second->address;
    uint64_t first_end = first->address + first->size - 1;
    uint64_t second_end = second->address + second->size - 1;
    uint64_t end = first_end < second_end ? first_end : second_end;
    if (start > end) { return 0; }
    if (space != PC_PCI_IO_PORT) { return 1; }
    // ACPI I/O windows can select complementary ISA/non-ISA subranges.
    // ISA decodes the first 256 ports in each 1024-port period (Table 6.50).
    unsigned selected = first->io_range_type & second->io_range_type;
    if (!selected) { return 0; }
    unsigned offset = start & 0x3ff, advance = 0;
    if (selected == 1 && offset < 0x100) { advance = 0x100 - offset; }
    if (selected == 2 && offset >= 0x100) { advance = 0x400 - offset; }
    return advance <= end - start;
}

void pcFreePciResources(struct PcPciResources* resources)
{
    if (!resources) { return; }
    if (resources->windows) { tlsf_free(tlsf, resources->windows); }
    *resources = (struct PcPciResources) {0};
}

const char* pcReadPciResources(const uacpi_resources* resources, struct PcPciResources* result)
{
    if (!resources || !resources->entries || !resources->length || !result || result->windows || result->count ||
        resources->length - 1 > UINTPTR_MAX - (uintptr_t)resources->entries) {
        return "Missing or invalid ACPI PCI resources";
    }
    struct PcPciResources pending = {0};
    const char* error = readResources(resources, NULL, &pending.count);
    if (error || !pending.count) {
        if (!error) { *result = pending; }
        return error;
    }
    pending.windows = tlsf_malloc(tlsf, (uintptr_t)pending.count * sizeof(*pending.windows));
    if (!pending.windows) { return "Cannot allocate ACPI PCI windows"; }
    error = readResources(resources, pending.windows, &pending.count);
    for (uint32_t i = 0; !error && i < pending.count; ++i) {
        const struct PcPciWindow* window = &pending.windows[i];
        for (uint32_t j = 0; j < i; ++j) {
            const struct PcPciWindow* other = &pending.windows[j];
            if (windowsOverlap(window, other)) {
                error = "Overlapping ACPI PCI producer windows";
                break;
            }
        }
    }
    if (error) { pcFreePciResources(&pending); return error; }
    *result = pending;
    return NULL;
}

// ACPI 6.6, _PRT SourceIndex selects a resource descriptor, not an element of
// its interrupt list. An interrupt link's current allocation must be singular.
const char* pcReadAcpiIrq(const uacpi_resource* resource, struct PcAcpiIrq* result)
{
    if (!resource || !result) { return "Missing ACPI IRQ resource"; }
    unsigned triggering, polarity, shared, wake;
    uint32_t number;
    unsigned legacy = resource->type == UACPI_RESOURCE_TYPE_IRQ;
    if (legacy) {
        if (resource->length < offsetof(uacpi_resource, irq.irqs) + 1 || resource->irq.num_irqs != 1) {
            return "PCI link has no single current IRQ assignment";
        }
        const uacpi_resource_irq* irq = &resource->irq;
        number = irq->irqs[0];
        triggering = irq->triggering; polarity = irq->polarity;
        shared = irq->sharing; wake = irq->wake_capability;
        if (number > 15 || (triggering == UACPI_TRIGGERING_EDGE) !=
            (polarity == UACPI_POLARITY_ACTIVE_HIGH)) { return "Invalid PC-AT PCI link IRQ"; }
    } else if (resource->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ) {
        if (resource->length < offsetof(uacpi_resource, extended_irq.irqs) + sizeof(uint32_t) ||
            resource->extended_irq.num_irqs != 1) { return "PCI link has no single current extended IRQ assignment"; }
        const uacpi_resource_extended_irq* irq = &resource->extended_irq;
        if (irq->direction > UACPI_CONSUMER || irq->source.length || irq->source.index_present) {
            return "PCI link IRQ source requires parent resolution";
        }
        number = irq->irqs[0];
        triggering = irq->triggering; polarity = irq->polarity;
        shared = irq->sharing; wake = irq->wake_capability;
    } else { return "PCI link source index does not select an IRQ descriptor"; }
    if (triggering > UACPI_TRIGGERING_EDGE || polarity > UACPI_POLARITY_ACTIVE_LOW ||
        shared > UACPI_SHARED || wake > UACPI_WAKE_CAPABLE) { return "Invalid PCI link IRQ attributes"; }
    *result = (struct PcAcpiIrq){
        .number = number, .legacy = legacy, .shared = shared, .wake_capable = wake,
        .sense = polarity ? (triggering ? 3 : 1) : (triggering ? 0 : 2),
    };
    return NULL;
}

const char* pcReadPciLinkResource(const uacpi_resources* resources,
    uint32_t source_index, struct PcAcpiIrq* result)
{
    if (!resources || !resources->entries || !resources->length || !result ||
        resources->length - 1 > UINTPTR_MAX - (uintptr_t)resources->entries) {
        return "Missing or invalid PCI link resources";
    }
    const uint8_t* position = (const void*)resources->entries;
    size_t remaining = resources->length;
    uint64_t index = 0;
    struct PcAcpiIrq pending;
    unsigned found = 0;
    while (remaining) {
        if (remaining < offsetof(uacpi_resource, irq) || (uintptr_t)position % _Alignof(uacpi_resource)) {
            return "Truncated or unaligned PCI link resources";
        }
        const uacpi_resource* resource = (const void*)position;
        if (resource->length < offsetof(uacpi_resource, irq) || resource->length > remaining ||
            resource->type > UACPI_RESOURCE_TYPE_MAX) { return "Invalid PCI link resource list"; }
        if (resource->type == UACPI_RESOURCE_TYPE_END_TAG) {
            if (resource->length != remaining) { return "Data follows PCI link resource end tag"; }
            if (!found) { return "PCI link source index is outside its current resources"; }
            *result = pending;
            return NULL;
        }
        if (resource->type == UACPI_RESOURCE_TYPE_START_DEPENDENT ||
            resource->type == UACPI_RESOURCE_TYPE_END_DEPENDENT) {
            return "PCI link current resources contain alternatives";
        }
        if (index == source_index) {
            const char* error = pcReadAcpiIrq(resource, &pending);
            if (error) { return error; }
            found = 1;
        }
        ++index;
        position += resource->length;
        remaining -= resource->length;
    }
    return "PCI link resources have no end tag";
}

void pcFreePciRanges(struct PcPciRanges* ranges)
{
    if (!ranges) { return; }
    if (ranges->entries) { tlsf_free(tlsf, ranges->entries); }
    *ranges = (struct PcPciRanges){0};
}

static const char* memoryRanges(const struct PcPciResources* resources, struct PcPciRange* entries,
    uint32_t* count)
{
    uint64_t found = 0;
    for (uint32_t i = 0; i < resources->count; ++i) {
        const struct PcPciWindow* window = &resources->windows[i];
        if (window->kind == PC_PCI_BUS || window->kind == PC_PCI_IO_PORT) { continue; }
        if (!window->size || window->size - 1 > UINT64_MAX - window->address ||
            window->size - 1 > UINT64_MAX - window->cpu_address) { return "Invalid PCI memory translation"; }
        if (window->kind == PC_PCI_MEMORY) {
            // ACPI 6.6: legacy _MEM 1/2 are deprecated equivalents of 3 for
            // PCI apertures. Extended descriptors use EFI_MEMORY_WC instead.
            unsigned prefetch = window->extended_attributes ? !!(window->attributes & 2) : !!window->caching;
            uint32_t flags = UINT32_C(0x83000000) | (prefetch ? UINT32_C(0x40000000) : 0);
            if (entries) {
                entries[found] = (struct PcPciRange){window->address, window->cpu_address, window->size, flags};
            }
            ++found;
            if (window->address <= UINT32_MAX) {
                uint64_t size = UINT64_C(0x100000000) - window->address;
                if (size > window->size) { size = window->size; }
                if (entries) {
                    entries[found] = (struct PcPciRange){window->address, window->cpu_address, size,
                        flags & ~UINT32_C(0x01000000)};
                }
                ++found;
            }
        } else if (window->kind == PC_PCI_IO_MEMORY) {
            if (!window->io_range_type || window->io_range_type > 3 || window->address > UINT32_MAX ||
                window->size - 1 > UINT32_MAX - window->address) { return "Invalid PCI I/O-memory selection"; }
            uint64_t offset = 0;
            while (offset < window->size) {
                unsigned low = (window->address + offset) & 0x3ff;
                unsigned selection = low < 0x100 ? 2 : 1;
                uint64_t size = window->size - offset;
                if (window->io_range_type != 3) {
                    unsigned remaining = low < 0x100 ? 0x100 - low : 0x400 - low;
                    if (size > remaining) { size = remaining; }
                }
                if (window->io_range_type & selection) {
                    if (entries) {
                        entries[found] = (struct PcPciRange){window->address + offset,
                            window->cpu_address + offset, size, UINT32_C(0x81000000)};
                    }
                    ++found;
                }
                offset += size;
            }
        } else { return "Invalid PCI producer window kind"; }
        if (found > UINT32_MAX / sizeof(struct PcPciRange)) { return "Too many PCI memory translations"; }
    }
    *count = found;
    return NULL;
}

const char* pcPciMemoryRanges(const struct PcPciResources* resources, struct PcPciRanges* result)
{
    if (!resources || (resources->count && !resources->windows) || !result || result->entries || result->count) {
        return "Invalid PCI memory translation request";
    }
    struct PcPciRanges pending = {0};
    const char* error = memoryRanges(resources, NULL, &pending.count);
    if (!error && pending.count) {
        pending.entries = tlsf_malloc(tlsf, (uintptr_t)pending.count * sizeof(*pending.entries));
        if (!pending.entries) { error = "Cannot allocate PCI memory translations"; }
        else { error = memoryRanges(resources, pending.entries, &pending.count); }
    }
    if (error) { pcFreePciRanges(&pending); }
    else { *result = pending; }
    return error;
}

const char* pcPciConfigWindow(const struct PcAcpiMcfg* mcfg, unsigned segment, unsigned base_bus,
    const struct PcPciResources* resources, struct PcAcpiConfig* result)
{
    if (!mcfg || (mcfg->count && !mcfg->table) || segment > UINT16_MAX || base_bus > UINT8_MAX ||
        !resources || (resources->count && !resources->windows) || !result) {
        return "Invalid PCI root configuration request";
    }
    uint8_t buses[256] = {0};
    unsigned end_bus = base_bus;
    for (uint32_t i = 0; i < resources->count; ++i) {
        const struct PcPciWindow* window = &resources->windows[i];
        if (window->kind != PC_PCI_BUS) { continue; }
        if (window->address < base_bus || window->address > UINT8_MAX || !window->size ||
            window->size - 1 > UINT8_MAX - window->address || window->cpu_address != window->address) {
            return "PCI root bus resources disagree with _BBN";
        }
        unsigned last = window->address + window->size - 1;
        if (last > end_bus) { end_bus = last; }
        for (unsigned bus = window->address; bus <= last; ++bus) {
            if (buses[bus]) { return "Overlapping PCI root bus resources"; }
            buses[bus] = 1;
        }
    }
    struct PcAcpiConfig pending = {.segment = segment, .start_bus = base_bus, .end_bus = end_bus};
    for (unsigned bus = base_bus; bus <= end_bus; ++bus) {
        if (!buses[bus]) { return "Missing or discontinuous PCI root bus resources"; }
        unsigned found = 0;
        for (uint32_t i = 0; i < mcfg->count; ++i) {
            struct PcAcpiConfig allocation;
            if (!pcAcpiConfig(mcfg, i, &allocation)) { return "Invalid PCI MCFG allocation"; }
            if (allocation.segment != segment || bus < allocation.start_bus || bus > allocation.end_bus) { continue; }
            if (++found != 1 || !allocation.address ||
                (pending.address && pending.address != allocation.address)) {
                return "PCI root does not have one continuous ECAM window";
            }
            pending.address = allocation.address;
        }
        if (!found) { return "PCI root bus has no MCFG coverage"; }
    }
    *result = pending;
    return NULL;
}
