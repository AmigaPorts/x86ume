/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/acpi_devicetree.h"

#include <uacpi/acpi.h>
#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/tables.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>
#include "emu68/pc/acpi_interrupt.h"
#include "emu68/pc/pci_mapping.h"
#include "emu68/pc/pci_resources.h"
#include "emu68/pc/io_ports.h"
#include "emu68/x86_64/mmu.h"
#include "support.h"

struct AcpiTreeAllocation {
    struct AcpiTreeAllocation* next;
    size_t size;
};

struct AcpiTreeBuilder {
    struct PcAcpiTree tree;
    const char* error;
    uint32_t size;
};

static struct PcAcpiTree published;

static void* allocate(struct AcpiTreeBuilder* builder, size_t size)
{
    if (builder->error) { return NULL; }
    // FDT lengths and offsets are 32 bit. Include allocation overhead as a
    // conservative bound before appending anything to the detached snapshot.
    size_t header = sizeof(struct AcpiTreeAllocation);
    if (size > UINT32_MAX - header || size + header > UINT32_MAX - builder->size) {
        builder->error = "ACPI device tree is too large";
        return NULL;
    }
    struct AcpiTreeAllocation* block = uacpi_kernel_alloc(header + size);
    if (!block) { builder->error = "Cannot allocate ACPI device tree"; return NULL; }
    block->size = header + size;
    block->next = builder->tree.allocations;
    builder->tree.allocations = block;
    builder->size += header + size;
    bzero(block + 1, size);
    return block + 1;
}

void pcFreeAcpiTree(struct PcAcpiTree* tree)
{
    if (!tree) { return; }
    struct AcpiTreeAllocation* block = tree->allocations;
    while (block) {
        struct AcpiTreeAllocation* next = block->next;
        uacpi_kernel_free(block);
        block = next;
    }
    *tree = (struct PcAcpiTree){0};
}

static of_node_t* makeNode(struct AcpiTreeBuilder* builder, of_node_t* parent, const char* name)
{
    size_t size = strlen(name) + 1;
    of_node_t* node = allocate(builder, sizeof(*node) + size);
    if (!node) { return NULL; }
    node->on_name = (char*)(node + 1);
    memcpy(node->on_name, name, size);
    if (parent) { dt_add_node(parent, node); }
    return node;
}

static void property(struct AcpiTreeBuilder* builder, of_node_t* node,
    const char* name, const void* data, size_t size)
{
    if (builder->error) { return; }
    size_t length = strlen(name) + 1;
    if (size > UINT32_MAX - sizeof(of_property_t) - length) {
        builder->error = "ACPI property is too large";
        return;
    }
    of_property_t* prop = allocate(builder, sizeof(*prop) + length + size);
    if (!prop) { return; }
    prop->op_name = (char*)(prop + 1);
    memcpy(prop->op_name, name, length);
    prop->op_length = size;
    prop->op_value = size ? prop->op_name + length : NULL;
    if (size) { memcpy(prop->op_value, data, size); }
    prop->op_next = node->on_properties;
    node->on_properties = prop;
}

static void textProperty(struct AcpiTreeBuilder* builder, of_node_t* node,
    const char* name, const char* text)
{
    property(builder, node, name, text, strlen(text) + 1);
}

static void integerProperty(struct AcpiTreeBuilder* builder, of_node_t* node,
    const char* name, uint64_t value, unsigned cells)
{
    uint32_t data[2] = {BE32(value >> 32), BE32(value)};
    property(builder, node, name, data + 2 - cells, cells * 4);
}

static void evaluationError(struct AcpiTreeBuilder* builder, of_node_t* node,
    const char* name, uacpi_status status)
{
    if (status == UACPI_STATUS_OUT_OF_MEMORY) {
        builder->error = "Cannot evaluate ACPI device description: out of memory";
        return;
    }
    // A defective firmware method must not hide the device, its other
    // properties, or its children. Keep the error distinct from method absence.
    char error_name[40];
    size_t length = strlen(name);
    if (length + sizeof("-error") > sizeof(error_name)) {
        builder->error = "ACPI property name is too long";
        return;
    }
    memcpy(error_name, name, length);
    memcpy(error_name + length, "-error", sizeof("-error"));
    textProperty(builder, node, error_name, uacpi_status_to_string(status));
}

static int hasObject(struct AcpiTreeBuilder* builder, of_node_t* node,
    uacpi_namespace_node* source, const char* method, const char* name)
{
    if (builder->error) { return 0; }
    uacpi_namespace_node* object;
    uacpi_status status = uacpi_namespace_node_find(source, method, &object);
    if (status == UACPI_STATUS_OK) { return 1; }
    if (status != UACPI_STATUS_NOT_FOUND) { evaluationError(builder, node, name, status); }
    return 0;
}

static void identifier(struct AcpiTreeBuilder* builder, of_node_t* node,
    uacpi_namespace_node* source, const char* method, const char* name,
    uacpi_status (*evaluate)(uacpi_namespace_node*, uacpi_id_string**))
{
    if (!hasObject(builder, node, source, method, name)) { return; }
    uacpi_id_string* value = NULL;
    uacpi_status status = evaluate(source, &value);
    if (status == UACPI_STATUS_OK) { property(builder, node, name, value->value, value->size); }
    else { evaluationError(builder, node, name, status); }
    uacpi_free_id_string(value);
}

static void compatibleIds(struct AcpiTreeBuilder* builder, of_node_t* node, uacpi_namespace_node* source)
{
    if (!hasObject(builder, node, source, "_CID", "acpi,cid")) { return; }
    uacpi_pnp_id_list* list = NULL;
    uacpi_status status = uacpi_eval_cid(source, &list);
    if (status != UACPI_STATUS_OK) {
        evaluationError(builder, node, "acpi,cid", status);
        return;
    }
    size_t length = 0;
    for (uint32_t i = 0; i < list->num_ids; ++i) {
        if (list->ids[i].size > UINT32_MAX - length) {
            builder->error = "ACPI compatible ID list is too large";
            break;
        }
        length += list->ids[i].size;
    }
    char* data = builder->error ? NULL : uacpi_kernel_alloc(length ? length : 1);
    if (!data && !builder->error) { builder->error = "Cannot allocate ACPI compatible IDs"; }
    if (data) {
        size_t offset = 0;
        for (uint32_t i = 0; i < list->num_ids; ++i) {
            memcpy(data + offset, list->ids[i].value, list->ids[i].size);
            offset += list->ids[i].size;
        }
        property(builder, node, "acpi,cid", data, length);
        uacpi_kernel_free(data);
    }
    uacpi_free_pnp_id_list(list);
}

static void dependencies(struct AcpiTreeBuilder* builder, of_node_t* node, uacpi_namespace_node* source)
{
    if (!hasObject(builder, node, source, "_DEP", "acpi,dep")) { return; }
    uacpi_object* object = NULL;
    uacpi_object_array entries = {0};
    const char** paths = NULL;
    size_t count = 0, length = 0;
    uacpi_status status = uacpi_eval_simple_package(source, "_DEP", &object);
    if (status == UACPI_STATUS_OK) { status = uacpi_object_get_package(object, &entries); }
    if (status != UACPI_STATUS_OK) { goto done; }
    if (entries.count > UINT32_MAX / sizeof(*paths)) {
        builder->error = "ACPI dependency list is too large";
        goto done;
    }
    if (entries.count) {
        paths = uacpi_kernel_alloc(entries.count * sizeof(*paths));
        if (!paths) { status = UACPI_STATUS_OUT_OF_MEMORY; goto done; }
    }
    for (size_t i = 0; i < entries.count; ++i) {
        uacpi_namespace_node* target;
        status = uacpi_object_resolve_as_aml_namepath(entries.objects[i], source, &target);
        if (status != UACPI_STATUS_OK) { goto done; }
        uacpi_object_type type;
        status = uacpi_namespace_node_type(target, &type);
        if (status != UACPI_STATUS_OK) { goto done; }
        if (type != UACPI_OBJECT_DEVICE) { status = UACPI_STATUS_TYPE_MISMATCH; goto done; }
        paths[count] = uacpi_namespace_node_generate_absolute_path(target);
        if (!paths[count]) { status = UACPI_STATUS_OUT_OF_MEMORY; goto done; }
        size_t size = strlen(paths[count++]) + 1;
        if (size > UINT32_MAX - length) {
            builder->error = "ACPI dependency paths are too large";
            goto done;
        }
        length += size;
    }
    // Copy the complete list before interpreter shutdown. Preserve firmware
    // order and disabled targets; initialization policy belongs to the guest.
    // Never publish a partial list when one reference cannot be resolved.
    char* data = uacpi_kernel_alloc(length ? length : 1);
    if (!data) { status = UACPI_STATUS_OUT_OF_MEMORY; goto done; }
    size_t offset = 0;
    for (size_t i = 0; i < count; ++i) {
        size_t size = strlen(paths[i]) + 1;
        memcpy(data + offset, paths[i], size);
        offset += size;
    }
    property(builder, node, "acpi,dep", data, length);
    uacpi_kernel_free(data);
done:
    for (size_t i = 0; i < count; ++i) { uacpi_free_absolute_path(paths[i]); }
    uacpi_kernel_free(paths);
    uacpi_object_unref(object);
    if (status != UACPI_STATUS_OK) { evaluationError(builder, node, "acpi,dep", status); }
}

static void number(struct AcpiTreeBuilder* builder, of_node_t* node,
    uacpi_namespace_node* source, const char* method, const char* name)
{
    if (!hasObject(builder, node, source, method, name)) { return; }
    uacpi_u64 value;
    uacpi_status status = uacpi_eval_simple_integer(source, method, &value);
    if (status == UACPI_STATUS_OK) { integerProperty(builder, node, name, value, 2); }
    else { evaluationError(builder, node, name, status); }
}

static void assignedResources(struct AcpiTreeBuilder* builder, of_node_t* node,
    const struct PcPciMemoryMapping* mappings, uint32_t mapping_count,
    const struct PcAcpiMadt* madt, const struct PcInterruptDomain* domains);

static void bufferProperty(struct AcpiTreeBuilder* builder, of_node_t* node,
    uacpi_namespace_node* source, const char* method, const char* name)
{
    if (!hasObject(builder, node, source, method, name)) { return; }
    uacpi_object* object = NULL;
    uacpi_data_view buffer;
    uacpi_status status = uacpi_eval_simple_buffer(source, method, &object);
    if (status == UACPI_STATUS_OK) { status = uacpi_object_get_buffer(object, &buffer); }
    if (status == UACPI_STATUS_OK) {
        // Preserve the ACPI wire bytes. Register translations are published separately.
        property(builder, node, name, buffer.const_data, buffer.length);
    } else { evaluationError(builder, node, name, status); }
    uacpi_object_unref(object);
}

static int hasPnpId(of_node_t* node, const char* property_name, const char* id)
{
    const of_property_t* prop = dt_find_property(node, property_name);
    if (!prop) { return 0; }
    // Both identifier() and compatibleIds() store complete NUL-terminated IDs.
    const char* ids = prop->op_value;
    for (size_t i = 0; i < prop->op_length; i += strlen(ids + i) + 1) {
        if (!strcmp(ids + i, id)) { return 1; }
    }
    return 0;
}

static int staticObject(struct AcpiTreeBuilder* builder, of_node_t* node,
    uacpi_namespace_node* source, const char* path, const char* name, uacpi_object_type expected)
{
    uacpi_namespace_node* object;
    uacpi_object_type type;
    uacpi_status status = uacpi_namespace_node_find(source, path, &object);
    if (status == UACPI_STATUS_NOT_FOUND) { return 0; }
    if (status == UACPI_STATUS_OK) {
        status = uacpi_namespace_node_type(object, &type);
    }
    if (status != UACPI_STATUS_OK) {
        evaluationError(builder, node, name, status);
        return 0;
    }
    return type == expected && !uacpi_namespace_node_is_alias(object);
}

static void eventDescriptions(struct AcpiTreeBuilder* builder, of_node_t* node, uacpi_namespace_node* source)
{
    // Snapshot only data objects. Some firmware implements _WDG as a method
    // with side effects. A package-valued _GPE refers to a separate GPE block.
    if ((hasPnpId(node, "acpi,hid", "PNP0C09") || hasPnpId(node, "acpi,cid", "PNP0C09")) &&
        staticObject(builder, node, source, "_GPE", "acpi,gpe", UACPI_OBJECT_INTEGER)) {
        number(builder, node, source, "_GPE", "acpi,gpe");
    }
    if ((hasPnpId(node, "acpi,hid", "PNP0C14") || hasPnpId(node, "acpi,cid", "PNP0C14")) &&
        staticObject(builder, node, source, "_WDG", "acpi,wdg", UACPI_OBJECT_BUFFER)) {
        bufferProperty(builder, node, source, "_WDG", "acpi,wdg");
    }
}

static void hidDescriptorAddress(struct AcpiTreeBuilder* builder, of_node_t* node, uacpi_namespace_node* source)
{
    // HID over I2C 1.0, firmware device-specific method, revision 1.
    static const uint8_t uuid[] = {0xf7, 0xf6, 0xdf, 0x3c, 0x67, 0x42, 0x55, 0x45,
        0xad, 0x05, 0xb3, 0x0a, 0x3d, 0x89, 0x38, 0xde};
    static const char name[] = "hid-descr-addr";
    if ((!hasPnpId(node, "acpi,cid", "PNP0C50") && !hasPnpId(node, "acpi,hid", "PNP0C50")) ||
        !hasObject(builder, node, source, "_DSM", name)) { return; }

    uacpi_object* argv[] = {
        uacpi_object_create_buffer((uacpi_data_view){.const_bytes = uuid, .length = sizeof(uuid)}),
        uacpi_object_create_integer(1), uacpi_object_create_integer(0),
        uacpi_object_create_package((uacpi_object_array){0})
    };
    uacpi_object_array args = {.objects = argv, .count = 4};
    uacpi_object* mask = NULL;
    uacpi_data_view bytes;
    uacpi_status status = UACPI_STATUS_OUT_OF_MEMORY;
    if (argv[0] && argv[1] && argv[2] && argv[3]) {
        status = uacpi_eval_buffer(source, "_DSM", &args, &mask);
        if (status == UACPI_STATUS_OK) { status = uacpi_object_get_buffer(mask, &bytes); }
        if (status == UACPI_STATUS_OK && bytes.length && (bytes.const_bytes[0] & 3) == 3) {
            uacpi_u64 reg;
            status = uacpi_object_assign_integer(argv[2], 1);
            if (status == UACPI_STATUS_OK) { status = uacpi_eval_integer(source, "_DSM", &args, &reg); }
            if (status == UACPI_STATUS_OK) {
                if (reg <= UINT16_MAX) { integerProperty(builder, node, name, reg, 1); }
                else { status = UACPI_STATUS_INVALID_ARGUMENT; }
            }
        }
    }
    if (status != UACPI_STATUS_OK) { evaluationError(builder, node, name, status); }
    uacpi_object_unref(mask);
    for (unsigned i = 0; i < args.count; ++i) { uacpi_object_unref(argv[i]); }
}

static void objectInfo(struct AcpiTreeBuilder* builder, of_node_t* node,
    uacpi_namespace_node* source, uacpi_object_type type)
{
    if (type != UACPI_OBJECT_PROCESSOR && type != UACPI_OBJECT_POWER_RESOURCE) { return; }
    uacpi_object* object = NULL;
    uacpi_status status = uacpi_eval_simple(source, NULL, &object);
    if (status == UACPI_STATUS_OK && type == UACPI_OBJECT_PROCESSOR) {
        uacpi_processor_info info;
        status = uacpi_object_get_processor_info(object, &info);
        if (status == UACPI_STATUS_OK) {
            integerProperty(builder, node, "acpi,processor-id", info.id, 1);
            integerProperty(builder, node, "acpi,pblk-address", info.block_address, 2);
            integerProperty(builder, node, "acpi,pblk-length", info.block_length, 1);
        }
    } else if (status == UACPI_STATUS_OK) {
        uacpi_power_resource_info info;
        status = uacpi_object_get_power_resource_info(object, &info);
        if (status == UACPI_STATUS_OK) {
            integerProperty(builder, node, "acpi,system-level", info.system_level, 1);
            integerProperty(builder, node, "acpi,resource-order", info.resource_order, 1);
        }
    }
    if (status != UACPI_STATUS_OK) { evaluationError(builder, node, "acpi,object", status); }
    uacpi_object_unref(object);
}

static of_node_t* namespaceNode(struct AcpiTreeBuilder* builder, const char* path)
{
    of_node_t* parent = builder->tree.root;
    if (*path++ != '\\') { builder->error = "Invalid ACPI absolute path"; return NULL; }
    while (*path) {
        char name[5];
        unsigned length = 0;
        while (*path && *path != '.' && length < 4) { name[length++] = *path++; }
        if (length != 4 || (*path && *path != '.')) {
            builder->error = "Invalid ACPI namespace segment";
            return NULL;
        }
        name[length] = 0;
        of_node_t* node = parent->on_children;
        while (node && strcmp(node->on_name, name)) { node = node->on_next; }
        if (!node) { node = makeNode(builder, parent, name); }
        if (!node) { return NULL; }
        parent = node;
        if (*path) { ++path; }
    }
    return parent;
}

static uacpi_iteration_decision describeDevice(void* context, uacpi_namespace_node* source, uacpi_u32 depth)
{
    (void)depth;
    struct AcpiTreeBuilder* builder = context;
    const char* path = uacpi_namespace_node_generate_absolute_path(source);
    if (!path) { builder->error = "Cannot allocate ACPI device path"; return UACPI_ITERATION_DECISION_BREAK; }
    of_node_t* node = namespaceNode(builder, path);
    if (node) { textProperty(builder, node, "acpi,path", path); }
    uacpi_free_absolute_path(path);
    if (!node) { return UACPI_ITERATION_DECISION_BREAK; }
    uacpi_object_type type;
    uacpi_status status = uacpi_namespace_node_type(source, &type);
    if (status != UACPI_STATUS_OK) { builder->error = "Cannot read ACPI device type"; goto done; }
    const char* compatible;
    switch (type) {
        case UACPI_OBJECT_DEVICE: compatible = "acpi,device"; break;
        case UACPI_OBJECT_PROCESSOR: compatible = "acpi,processor"; break;
        case UACPI_OBJECT_THERMAL_ZONE: compatible = "acpi,thermal-zone"; break;
        case UACPI_OBJECT_POWER_RESOURCE: compatible = "acpi,power-resource"; break;
        default: builder->error = "ACPI device changed type during discovery"; goto done;
    }
    textProperty(builder, node, "compatible", compatible);
    objectInfo(builder, node, source, type);
    if (uacpi_namespace_node_is_alias(source)) { property(builder, node, "acpi,alias", NULL, 0); }
    identifier(builder, node, source, "_HID", "acpi,hid", uacpi_eval_hid);
    identifier(builder, node, source, "_UID", "acpi,uid", uacpi_eval_uid);
    identifier(builder, node, source, "_CLS", "acpi,cls", uacpi_eval_cls);
    compatibleIds(builder, node, source);
    dependencies(builder, node, source);
    number(builder, node, source, "_ADR", "acpi,adr");
    number(builder, node, source, "_SEG", "acpi,seg");
    number(builder, node, source, "_BBN", "acpi,bbn");
    number(builder, node, source, "_CCA", "acpi,cca");

    if (builder->error) { goto done; }
    // Missing Device/Processor._STA has the ACPI-defined default. Other
    // object kinds must not acquire invented device-state flags.
    uacpi_namespace_node* sta;
    uacpi_u64 state = 0x0f;
    status = uacpi_namespace_node_find(source, "_STA", &sta);
    int device_state = type == UACPI_OBJECT_DEVICE || type == UACPI_OBJECT_PROCESSOR;
    if (status == UACPI_STATUS_NOT_FOUND && device_state) { status = UACPI_STATUS_OK; }
    else if (status == UACPI_STATUS_OK) { status = uacpi_eval_simple_integer(sta, NULL, &state); }
    if (status == UACPI_STATUS_OK) {
        integerProperty(builder, node, "acpi,sta", state, 2);
        // PowerResource._STA returns its on/off state, not Device._STA flags.
        if (device_state) {
            textProperty(builder, node, "status", (state & 3) == 3 ? "okay" : "disabled");
            if (type == UACPI_OBJECT_DEVICE && (state & 3) == 3 && !uacpi_namespace_node_is_alias(source)) {
                hidDescriptorAddress(builder, node, source);
                eventDescriptions(builder, node, source);
            }
        }
    } else if (status != UACPI_STATUS_NOT_FOUND) {
        evaluationError(builder, node, "acpi,sta", status);
        textProperty(builder, node, "status", "fail");
    }
    bufferProperty(builder, node, source, "_CRS", "acpi,crs");
    // Keep active fixed MMIO free for identity translation when placing high BARs.
    // Decode the snapshot without evaluating firmware a second time.
    if (type == UACPI_OBJECT_DEVICE && status == UACPI_STATUS_OK && (state & 3) == 3 &&
        !uacpi_namespace_node_is_alias(source)) {
        assignedResources(builder, node, NULL, 0, NULL, NULL);
    }
    bufferProperty(builder, node, source, "_PRS", "acpi,prs");
    bufferProperty(builder, node, source, "_DMA", "acpi,dma");
    ++builder->tree.devices;
done:
    return builder->error ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}

static void firmwareTables(struct AcpiTreeBuilder* builder)
{
    size_t count = uacpi_table_count();
    if (count > UINT32_MAX) { builder->error = "Too many ACPI tables"; return; }
    of_node_t* parent = makeNode(builder, builder->tree.root, "tables");
    if (!parent) { return; }
    textProperty(builder, parent, "compatible", "acpi,tables");
    integerProperty(builder, parent, "acpi,table-count", count, 1);
    for (size_t i = 0; i < count && !builder->error; ++i) {
        // Signatures are not unique: firmware may supply several SSDTs or
        // OEM tables. Keep each installed table, in interpreter table order.
        char name[] = "table-00000000";
        for (unsigned digit = 0; digit < 8; ++digit) {
            name[6 + digit] = "0123456789abcdef"[(i >> (28 - 4 * digit)) & 15];
        }
        of_node_t* node = makeNode(builder, parent, name);
        if (!node) { break; }
        textProperty(builder, node, "compatible", "acpi,table");
        integerProperty(builder, node, "acpi,index", i, 1);
        uacpi_table table;
        uacpi_status status = uacpi_table_get_by_index(i, &table);
        if (status != UACPI_STATUS_OK) {
            evaluationError(builder, node, "acpi,table", status);
            continue;
        }
        // Get the original table, not the interpreter's sanitized FADT.
        // Signature and length are also the first fields of the special FACS
        // header. Its mutable fields are a snapshot, never shared guest state.
        char signature[5] = {0};
        memcpy(signature, table.hdr->signature, 4);
        textProperty(builder, node, "acpi,signature", signature);
        property(builder, node, "acpi,table", table.ptr, table.hdr->length);
        status = uacpi_table_unref(&table);
        if (status != UACPI_STATUS_OK && !builder->error) {
            builder->error = "Cannot release ACPI table snapshot reference";
        }
    }
}

const char* pcReadAcpiTree(struct PcAcpiTree* result)
{
    if (!result || result->root || result->allocations || result->devices ||
        result->registers || result->iommus || result->sci) {
        return "Invalid ACPI device-tree snapshot request";
    }
    if (uacpi_get_current_init_level() != UACPI_INIT_LEVEL_NAMESPACE_INITIALIZED) {
        return "ACPI namespace is not initialized";
    }
    struct AcpiTreeBuilder builder = {0};
    builder.tree.root = makeNode(&builder, NULL, "acpi");
    if (builder.tree.root) {
        textProperty(&builder, builder.tree.root, "compatible", "emu68,acpi-namespace");
        // The SCI has its own defaults for bus-conforming MADT flags.
        // Preserve the actual firmware route before releasing the interpreter.
        const struct PcAcpiSci* sci = pcAcpiCurrentSci();
        if (sci) {
            struct PcAcpiSci* copy = allocate(&builder, sizeof(*copy));
            if (copy) {
                *copy = *sci;
                builder.tree.sci = copy;
            }
        }

        uacpi_object_type_bits types = UACPI_OBJECT_DEVICE_BIT | UACPI_OBJECT_PROCESSOR_BIT |
            UACPI_OBJECT_THERMAL_ZONE_BIT | UACPI_OBJECT_POWER_RESOURCE_BIT;
        uacpi_status status = uacpi_namespace_for_each_child(uacpi_namespace_root(),
            describeDevice, NULL, types, UACPI_MAX_DEPTH_ANY, &builder);
        if (status != UACPI_STATUS_OK && !builder.error) { builder.error = "Cannot enumerate ACPI namespace"; }
        integerProperty(&builder, builder.tree.root, "acpi,device-count", builder.tree.devices, 1);
        if (!builder.error) { firmwareTables(&builder); }
    }
    if (builder.error) { pcFreeAcpiTree(&builder.tree); return builder.error; }
    *result = builder.tree;
    return NULL;
}

static of_node_t* nextNode(of_node_t* node, of_node_t* root)
{
    if (node->on_children) { return node->on_children; }
    while (node != root && !node->on_next) { node = node->on_parent; }
    return node == root ? NULL : node->on_next;
}

// Only fixed consumer resources become register ranges. SystemIO uses the
// installed port window; bridge apertures and externally supplied resources
// retain their raw descriptions without inventing a CPU memory address.
static int registerResource(const uacpi_resource* resource, uint64_t* address, uint64_t* size,
    int* writable, int* io)
{
    *io = 0;
    *writable = 1;
    const uacpi_resource_address_common* common = NULL;
    const uacpi_resource_source* source = NULL;
    uint64_t maximum = 0, translation = 0;
    switch (resource->type) {
        case UACPI_RESOURCE_TYPE_IO:
            if (resource->io.minimum != resource->io.maximum) { return 0; }
            *io = 1;
            *address = resource->io.minimum;
            *size = resource->io.length;
            break;
        case UACPI_RESOURCE_TYPE_FIXED_IO:
            *io = 1;
            *address = resource->fixed_io.address;
            *size = resource->fixed_io.length;
            break;
        case UACPI_RESOURCE_TYPE_FIXED_MEMORY32:
            *writable = resource->fixed_memory32.write_status;
            *address = resource->fixed_memory32.address;
            *size = resource->fixed_memory32.length;
            break;
        case UACPI_RESOURCE_TYPE_MEMORY24:
            if (resource->memory24.minimum != resource->memory24.maximum) { return 0; }
            *writable = resource->memory24.write_status;
            *address = (uint64_t)resource->memory24.minimum << 8;
            *size = (uint64_t)resource->memory24.length << 8;
            break;
        case UACPI_RESOURCE_TYPE_MEMORY32:
            if (resource->memory32.minimum != resource->memory32.maximum) { return 0; }
            *writable = resource->memory32.write_status;
            *address = resource->memory32.minimum;
            *size = resource->memory32.length;
            break;
        case UACPI_RESOURCE_TYPE_ADDRESS16:
            common = &resource->address16.common;
            source = &resource->address16.source;
            *address = resource->address16.minimum;
            maximum = resource->address16.maximum;
            *size = resource->address16.address_length;
            translation = resource->address16.translation_offset;
            break;
        case UACPI_RESOURCE_TYPE_ADDRESS32:
            common = &resource->address32.common;
            source = &resource->address32.source;
            *address = resource->address32.minimum;
            maximum = resource->address32.maximum;
            *size = resource->address32.address_length;
            translation = resource->address32.translation_offset;
            break;
        case UACPI_RESOURCE_TYPE_ADDRESS64:
            common = &resource->address64.common;
            source = &resource->address64.source;
            *address = resource->address64.minimum;
            maximum = resource->address64.maximum;
            *size = resource->address64.address_length;
            translation = resource->address64.translation_offset;
            break;
        case UACPI_RESOURCE_TYPE_ADDRESS64_EXTENDED:
            common = &resource->address64_extended.common;
            *address = resource->address64_extended.minimum;
            maximum = resource->address64_extended.maximum;
            *size = resource->address64_extended.address_length;
            translation = resource->address64_extended.translation_offset;
            break;
        default: return 0;
    }
    if (common) { *io = common->type == UACPI_RANGE_IO; }
    if (common && ((common->type != UACPI_RANGE_MEMORY && !*io) || common->direction != UACPI_CONSUMER ||
        common->decode_type != UACPI_POSITIVE_DECODE || !common->fixed_min_address ||
        !common->fixed_max_address || (*io ? (common->attribute.io.translation || common->attribute.io.translation_type) :
            common->attribute.memory.translation) || translation ||
        maximum < *address || !*size || *size - 1 != maximum - *address ||
        (source && (source->length || source->index_present)))) { return 0; }
    if (common && !*io) { *writable = common->attribute.memory.write_status; }
    return *size && *size - 1 <= UINT64_MAX - *address;
}

static int mappedMemory(uint64_t physical, uint64_t size, uint64_t address, int writable)
{
    // The original low Amiga address space and top configuration area are not
    // PC peripheral windows. In particular, standalone loading replaces low
    // mappings after platform discovery; do not advertise those as hardware.
    if (address < 0x1000000 || address >= UINT64_C(0xff000000) ||
        size > UINT64_C(0xff000000) - address) { return 0; }
    for (uint64_t done = 0; done < size;) {
        struct MmuMapping mapping;
        if (!mmuReadMapping(address + done, &mapping) || !mapping.user || (writable && !mapping.writable) ||
            mapping.physical != physical + done) { return 0; }
        done += mapping.size < size - done ? mapping.size : size - done;
    }
    return 1;
}

static int guestAddress(uint64_t physical, uint64_t size, int writable,
    const struct PcPciMemoryMapping* mappings, uint32_t count, uint32_t* address)
{
    // Prefer the platform's selected aliases, including windows above 4 GiB.
    // Verify the installed pages rather than treating a layout plan as access.
    for (uint32_t i = 0; i < count; ++i) {
        if (physical < mappings[i].physical) { continue; }
        uint64_t offset = physical - mappings[i].physical;
        if (offset >= mappings[i].size || size > mappings[i].size - offset ||
            offset > UINT32_MAX - mappings[i].address) { continue; }
        uint64_t candidate = mappings[i].address + offset;
        if (mappedMemory(physical, size, candidate, writable)) { *address = candidate; return 1; }
    }
    if (physical <= UINT32_MAX && mappedMemory(physical, size, physical, writable)) {
        *address = physical;
        return 1;
    }
    return 0;
}

static void assignedResources(struct AcpiTreeBuilder* builder, of_node_t* node,
    const struct PcPciMemoryMapping* mappings, uint32_t mapping_count,
    const struct PcAcpiMadt* madt, const struct PcInterruptDomain* domains)
{
    of_property_t* crs = dt_find_property(node, "acpi,crs");
    if (!crs || !crs->op_length || builder->error) { return; }
    const uint8_t* bytes = crs->op_value;
    // The smallest fixed-I/O descriptor needs four bytes. Reserve enough space
    // for register pairs and their original descriptor indices together.
    // Before the MADT domains and PCI layout exist, collect physical spans only.
    // Publication later checks the actual mappings and resolves interrupts.
    const int collecting = !madt;
    const struct PcAcpiRegister* spans = builder->tree.registers;
    size_t capacity = crs->op_length / 4 + 1;
    uint32_t* registers = collecting ? NULL : uacpi_kernel_alloc(capacity * 3 * sizeof(uint32_t));
    size_t irq_capacity = crs->op_length / 3 + 1;
    uint32_t* interrupts = collecting ? NULL : uacpi_kernel_alloc(irq_capacity * 4 * sizeof(uint32_t));
    if (!collecting && (!registers || !interrupts)) {
        uacpi_kernel_free(registers);
        uacpi_kernel_free(interrupts);
        builder->error = "Cannot allocate ACPI resource descriptions";
        return;
    }
    uint32_t* indices = collecting ? NULL : registers + capacity * 2;
    uint32_t* irq_indices = collecting ? NULL : interrupts + irq_capacity * 3;
    uint32_t count = 0, irq_count = 0, index = 0, offset = 0;
    const char* error = NULL;
    const char* irq_error = NULL;
    int end = 0;
    while (offset < crs->op_length) {
        uint8_t tag = bytes[offset];
        uint32_t remaining = crs->op_length - offset;
        uint32_t length;
        if (tag & 0x80) {
            if (remaining < 3) { error = "Truncated resource header"; break; }
            length = 3 + bytes[offset + 1] + ((uint32_t)bytes[offset + 2] << 8);
        } else { length = 1 + (tag & 7); }
        if (length > remaining) { error = "Truncated resource descriptor"; break; }
        if ((tag & 0xf8) == 0x78) {
            if (tag != 0x79 || length != remaining) { error = "Invalid resource EndTag"; break; }
            if (bytes[offset + 1]) {
                uint8_t checksum = 0;
                for (uint32_t i = 0; i < crs->op_length; ++i) { checksum += bytes[i]; }
                if (checksum) { error = "Invalid resource checksum"; break; }
            }
            end = 1;
            break;
        }
        if ((tag & 0xf8) == 0x30 || (tag & 0xf8) == 0x38) {
            error = "Dependent alternatives are not assigned registers";
            break;
        }
        if ((tag & 0xf8) == 0x40 || (tag & 0xf8) == 0x48 ||
            tag == 0x81 || tag == 0x85 || tag == 0x86 || tag == 0x87 ||
            tag == 0x88 || tag == 0x8a || tag == 0x8b) {
            uacpi_resource* resource = NULL;
            uacpi_data_view view = {.const_data = bytes + offset, .length = length};
            uacpi_status status = uacpi_get_resource_from_buffer(view, &resource);
            if (status != UACPI_STATUS_OK) {
                if (status == UACPI_STATUS_OUT_OF_MEMORY) { builder->error = "Cannot decode ACPI memory resource"; }
                error = uacpi_status_to_string(status);
                break;
            }
            uint64_t physical = 0, size = 0;
            uint32_t address;
            int writable, io;
            int fixed = registerResource(resource, &physical, &size, &writable, &io) && size <= UINT32_MAX;
            if (collecting) {
                if (fixed && !io && physical <= UINT32_MAX && size <= UINT64_C(0x100000000) - physical) {
                    struct PcAcpiRegister* span = allocate(builder, sizeof(*span));
                    if (span) {
                        *span = (struct PcAcpiRegister){spans, physical, size};
                        spans = span;
                    }
                }
            } else if (fixed && (io ? pcIoPortAddress(physical, size, &address) :
                    guestAddress(physical, size, writable, mappings, mapping_count, &address))) {
                registers[2 * count] = BE32(address);
                registers[2 * count + 1] = BE32(size);
                indices[count++] = BE32(index);
            }
            uacpi_free_resource(resource);
        }
        if (!collecting && !irq_error && ((tag & 0xf8) == 0x20 || tag == 0x89)) {
            uacpi_resource* resource = NULL;
            uacpi_data_view view = {.const_data = bytes + offset, .length = length};
            uacpi_status status = uacpi_get_resource_from_buffer(view, &resource);
            if (status != UACPI_STATUS_OK) {
                if (status == UACPI_STATUS_OUT_OF_MEMORY) { builder->error = "Cannot decode ACPI IRQ resource"; }
                irq_error = uacpi_status_to_string(status);
            } else {
                // Producer descriptors and empty disabled assignments are not
                // device interrupt inputs. _PRS alternatives are never used.
                int assigned = resource->type == UACPI_RESOURCE_TYPE_IRQ ? resource->irq.num_irqs != 0 :
                    resource->extended_irq.direction == UACPI_CONSUMER && resource->extended_irq.num_irqs != 0;
                struct PcAcpiIrq irq;
                if (assigned) { irq_error = pcReadAcpiIrq(resource, &irq); }
                uint32_t controller, input;
                if (assigned && !irq_error) {
                    // _PIC(1) was selected before the snapshot. Firmware
                    // resource numbers already use the APIC global model.
                    irq_error = pcResolveInterrupt(madt, domains, irq.number, &controller, &input);
                }
                if (assigned && !irq_error) {
                    interrupts[3 * irq_count] = BE32(controller);
                    interrupts[3 * irq_count + 1] = BE32(input);
                    interrupts[3 * irq_count + 2] = BE32(irq.sense);
                    irq_indices[irq_count++] = BE32(index);
                }
                uacpi_free_resource(resource);
            }
        }
        offset += length;
        ++index;
    }
    if (!error && !end) { error = "Missing resource EndTag"; }
    if (collecting) {
        if (!error && !builder->error) {
            builder->tree.registers = spans;
        }
        return;
    }
    if (error) { textProperty(builder, node, "acpi,reg-error", error); }
    else if (count) {
        property(builder, node, "reg", registers, count * 2 * sizeof(uint32_t));
        property(builder, node, "acpi,reg-index", indices, count * sizeof(uint32_t));
    }
    if (error || irq_error) { textProperty(builder, node, "acpi,interrupt-error", error ? error : irq_error); }
    else if (irq_count) {
        property(builder, node, "interrupts-extended", interrupts, irq_count * 3 * sizeof(uint32_t));
        property(builder, node, "acpi,interrupt-index", irq_indices, irq_count * sizeof(uint32_t));
    }
    uacpi_kernel_free(registers);
    uacpi_kernel_free(interrupts);
}

struct IommuBuilder {
    struct AcpiTreeBuilder builder;
    struct PcIommuWindow** tail;
    const uint8_t* table;
    of_node_t* node;
};

static const char* collectIommu(void* context, const uint8_t* table, uint32_t index,
    uint64_t physical, uint32_t size)
{
    struct IommuBuilder* plan = context;
    struct AcpiTreeBuilder* builder = &plan->builder;

    // Match the exact checked firmware bytes to the detached uACPI snapshot.
    // Never use a signature alone to grant access to a physical register.
    if (plan->table != table) {
        uint32_t length;
        memcpy(&length, table + 4, sizeof(length));
        plan->table = table;
        plan->node = NULL;
        of_node_t* root = builder->tree.root;
        for (of_node_t* node = root; node; node = nextNode(node, root)) {
            of_property_t* raw = dt_find_property(node, "acpi,table");
            if (!raw || raw->op_length < 4) {
                continue;
            }

            const uint8_t* bytes = raw->op_value;
            if (bytes[0] != table[0] || bytes[1] != table[1] || bytes[2] != table[2] || bytes[3] != table[3]) {
                continue;
            }
            if (plan->node || raw->op_length != length) {
                return "Ambiguous ACPI IOMMU table";
            }
            for (uint32_t i = 4; i < length; ++i) {
                if (bytes[i] != table[i]) {
                    return "Changed ACPI IOMMU table";
                }
            }
            plan->node = node;
        }
        if (!plan->node) {
            return "Missing ACPI IOMMU table snapshot";
        }
    }

    struct PcIommuWindow* window = allocate(builder, sizeof(*window));
    if (!window) {
        return builder->error;
    }
    window->node = plan->node;
    window->physical = physical;
    window->index = index;
    window->size = size;
    *plan->tail = window;
    plan->tail = &window->next;
    return NULL;
}

static const char* describeIommus(struct AcpiTreeBuilder* builder)
{
    struct PcIommuWindow* first = builder->tree.iommus;
    while (first) {
        uint32_t count = 0;
        struct PcIommuWindow* end = first;
        while (end && end->node == first->node) {
            ++count;
            end = end->next;
        }

        // Match the reg/acpi,reg-index pairs already used for _CRS.
        uint32_t* data = uacpi_kernel_alloc(count * 3 * sizeof(*data));
        if (!data) {
            return "Cannot allocate ACPI IOMMU register descriptions";
        }
        struct PcIommuWindow* window = first;
        for (uint32_t i = 0; i < count; ++i, window = window->next) {
            data[2 * i] = BE32(window->address);
            data[2 * i + 1] = BE32(window->size);
            data[2 * count + i] = BE32(window->index);
        }
        property(builder, first->node, "reg", data, count * 2 * sizeof(*data));
        property(builder, first->node, "acpi,reg-index", data + 2 * count, count * sizeof(*data));
        uacpi_kernel_free(data);
        if (builder->error) {
            return builder->error;
        }
        first = end;
    }
    return NULL;
}

const char* pcMapAcpiIommus(struct PcAcpiTree* tree, const struct PcAcpi* acpi)
{
    if (!tree || !tree->root || tree->iommus || !acpi) {
        return "Invalid ACPI IOMMU snapshot";
    }

    struct IommuBuilder plan = {.builder.tree = *tree};
    struct AcpiTreeBuilder* builder = &plan.builder;
    for (struct AcpiTreeAllocation* block = tree->allocations; block; block = block->next) {
        builder->size += block->size;
    }
    plan.tail = &builder->tree.iommus;
    const char* error = pcVisitAcpiIommus(acpi, collectIommu, &plan);
    struct PcIommuWindow* windows = builder->tree.iommus;
    const struct PcIommuWindow* previous = published.iommus;
    if (!error && (windows || previous)) {
        error = pcPrepareIommuWindows(windows, previous);
        if (!error) {
            error = describeIommus(builder);
            if (error && !previous) {
                pcReleaseIommuWindows(windows);
            } else if (!error && !previous) {
                error = pcInstallIommuWindows(windows);
            }
        }
    }
    *tree = builder->tree;
    return error;
}

static const char* describeResources(struct PcAcpiTree* tree,
    const struct PcPciMemoryMapping* mappings, uint32_t count,
    const struct PcAcpiMadt* madt, const uint32_t* input_counts)
{
    if (!madt || !madt->table || !madt->io_apic_count || !input_counts ||
        madt->io_apic_count > UINT32_MAX / sizeof(struct PcInterruptDomain)) {
        return "Missing ACPI interrupt domains";
    }
    struct PcInterruptDomain* domains = uacpi_kernel_alloc(madt->io_apic_count * sizeof(*domains));
    if (!domains) { return "Cannot allocate ACPI interrupt domains"; }
    const char* error = pcReadInterruptDomains(madt, input_counts, domains);
    if (error) { uacpi_kernel_free(domains); return error; }
    struct AcpiTreeBuilder builder = {.tree = *tree};
    for (struct AcpiTreeAllocation* block = tree->allocations; block; block = block->next) {
        builder.size += block->size;
    }
    if (pcIoPortBase()) {
        uint32_t window[] = {__builtin_bswap32(pcIoPortBase()), __builtin_bswap32(65536)};
        property(&builder, tree->root, "acpi,io-port-window", window, sizeof(window));
    }
    // Fixed events and FADT GPEs share the SCI. An EC's _GPE is a bit
    // number within a block, never an independent I/O APIC input.
    if (tree->sci) {
        const struct PcAcpiSci* sci = tree->sci;
        uint32_t controller, input;
        const char* irq_error = pcResolveInterrupt(madt, domains, sci->gsi, &controller, &input);

        if (irq_error) {
            textProperty(&builder, tree->root, "acpi,interrupt-error", irq_error);
        } else {
            uint32_t sense = sci->active_low ? (sci->level_triggered ? 1 : 3) : (sci->level_triggered ? 2 : 0);
            uint32_t cells[] = {BE32(controller), BE32(input), BE32(sense)};
            property(&builder, tree->root, "interrupts-extended", cells, sizeof(cells));
        }
    }

    // Namespace ancestry is not a hardware bus topology. Normalized registers
    // are in the guest CPU address space; every namespace scope is identity.
    for (of_node_t* node = tree->root; node && !builder.error; node = nextNode(node, tree->root)) {
        integerProperty(&builder, node, "#address-cells", 1, 1);
        integerProperty(&builder, node, "#size-cells", 1, 1);
        property(&builder, node, "ranges", NULL, 0);
        assignedResources(&builder, node, mappings, count, madt, domains);
    }
    uacpi_kernel_free(domains);
    if (builder.error) {
        // Remove only this attempt's prepended properties and allocations so
        // callers can free or retry the original complete snapshot.
        for (of_node_t* node = tree->root; node; node = nextNode(node, tree->root)) {
            while (node->on_properties) {
                of_property_t* prop = node->on_properties;
                if (strcmp(prop->op_name, "#address-cells") && strcmp(prop->op_name, "#size-cells") &&
                    strcmp(prop->op_name, "ranges") && strcmp(prop->op_name, "reg") &&
                    strcmp(prop->op_name, "acpi,reg-index") && strcmp(prop->op_name, "acpi,reg-error") &&
                    strcmp(prop->op_name, "interrupts-extended") && strcmp(prop->op_name, "acpi,interrupt-index") &&
                    strcmp(prop->op_name, "acpi,interrupt-error") && strcmp(prop->op_name, "acpi,io-port-window")) { break; }
                node->on_properties = prop->op_next;
            }
        }
        struct AcpiTreeAllocation* block = builder.tree.allocations;
        while (block != tree->allocations) {
            struct AcpiTreeAllocation* next = block->next;
            uacpi_kernel_free(block);
            block = next;
        }
        return builder.error;
    }
    *tree = builder.tree;
    return NULL;
}

static int sameTree(of_node_t* first, of_node_t* second)
{
    of_node_t* a = first;
    of_node_t* b = second;
    while (a && b) {
        if (strcmp(a->on_name, b->on_name) || !!a->on_children != !!b->on_children ||
            (a != first && !!a->on_next != !!b->on_next)) { return 0; }
        of_property_t* x = a->on_properties;
        of_property_t* y = b->on_properties;
        while (x && y) {
            if (strcmp(x->op_name, y->op_name) || x->op_length != y->op_length) { return 0; }
            const uint8_t* p = x->op_value;
            const uint8_t* q = y->op_value;
            for (uint32_t i = 0; i < x->op_length; ++i) { if (p[i] != q[i]) { return 0; } }
            x = x->op_next;
            y = y->op_next;
        }
        if (x || y) { return 0; }
        a = nextNode(a, first);
        b = nextNode(b, second);
    }
    return !a && !b;
}

const char* pcPublishAcpiTree(struct PcAcpiTree* tree,
    const struct PcPciMemoryMapping* mappings, uint32_t count,
    const struct PcAcpiMadt* madt, const uint32_t* input_counts)
{
    of_node_t* root = dt_find_node("/");
    if (!root || !tree || !tree->root || !tree->allocations || (count && !mappings)) {
        return "Missing ACPI device-tree snapshot";
    }
    of_node_t** entry = &root->on_children;
    while (*entry && strcmp((*entry)->on_name, "acpi")) { entry = &(*entry)->on_next; }
    if (*entry && *entry != published.root) { return "Supplied /acpi conflicts with runtime ACPI namespace"; }
    const char* error = describeResources(tree, mappings, count, madt, input_counts);
    if (error) { return error; }
    // Re-evaluate firmware on every call, but retain stable node identities and
    // storage when the new snapshot is identical to the published description.
    if (*entry && sameTree(published.root, tree->root)) {
        pcFreeAcpiTree(tree);
        kprintf("[ACPI] Retained %u namespace devices in device tree\n", published.devices);
        return NULL;
    }
    tree->root->on_parent = root;
    tree->root->on_next = *entry ? (*entry)->on_next : NULL;
    *entry = tree->root;
    pcFreeAcpiTree(&published);
    published = *tree;
    *tree = (struct PcAcpiTree){0};
    kprintf("[ACPI] Published %u namespace devices in device tree\n", published.devices);
    return NULL;
}
