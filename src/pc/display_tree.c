/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/display.h"
#include "devicetree.h"
#include "support.h"
#include "tlsf.h"

// Like generated PCI nodes, the description owns a single allocation. Publish
// only after all validation and allocation succeed; firmware nodes stay intact.
struct FramebufferTree {
    of_node_t node;
    of_property_t properties[7];
    char name[29];
    uint32_t reg[4], width, height, stride;
};

static unsigned cells(of_node_t* node, const char* name, unsigned fallback)
{
    of_property_t* property = dt_find_property(node, name);
    if (!property) { return fallback; }
    if (!property->op_value || property->op_length != 4) { return 0; }
    uint32_t value;
    memcpy(&value, property->op_value, 4);
    value = BE32(value);
    return value == 1 || value == 2 ? value : 0;
}

static void property(struct FramebufferTree* tree, unsigned index, const char* name,
    const void* value, unsigned size)
{
    of_property_t* p = &tree->properties[index];
    *p = (of_property_t) {tree->node.on_properties, (char*)name, (void*)value, size, true};
    tree->node.on_properties = p;
}

const char* pcDescribeFramebuffer(const struct PcDisplayInfo* display)
{
    of_node_t* chosen = dt_find_node("/chosen");
    if (!chosen || !display) { return "Missing framebuffer or chosen description"; }
    const struct PcFramebuffer* fb = &display->framebuffer;
    uint64_t size = (uint64_t)fb->pitch * fb->dimensions.height;
    unsigned ac = cells(chosen, "#address-cells", 2), sc = cells(chosen, "#size-cells", 1);
    if (!ac || !sc || !fb->address || !fb->dimensions.width || !fb->dimensions.height ||
        fb->pitch < 2u * fb->dimensions.width || !size || size > display->memory_size ||
        size - 1 > UINT64_MAX - fb->address ||
        (ac == 1 && (fb->address > UINT32_MAX || size - 1 > UINT32_MAX - fb->address))) {
        return "Invalid boot framebuffer description";
    }
    char name[29] = "framebuffer@";
    unsigned end = 12;
    for (unsigned nibble = 16; nibble-- > 0;) {
        unsigned digit = (fb->address >> (nibble * 4)) & 15;
        if (end != 12 || digit || !nibble) { name[end++] = "0123456789abcdef"[digit]; }
    }
    name[end] = 0;
    for (of_node_t* node = chosen->on_children; node; node = node->on_next) {
        if (!strcmp(node->on_name, name)) { return "Framebuffer description already exists"; }
    }
    struct FramebufferTree* tree = tlsf_malloc(tlsf, sizeof(*tree));
    if (!tree) { return "Cannot allocate framebuffer description"; }
    bzero(tree, sizeof(*tree));
    memcpy(tree->name, name, end + 1);
    tree->node.on_name = tree->name;
    unsigned n = 0;
    if (ac == 2) { tree->reg[n++] = BE32(fb->address >> 32); }
    tree->reg[n++] = BE32(fb->address);
    if (sc == 2) { tree->reg[n++] = BE32(size >> 32); }
    tree->reg[n++] = BE32(size);
    tree->width = BE32(fb->dimensions.width);
    tree->height = BE32(fb->dimensions.height);
    tree->stride = BE32(fb->pitch);
    property(tree, 0, "compatible", "simple-framebuffer", sizeof("simple-framebuffer"));
    property(tree, 1, "reg", tree->reg, n * 4);
    property(tree, 2, "width", &tree->width, 4);
    property(tree, 3, "height", &tree->height, 4);
    property(tree, 4, "stride", &tree->stride, 4);
    // Native display currently accepts RGB565 only. Describe that actual mode;
    // neither PCI identity nor preferred EDID timing determines these values.
    property(tree, 5, "format", "r5g6b5", sizeof("r5g6b5"));
    property(tree, 6, "little-endian", NULL, 0);
    dt_add_node(chosen, &tree->node);
    return NULL;
}
