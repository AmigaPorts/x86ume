/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/boot_info.h"
#include "emu68/pc/acpi.h"

#include "devicetree.h"
#include "support.h"

// Protocol offsets are taken from the Multiboot v1 specification. No boot
// loader headers or implementation code are used here.
static uint32_t read32(const uint8_t* data)
{
    return data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static uint64_t read64(const uint8_t* data)
{
    return read32(data) | ((uint64_t)read32(data + 4) << 32);
}

static uint32_t readTreeWord(const uint8_t* data)
{
    return __builtin_bswap32(read32(data));
}

static uint64_t readTreeAddress(const uint8_t* data)
{
    return ((uint64_t)readTreeWord(data) << 32) | readTreeWord(data + 4);
}

static const uint8_t* physicalData(const struct PcBootInfo* info, uint64_t address, uint64_t size)
{
    if (address >= info->window_size || size > info->window_size - address) {
        return NULL;
    }
    return (const uint8_t*)(info->physical_window + address);
}

const char* pcReadBootInfo(uint32_t magic, uint32_t address, uintptr_t physical_window,
    uint64_t window_size, struct PcBootInfo* result)
{
    *result = (struct PcBootInfo) { .physical_window = physical_window, .window_size = window_size };
    if (magic != 0x2badb002) {
        return "Invalid Multiboot handoff";
    }
    const uint8_t* data = physicalData(result, address, 52);
    if (!data) {
        return "Multiboot information is outside the physical window";
    }
    uint32_t flags = read32(data);
    if (!(flags & (1u << 6))) {
        return "Multiboot memory map is required";
    }
    result->memory_map_size = read32(data + 44);
    result->memory_map = read32(data + 48);
    const uint8_t* map = physicalData(result, result->memory_map, result->memory_map_size);
    if (!map || !result->memory_map_size) {
        return "Invalid Multiboot memory map";
    }
    for (uint32_t offset = 0; offset < result->memory_map_size;) {
        uint32_t remaining = result->memory_map_size - offset;
        if (remaining < 4) {
            return "Truncated Multiboot memory entry";
        }
        uint32_t size = read32(map + offset);
        if (size < 20 || size > remaining - 4) {
            return "Invalid Multiboot memory entry size";
        }
        uint64_t base = read64(map + offset + 4);
        uint64_t length = read64(map + offset + 12);
        if (length > UINT64_MAX - base) {
            return "Multiboot memory range overflows";
        }
        offset += size + 4;
    }
    if (flags & (1u << 2)) {
        uint32_t location = read32(data + 16);
        const uint8_t* command = physicalData(result, location, 1);
        if (!command) {
            return "Invalid Multiboot command line";
        }
        uint64_t available = window_size - location;
        uint32_t size = 0;
        while (size < available && size < UINT32_MAX && command[size]) {
            ++size;
        }
        if (size == available || size == UINT32_MAX) {
            return "Unterminated Multiboot command line";
        }
        result->command_line = (const char*)command;
        result->command_line_size = size + 1;
    }
    if (flags & (1u << 3)) {
        result->module_count = read32(data + 20);
        result->modules = read32(data + 24);
        const uint8_t* modules = physicalData(result, result->modules, (uint64_t)result->module_count * 16);
        if (result->module_count && !modules) {
            return "Invalid Multiboot module list";
        }
        for (uint32_t i = 0; i < result->module_count; ++i) {
            uint32_t start = read32(modules + (uint64_t)i * 16);
            uint32_t end = read32(modules + (uint64_t)i * 16 + 4);
            if (end <= start || !physicalData(result, start, end - start)) {
                return "Invalid Multiboot module range";
            }
            const uint8_t* module = physicalData(result, start, end - start);
            if (end - start >= 4 && readTreeWord(module) == FDT_MAGIC) {
                if (result->device_tree) {
                    return "Only one compiled device tree may be supplied";
                }
                result->device_tree = module;
                result->device_tree_size = end - start;
            } else if (!result->image_end) {
                result->image_start = start;
                result->image_end = end;
            }
            uint32_t command_address = read32(modules + (uint64_t)i * 16 + 8);
            if (command_address) {
                const uint8_t* command = physicalData(result, command_address, 1);
                if (!command) { return "Invalid Multiboot module command line"; }
                uint64_t length = 0;
                while (length < window_size - command_address && command[length]) { ++length; }
                if (length == window_size - command_address || length >= UINT32_MAX) {
                    return "Unterminated Multiboot module command line";
                }
            }
            for (uint32_t j = 0; j < i; ++j) {
                uint32_t previous_start = read32(modules + (uint64_t)j * 16);
                uint32_t previous_end = read32(modules + (uint64_t)j * 16 + 4);
                if (start < previous_end && previous_start < end) { return "Overlapping Multiboot modules"; }
            }
        }
    }
    if (flags & (1u << 12)) {
        data = physicalData(result, address, 116);
        if (!data) {
            return "Truncated Multiboot framebuffer information";
        }
        // Text mode has no usable pixel buffer; the native VGA driver can
        // still select a mode. A graphics handoff must match the original
        // RGB565 interface, including byte pitch and component positions.
        if (data[109] != 2) {
            uint64_t base = read64(data + 88);
            uint32_t pitch = read32(data + 96);
            uint32_t width = read32(data + 100);
            uint32_t height = read32(data + 104);
            const uint8_t* colors = data + 110;
            // The published byte layout places color_info at 110. GRUB's
            // Multiboot v1 ABI aligns that union to 112; accept its two zero
            // padding bytes too, while still requiring the exact RGB565 masks.
            if (!colors[0] && !colors[1]) {
                data = physicalData(result, address, 118);
                if (!data) {
                    return "Truncated Multiboot framebuffer color information";
                }
                colors = data + 112;
            }
            if (data[109] != 1 || data[108] != 16 ||
                colors[0] != 11 || colors[1] != 5 || colors[2] != 5 ||
                colors[3] != 6 || colors[4] != 0 || colors[5] != 5) {
                return "Boot framebuffer requires RGB565 (16-bit) graphics";
            }
            if (!base || (base & 1) || !width || width > UINT16_MAX || !height || height > UINT16_MAX ||
                (pitch & 1) || pitch < 2u * width || base >= UINT64_C(0x100000000) ||
                (uint64_t)pitch * height > UINT64_C(0x100000000) - base) {
                return "Invalid boot framebuffer dimensions or address";
            }
            result->framebuffer = (struct PcFramebuffer) { base, pitch, { width, height } };
        }
    }
    return NULL;
}

struct TreeWriter {
    uint8_t* data;
    uint32_t offset;
    uint32_t capacity;
    int failed;
};

struct BootTree {
    const uint8_t* data;
    uint32_t structure;
    uint32_t structure_end;
    uint32_t strings;
    uint32_t strings_size;
    uint32_t reservations;
    uint32_t reservations_size;
    uint32_t address_cells;
    uint32_t size_cells;
    uint32_t module_address_cells;
    uint32_t module_size_cells;
    int model;
    int compatible;
};

struct TreeToken {
    uint32_t type;
    uint32_t next;
    uint32_t name_offset;
    uint32_t size;
    const char* name;
    const uint8_t* value;
};

static uint32_t boundedStringSize(const uint8_t* data, uint32_t capacity)
{
    for (uint32_t i = 0; i < capacity; ++i) {
        if (!data[i]) {
            return i + 1;
        }
    }
    return 0;
}

static int nodeIs(const char* name, const char* base)
{
    while (*base && *name == *base) {
        ++name;
        ++base;
    }
    return !*base && (!*name || *name == '@');
}

static int treeToken(const struct BootTree* tree, uint32_t offset, struct TreeToken* token)
{
    if (offset > tree->structure_end || tree->structure_end - offset < 4) {
        return 0;
    }
    *token = (struct TreeToken) { .type = readTreeWord(tree->data + offset) };
    offset += 4;
    switch (token->type) {
        case FDT_BEGIN_NODE:
            token->name = (const char*)tree->data + offset;
            token->size = boundedStringSize(tree->data + offset, tree->structure_end - offset);
            if (!token->size) {
                return 0;
            }
            break;
        case FDT_PROP:
            if (tree->structure_end - offset < 8) {
                return 0;
            }
            token->size = readTreeWord(tree->data + offset);
            token->name_offset = readTreeWord(tree->data + offset + 4);
            if (token->name_offset >= tree->strings_size ||
                !boundedStringSize(tree->data + tree->strings + token->name_offset,
                    tree->strings_size - token->name_offset)) {
                return 0;
            }
            token->name = (const char*)tree->data + tree->strings + token->name_offset;
            offset += 8;
            token->value = tree->data + offset;
            break;
        case FDT_END_NODE:
        case FDT_NOP:
        case FDT_END:
            break;
        default:
            return 0;
    }
    uint64_t padded_size = ((uint64_t)token->size + 3) & ~UINT64_C(3);
    if (padded_size > tree->structure_end - offset) {
        return 0;
    }
    token->next = offset + padded_size;
    return 1;
}

static const char* readBootTree(const struct PcBootInfo* info, struct BootTree* tree)
{
    *tree = (struct BootTree) { .data = info->device_tree, .address_cells = 2, .size_cells = 2 };
    if (!tree->data) {
        return NULL;
    }
    tree->size_cells = 1; // Device Tree's default when the supplied root omits it.
    const uint8_t* data = tree->data;
    if (info->device_tree_size < 36) {
        return "Truncated device tree header";
    }
    uint32_t size = readTreeWord(data + 4);
    uint32_t version = readTreeWord(data + 20);
    uint32_t header_size = version == 16 ? 36 : 40;
    if (size > info->device_tree_size || size < header_size || version < 16 || readTreeWord(data + 24) > 17) {
        return "Invalid device tree size or version";
    }
    tree->structure = readTreeWord(data + 8);
    tree->strings = readTreeWord(data + 12);
    tree->reservations = readTreeWord(data + 16);
    tree->strings_size = readTreeWord(data + 32);
    if (tree->reservations < header_size || (tree->reservations & 7) ||
        tree->structure < tree->reservations || (tree->structure & 3) ||
        tree->strings < tree->structure || tree->strings > size || tree->strings_size > size - tree->strings) {
        return "Invalid device tree block offsets";
    }
    uint32_t structure_size = version == 16 ? tree->strings - tree->structure : readTreeWord(data + 36);
    if (structure_size > tree->strings - tree->structure) {
        return "Invalid device tree structure size";
    }
    tree->structure_end = tree->structure + structure_size;
    uint32_t offset = tree->reservations;
    for (;;) {
        if (tree->structure - offset < 16) {
            return "Unterminated device tree reservation map";
        }
        uint64_t address = readTreeAddress(data + offset);
        uint64_t length = readTreeAddress(data + offset + 8);
        if (!address && !length) {
            break;
        }
        if (length > UINT64_MAX - address) {
            return "Device tree reservation overflows";
        }
        offset += 16;
    }
    tree->reservations_size = offset - tree->reservations;

    unsigned depth = 0, roots = 0, memory_nodes = 0, chosen_nodes = 0;
    int properties_allowed = 0, memory_node = 0, chosen_node = 0;
    for (offset = tree->structure; offset < tree->structure_end;) {
        struct TreeToken token;
        if (!treeToken(tree, offset, &token)) {
            return "Invalid device tree token";
        }
        if (token.type == FDT_BEGIN_NODE) {
            if (!depth && (++roots != 1 || *token.name)) {
                return "Invalid device tree root";
            }
            if (depth == 1) {
                memory_node = nodeIs(token.name, "memory");
                memory_nodes += memory_node;
                chosen_node = nodeIs(token.name, "chosen");
                chosen_nodes += chosen_node;
                if (memory_nodes > 1 || chosen_nodes > 1) {
                    return "Duplicate PC memory or chosen node";
                }
                if (nodeIs(token.name, "fragment") || !strcmp(token.name, "__fixups__") ||
                    !strcmp(token.name, "__local_fixups__")) {
                    return "Apply overlays to the configuration tree before booting";
                }
            }
            ++depth;
            properties_allowed = 1;
        } else if (token.type == FDT_PROP) {
            if (!depth || !properties_allowed) {
                return "Device tree property outside a node's property list";
            }
            if ((depth == 1 || (depth == 2 && memory_node)) &&
                (!strcmp(token.name, "#address-cells") || !strcmp(token.name, "#size-cells"))) {
                if (token.size != 4 || readTreeWord(token.value) < 1 || readTreeWord(token.value) > 2) {
                    return "PC device tree addresses and sizes require one or two cells";
                }
                uint32_t* cells = !strcmp(token.name, "#address-cells") ? &tree->address_cells : &tree->size_cells;
                if (depth == 1) {
                    *cells = readTreeWord(token.value);
                } else if (*cells != readTreeWord(token.value)) {
                    return "PC memory node cell counts must match its root";
                }
            }
            if (depth == 2 && chosen_node &&
                (!strcmp(token.name, "#address-cells") || !strcmp(token.name, "#size-cells"))) {
                if (token.size != 4 || readTreeWord(token.value) < 1 || readTreeWord(token.value) > 2) {
                    return "PC boot module addresses and sizes require one or two cells";
                }
                uint32_t* cells = !strcmp(token.name, "#address-cells") ?
                    &tree->module_address_cells : &tree->module_size_cells;
                *cells = readTreeWord(token.value);
            }
            if (depth == 1) {
                tree->model |= !strcmp(token.name, "model");
                tree->compatible |= !strcmp(token.name, "compatible");
            }
        } else if (token.type == FDT_END_NODE) {
            if (!depth) {
                return "Unbalanced device tree nodes";
            }
            --depth;
            properties_allowed = 0;
        } else if (token.type == FDT_END) {
            if (depth || roots != 1 || (version != 16 && token.next != tree->structure_end)) {
                return "Invalid device tree end";
            }
            tree->structure_end = token.next;
            return NULL;
        }
        offset = token.next;
    }
    return "Device tree has no end token";
}

static const char property_names[] =
    "#address-cells\0#size-cells\0model\0compatible\0device_type\0reg\0"
    "bootargs\0linux,initrd-start\0linux,initrd-end\0emu68,multiboot-memory-map\0";

static void appendData(struct TreeWriter* writer, const void* data, uint32_t size)
{
    if (writer->failed || size > writer->capacity - writer->offset) {
        writer->failed = 1;
        return;
    }
    if (size && writer->data) {
        memcpy(writer->data + writer->offset, data, size);
    }
    writer->offset += size;
}

static void appendWord(struct TreeWriter* writer, uint32_t value)
{
    value = BE32(value);
    appendData(writer, &value, sizeof(value));
}

static void alignStructure(struct TreeWriter* writer)
{
    const uint32_t zero = 0;
    appendData(writer, &zero, (0u - writer->offset) & 3);
}

static void beginNode(struct TreeWriter* writer, const char* name)
{
    appendWord(writer, FDT_BEGIN_NODE);
    appendData(writer, name, strlen(name) + 1);
    alignStructure(writer);
}

static void propertyHeader(struct TreeWriter* writer, const char* name, uint32_t size)
{
    uint32_t offset = 0;
    while (offset < sizeof(property_names) && strcmp(property_names + offset, name)) {
        offset += strlen(property_names + offset) + 1;
    }
    appendWord(writer, FDT_PROP);
    appendWord(writer, size);
    appendWord(writer, offset);
}

static void property(struct TreeWriter* writer, const char* name, const void* data, uint32_t size)
{
    propertyHeader(writer, name, size);
    appendData(writer, data, size);
    alignStructure(writer);
}

static void propertyWord(struct TreeWriter* writer, const char* name, uint32_t value)
{
    value = BE32(value);
    property(writer, name, &value, sizeof(value));
}

static int memoryRange(struct TreeWriter* writer, const struct BootTree* tree,
    uint64_t start, uint64_t end, uint32_t* count)
{
    const uint64_t page_mask = 0x1fffff;
    // Keep firmware's low-memory area and all partial kernel pages outside the
    // RAM supplied to the original 2-MiB reservation/relocation machinery.
    if (start < 0x100000) {
        start = 0x100000;
    }
    if (start > UINT64_MAX - page_mask) {
        return 1;
    }
    start = (start + page_mask) & ~page_mask;
    end &= ~page_mask;
    if (start < end) {
        if ((tree->address_cells == 1 && start > UINT32_MAX) ||
            (tree->size_cells == 1 && end - start > UINT32_MAX)) {
            return 0;
        }
        if (writer) {
            if (tree->address_cells == 2) {
                appendWord(writer, start >> 32);
            }
            appendWord(writer, start);
            if (tree->size_cells == 2) {
                appendWord(writer, (end - start) >> 32);
            }
            appendWord(writer, end - start);
        }
        ++*count;
    }
    return 1;
}

// Include both ends even for an empty range, without treating it as occupied.
static int rangeBoundary(uint64_t position, uint64_t start, uint64_t end, uint64_t* next)
{
    if (start > position && start < *next) {
        *next = start;
    }
    if (end > position && end < *next) {
        *next = end;
    }
    return start <= position && position < end;
}

// pcReadBootInfo validated the complete variable-length map. Require explicit
// coverage by the requested type, including every overlapping descriptor.
static int firmwareBoundary(const struct PcBootInfo* info, uint32_t required,
    uint64_t position, uint64_t* next, int allow_hole)
{
    const uint8_t* map = physicalData(info, info->memory_map, info->memory_map_size);
    int covered = 0, conflict = 0;

    for (uint32_t offset = 0; offset < info->memory_map_size;) {
        uint64_t base = read64(map + offset + 4);
        uint64_t end = base + read64(map + offset + 12);
        uint32_t type = read32(map + offset + 20);
        if (rangeBoundary(position, base, end, next)) {
            covered |= type == required;
            conflict |= type != required;
        }
        offset += read32(map + offset) + 4;
    }
    return (covered || allow_hole) && !conflict;
}

struct BootReservation {
    const struct PcBootInfo* info;
    const struct PcAcpi* acpi;
    uint64_t kernel_start, kernel_end;
};

static const char* checkBootRange(const struct BootReservation* boot, uint64_t first,
    uint64_t last, int mmio)
{
    const struct PcBootInfo* info = boot->info;

    // The bootstrap heap and loader modules have fixed locations independent
    // of the RAM sweep. The device tree and secondary pages use type 1 only.
    if (boot->kernel_start <= last && first < boot->kernel_end) {
        return "Initial kernel reservation overlaps DMA reserved memory";
    }

    const uint8_t* modules = physicalData(info, info->modules, (uint64_t)info->module_count * 16);
    for (uint32_t i = 0; i < info->module_count; ++i) {
        const uint8_t* entry = modules + (uint64_t)i * 16;

        if (read32(entry) <= last && first < read32(entry + 4)) {
            return "Boot module overlaps DMA reserved memory";
        }
    }

    // The ACPI visitor validates the inclusive limit and excludes UINT64_MAX.
    while (first <= last) {
        uint64_t next = last + 1;

        if (!firmwareBoundary(info, 2, first, &next, mmio)) {
            return mmio ? "IOMMU registers overlap firmware memory" :
                "DMA memory is not reserved by firmware";
        }
        first = next;
    }

    return NULL;
}

struct DmaReservation {
    uint64_t first, last;
};

static const char* checkReservedRegisters(const void* context, uint64_t first, uint64_t last)
{
    const struct DmaReservation* memory = context;

    if (first <= memory->last && memory->first <= last) {
        return "IOMMU registers overlap DMA reserved memory";
    }

    return NULL;
}

static const char* checkBootReservation(const void* context, uint64_t first, uint64_t last)
{
    const struct BootReservation* boot = context;
    const char* error = checkBootRange(boot, first, last, 0);

    if (error) {
        return error;
    }

    // Firmware type 2 can describe either RAM or MMIO. Check each reserved
    // memory range against all register windows, regardless of record order.
    const struct DmaReservation memory = {first, last};
    return pcVisitAcpiDmaRanges(boot->acpi, NULL, checkReservedRegisters, &memory);
}

static const char* checkBootRegisters(const void* context, uint64_t first, uint64_t last)
{
    return checkBootRange(context, first, last, 1);
}

const char* pcCheckBootDmaReservations(const struct PcBootInfo* info, uint64_t kernel_start, uint64_t kernel_size)
{
    if (!kernel_size || kernel_size > UINT64_MAX - kernel_start) {
        return "Invalid initial kernel reservation";
    }

    struct PcAcpi acpi;
    const char* error = pcReadAcpi(info->physical_window, info->window_size, 0, &acpi);
    if (error) {
        return error;
    }

    const struct BootReservation boot = {info, &acpi, kernel_start, kernel_start + kernel_size};
    return pcVisitAcpiDmaRanges(&acpi, checkBootReservation, checkBootRegisters, &boot);
}

static int memoryBoundary(const struct PcBootInfo* info, const struct BootTree* tree,
    uint64_t position, uint64_t* next)
{
    int available = firmwareBoundary(info, 1, position, next, 0);
    int reserved = 0;

    // A supplied tree can reserve platform data not listed separately by
    // firmware. Keep it out of RAM before the original allocator runs.
    for (uint32_t offset = 0; offset < tree->reservations_size; offset += 16) {
        const uint8_t* entry = tree->data + tree->reservations + offset;
        uint64_t base = readTreeAddress(entry);
        uint64_t end = base + readTreeAddress(entry + 8);
        reserved |= rangeBoundary(position, base, end, next);
    }
    reserved |= rangeBoundary(position, info->framebuffer.address,
        info->framebuffer.address + (uint64_t)info->framebuffer.pitch * info->framebuffer.dimensions.height, next);
    return available && !reserved;
}

static uint32_t memoryRanges(const struct PcBootInfo* info, const struct BootTree* tree, struct TreeWriter* writer)
{
    uint64_t position = 0, start = 0;
    int in_memory = 0;
    uint32_t count = 0;
    // Sweep firmware range boundaries. This preserves holes, subtracts reserved
    // overlaps, merges adjacent available spans and orders the resulting banks,
    // without requiring an allocator before boot() initializes TLSF.
    for (;;) {
        uint64_t next = UINT64_MAX;
        int usable = memoryBoundary(info, tree, position, &next);
        if (in_memory && !usable) {
            if (!memoryRange(writer, tree, start, position, &count)) {
                return UINT32_MAX;
            }
        } else if (!in_memory && usable) {
            start = position;
        }
        in_memory = usable;
        if (next == UINT64_MAX) {
            if (in_memory && !memoryRange(writer, tree, start, next, &count)) {
                return UINT32_MAX;
            }
            return count;
        }
        position = next;
    }
}

static int hasBootModules(const struct PcBootInfo* info)
{
    return info->module_count > (unsigned)(info->image_end != 0) + (unsigned)(info->device_tree != NULL);
}

enum BootNode { ROOT_NODE, MEMORY_NODE, CHOSEN_NODE, OTHER_NODE };

static void bootProperties(struct TreeWriter* writer, const struct PcBootInfo* info,
    const struct BootTree* tree, uint32_t ranges, enum BootNode node)
{
    if (node == ROOT_NODE) {
        propertyWord(writer, "#address-cells", tree->address_cells);
        propertyWord(writer, "#size-cells", tree->size_cells);
        if (!tree->model) {
            property(writer, "model", "Standalone PC", sizeof("Standalone PC"));
        }
        if (!tree->compatible) {
            property(writer, "compatible", "emu68,pc", sizeof("emu68,pc"));
        }
    } else if (node == MEMORY_NODE) {
        property(writer, "device_type", "memory", sizeof("memory"));
        propertyHeader(writer, "reg", ranges * 4 * (tree->address_cells + tree->size_cells));
        memoryRanges(info, tree, writer);
    } else if (node == CHOSEN_NODE) {
        if (hasBootModules(info)) {
            propertyWord(writer, "#address-cells", tree->module_address_cells ? tree->module_address_cells : tree->address_cells);
            propertyWord(writer, "#size-cells", tree->module_size_cells ? tree->module_size_cells : tree->size_cells);
        }
        // Retain the validated loader description before its storage is reused.
        // /memory/reg serves the original allocator and intentionally excludes
        // firmware/NVS/reserved ranges. Preserve the complete handoff separately,
        // including variable-sized records and uninterpreted extension bytes.
        property(writer, "emu68,multiboot-memory-map",
            physicalData(info, info->memory_map, info->memory_map_size), info->memory_map_size);
        if (info->command_line) {
            property(writer, "bootargs", info->command_line, info->command_line_size);
        }
        if (info->image_end) {
            // Keep the original startup's 32-bit initrd property representation.
            propertyWord(writer, "linux,initrd-start", info->image_start);
            propertyWord(writer, "linux,initrd-end", info->image_end);
        }
    }
}

// Additional files are ordinary boot modules, independent of their contents.
// The first non-DTB module remains the standalone executable.
static void bootModules(struct TreeWriter* writer, const struct PcBootInfo* info, const struct BootTree* tree)
{
    unsigned ac = tree->module_address_cells ? tree->module_address_cells : tree->address_cells;
    unsigned sc = tree->module_size_cells ? tree->module_size_cells : tree->size_cells;
    const uint8_t* modules = physicalData(info, info->modules, (uint64_t)info->module_count * 16);
    for (uint32_t i = 0; i < info->module_count; ++i) {
        const uint8_t* entry = modules + (uint64_t)i * 16;
        uint32_t start = read32(entry), end = read32(entry + 4);
        const void* data = physicalData(info, start, end - start);
        if (start == info->image_start || data == info->device_tree) { continue; }
        char name[] = "module@00000000";
        for (unsigned n = 0; n < 8; ++n) { name[7 + n] = "0123456789abcdef"[(start >> (28 - 4 * n)) & 15]; }
        beginNode(writer, name);
        property(writer, "compatible", "multiboot,module", sizeof("multiboot,module"));
        propertyHeader(writer, "reg", 4 * (ac + sc));
        if (ac == 2) { appendWord(writer, 0); }
        appendWord(writer, start);
        if (sc == 2) { appendWord(writer, 0); }
        appendWord(writer, end - start);
        uint32_t command_address = read32(entry + 8);
        if (command_address) {
            const char* command = (const char*)physicalData(info, command_address, 1);
            property(writer, "bootargs", command, strlen(command) + 1);
        }
        appendWord(writer, FDT_END_NODE);
    }
}

static int replacedProperty(enum BootNode node, const char* name, const struct PcBootInfo* info)
{
    if (node == ROOT_NODE) {
        return !strcmp(name, "#address-cells") || !strcmp(name, "#size-cells");
    }
    if (node == MEMORY_NODE) {
        return !strcmp(name, "reg") || !strcmp(name, "device_type");
    }
    if (node == CHOSEN_NODE) {
        return (hasBootModules(info) && (!strcmp(name, "#address-cells") || !strcmp(name, "#size-cells"))) ||
            !strcmp(name, "emu68,multiboot-memory-map") ||
            !strcmp(name, "linux,initrd-start") || !strcmp(name, "linux,initrd-end") ||
            (info->command_line && !strcmp(name, "bootargs"));
    }
    return 0;
}

static void missingBootNodes(struct TreeWriter* writer, const struct PcBootInfo* info,
    const struct BootTree* tree, uint32_t ranges, int memory, int chosen)
{
    if (!memory) {
        beginNode(writer, "memory");
        bootProperties(writer, info, tree, ranges, MEMORY_NODE);
        appendWord(writer, FDT_END_NODE);
    }
    if (!chosen) {
        beginNode(writer, "chosen");
        bootProperties(writer, info, tree, ranges, CHOSEN_NODE);
        bootModules(writer, info, tree);
        appendWord(writer, FDT_END_NODE);
    }
}

static void copyBootTree(struct TreeWriter* writer, const struct PcBootInfo* info,
    const struct BootTree* tree, uint32_t ranges)
{
    if (!tree->data) {
        beginNode(writer, "");
        bootProperties(writer, info, tree, ranges, ROOT_NODE);
        missingBootNodes(writer, info, tree, ranges, 0, 0);
        appendWord(writer, FDT_END_NODE);
        appendWord(writer, FDT_END);
        return;
    }
    unsigned depth = 0;
    enum BootNode child = OTHER_NODE;
    int memory = 0, chosen = 0;
    for (uint32_t offset = tree->structure; offset < tree->structure_end;) {
        struct TreeToken token;
        // The complete source was validated before writing any output.
        if (!treeToken(tree, offset, &token)) {
            writer->failed = 1;
            return;
        }
        if (token.type == FDT_BEGIN_NODE) {
            if (depth == 1) {
                child = OTHER_NODE;
                if (nodeIs(token.name, "memory")) {
                    child = MEMORY_NODE;
                    memory = 1;
                } else if (nodeIs(token.name, "chosen")) {
                    child = CHOSEN_NODE;
                    chosen = 1;
                }
            }
            beginNode(writer, token.name);
            ++depth;
            bootProperties(writer, info, tree, ranges, depth == 1 ? ROOT_NODE : depth == 2 ? child : OTHER_NODE);
        } else if (token.type == FDT_PROP) {
            enum BootNode node = depth == 1 ? ROOT_NODE : depth == 2 ? child : OTHER_NODE;
            if (!replacedProperty(node, token.name, info)) {
                appendWord(writer, FDT_PROP);
                appendWord(writer, token.size);
                appendWord(writer, sizeof(property_names) + token.name_offset);
                appendData(writer, token.value, token.size);
                alignStructure(writer);
            }
        } else {
            if (token.type == FDT_END_NODE) {
                if (depth == 2 && child == CHOSEN_NODE) { bootModules(writer, info, tree); }
                if (depth == 1) {
                    missingBootNodes(writer, info, tree, ranges, memory, chosen);
                }
                --depth;
            }
            appendWord(writer, token.type);
        }
        offset = token.next;
    }
}

static void imageReservation(struct TreeWriter* writer, uint32_t start, uint32_t end, const struct BootTree* tree)
{
    // Supplied reservations are retained. Add only image spans not already
    // covered, so the output reservation entries do not overlap one another.
    uint64_t position = start;
    while (position < end) {
        uint64_t covered_end = position, next = end;
        for (uint32_t offset = 0; offset < tree->reservations_size; offset += 16) {
            const uint8_t* entry = tree->data + tree->reservations + offset;
            uint64_t start = readTreeAddress(entry);
            uint64_t end = start + readTreeAddress(entry + 8);
            if (start <= position && end > covered_end) {
                covered_end = end;
            }
            if (start > position && start < next) {
                next = start;
            }
        }
        if (covered_end > position) {
            position = covered_end;
        } else {
            appendWord(writer, 0);
            appendWord(writer, position);
            appendWord(writer, 0);
            appendWord(writer, next - position);
            position = next;
        }
    }
}

static const char* buildDeviceTree(const struct PcBootInfo* info, void* buffer, uint32_t capacity, uint32_t* size)
{
    struct fdt_header* header = buffer;
    if (header) {
        *header = (struct fdt_header) { 0 };
    }
    struct BootTree tree;
    const char* error = readBootTree(info, &tree);
    if (error) {
        return error;
    }
    if (tree.strings_size > UINT32_MAX - sizeof(property_names)) {
        return "Device tree strings are too large";
    }
    uint32_t ranges = memoryRanges(info, &tree, NULL);
    if (ranges == UINT32_MAX) {
        return "PC memory ranges do not fit the supplied tree's cell counts";
    }
    if (!ranges || ranges > UINT32_MAX / 16) {
        return "No usable PC memory ranges";
    }
    struct TreeWriter writer = { buffer, sizeof(*header), capacity, 0 };
    if (tree.data) {
        appendData(&writer, tree.data + tree.reservations, tree.reservations_size);
    }
    const uint8_t* modules = physicalData(info, info->modules, (uint64_t)info->module_count * 16);
    for (uint32_t i = 0; i < info->module_count; ++i) {
        const uint8_t* entry = modules + (uint64_t)i * 16;
        uint32_t start = read32(entry), end = read32(entry + 4);
        if (physicalData(info, start, end - start) != info->device_tree) {
            imageReservation(&writer, start, end, &tree);
        }
    }
    const uint64_t terminator[2] = { 0, 0 };
    appendData(&writer, terminator, sizeof(terminator));
    uint32_t structure = writer.offset;
    copyBootTree(&writer, info, &tree, ranges);
    uint32_t strings = writer.offset;
    appendData(&writer, property_names, sizeof(property_names));
    if (tree.data) {
        appendData(&writer, tree.data + tree.strings, tree.strings_size);
    }
    alignStructure(&writer); // dt_parse copies whole words.
    if (writer.failed) {
        return "Device tree buffer is too small";
    }
    *size = writer.offset;
    if (header) {
        *header = (struct fdt_header) {
            .magic = BE32(FDT_MAGIC), .totalsize = BE32(writer.offset),
            .off_dt_struct = BE32(structure), .off_dt_strings = BE32(strings),
            .off_mem_rsvmap = BE32(sizeof(*header)), .version = BE32(17), .last_comp_version = BE32(16),
            .boot_cpuid_phys = tree.data ? BE32(readTreeWord(tree.data + 28)) : 0,
            .size_dt_strings = BE32(sizeof(property_names) + tree.strings_size), .size_dt_struct = BE32(strings - structure)
        };
    }
    return NULL;
}

const char* pcBuildDeviceTree(const struct PcBootInfo* info, void* buffer, uint32_t capacity)
{
    if (!buffer || ((uintptr_t)buffer & 7) || capacity < sizeof(struct fdt_header)) {
        return "Device tree buffer is too small or misaligned";
    }
    uint32_t size;
    return buildDeviceTree(info, buffer, capacity, &size);
}

// Search only the mapped interval. Keep source storage intact until the
// caller has copied the tree/image and completed the loader handoff.
static uint64_t findBootMemory(const struct PcBootInfo* info, const struct BootTree* tree,
    uint64_t kernel_start, uint64_t kernel_end, uint64_t first, uint64_t last,
    uint64_t alignment_mask, uint32_t size)
{
    uint64_t position = first, start = position;
    int in_memory = 0;
    while (position < last) {
        uint64_t next = last;
        int available = memoryBoundary(info, tree, position, &next);
        int occupied = rangeBoundary(position, kernel_start, kernel_end, &next);
        occupied |= rangeBoundary(position, info->memory_map,
            (uint64_t)info->memory_map + info->memory_map_size, &next);
        occupied |= rangeBoundary(position, info->modules,
            (uint64_t)info->modules + (uint64_t)info->module_count * 16, &next);
        const uint8_t* modules = physicalData(info, info->modules, (uint64_t)info->module_count * 16);
        for (uint32_t i = 0; i < info->module_count; ++i) {
            const uint8_t* entry = modules + (uint64_t)i * 16;
            occupied |= rangeBoundary(position, read32(entry), read32(entry + 4), &next);
            uint32_t address = read32(entry + 8);
            if (address) {
                const char* command = (const char*)physicalData(info, address, 1);
                occupied |= rangeBoundary(position, address, (uint64_t)address + strlen(command) + 1, &next);
            }
        }
        if (info->command_line) {
            uint64_t address = (uintptr_t)info->command_line - info->physical_window;
            occupied |= rangeBoundary(position, address, address + info->command_line_size, &next);
        }
        if (info->device_tree) {
            uint64_t address = (uintptr_t)info->device_tree - info->physical_window;
            occupied |= rangeBoundary(position, address, address + info->device_tree_size, &next);
        }
        int usable = available && !occupied;
        if (usable && !in_memory) {
            start = position;
        }
        in_memory = usable;
        if (usable && start <= UINT64_MAX - alignment_mask) {
            uint64_t aligned = (start + alignment_mask) & ~alignment_mask;
            if (aligned <= next && size <= next - aligned) {
                return aligned;
            }
        }
        position = next;
    }
    return 0;
}

// dt_parse relocates the FDT before startup copies the Multiboot modules.
static uint32_t module_reservations_offset;

void pcReleaseBootModules(void* fdt)
{
    if (module_reservations_offset) {
        struct fdt_reserve_entry* end = (void*)((uint8_t*)fdt + module_reservations_offset);
        *end = (struct fdt_reserve_entry){ 0 };
        module_reservations_offset = 0;
    }
}

const char* pcPrepareDeviceTree(const struct PcBootInfo* info, uint64_t kernel_start,
    uint64_t kernel_size, void** result)
{
    *result = NULL;
    if (!kernel_size || kernel_size > UINT64_MAX - kernel_start) {
        return "Invalid initial kernel reservation";
    }
    uint64_t kernel_end = kernel_start + kernel_size;
    uint64_t framebuffer_end = info->framebuffer.address +
        (uint64_t)info->framebuffer.pitch * info->framebuffer.dimensions.height;
    if (info->framebuffer.address && info->framebuffer.address < kernel_end && kernel_start < framebuffer_end) {
        return "Boot framebuffer overlaps the initial kernel reservation";
    }
    const uint8_t* modules = physicalData(info, info->modules, (uint64_t)info->module_count * 16);
    for (uint32_t i = 0; i < info->module_count; ++i) {
        const uint8_t* entry = modules + (uint64_t)i * 16;
        uint32_t start = read32(entry), end = read32(entry + 4);
        if (physicalData(info, start, end - start) != info->device_tree &&
            start < kernel_end && kernel_start < end) {
            return "Boot module overlaps the initial kernel reservation";
        }
    }
    // Measure with the same writer, including copied configuration, reservations
    // and padding. No heap or fixed-size tree buffer is needed before boot().
    uint32_t size;
    const char* error = buildDeviceTree(info, NULL, UINT32_MAX, &size);
    if (error) {
        return error;
    }
    struct BootTree tree;
    error = readBootTree(info, &tree);
    if (error) {
        return error;
    }
    uint64_t address = findBootMemory(info, &tree, kernel_start, kernel_end,
        0x100000, info->window_size, 7, size);
    if (address) {
        void* buffer = (void*)(info->physical_window + address);
        error = pcBuildDeviceTree(info, buffer, size);
        if (!error) {
            // Firmware reservations precede the temporary loader reservations.
            module_reservations_offset = sizeof(struct fdt_header) + tree.reservations_size;
            *result = buffer;
        }
        return error;
    }
    return "No mapped RAM for the initial device tree";
}

const char* pcFindSecondaryMemory(const struct PcBootInfo* info, uint64_t kernel_start,
    uint64_t kernel_size, uintptr_t* result)
{
    *result = 0;
    if (!kernel_size || kernel_size > UINT64_MAX - kernel_start) {
        return "Invalid initial kernel reservation";
    }
    struct BootTree tree;
    const char* error = readBootTree(info, &tree);
    if (error) {
        return error;
    }
    uint64_t limit = info->window_size < 0x100000 ? info->window_size : 0x100000;
    // The first page contains the firmware interrupt vectors and BIOS data.
    // The next free pair holds the SIPI entry and a 32-bit-addressable CR3
    // copy; the secondary can then switch to a shared root above 4 GiB.
    *result = findBootMemory(info, &tree, kernel_start, kernel_start + kernel_size,
        4096, limit, 4095, 8192);
    return *result ? NULL : "No mapped low RAM for secondary CPU startup";
}
