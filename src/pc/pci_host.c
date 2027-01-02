/* SPDX-License-Identifier: MPL-2.0 */
#include <uacpi/acpi.h>
#include <uacpi/uacpi.h>
#include <uacpi/kernel_api.h>
#include <uacpi/resources.h>
#include <uacpi/utilities.h>
#include "emu68/pc/pci_host.h"
#include "emu68/pc/pci_routing.h"
#include "support.h"

static const char* evaluationError(const char* method, uacpi_status status)
{
    kprintf("[ACPI] PCI root %s: %s\n", method, uacpi_status_to_string(status));
    return "Cannot evaluate PCI root description";
}

static const char* readNumber(uacpi_namespace_node* node, const char* name, unsigned maximum, unsigned* result)
{
    uacpi_namespace_node* object;
    uacpi_status status = uacpi_namespace_node_find(node, name, &object);
    if (status == UACPI_STATUS_NOT_FOUND) { *result = 0; return NULL; }
    if (status != UACPI_STATUS_OK) { return evaluationError(name, status); }
    uacpi_u64 number;
    status = uacpi_eval_simple_integer(object, NULL, &number);
    if (status != UACPI_STATUS_OK) { return evaluationError(name, status); }
    if (number > maximum) { return "PCI root identifier has reserved bits set"; }
    *result = number;
    return NULL;
}

void pcFreePciRoot(struct PcPciRoot* root)
{
    if (!root) { return; }
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    pcFreePciResources(&root->resources);
    pcFreePciRanges(&root->ranges);
    pcFreePciRanges(&root->assigned);
    pcFreePciInterrupts(&root->interrupts);
    uacpi_kernel_restore_interrupts(flags);
    *root = (struct PcPciRoot){0};
}

// Firmware can describe disabled chipset functions whose GSIs are outside the
// implemented I/O APIC inputs. Do not invent controller mappings for them. Keep
// valid routes for empty slots (including hotplug), and fail normally if an
// unroutable function is present. The complete ACPI snapshot remains unchanged.
static const char* filterAbsentInterrupts(const struct PcAcpiConfig* config,
    const struct PcAcpiMadt* madt, const uint32_t* input_counts, struct PcPciRouting* routing)
{
    uint32_t retained = 0;
    for (uint32_t i = 0; i < routing->count; ++i) {
        const struct PcPciRoute* route = &routing->routes[i];
        int covered = 0;
        for (uint32_t n = 0; n < madt->io_apic_count; ++n) {
            struct PcAcpiIoApic io;
            if (!pcAcpiIoApic(madt, n, &io) || !input_counts[n] ||
                io.gsi_base > UINT32_MAX - (input_counts[n] - 1)) {
                return "Invalid PCI interrupt domain";
            }
            if (route->irq.number >= io.gsi_base && route->irq.number - io.gsi_base < input_counts[n]) {
                covered = 1;
            }
        }
        if (!covered) {
            uacpi_pci_address address = {config->segment, route->device >> 8,
                (route->device >> 3) & 31, route->device & 7};
            uacpi_handle handle;
            uacpi_status status = uacpi_kernel_pci_device_open(address, &handle);
            if (status != UACPI_STATUS_OK) { return evaluationError("IRQ function config open", status); }
            uacpi_u16 vendor;
            status = uacpi_kernel_pci_read16(handle, 0, &vendor);
            uacpi_kernel_pci_device_close(handle);
            if (status != UACPI_STATUS_OK) { return evaluationError("IRQ function config read", status); }
            if (vendor == 1) { return evaluationError("IRQ function not ready", UACPI_STATUS_HARDWARE_TIMEOUT); }
            if (vendor == UINT16_MAX) { continue; }
        }
        routing->routes[retained++] = *route;
    }
    routing->count = retained;
    return NULL;
}

const char* pcReadPciRoot(uacpi_namespace_node* node, const struct PcAcpiMcfg* mcfg,
    const struct PcAcpiMadt* madt, const uint32_t* input_counts, struct PcPciRoot* result)
{
    if (!node || !mcfg || !madt || !input_counts || !result || result->config.address ||
        result->config.segment || result->config.start_bus || result->config.end_bus ||
        result->resources.windows || result->resources.count || result->ranges.entries || result->ranges.count ||
        result->assigned.entries || result->assigned.count ||
        result->interrupts.entries || result->interrupts.count || result->routing_present) {
        return "Invalid PCI root description request";
    }
    uacpi_u32 state;
    uacpi_status status = uacpi_eval_sta(node, &state);
    if (status != UACPI_STATUS_OK) { return evaluationError("_STA", status); }
    const unsigned required = ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_ENABLED;
    if ((state & required) != required) { return "PCI root is not present and enabled"; }
    unsigned segment, bus;
    const char* error = readNumber(node, "_SEG", UINT16_MAX, &segment);
    if (!error) { error = readNumber(node, "_BBN", UINT8_MAX, &bus); }
    if (error) { return error; }
    uacpi_resources* resources;
    status = uacpi_get_current_resources(node, &resources);
    if (status != UACPI_STATUS_OK) { return evaluationError("_CRS", status); }
    struct PcPciRoot pending = {0};
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    error = pcReadPciResources(resources, &pending.resources);
    if (!error) { error = pcPciConfigWindow(mcfg, segment, bus, &pending.resources, &pending.config); }
    if (!error) { error = pcPciMemoryRanges(&pending.resources, &pending.ranges); }
    uacpi_kernel_restore_interrupts(flags);
    uacpi_free_resources(resources);
    struct PcPciRouting routing = {0};
    if (!error) { error = pcReadPciTreeRouting(node, &pending.config, &routing); }
    if (!error) { error = filterAbsentInterrupts(&pending.config, madt, input_counts, &routing); }
    if (!error) {
        pending.routing_present = routing.present;
        // Absence is retained separately; an MSI-only root need not have _PRT.
        routing.present = 1;
        flags = uacpi_kernel_disable_interrupts();
        error = pcResolvePciInterrupts(madt, input_counts, &routing, &pending.interrupts);
        uacpi_kernel_restore_interrupts(flags);
    }
    pcFreePciRouting(&routing);
    if (error) { pcFreePciRoot(&pending); }
    else { *result = pending; }
    return error;
}

struct PciRootEntry {
    struct PciRootEntry* next;
    struct PcPciRoot root;
};

struct PciRootCollection {
    const struct PcAcpiMcfg* mcfg;
    const struct PcAcpiMadt* madt;
    const uint32_t* input_counts;
    struct PciRootEntry* first;
    struct PciRootEntry** tail;
    const char* error;
    uint32_t count;
};

static int rootId(const uacpi_id_string* id)
{
    return id && (!strcmp(id->value, "PNP0A03") || !strcmp(id->value, "PNP0A08"));
}

static const char* identifiesRoot(uacpi_namespace_node* node, int* matches)
{
    *matches = 0;
    uacpi_namespace_node* object;
    uacpi_status status = uacpi_namespace_node_find(node, "_HID", &object);
    if (status != UACPI_STATUS_NOT_FOUND) {
        if (status != UACPI_STATUS_OK) { return evaluationError("_HID lookup", status); }
        uacpi_id_string* id;
        status = uacpi_eval_hid(node, &id);
        if (status != UACPI_STATUS_OK) { return evaluationError("_HID", status); }
        *matches = rootId(id);
        uacpi_free_id_string(id);
        if (*matches) { return NULL; }
    }
    status = uacpi_namespace_node_find(node, "_CID", &object);
    if (status == UACPI_STATUS_NOT_FOUND) { return NULL; }
    if (status != UACPI_STATUS_OK) { return evaluationError("_CID lookup", status); }
    uacpi_pnp_id_list* ids;
    status = uacpi_eval_cid(node, &ids);
    if (status != UACPI_STATUS_OK) { return evaluationError("_CID", status); }
    for (uacpi_size i = 0; i < ids->num_ids; ++i) {
        if (rootId(&ids->ids[i])) { *matches = 1; break; }
    }
    uacpi_free_pnp_id_list(ids);
    return NULL;
}

static const char* checkRootPair(const struct PcPciRoot* first, const struct PcPciRoot* second)
{
    const struct PcAcpiConfig* a = &first->config;
    const struct PcAcpiConfig* b = &second->config;
    if (a->segment == b->segment && a->start_bus <= b->end_bus && b->start_bus <= a->end_bus) {
        return "PCI firmware roots have overlapping bus ownership";
    }
    uint64_t a_start = a->address + ((uint64_t)a->start_bus << 20);
    uint64_t a_end = a->address + (((uint64_t)a->end_bus + 1) << 20);
    uint64_t b_start = b->address + ((uint64_t)b->start_bus << 20);
    uint64_t b_end = b->address + (((uint64_t)b->end_bus + 1) << 20);
    if (a_start < b_end && b_start < a_end) { return "PCI firmware roots share configuration registers"; }
    for (uint32_t i = 0; i < first->interrupts.count; ++i) {
        const struct PcPciInterrupt* one = &first->interrupts.entries[i];
        for (uint32_t j = 0; j < second->interrupts.count; ++j) {
            const struct PcPciInterrupt* two = &second->interrupts.entries[j];
            if (one->controller == two->controller && one->input == two->input && one->sense != two->sense) {
                return "PCI roots disagree on shared interrupt polarity or trigger mode";
            }
        }
    }
    return NULL;
}

static uacpi_iteration_decision collectRoot(void* context, uacpi_namespace_node* node, uacpi_u32 depth)
{
    (void)depth;
    struct PciRootCollection* collection = context;
    uacpi_u32 state;
    uacpi_status status = uacpi_eval_sta(node, &state);
    if (status != UACPI_STATUS_OK) { collection->error = evaluationError("discovery _STA", status); goto failed; }
    // ACPI permits a functioning container to have children even when the
    // container itself is not present. An absent, nonfunctioning subtree is off.
    if (!(state & (ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_FUNCTIONING))) {
        return UACPI_ITERATION_DECISION_NEXT_PEER;
    }
    int matches;
    collection->error = identifiesRoot(node, &matches);
    if (collection->error) { goto failed; }
    if (!matches) { return UACPI_ITERATION_DECISION_CONTINUE; }
    const unsigned required = ACPI_STA_RESULT_DEVICE_PRESENT | ACPI_STA_RESULT_DEVICE_ENABLED;
    if ((state & required) != required) { return UACPI_ITERATION_DECISION_NEXT_PEER; }
    if (collection->count == UINT32_MAX / sizeof(struct PcPciRoot)) {
        collection->error = "Too many PCI firmware roots"; goto failed;
    }
    struct PciRootEntry* entry = uacpi_kernel_alloc(sizeof(*entry));
    if (!entry) { collection->error = "Cannot allocate PCI firmware root"; goto failed; }
    *entry = (struct PciRootEntry){0};
    collection->error = pcReadPciRoot(node, collection->mcfg, collection->madt,
        collection->input_counts, &entry->root);
    for (struct PciRootEntry* other = collection->first; other && !collection->error; other = other->next) {
        collection->error = checkRootPair(&other->root, &entry->root);
    }
    if (collection->error) {
        pcFreePciRoot(&entry->root);
        uacpi_kernel_free(entry);
        goto failed;
    }
    *collection->tail = entry;
    collection->tail = &entry->next;
    ++collection->count;
    return UACPI_ITERATION_DECISION_CONTINUE;
failed:
    return UACPI_ITERATION_DECISION_BREAK;
}

void pcFreePciRoots(struct PcPciRoots* roots)
{
    if (!roots) { return; }
    for (uint32_t i = 0; i < roots->count; ++i) { pcFreePciRoot(&roots->entries[i]); }
    uacpi_kernel_free(roots->entries);
    *roots = (struct PcPciRoots){0};
}

const char* pcReadPciRoots(uacpi_namespace_node* scope, const struct PcAcpiMcfg* mcfg,
    const struct PcAcpiMadt* madt, const uint32_t* input_counts, struct PcPciRoots* result)
{
    if (!scope || !mcfg || !madt || !input_counts || !result || result->entries || result->count) {
        return "Invalid PCI root collection request";
    }
    struct PciRootCollection collection = {.mcfg = mcfg, .madt = madt, .input_counts = input_counts};
    collection.tail = &collection.first;
    uacpi_status status = uacpi_namespace_for_each_child(scope, collectRoot, NULL,
        UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY, &collection);
    if (!collection.error && status != UACPI_STATUS_OK) {
        collection.error = evaluationError("root namespace", status);
    }
    struct PcPciRoots pending = {0};
    if (!collection.error && collection.count) {
        pending.entries = uacpi_kernel_alloc((uacpi_size)collection.count * sizeof(*pending.entries));
        if (!pending.entries) { collection.error = "Cannot allocate PCI root collection"; }
    }
    while (collection.first) {
        struct PciRootEntry* entry = collection.first;
        collection.first = entry->next;
        if (collection.error) { pcFreePciRoot(&entry->root); }
        else { pending.entries[pending.count++] = entry->root; }
        uacpi_kernel_free(entry);
    }
    if (!collection.error) { *result = pending; }
    return collection.error;
}
