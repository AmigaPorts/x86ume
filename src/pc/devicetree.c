/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/devicetree.h"
#include "emu68/pc/pci_routing.h"
#include "emu68/pc/io_apic.h"

#include "devicetree.h"
#include "support.h"
#include "tlsf.h"

static const char local_compatible[] = "intel,ce4100-lapic";
static const char io_compatible[] = "intel,ce4100-ioapic";

static int matches(const of_property_t* property, const char* expected)
{
    if (!property || !property->op_value) { return 0; }
    const char* data = property->op_value;
    uint32_t offset = 0;
    while (offset < property->op_length) {
        uint32_t size = 0;
        while (size < property->op_length - offset && data[offset + size]) { ++size; }
        if (size == property->op_length - offset) { return 0; }
        if (!strcmp(data + offset, expected)) { return 1; }
        offset += size + 1;
    }
    return 0;
}

static int containsCompatible(of_node_t* node, const char* compatible)
{
    if (matches(dt_find_property(node, "compatible"), compatible)) { return 1; }
    for (of_node_t* child = node->on_children; child; child = child->on_next) {
        if (containsCompatible(child, compatible)) { return 1; }
    }
    return 0;
}

static const char* scanTree(of_node_t* node, uint32_t* last_phandle, int* supplied)
{
    of_property_t* compatible = dt_find_property(node, "compatible");
    if (matches(compatible, local_compatible) || matches(compatible, io_compatible)) { *supplied = 1; }
    const char* names[] = { "phandle", "linux,phandle" };
    uint32_t handle = 0;
    for (unsigned i = 0; i < 2; ++i) {
        of_property_t* property = dt_find_property(node, names[i]);
        if (!property) { continue; }
        if (!property->op_value || property->op_length != 4) { return "Invalid device-tree phandle"; }
        uint32_t value;
        memcpy(&value, property->op_value, sizeof(value));
        value = BE32(value);
        if (!value || value == UINT32_MAX || (handle && handle != value)) { return "Invalid device-tree phandle"; }
        handle = value;
        if (value > *last_phandle) { *last_phandle = value; }
    }
    for (of_node_t* child = node->on_children; child; child = child->on_next) {
        const char* error = scanTree(child, last_phandle, supplied);
        if (error) { return error; }
    }
    return NULL;
}

static unsigned cellCount(of_node_t* root, const char* name, unsigned fallback)
{
    of_property_t* property = dt_find_property(root, name);
    if (!property) { return fallback; }
    if (!property->op_value || property->op_length != 4) { return 0; }
    uint32_t value;
    memcpy(&value, property->op_value, sizeof(value));
    value = BE32(value);
    return value == 1 || value == 2 ? value : 0;
}

static void hardwareName(char* name, const char* prefix, uint64_t address)
{
    unsigned offset = strlen(prefix);
    memcpy(name, prefix, offset);
    int leading = 1;
    for (unsigned nibble = 16; nibble-- > 0;) {
        unsigned digit = (address >> (nibble * 4)) & 15;
        if (leading && !digit && nibble) { continue; }
        leading = 0;
        name[offset++] = "0123456789abcdef"[digit];
    }
    name[offset] = 0;
}

static of_node_t* namedChild(of_node_t* root, const char* name)
{
    for (of_node_t* node = root->on_children; node; node = node->on_next) {
        if (!strcmp(node->on_name, name)) { return node; }
    }
    return NULL;
}

static const char* addController(of_node_t* root, const char* compatible, uint64_t address, uint32_t size,
    unsigned address_cells, unsigned size_cells, uint32_t phandle)
{
    char name[38];
    hardwareName(name, "interrupt-controller@", address);
    of_node_t* node = dt_make_node(name);
    if (!node) { return "Cannot allocate interrupt-controller description"; }
    uint32_t reg[4], count = 0;
    if (address_cells == 2) { reg[count++] = BE32(address >> 32); }
    reg[count++] = BE32(address);
    if (size_cells == 2) { reg[count++] = 0; }
    reg[count++] = BE32(size);
    uint32_t cells = BE32(2), handle = BE32(phandle);
    dt_add_property(node, "compatible", compatible, strlen(compatible) + 1);
    dt_add_property(node, "reg", reg, count * sizeof(*reg));
    dt_add_property(node, "interrupt-controller", NULL, 0);
    uint32_t address_cells_value = 0;
    dt_add_property(node, "#address-cells", &address_cells_value, sizeof(address_cells_value));
    dt_add_property(node, "#interrupt-cells", &cells, sizeof(cells));
    dt_add_property(node, "phandle", &handle, sizeof(handle));
    dt_add_node(root, node);
    return NULL;
}

const char* pcDescribeInterrupts(const struct PcAcpiMadt* madt)
{
    of_node_t* root = dt_find_node("/");
    if (!root || !madt || !madt->table || !madt->local_apic_address) { return "Missing PC interrupt description"; }
    uint32_t last_phandle = 0;
    int supplied = 0;
    const char* error = scanTree(root, &last_phandle, &supplied);
    if (error || supplied) { return error; }
    unsigned ac = cellCount(root, "#address-cells", 2), sc = cellCount(root, "#size-cells", 1);
    if (!ac || !sc) { return "Unsupported root device-tree cell counts"; }
    if (madt->io_apic_count >= UINT32_MAX - 1 - last_phandle) { return "No free interrupt-controller phandles"; }
    of_node_t* platform = dt_find_node("/emu68");
    if (dt_find_property(platform, "ioapic-gsi-bases")) {
        return "I/O APIC numbering exists without controller descriptions";
    }
    if (madt->io_apic_count > UINT32_MAX / (2 * sizeof(uint32_t))) {
        return "I/O APIC numbering is too large";
    }
    // Check every generated name/range before publishing any node. Keep supplied
    // nodes intact, including ones whose names collide but whose type differs.
    for (uint32_t i = 0; i <= madt->io_apic_count; ++i) {
        uint64_t address = madt->local_apic_address;
        uint32_t size = 0x1000;
        if (i) {
            struct PcAcpiIoApic io;
            if (!pcAcpiIoApic(madt, i - 1, &io)) { return "Incomplete ACPI I/O APIC description"; }
            address = io.address;
            size = 0x20; // IOREGSEL and IOWIN; firmware need not align to a page.
            for (uint32_t previous = 0; previous + 1 < i; ++previous) {
                struct PcAcpiIoApic other;
                pcAcpiIoApic(madt, previous, &other);
                if (address < (uint64_t)other.address + size && other.address < address + size) {
                    return "Overlapping I/O APIC register windows";
                }
            }
            if (address < madt->local_apic_address + 0x1000 &&
                madt->local_apic_address < address + size) { return "Overlapping APIC register windows"; }
        }
        if (address > UINT64_MAX - size || (ac == 1 && address + size > UINT64_C(0x100000000))) {
            return "APIC registers do not fit the root address cells";
        }
        char name[38];
        hardwareName(name, "interrupt-controller@", address);
        if (namedChild(root, name)) { return "Interrupt-controller node name is already in use"; }
    }
    uint32_t map_size = madt->io_apic_count * 2 * sizeof(uint32_t);
    uint32_t* bases = map_size ? tlsf_malloc(tlsf, map_size) : NULL;
    if (map_size && !bases) { return "Cannot allocate I/O APIC numbering"; }
    // This platform metadata relates firmware GSIs to standard controller
    // phandles. It does not infer trigger modes, pin counts or ownership.
    error = addController(root, local_compatible, madt->local_apic_address, 0x1000, ac, sc, ++last_phandle);
    for (uint32_t i = 0; !error && i < madt->io_apic_count; ++i) {
        struct PcAcpiIoApic io;
        pcAcpiIoApic(madt, i, &io);
        bases[2 * i] = BE32(++last_phandle);
        bases[2 * i + 1] = BE32(io.gsi_base);
        error = addController(root, io_compatible, io.address, 0x20, ac, sc, last_phandle);
    }
    if (!error && !platform) {
        platform = dt_make_node("emu68");
        if (!platform) { error = "Cannot allocate PC platform description"; }
        else { dt_add_node(root, platform); }
    }
    if (!error) { dt_add_property(platform, "ioapic-gsi-bases", bases, map_size); }
    if (bases) { tlsf_free(tlsf, bases); }
    return error;
}

const char* pcDescribeInterruptWiring(const struct PcAcpiMadt* madt)
{
    of_node_t* platform = dt_find_node("/emu68");
    if (!platform || !madt || !madt->table) { return "Missing firmware interrupt wiring"; }
    uint32_t isa[16 * 3];
    for (unsigned irq = 0; irq < 16; ++irq) {
        uint32_t gsi = irq, sense = 0; // ISA bus-conforming: active-high edge.
        for (unsigned i = 0; i < madt->override_count; ++i) {
            struct PcAcpiOverride entry;
            if (!pcAcpiOverride(madt, i, &entry)) { return "Incomplete ISA interrupt override"; }
            if (entry.source == irq) {
                gsi = entry.gsi;
                unsigned low = (entry.flags & 3) == 3;
                unsigned level = (entry.flags & 12) == 12;
                sense = low ? (level ? 1 : 3) : (level ? 2 : 0);
            }
        }
        isa[3 * irq] = BE32(irq);
        isa[3 * irq + 1] = BE32(gsi);
        isa[3 * irq + 2] = BE32(sense);
    }
    if (madt->nmi_source_count > UINT32_MAX / sizeof(uint32_t)) { return "Too many NMI sources"; }
    unsigned size = madt->nmi_source_count * sizeof(uint32_t);
    uint32_t* nmi = size ? tlsf_malloc(tlsf, size) : NULL;
    if (size && !nmi) { return "Cannot allocate NMI description"; }
    for (unsigned i = 0; i < madt->nmi_source_count; ++i) {
        struct PcAcpiNmiSource source;
        if (!pcAcpiNmiSource(madt, i, &source)) {
            tlsf_free(tlsf, nmi);
            return "Incomplete NMI description";
        }
        nmi[i] = BE32(source.gsi);
    }
    const char* names[] = { "isa-interrupts", "nmi-interrupts" };
    const void* data[] = { isa, nmi };
    unsigned lengths[] = { sizeof(isa), size };
    const char* error = NULL;
    for (unsigned i = 0; i < 2; ++i) {
        of_property_t* property = dt_find_property(platform, names[i]);
        if (!property) { continue; }
        if (property->op_length != lengths[i] || (lengths[i] && !property->op_value)) {
            error = "Supplied interrupt wiring disagrees with firmware";
            break;
        }
        for (unsigned byte = 0; byte < lengths[i]; ++byte) {
            if (((const uint8_t*)property->op_value)[byte] != ((const uint8_t*)data[i])[byte]) {
                error = "Supplied interrupt wiring disagrees with firmware";
                break;
            }
        }
        if (error) { break; }
    }
    if (!error) {
        for (unsigned i = 0; i < 2; ++i) {
            if (!dt_find_property(platform, names[i])) { dt_add_property(platform, names[i], data[i], lengths[i]); }
        }
    }
    if (nmi) { tlsf_free(tlsf, nmi); }
    return error;
}

const char* pcDescribeHpet(const struct PcAcpiHpet* hpet, unsigned comparator_count)
{
    of_node_t* root = dt_find_node("/");
    if (!root || !hpet || !hpet->address || (hpet->address & 1023) ||
        !comparator_count || comparator_count > 32) {
        return "Missing or invalid HPET description";
    }
    const char compatible[] = "intel,ce4100-hpet";
    // A supplied description, including a disabled device, is authoritative.
    // Do not create an enabled fallback that bypasses that choice.
    if (containsCompatible(root, compatible)) { return NULL; }
    unsigned ac = cellCount(root, "#address-cells", 2), sc = cellCount(root, "#size-cells", 1);
    if (!ac || !sc) { return "Unsupported root device-tree cell counts"; }
    uint32_t size = 0x100 + 0x20 * comparator_count;
    if (hpet->address > UINT64_MAX - size ||
        (ac == 1 && hpet->address + size > UINT64_C(0x100000000))) {
        return "HPET registers do not fit the root address cells";
    }
    char name[22];
    hardwareName(name, "hpet@", hpet->address);
    if (namedChild(root, name)) { return "HPET node name is already in use"; }
    of_node_t* node = dt_make_node(name);
    if (!node) { return "Cannot allocate HPET description"; }
    uint32_t reg[4], count = 0;
    if (ac == 2) { reg[count++] = BE32(hpet->address >> 32); }
    reg[count++] = BE32(hpet->address);
    if (sc == 2) { reg[count++] = 0; }
    reg[count++] = BE32(size);
    dt_add_property(node, "compatible", compatible, sizeof(compatible));
    dt_add_property(node, "reg", reg, count * sizeof(*reg));
    dt_add_node(root, node);
    return NULL;
}

struct CpuTreeNode {
    of_node_t node;
    of_property_t properties[4];
    char name[13]; // cpu@ plus a full APIC ID and terminator.
    uint32_t address, block_size;
};

struct CpuTree {
    of_node_t node;
    of_property_t properties[2];
    uint32_t address_cells, size_cells;
    struct CpuTreeNode cpus[];
};

const char* pcDescribeCpuCaches(const struct PcCpuCache* cpus, unsigned count)
{
    of_node_t* root = dt_find_node("/");
    if (!root) { return "Missing device-tree root for CPU descriptions"; }
    if (namedChild(root, "cpus")) { return NULL; }
    if (!cpus || !count || count > (UINT32_MAX - sizeof(struct CpuTree)) / sizeof(struct CpuTreeNode)) {
        return "Invalid CPU cache descriptions";
    }
    for (unsigned i = 0; i < count; ++i) {
        if (cpus[i].apic_id == UINT32_MAX || cpus[i].block_size < 8 ||
            (cpus[i].block_size & (cpus[i].block_size - 1))) { return "Invalid CPU cache description"; }
        for (unsigned j = 0; j < i; ++j) {
            if (cpus[i].apic_id == cpus[j].apic_id) { return "Duplicate CPU cache APIC ID"; }
        }
    }
    size_t size = sizeof(struct CpuTree) + count * sizeof(struct CpuTreeNode);
    struct CpuTree* tree = tlsf_malloc(tlsf, size);
    if (!tree) { return "Cannot allocate CPU cache descriptions"; }
    bzero(tree, size);
    tree->node.on_name = "cpus";
    tree->address_cells = BE32(1);
    tree->properties[0] = (of_property_t){ .op_name = "#address-cells", .op_length = 4,
        .op_value = &tree->address_cells, .op_next = &tree->properties[1] };
    tree->properties[1] = (of_property_t){ .op_name = "#size-cells", .op_length = 4,
        .op_value = &tree->size_cells };
    tree->node.on_properties = tree->properties;
    for (unsigned i = 0; i < count; ++i) {
        struct CpuTreeNode* cpu = &tree->cpus[i];
        hardwareName(cpu->name, "cpu@", cpus[i].apic_id);
        cpu->node.on_name = cpu->name;
        cpu->address = BE32(cpus[i].apic_id);
        cpu->block_size = BE32(cpus[i].block_size);
        cpu->properties[0] = (of_property_t){ .op_name = "device_type", .op_length = sizeof("cpu"),
            .op_value = "cpu", .op_next = &cpu->properties[1] };
        cpu->properties[1] = (of_property_t){ .op_name = "reg", .op_length = 4,
            .op_value = &cpu->address, .op_next = &cpu->properties[2] };
        cpu->properties[2] = (of_property_t){ .op_name = "d-cache-block-size", .op_length = 4,
            .op_value = &cpu->block_size, .op_next = &cpu->properties[3] };
        cpu->properties[3] = (of_property_t){ .op_name = "status", .op_length = sizeof("okay"),
            .op_value = "okay" };
        cpu->node.on_properties = cpu->properties;
        dt_add_node(&tree->node, &cpu->node);
    }
    dt_add_node(root, &tree->node);
    return NULL;
}

const char* pcDescribeCpuRoles(const uint32_t* apic_ids, unsigned count)
{
    of_node_t* platform = dt_find_node("/emu68");
    if (!platform || !apic_ids || !count || count > 8) { return "Missing PC CPU-role description"; }
    uint32_t roles[8];
    for (unsigned i = 0; i < count; ++i) {
        if (apic_ids[i] == UINT32_MAX) { return "Invalid CPU-role APIC ID"; }
        for (unsigned j = 0; j < i; ++j) {
            if (apic_ids[j] == apic_ids[i]) { return "Duplicate CPU-role APIC ID"; }
        }
        roles[i] = BE32(apic_ids[i]);
    }
    unsigned size = count * sizeof(*roles);
    of_property_t* property = dt_find_property(platform, "cpu-apic-ids");
    if (property) {
        if (property->op_length != size || !property->op_value) {
            return "Supplied CPU roles disagree with native topology";
        }
        for (unsigned i = 0; i < count; ++i) {
            uint32_t id;
            memcpy(&id, (const uint8_t*)property->op_value + i * sizeof(id), sizeof(id));
            if (id != roles[i]) { return "Supplied CPU roles disagree with native topology"; }
        }
        return NULL;
    }
    dt_add_property(platform, "cpu-apic-ids", roles, size);
    return NULL;
}

const char* pcDescribeInterruptVectors(const uint32_t vectors[][8], unsigned count)
{
    of_node_t* platform = dt_find_node("/emu68");
    if (!platform || !vectors || !count || count > 8) { return "Invalid CPU interrupt-vector description"; }
    of_property_t* roles = dt_find_property(platform, "cpu-apic-ids");
    if (!roles || !roles->op_value || roles->op_length != count * sizeof(uint32_t)) {
        return "Interrupt vectors require matching CPU-role metadata";
    }
    uint32_t cells[8 * 8];
    for (unsigned cpu = 0; cpu < count; ++cpu) {
        if (vectors[cpu][0] || (vectors[cpu][7] & UINT32_C(0x80000000))) {
            return "Exception or spurious vector cannot deliver a guest interrupt";
        }
        for (unsigned bank = 0; bank < 8; ++bank) { cells[cpu * 8 + bank] = BE32(vectors[cpu][bank]); }
    }
    unsigned size = count * 8 * sizeof(uint32_t);
    of_property_t* property = dt_find_property(platform, "cpu-interrupt-vectors");
    if (property) {
        if (property->op_length != size || !property->op_value) {
            return "Supplied interrupt vectors disagree with installed CPU tables";
        }
        for (unsigned i = 0; i < count * 8; ++i) {
            uint32_t word;
            memcpy(&word, (const uint8_t*)property->op_value + i * sizeof(word), sizeof(word));
            if (word != cells[i]) { return "Supplied interrupt vectors disagree with installed CPU tables"; }
        }
        return NULL;
    }
    dt_add_property(platform, "cpu-interrupt-vectors", cells, size);
    return NULL;
}

// A generated PCI node owns one allocation containing its properties and data.
// This permits abandoning the entire pending set without changing the tree.
struct PciTreeNode {
    of_node_t node;
    of_property_t properties[10];
    char name[21];
    uint32_t data[];
};

static int pciInterval(uint64_t address, uint64_t size, unsigned cells)
{
    return size && size - 1 <= UINT64_MAX - address &&
        (cells == 2 || (address <= UINT32_MAX && size - 1 <= UINT32_MAX - address));
}

static int pciOverlap(uint64_t first, uint64_t first_size, uint64_t second, uint64_t second_size)
{
    return first <= second ? second - first < first_size : first - second < second_size;
}

static of_node_t* pciController(of_node_t* node, uint32_t handle, unsigned* found)
{
    of_node_t* result = NULL;
    of_property_t* property = dt_find_property(node, "phandle");
    if (!property) { property = dt_find_property(node, "linux,phandle"); }
    if (property && property->op_value && property->op_length == 4) {
        uint32_t value;
        memcpy(&value, property->op_value, 4);
        if (BE32(value) == handle) { result = node; ++*found; }
    }
    for (of_node_t* child = node->on_children; child; child = child->on_next) {
        of_node_t* match = pciController(child, handle, found);
        if (match) { result = match; }
    }
    return result;
}

static int containsPciHost(of_node_t* node)
{
    if (matches(dt_find_property(node, "device_type"), "pci") ||
        matches(dt_find_property(node, "compatible"), "pci-host-ecam-generic") ||
        matches(dt_find_property(node, "compatible"), "pci-host-cam-generic")) { return 1; }
    for (of_node_t* child = node->on_children; child; child = child->on_next) {
        if (containsPciHost(child)) { return 1; }
    }
    return 0;
}

static int pciControllerEnabled(of_node_t* node)
{
    for (; node; node = node->on_parent) {
        of_property_t* status = dt_find_property(node, "status");
        if (status && !((status->op_length == 3 && matches(status, "ok")) ||
            (status->op_length == 5 && matches(status, "okay")))) { return 0; }
    }
    return 1;
}

static uint64_t pciCells(const uint8_t* data, unsigned count)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < count * 4; ++i) { value = (value << 8) | data[i]; }
    return value;
}

static const char* pciTranslateCpu(of_node_t* bus, uint64_t address, uint64_t size, uint64_t* result)
{
    unsigned ac = cellCount(bus, "#address-cells", 2), sc = cellCount(bus, "#size-cells", 1);
    if (!ac || !sc || !pciInterval(address, size, ac)) { return "Invalid PCI CPU window"; }
    while (bus->on_parent) {
        unsigned parent_ac = cellCount(bus->on_parent, "#address-cells", 2);
        of_property_t* ranges = dt_find_property(bus, "ranges");
        if (!parent_ac || !ranges || (ranges->op_length && !ranges->op_value)) {
            return "Missing PCI CPU bus translation";
        }
        uint64_t translated = address;
        if (ranges->op_length) {
            unsigned stride = (ac + parent_ac + sc) * 4, found = 0;
            if (ranges->op_length % stride) { return "Invalid PCI CPU bus ranges"; }
            const uint8_t* entries = ranges->op_value;
            for (uint32_t offset = 0; offset < ranges->op_length; offset += stride) {
                uint64_t child = pciCells(entries + offset, ac);
                uint64_t parent = pciCells(entries + offset + ac * 4, parent_ac);
                uint64_t length = pciCells(entries + offset + (ac + parent_ac) * 4, sc);
                if (!pciInterval(child, length, ac) || !pciInterval(parent, length, parent_ac)) {
                    return "Invalid PCI CPU translation extent";
                }
                if (!pciOverlap(address, size, child, length)) { continue; }
                if (++found != 1 || address < child || size > length || address - child > length - size) {
                    return "Ambiguous or partial PCI CPU translation";
                }
                translated = parent + (address - child);
            }
            if (!found) { return "Untranslated PCI CPU registers"; }
        }
        if (!pciInterval(translated, size, parent_ac)) { return "PCI CPU translation overflows"; }
        address = translated;
        bus = bus->on_parent;
        ac = parent_ac;
        sc = cellCount(bus, "#size-cells", 1);
        if (!sc) { return "Invalid PCI CPU parent size cells"; }
    }
    *result = address;
    return NULL;
}

static const char* pciControllerAddress(of_node_t* node, uint64_t* result)
{
    of_node_t* bus = node->on_parent;
    if (!bus) { return "PCI interrupt controller has no parent bus"; }
    unsigned ac = cellCount(bus, "#address-cells", 2), sc = cellCount(bus, "#size-cells", 1);
    of_property_t* reg = dt_find_property(node, "reg");
    if (!ac || !sc || !reg || !reg->op_value || reg->op_length != (ac + sc) * 4) {
        return "Invalid PCI interrupt-controller registers";
    }
    const uint8_t* data = reg->op_value;
    uint64_t address = pciCells(data, ac), size = pciCells(data + ac * 4, sc);
    if (size < 0x20 || !pciInterval(address, size, ac)) { return "Invalid I/O APIC register extent"; }
    return pciTranslateCpu(bus, address, size, result);
}

const char* pcReadInterruptDomains(const struct PcAcpiMadt* madt, const uint32_t* input_counts,
    struct PcInterruptDomain* domains)
{
    if (!madt || !madt->table || !madt->io_apic_count || !input_counts || !domains) {
        return "Missing interrupt domain description";
    }
    of_node_t* root = dt_find_node("/");
    of_property_t* bases = dt_find_property(dt_find_node("/emu68"), "ioapic-gsi-bases");
    if (!root || !bases || !bases->op_value || bases->op_length / 8 != madt->io_apic_count ||
        bases->op_length % 8) { return "Incomplete I/O APIC device-tree numbering"; }
    uint32_t last_phandle = 0;
    int supplied = 0;
    const char* error = scanTree(root, &last_phandle, &supplied);
    if (error) { return error; }
    const uint8_t* data = bases->op_value;
    for (uint32_t i = 0; i < madt->io_apic_count; ++i) {
        struct PcAcpiIoApic io;
        if (!pcAcpiIoApic(madt, i, &io) || !input_counts[i] || input_counts[i] > PC_IO_APIC_INPUTS_MAX ||
            io.gsi_base > UINT32_MAX - (input_counts[i] - 1)) { return "Invalid probed I/O APIC extent"; }
        uint32_t handle = 0;
        for (uint32_t j = 0; j < madt->io_apic_count; ++j) {
            uint32_t phandle = pciCells(data + 8 * j, 1), base = pciCells(data + 8 * j + 4, 1);
            if (!phandle || phandle == UINT32_MAX) { return "Invalid I/O APIC numbering phandle"; }
            if (base == io.gsi_base) {
                if (handle) { return "Duplicate I/O APIC device-tree base"; }
                handle = phandle;
            }
        }
        unsigned found = 0;
        of_node_t* node = handle ? pciController(root, handle, &found) : NULL;
        if (found != 1 || !matches(dt_find_property(node, "compatible"), io_compatible) ||
            !dt_find_property(node, "interrupt-controller") || !pciControllerEnabled(node) ||
            cellCount(node, "#interrupt-cells", 0) != 2) { return "PCI IRQ target is not a unique enabled I/O APIC"; }
        of_property_t* address_cells = dt_find_property(node, "#address-cells");
        if (!address_cells || !address_cells->op_value || address_cells->op_length != 4 ||
            pciCells(address_cells->op_value, 1)) { return "Invalid I/O APIC interrupt-parent address cells"; }
        uint64_t physical;
        error = pciControllerAddress(node, &physical);
        if (error) { return error; }
        if (physical != io.address) { return "I/O APIC tree registers disagree with firmware"; }
        for (uint32_t j = 0; j < i; ++j) {
            if (domains[j].phandle == handle ||
                pciOverlap(domains[j].base, domains[j].count, io.gsi_base, input_counts[i])) {
                return "Ambiguous I/O APIC interrupt domains";
            }
        }
        domains[i] = (struct PcInterruptDomain){io.gsi_base, input_counts[i], handle};
    }
    return NULL;
}

const char* pcResolveInterrupt(const struct PcAcpiMadt* madt, const struct PcInterruptDomain* domains,
    uint32_t gsi, uint32_t* controller, uint32_t* input)
{
    if (!madt || !madt->table || !domains || !controller || !input) { return "Missing interrupt resolution input"; }
    for (uint32_t n = 0; n < madt->nmi_source_count; ++n) {
        struct PcAcpiNmiSource nmi;
        if (!pcAcpiNmiSource(madt, n, &nmi) || nmi.gsi == gsi) { return "IRQ conflicts with firmware NMI"; }
    }
    for (uint32_t i = 0; i < madt->io_apic_count; ++i) {
        if (gsi >= domains[i].base && gsi - domains[i].base < domains[i].count) {
            *controller = domains[i].phandle;
            *input = gsi - domains[i].base;
            return NULL;
        }
    }
    kprintf("[INTC] No I/O APIC input for GSI %u\n", gsi);
    for (uint32_t i = 0; i < madt->io_apic_count; ++i) {
        kprintf("[INTC] Domain %u: GSI base %u, inputs %u\n",
            domains[i].phandle, domains[i].base, domains[i].count);
    }
    return "IRQ has no probed I/O APIC input";
}

void pcFreePciInterrupts(struct PcPciInterrupts* interrupts)
{
    if (!interrupts) { return; }
    if (interrupts->entries) { tlsf_free(tlsf, interrupts->entries); }
    *interrupts = (struct PcPciInterrupts){0};
}

const char* pcResolvePciInterrupts(const struct PcAcpiMadt* madt, const uint32_t* input_counts,
    const struct PcPciRouting* routing, struct PcPciInterrupts* result)
{
    if (!madt || !madt->table || !madt->io_apic_count || !input_counts || !routing ||
        !routing->present || (routing->count && !routing->routes) || !result || result->entries || result->count ||
        madt->io_apic_count > UINT32_MAX / sizeof(struct PcInterruptDomain) ||
        routing->count > UINT32_MAX / sizeof(struct PcPciInterrupt)) { return "Invalid PCI IRQ resolution request"; }
    struct PcInterruptDomain* domains = tlsf_malloc(tlsf, madt->io_apic_count * sizeof(*domains));
    if (!domains) { return "Cannot allocate PCI interrupt domains"; }
    const char* error = pcReadInterruptDomains(madt, input_counts, domains);
    struct PcPciInterrupts pending = {0};
    if (!error && routing->count) {
        pending.entries = tlsf_malloc(tlsf, routing->count * sizeof(*pending.entries));
        if (!pending.entries) { error = "Cannot allocate PCI controller routes"; }
    }
    for (uint32_t i = 0; !error && i < routing->count; ++i) {
        const struct PcPciRoute* route = &routing->routes[i];
        // _PIC-selected AML resources already use global interrupt numbers.
        // MADT ISA overrides must not remap those numbers a second time.
        uint32_t gsi = route->irq.number;
        if (route->pin < 1 || route->pin > 4 || route->irq.sense > 3 || route->irq.shared > 1 ||
            route->irq.wake_capable > 1 || route->irq.legacy > 1 ||
            (route->irq.legacy && (gsi > 15 || route->irq.sense > 1))) {
            error = "Invalid PCI IRQ attributes"; break;
        }
        for (uint32_t j = 0; !error && j < i; ++j) {
            const struct PcPciRoute* other = &routing->routes[j];
            if (other->device == route->device && other->pin == route->pin) { error = "Duplicate PCI controller route"; }
            if (other->irq.number == gsi && other->irq.sense != route->irq.sense) {
                error = "Conflicting PCI IRQ polarity or trigger mode";
            }
        }
        if (error) { break; }
        uint32_t controller, input;
        error = pcResolveInterrupt(madt, domains, gsi, &controller, &input);
        if (error) {
            kprintf("[ACPI] PCI %02x:%02x.%u INT%c: GSI %u: %s\n",
                route->device >> 8, (route->device >> 3) & 31, route->device & 7,
                'A' + route->pin - 1, gsi, error);
        }
        if (!error) {
            pending.entries[pending.count++] = (struct PcPciInterrupt){route->device, route->pin,
                route->irq.sense, controller, input};
        }
    }
    tlsf_free(tlsf, domains);
    if (error) { pcFreePciInterrupts(&pending); }
    else { *result = pending; }
    return error;
}

static const char* checkPciHost(of_node_t* root, const struct PcPciHost* host, unsigned ac, unsigned sc)
{
    const struct PcAcpiConfig* config = &host->config;
    uint64_t offset = (uint64_t)config->start_bus << 20;
    uint64_t size = ((uint64_t)config->end_bus - config->start_bus + 1) << 20;
    if (!config->address || (config->address & 0xfffff) || config->start_bus > config->end_bus ||
        offset > UINT64_MAX - config->address || !pciInterval(config->address + offset, size, 2) ||
        !host->config_address || (host->config_address & 0xfffff) || !pciInterval(host->config_address, size, ac)) {
        return "Invalid PCI configuration window";
    }
    char name[21];
    hardwareName(name, "pci@", host->config_address);
    if (namedChild(root, name)) { return "PCI node name is already in use"; }
    if ((host->range_count && !host->ranges) || (host->interrupt_count && !host->interrupts)) {
        return "Missing PCI resources or routing";
    }
    // Every serialized length is a 32-bit byte count. Bound arithmetic before
    // inspecting arrays or allocating one node containing all of its properties.
    uint64_t words = ac + sc + 6 + (uint64_t)host->range_count * (5 + ac) +
        (uint64_t)host->interrupt_count * 7;
    if (words > (UINT32_MAX - sizeof(struct PciTreeNode)) / 4) { return "PCI description is too large"; }
    for (uint32_t i = 0; i < host->range_count; ++i) {
        const struct PcPciRange* range = &host->ranges[i];
        unsigned space = (range->flags >> 24) & 3;
        if (!space || (range->flags & ~UINT32_C(0xc3000000)) ||
            !pciInterval(range->pci_address, range->size, space == 3 ? 2 : 1) ||
            !pciInterval(range->cpu_address, range->size, ac)) { return "Invalid PCI resource range"; }
        for (uint32_t j = 0; j < i; ++j) {
            const struct PcPciRange* other = &host->ranges[j];
            if (((other->flags >> 24) & 3) == space &&
                pciOverlap(range->pci_address, range->size, other->pci_address, other->size)) {
                return "Ambiguous PCI resource ranges";
            }
        }
    }
    for (uint32_t i = 0; i < host->interrupt_count; ++i) {
        const struct PcPciInterrupt* route = &host->interrupts[i];
        unsigned bus = route->device >> 8, found = 0;
        if (bus < config->start_bus || bus > config->end_bus || route->pin < 1 || route->pin > 4 ||
            route->sense > 3 || !route->controller || route->controller == UINT32_MAX) {
            return "Invalid PCI interrupt route";
        }
        of_node_t* controller = pciController(root, route->controller, &found);
        if (found != 1 || !matches(dt_find_property(controller, "compatible"), io_compatible) ||
            !dt_find_property(controller, "interrupt-controller") ||
            cellCount(controller, "#interrupt-cells", 0) != 2 || !pciControllerEnabled(controller)) {
            return "PCI interrupt target is not an enabled I/O APIC";
        }
        // The standard I/O APIC binding has no parent unit-address cells.
        of_property_t* address_cells = dt_find_property(controller, "#address-cells");
        uint32_t value;
        if (!address_cells || !address_cells->op_value || address_cells->op_length != 4) {
            return "Invalid PCI interrupt-parent address cells";
        }
        memcpy(&value, address_cells->op_value, 4);
        if (value) { return "Unsupported PCI interrupt-parent address cells"; }
        for (uint32_t j = 0; j < i; ++j) {
            if (host->interrupts[j].device == route->device && host->interrupts[j].pin == route->pin) {
                return "Duplicate PCI interrupt route";
            }
        }
    }
    return NULL;
}

static void pciProperty(struct PciTreeNode* tree, unsigned index, const char* name, const void* data, uint32_t size)
{
    of_property_t* property = &tree->properties[index];
    property->op_name = (char*)name;
    property->op_value = size ? (void*)data : NULL;
    property->op_length = size;
    property->op_next = tree->node.on_properties;
    tree->node.on_properties = property;
}

const char* pcDescribePci(const struct PcPciHost* hosts, uint32_t count)
{
    of_node_t* root = dt_find_node("/");
    if (!root || (count && !hosts)) { return "Missing PCI host description"; }
    if (containsPciHost(root)) { return NULL; }
    unsigned ac = cellCount(root, "#address-cells", 2), sc = cellCount(root, "#size-cells", 1);
    if (!ac || !sc) { return "Unsupported root device-tree cell counts"; }
    uint32_t last_phandle = 0;
    int supplied = 0;
    const char* error = scanTree(root, &last_phandle, &supplied);
    if (error) { return error; }
    for (uint32_t i = 0; i < count; ++i) {
        const struct PcPciHost* host = &hosts[i];
        error = checkPciHost(root, host, ac, sc);
        if (error) { return error; }
        uint64_t start = host->config_address;
        uint64_t size = ((uint64_t)host->config.end_bus - host->config.start_bus + 1) << 20;
        for (uint32_t j = 0; j < i; ++j) {
            const struct PcAcpiConfig* previous = &hosts[j].config;
            if ((previous->segment == host->config.segment &&
                    previous->start_bus <= host->config.end_bus && host->config.start_bus <= previous->end_bus) ||
                pciOverlap(start, size, hosts[j].config_address,
                    ((uint64_t)previous->end_bus - previous->start_bus + 1) << 20) ||
                pciOverlap(host->config.address + ((uint64_t)host->config.start_bus << 20), size,
                    previous->address + ((uint64_t)previous->start_bus << 20),
                    ((uint64_t)previous->end_bus - previous->start_bus + 1) << 20)) {
                return "Overlapping PCI host windows";
            }
        }
    }
    of_node_t* pending = NULL;
    for (uint32_t i = 0; i < count; ++i) {
        const struct PcPciHost* host = &hosts[i];
        uint32_t range_words = host->range_count * (5 + ac), map_words = host->interrupt_count * 7;
        uint32_t words = ac + sc + 6 + range_words + map_words;
        struct PciTreeNode* tree = tlsf_malloc(tlsf, sizeof(*tree) + words * 4);
        if (!tree) {
            while (pending) {
                of_node_t* next = pending->on_next;
                tlsf_free(tlsf, pending);
                pending = next;
            }
            return "Cannot allocate PCI host description";
        }
        bzero(tree, sizeof(*tree));
        tree->node.on_name = tree->name;
        uint64_t address = host->config_address;
        uint64_t size = ((uint64_t)host->config.end_bus - host->config.start_bus + 1) << 20;
        hardwareName(tree->name, "pci@", address);
        uint32_t* data = tree->data;
        if (ac == 2) { *data++ = BE32(address >> 32); }
        *data++ = BE32(address);
        if (sc == 2) { *data++ = 0; }
        *data++ = BE32(size);
        pciProperty(tree, 0, "reg", tree->data, (ac + sc) * 4);
        pciProperty(tree, 1, "compatible", "pci-host-ecam-generic", sizeof("pci-host-ecam-generic"));
        pciProperty(tree, 2, "device_type", "pci", sizeof("pci"));
        *data = BE32(3); pciProperty(tree, 3, "#address-cells", data++, 4);
        *data = BE32(2); pciProperty(tree, 4, "#size-cells", data++, 4);
        *data = BE32(1); pciProperty(tree, 5, "#interrupt-cells", data++, 4);
        *data = BE32(host->config.segment); pciProperty(tree, 6, "linux,pci-domain", data++, 4);
        data[0] = BE32(host->config.start_bus); data[1] = BE32(host->config.end_bus);
        pciProperty(tree, 7, "bus-range", data, 8); data += 2;
        pciProperty(tree, 8, "ranges", data, range_words * 4);
        for (uint32_t r = 0; r < host->range_count; ++r) {
            const struct PcPciRange* range = &host->ranges[r];
            *data++ = BE32(range->flags);
            *data++ = BE32(range->pci_address >> 32); *data++ = BE32(range->pci_address);
            if (ac == 2) { *data++ = BE32(range->cpu_address >> 32); }
            *data++ = BE32(range->cpu_address);
            *data++ = BE32(range->size >> 32); *data++ = BE32(range->size);
        }
        // No interrupt-map-mask: exact BDF/pin matching includes functions.
        pciProperty(tree, 9, "interrupt-map", data, map_words * 4);
        for (uint32_t r = 0; r < host->interrupt_count; ++r) {
            const struct PcPciInterrupt* route = &host->interrupts[r];
            *data++ = BE32((uint32_t)route->device << 8); *data++ = 0; *data++ = 0;
            *data++ = BE32(route->pin); *data++ = BE32(route->controller);
            *data++ = BE32(route->input); *data++ = BE32(route->sense);
        }
        tree->node.on_next = pending;
        pending = &tree->node;
    }
    while (pending) {
        of_node_t* next = pending->on_next;
        dt_add_node(root, pending);
        pending = next;
    }
    return NULL;
}

void pcFreePciTree(struct PcPciTree* tree)
{
    if (!tree) { return; }
    for (uint32_t i = 0; tree->hosts && i < tree->count; ++i) {
        if (tree->hosts[i].ranges) { tlsf_free(tlsf, tree->hosts[i].ranges); }
    }
    if (tree->hosts) { tlsf_free(tlsf, tree->hosts); }
    *tree = (struct PcPciTree){0};
}

static const char* readPciTreeHost(of_node_t* node, struct PcPciTreeHost* host)
{
    if (!matches(dt_find_property(node, "compatible"), "pci-host-ecam-generic")) {
        return "Supplied PCI host does not describe ECAM";
    }
    of_property_t* property = dt_find_property(node, "linux,pci-domain");
    if (property) {
        if (!property->op_value || property->op_length != 4 || pciCells(property->op_value, 1) > 65535) {
            return "Invalid supplied PCI segment";
        }
        host->segment = pciCells(property->op_value, 1);
    }
    host->last_bus = 255;
    property = dt_find_property(node, "bus-range");
    if (property) {
        if (!property->op_value || property->op_length != 8) { return "Invalid supplied PCI buses"; }
        const uint8_t* data = property->op_value;
        uint64_t first = pciCells(data, 1), last = pciCells(data + 4, 1);
        if (first > last || last > 255) { return "Invalid supplied PCI buses"; }
        host->first_bus = first; host->last_bus = last;
    }
    of_node_t* parent = node->on_parent;
    if (!parent) { return "PCI host has no parent"; }
    unsigned ac = cellCount(parent, "#address-cells", 2), sc = cellCount(parent, "#size-cells", 1);
    property = dt_find_property(node, "reg");
    if (!ac || !sc || !property || !property->op_value || property->op_length != (ac + sc) * 4) {
        return "Invalid supplied ECAM registers";
    }
    const uint8_t* data = property->op_value;
    uint64_t size = ((uint64_t)host->last_bus - host->first_bus + 1) << 20;
    if (pciCells(data + ac * 4, sc) != size) { return "Supplied ECAM extent differs from its buses"; }
    const char* error = pciTranslateCpu(parent, pciCells(data, ac), size, &host->address);
    if (error) { return error; }
    if (!host->address || (host->address & 0xfffff)) { return "Unaligned supplied ECAM window"; }
    // A PCI child address is three cells; size is two. Do not inherit these
    // from a surrounding simple bus or interpret port numbers as CPU addresses.
    property = dt_find_property(node, "#address-cells");
    if (!property || !property->op_value || property->op_length != 4 || pciCells(property->op_value, 1) != 3) {
        return "Invalid supplied PCI address cells";
    }
    if (cellCount(node, "#size-cells", 0) != 2) { return "Invalid supplied PCI size cells"; }
    property = dt_find_property(node, "ranges");
    if (!property || (property->op_length && !property->op_value) || property->op_length % ((5 + ac) * 4)) {
        return "Missing or invalid supplied PCI ranges";
    }
    uint32_t count = property->op_length / ((5 + ac) * 4);
    if (count > UINT32_MAX / sizeof(*host->ranges)) { return "Too many supplied PCI ranges"; }
    if (count) {
        host->ranges = tlsf_malloc(tlsf, count * sizeof(*host->ranges));
        if (!host->ranges) { return "Cannot allocate supplied PCI ranges"; }
    }
    data = property->op_value;
    for (uint32_t i = 0; i < count; ++i, data += (5 + ac) * 4) {
        struct PcPciRange range = {.flags = pciCells(data, 1), .pci_address = pciCells(data + 4, 2),
            .size = pciCells(data + (3 + ac) * 4, 2)};
        unsigned space = (range.flags >> 24) & 3;
        if (!space || (range.flags & ~UINT32_C(0xc3000000)) ||
            !pciInterval(range.pci_address, range.size, space == 3 ? 2 : 1)) {
            return "Invalid supplied PCI child window";
        }
        error = pciTranslateCpu(parent, pciCells(data + 12, ac), range.size, &range.cpu_address);
        if (error) { return error; }
        for (uint32_t j = 0; j < i; ++j) {
            const struct PcPciRange* other = &host->ranges[j];
            if (((other->flags >> 24) & 3) == space &&
                pciOverlap(range.pci_address, range.size, other->pci_address, other->size)) {
                return "Ambiguous supplied PCI child windows";
            }
        }
        host->ranges[host->range_count++] = range;
    }
    return NULL;
}

static const char* readPciTreeNodes(of_node_t* node, struct PcPciTree* tree, int fill)
{
    if (matches(dt_find_property(node, "device_type"), "pci") ||
        matches(dt_find_property(node, "compatible"), "pci-host-ecam-generic") ||
        matches(dt_find_property(node, "compatible"), "pci-host-cam-generic")) {
        tree->present = 1;
        if (!pciControllerEnabled(node)) { return NULL; }
        if (tree->count == UINT32_MAX / sizeof(*tree->hosts)) { return "Too many supplied PCI hosts"; }
        if (!fill) { ++tree->count; return NULL; }
        return readPciTreeHost(node, &tree->hosts[tree->count++]);
    }
    for (of_node_t* child = node->on_children; child; child = child->on_next) {
        const char* error = readPciTreeNodes(child, tree, fill);
        if (error) { return error; }
    }
    return NULL;
}

const char* pcReadPciTree(struct PcPciTree* result)
{
    of_node_t* root = dt_find_node("/");
    if (!root || !result || result->hosts || result->count || result->present) { return "Invalid supplied PCI request"; }
    struct PcPciTree pending = {0};
    const char* error = readPciTreeNodes(root, &pending, 0);
    if (!error && pending.count) {
        pending.hosts = tlsf_malloc(tlsf, pending.count * sizeof(*pending.hosts));
        if (!pending.hosts) { return "Cannot allocate supplied PCI hosts"; }
        bzero(pending.hosts, pending.count * sizeof(*pending.hosts));
        pending.count = 0;
        error = readPciTreeNodes(root, &pending, 1);
    }
    if (error) { pcFreePciTree(&pending); }
    else { *result = pending; }
    return error;
}
