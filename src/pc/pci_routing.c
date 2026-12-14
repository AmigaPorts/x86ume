/* SPDX-License-Identifier: MPL-2.0 */
#include <uacpi/acpi.h>
#include <uacpi/uacpi.h>
#include <uacpi/resources.h>
#include <uacpi/utilities.h>

#include "emu68/pc/pci_routing.h"
#include "support.h"

static const char* evaluationError(const char* method, uacpi_status status)
{
    kprintf("[ACPI] PCI %s: %s\n", method, uacpi_status_to_string(status));
    return "Cannot evaluate PCI interrupt routing";
}

static const char* readLink(uacpi_namespace_node* link, uint32_t index, struct PcAcpiIrq* result)
{
    uacpi_u32 state;
    uacpi_status status = uacpi_eval_sta(link, &state);
    if (status != UACPI_STATUS_OK) { return evaluationError("link _STA", status); }
    const unsigned required = ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_ENABLED;
    if ((state & required) != required) { return "PCI interrupt link has no enabled current assignment"; }
    uacpi_resources* resources;
    status = uacpi_get_current_resources(link, &resources);
    if (status != UACPI_STATUS_OK) { return evaluationError("link _CRS", status); }
    const char* error = pcReadPciLinkResource(resources, index, result);
    uacpi_free_resources(resources);
    return error;
}

void pcFreePciRouting(struct PcPciRouting* routing)
{
    if (!routing) { return; }
    uacpi_kernel_free(routing->routes);
    *routing = (struct PcPciRouting){0};
}

const char* pcReadPciRouting(uacpi_namespace_node* node, unsigned bus, struct PcPciRouting* result)
{
    if (!node || bus > 255 || !result || result->routes || result->count || result->present) {
        return "Invalid PCI interrupt routing request";
    }
    uacpi_namespace_node* prt;
    uacpi_status status = uacpi_namespace_node_find(node, "_PRT", &prt);
    if (status == UACPI_STATUS_NOT_FOUND) { return NULL; }
    if (status != UACPI_STATUS_OK) { return evaluationError("_PRT lookup", status); }
    // Only absence of the namespace object means missing routing. An existing
    // method that fails evaluation must not be mistaken for an absent table.
    uacpi_object* object;
    status = uacpi_eval_simple_package(prt, NULL, &object);
    if (status != UACPI_STATUS_OK) { return evaluationError("_PRT", status); }
    uacpi_object_array entries;
    status = uacpi_object_get_package(object, &entries);
    const char* error = NULL;
    struct PcPciRouting pending = {.present = 1};
    if (status != UACPI_STATUS_OK) { error = evaluationError("_PRT package", status); goto done; }
    // One bus has only 32 slots and four interrupt pins per function. Bound
    // storage before allocation; no valid expanded table needs more entries.
    if (entries.count > 32 * 8 * 4) { error = "Too many PCI routing entries for one bus"; goto done; }
    if (entries.count) {
        uacpi_size capacity = entries.count > 128 ? 1024 : entries.count * 8;
        pending.routes = uacpi_kernel_alloc(capacity * sizeof(*pending.routes));
        if (!pending.routes) { error = "Cannot allocate PCI interrupt routing"; goto done; }
    }
    for (uacpi_size i = 0; i < entries.count; ++i) {
        uacpi_object_array fields;
        uacpi_u64 address, pin, source_index;
        if (uacpi_object_get_package(entries.objects[i], &fields) != UACPI_STATUS_OK || fields.count != 4 ||
            uacpi_object_get_integer(fields.objects[0], &address) != UACPI_STATUS_OK ||
            uacpi_object_get_integer(fields.objects[1], &pin) != UACPI_STATUS_OK ||
            uacpi_object_get_integer(fields.objects[3], &source_index) != UACPI_STATUS_OK ||
            address > UINT32_MAX || address >> 16 >= 32 || pin > 3 || source_index > UINT32_MAX) {
            error = "Invalid PCI routing entry"; goto done;
        }
        unsigned function = address & 65535;
        if (function > 7 && function != 65535) { error = "Invalid PCI routing function"; goto done; }
        struct PcAcpiIrq irq;
        uacpi_u64 source;
        if (uacpi_object_get_integer(fields.objects[2], &source) == UACPI_STATUS_OK) {
            if (source) { error = "PCI routing integer source must be zero"; goto done; }
            // _PRT supplies a GSI directly for hardwired PCI INTx, low/level.
            irq = (struct PcAcpiIrq){.number = source_index, .sense = 1, .shared = 1};
        } else {
            uacpi_namespace_node* link;
            status = uacpi_object_resolve_as_aml_namepath(fields.objects[2], node, &link);
            if (status != UACPI_STATUS_OK) { error = evaluationError("_PRT source", status); goto done; }
            error = readLink(link, source_index, &irq);
            if (error) { goto done; }
        }
        unsigned first = function == 65535 ? 0 : function, last = function == 65535 ? 7 : function;
        for (unsigned current = first; current <= last; ++current) {
            uint16_t device = (bus << 8) | ((address >> 16) << 3) | current;
            for (uint32_t j = 0; j < pending.count; ++j) {
                if (pending.routes[j].device == device && pending.routes[j].pin == pin + 1) {
                    error = "Duplicate PCI interrupt route"; goto done;
                }
            }
            pending.routes[pending.count++] = (struct PcPciRoute){device, pin + 1, irq};
        }
    }
done:
    uacpi_object_unref(object);
    if (error) { pcFreePciRouting(&pending); }
    else { *result = pending; }
    return error;
}

struct PciRoutingBus {
    uacpi_namespace_node* node;
    struct PcPciRouting routing;
    uint16_t device;
    uint8_t bus, end_bus, parent;
};

struct PciRoutingTree {
    struct PciRoutingBus* buses;
    const struct PcAcpiConfig* config;
    const char* error;
    unsigned count, current, capacity;
};

static uacpi_iteration_decision readBridge(void* context, uacpi_namespace_node* node, uacpi_u32 depth)
{
    (void)depth;
    struct PciRoutingTree* tree = context;
    struct PciRoutingBus* parent = &tree->buses[tree->current];
    uacpi_namespace_node* adr;
    uacpi_status status = uacpi_namespace_node_find(node, "_ADR", &adr);
    // ACPI-only devices (including interrupt links) do not identify functions
    // on this PCI bus. Their children are not implicitly on the parent bus.
    if (status == UACPI_STATUS_NOT_FOUND) { return UACPI_ITERATION_DECISION_CONTINUE; }
    if (status != UACPI_STATUS_OK) { tree->error = evaluationError("bridge _ADR lookup", status); goto failed; }
    uacpi_u32 state;
    status = uacpi_eval_sta(node, &state);
    if (status != UACPI_STATUS_OK) { tree->error = evaluationError("bridge _STA", status); goto failed; }
    const unsigned required = ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_ENABLED;
    if ((state & required) != required) { return UACPI_ITERATION_DECISION_CONTINUE; }
    uacpi_u64 address;
    status = uacpi_eval_simple_integer(adr, NULL, &address);
    if (status != UACPI_STATUS_OK) { tree->error = evaluationError("bridge _ADR", status); goto failed; }
    if (address > UINT32_MAX || address >> 16 >= 32 || (address & 65535) > 7) {
        tree->error = "Invalid PCI namespace function address"; goto failed;
    }
    uacpi_pci_address pci = {tree->config->segment, parent->bus, address >> 16, address & 65535};
    uacpi_handle handle;
    status = uacpi_kernel_pci_device_open(pci, &handle);
    if (status != UACPI_STATUS_OK) { tree->error = evaluationError("bridge config open", status); goto failed; }
    uacpi_u16 vendor;
    uacpi_u8 header;
    uacpi_u32 numbers = 0;
    status = uacpi_kernel_pci_read16(handle, 0, &vendor);
    if (status == UACPI_STATUS_OK && vendor != 65535) {
        if (vendor == 1) { status = UACPI_STATUS_HARDWARE_TIMEOUT; }
        else {
            status = uacpi_kernel_pci_read8(handle, 14, &header);
            if (status == UACPI_STATUS_OK && ((header & 127) == 1 || (header & 127) == 2)) {
                status = uacpi_kernel_pci_read32(handle, 24, &numbers);
            }
        }
    }
    uacpi_kernel_pci_device_close(handle);
    if (status != UACPI_STATUS_OK) { tree->error = evaluationError("bridge config read", status); goto failed; }
    if (vendor == 65535) { return UACPI_ITERATION_DECISION_CONTINUE; }
    if ((header & 127) != 1 && (header & 127) != 2) {
        uacpi_namespace_node* prt;
        status = uacpi_namespace_node_find(node, "_PRT", &prt);
        if (status == UACPI_STATUS_OK) { tree->error = "PCI routing table belongs to a non-bridge function"; goto failed; }
        if (status != UACPI_STATUS_NOT_FOUND) { tree->error = evaluationError("non-bridge _PRT lookup", status); goto failed; }
        return UACPI_ITERATION_DECISION_CONTINUE;
    }
    unsigned primary = numbers & 255, secondary = (numbers >> 8) & 255, subordinate = (numbers >> 16) & 255;
    // An unconfigured bridge has no reachable secondary bus to describe. Do
    // not assign one in the firmware reader or evaluate its children's _PRT.
    if (!secondary && !subordinate) { return UACPI_ITERATION_DECISION_CONTINUE; }
    if (primary != parent->bus || secondary <= parent->bus || secondary > subordinate || subordinate > parent->end_bus) {
        tree->error = "PCI bridge bus numbers disagree with its firmware parent"; goto failed;
    }
    uint16_t device = (parent->bus << 8) | (pci.device << 3) | pci.function;
    for (unsigned i = 1; i < tree->count; ++i) {
        const struct PciRoutingBus* other = &tree->buses[i];
        if (other->device == device || other->bus == secondary ||
            (other->parent == tree->current && secondary <= other->end_bus && other->bus <= subordinate)) {
            tree->error = "Overlapping or duplicate PCI firmware bridges"; goto failed;
        }
    }
    if (tree->count == tree->capacity) { tree->error = "Too many PCI firmware buses"; goto failed; }
    tree->buses[tree->count++] = (struct PciRoutingBus){.node = node, .device = device,
        .bus = secondary, .end_bus = subordinate, .parent = tree->current};
    return UACPI_ITERATION_DECISION_CONTINUE;
failed:
    return UACPI_ITERATION_DECISION_BREAK;
}

const char* pcReadPciTreeRouting(uacpi_namespace_node* node, const struct PcAcpiConfig* config,
    struct PcPciRouting* result)
{
    if (!node || !config || config->start_bus > config->end_bus || !result || result->routes ||
        result->count || result->present) { return "Invalid PCI firmware routing tree request"; }
    struct PciRoutingTree tree = {.config = config, .count = 1,
        .capacity = (unsigned)config->end_bus - config->start_bus + 1};
    tree.buses = uacpi_kernel_alloc(tree.capacity * sizeof(*tree.buses));
    if (!tree.buses) { return "Cannot allocate PCI firmware routing buses"; }
    tree.buses[0] = (struct PciRoutingBus){.node = node, .bus = config->start_bus, .end_bus = config->end_bus};
    struct PcPciRouting pending = {0};
    for (; tree.current < tree.count && !tree.error; ++tree.current) {
        struct PciRoutingBus* bus = &tree.buses[tree.current];
        tree.error = pcReadPciRouting(bus->node, bus->bus, &bus->routing);
        if (tree.error) { break; }
        if (!tree.current) { pending.present = bus->routing.present; }
        pending.count += bus->routing.count; // At most 256 buses with 1024 routes each.
        uacpi_status status = uacpi_namespace_for_each_child(bus->node, readBridge, NULL,
            UACPI_OBJECT_DEVICE_BIT, 1, &tree);
        if (!tree.error && status != UACPI_STATUS_OK) { tree.error = evaluationError("bridge namespace", status); }
    }
    if (!tree.error && pending.count) {
        pending.routes = uacpi_kernel_alloc((uacpi_size)pending.count * sizeof(*pending.routes));
        if (!pending.routes) { tree.error = "Cannot allocate PCI firmware routing tree"; }
        else {
            unsigned offset = 0;
            for (unsigned i = 0; i < tree.count; ++i) {
                const struct PcPciRouting* routing = &tree.buses[i].routing;
                if (routing->count) {
                    memcpy(pending.routes + offset, routing->routes, routing->count * sizeof(*routing->routes));
                    offset += routing->count;
                }
            }
        }
    }
    for (unsigned i = 0; i < tree.count; ++i) { pcFreePciRouting(&tree.buses[i].routing); }
    uacpi_kernel_free(tree.buses);
    if (tree.error) { pcFreePciRouting(&pending); }
    else { *result = pending; }
    return tree.error;
}
