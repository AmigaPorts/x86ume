/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/pci_bars.h"
#include <stddef.h>

struct BarSpan {
    uint64_t address, size;
    uint32_t flags;
};

static int readRegister(const struct PcPciBarAccess* access, uint32_t slot, unsigned offset,
    unsigned width, uint32_t* value)
{
    return access->read(access->context, slot + offset, width, value);
}

static int writeRegister(const struct PcPciBarAccess* access, uint32_t slot, unsigned offset,
    unsigned width, uint32_t value)
{
    return access->write(access->context, slot + offset, width, value);
}

static int matches(const struct PcPciBarAccess* access, uint32_t slot, unsigned offset,
    unsigned width, uint32_t value)
{
    uint32_t observed;
    return readRegister(access, slot, offset, width, &observed) && observed == value;
}

static int restored(const struct PcPciBarAccess* access, uint32_t slot, unsigned offset,
    unsigned width, uint32_t value)
{
    int written = writeRegister(access, slot, offset, width, value);
    return matches(access, slot, offset, width, value) && written;
}

static int probe(const struct PcPciBarAccess* access, uint32_t slot, unsigned offset,
    uint32_t low, uint32_t high, int wide, uint32_t probe_value,
    uint32_t* mask_low, uint32_t* mask_high)
{
    int good = writeRegister(access, slot, offset, 4, probe_value);
    if (good && wide) { good = writeRegister(access, slot, offset + 4, 4, UINT32_MAX); }
    if (good) { good = readRegister(access, slot, offset, 4, mask_low); }
    if (good && wide) { good = readRegister(access, slot, offset + 4, 4, mask_high); }

    // Both halves must be restored even if the previous transaction failed.
    if (wide && !restored(access, slot, offset + 4, 4, high)) { good = 0; }
    if (!restored(access, slot, offset, 4, low)) { good = 0; }
    return good;
}

static int decode(uint32_t low, uint32_t high, uint32_t mask_low, uint32_t mask_high,
    struct BarSpan* result)
{
    unsigned type = low & 6;
    uint64_t limit = type == 4 ? UINT64_MAX : type == 2 ? UINT64_C(0xfffff) : UINT32_MAX;
    uint64_t mask = (mask_low & ~UINT64_C(15)) | (type == 4 ? (uint64_t)mask_high << 32 : 0);
    uint64_t address = (low & ~UINT64_C(15)) | (type == 4 ? (uint64_t)high << 32 : 0);
    if ((mask_low & 15) != (low & 15) || (mask & ~limit) || (address & ~limit)) { return 0; }

    uint64_t size = ((~mask) & limit) + 1;
    if (!size || (size & (size - 1)) || mask != (limit & ~(size - 1)) ||
        (address & (size - 1)) || size - 1 > UINT64_MAX - address) { return 0; }
    *result = (struct BarSpan){address, size,
        (type == 4 ? UINT32_C(0x03000000) : UINT32_C(0x02000000)) |
        (low & 8 ? UINT32_C(0x40000000) : 0)};
    return 1;
}

static int restoreHeader(const struct PcPciBarAccess* access, uint32_t slot,
    const uint32_t* saved, unsigned count, unsigned rom_offset, uint32_t rom)
{
    // Retry an incomplete restoration before considering incoming decoding.
    for (unsigned i = count; i > 0; --i) {
        unsigned offset = 0x10 + 4 * (i - 1);
        if (!matches(access, slot, offset, 4, saved[i - 1])) {
            restored(access, slot, offset, 4, saved[i - 1]);
        }
    }
    if (!matches(access, slot, rom_offset, 4, rom)) {
        restored(access, slot, rom_offset, 4, rom);
    }

    int good = matches(access, slot, rom_offset, 4, rom) ||
        restored(access, slot, rom_offset, 4, rom);
    for (unsigned i = 0; i < count; ++i) {
        if (!matches(access, slot, 0x10 + 4 * i, 4, saved[i]) &&
            !restored(access, slot, 0x10 + 4 * i, 4, saved[i])) { good = 0; }
    }
    return good;
}

static const char* functionBars(const struct PcPciBarAccess* access, uint32_t slot, uint32_t header,
    const char* (*visit)(void*, uint64_t, uint64_t, uint32_t), void* context)
{
    unsigned count = (header & 0x7f) == 0 ? 6 : (header & 0x7f) == 1 ? 2 : 0;
    if (!count) { return NULL; }

    uint32_t saved[6], command, rom;
    unsigned rom_offset = count == 6 ? 0x30 : 0x38;
    if (!readRegister(access, slot, 4, 2, &command) ||
        !readRegister(access, slot, rom_offset, 4, &rom)) { return "Cannot read PCI command or ROM BAR"; }
    int rom_selected = (rom & 1) && (rom & UINT32_C(0xfffff800));
    if (rom_selected && access->select) {
        rom_selected = access->select(access->context, rom & UINT32_C(0xfffff800), UINT32_C(0x02000000));
        if (rom_selected < 0) { return "Assigned PCI ROM is outside firmware apertures"; }
    }
    unsigned selected[6] = {0};
    int needed = rom_selected;
    for (unsigned i = 0; i < count; ++i) {
        if (!readRegister(access, slot, 0x10 + 4 * i, 4, &saved[i])) { return "Cannot snapshot PCI BAR"; }
    }
    for (unsigned i = 0; i < count; ++i) {
        if (saved[i] & 1) { continue; } // Port BARs require no native MMIO mapping.
        unsigned type = saved[i] & 6;
        if (type == 6 || (type == 4 && i + 1 == count)) { return "Invalid PCI memory BAR header"; }
        unsigned index = i;
        uint32_t flags = type == 4 ? UINT32_C(0x03000000) : UINT32_C(0x02000000);
        if (saved[i] & 8) { flags |= UINT32_C(0x40000000); }
        uint64_t address = saved[i] & ~UINT64_C(15);
        if (type == 4) { address |= (uint64_t)saved[++i] << 32; }
        int selection = address && access->select ? access->select(access->context, address, flags) : !!address;
        if (selection < 0) { return "Assigned PCI BAR is outside firmware apertures"; }
        selected[index] = selection != 0;
        if (selection) { needed = 1; }
    }
    if (!needed) { return NULL; }

    uint32_t disabled = command & ~UINT32_C(3);
    if (disabled != command && !restored(access, slot, 4, 2, disabled)) {
        if (!restored(access, slot, 4, 2, command)) { return "PCI command restoration failed"; }
        return "Cannot exclude PCI decoding for BAR sizing";
    }

    struct BarSpan spans[7];
    unsigned span_count = 0;
    const char* error = NULL;
    for (unsigned i = 0; i < count && !error; ++i) {
        if (saved[i] & 1) { continue; }
        int wide = (saved[i] & 6) == 4;
        uint32_t high = wide ? saved[i + 1] : 0;
        if (selected[i]) {
            uint32_t low_mask = 0, high_mask = 0;
            if (!probe(access, slot, 0x10 + 4 * i, saved[i], high, wide,
                UINT32_MAX, &low_mask, &high_mask)) {
                error = "Cannot size and restore assigned PCI BAR";
            } else if (!decode(saved[i], high, low_mask, high_mask, &spans[span_count])) {
                error = "Invalid assigned PCI BAR size";
            } else { ++span_count; }
        }
        if (wide) { ++i; }
    }
    // Disabled ROMs do not need a CPU mapping. Never set the ROM enable bit
    // in the sizing value, including when restoring an enabled firmware ROM.
    if (!error && rom_selected) {
        uint32_t mask = 0, unused = 0;
        uint32_t address = rom & UINT32_C(0xfffff800);
        if (!probe(access, slot, rom_offset, rom, 0, 0, UINT32_C(0xfffff800), &mask, &unused)) {
            error = "Cannot size and restore assigned PCI ROM";
        } else {
            mask &= UINT32_C(0xfffff800);
            uint64_t size = (uint64_t)(~mask) + 1;
            if (!size || (size & (size - 1)) || size > UINT32_MAX ||
                (address & (size - 1)) || size > UINT64_C(0x100000000) - address) {
                error = "Invalid assigned PCI ROM size";
            } else {
                spans[span_count++] = (struct BarSpan){address, size, UINT32_C(0x02000000)};
            }
        }
    }
    // Never re-enable decoding if a BAR cannot be recovered. The caller must
    // stop bootstrap on this terminal hardware/configuration-access failure.
    if (!restoreHeader(access, slot, saved, count, rom_offset, rom)) {
        return "PCI BAR restoration failed; decoding remains disabled";
    }
    if (!restored(access, slot, 4, 2, command) &&
        !restored(access, slot, 4, 2, command)) { return "PCI command restoration failed"; }
    if (error) { return error; }

    for (unsigned i = 0; i < span_count; ++i) {
        error = visit(context, spans[i].address, spans[i].size, spans[i].flags);
        if (error) { return error; }
    }
    return NULL;
}

const char* pcVisitPciMemoryBars(const struct PcAcpiConfig* config,
    const struct PcPciBarAccess* access,
    const char* (*visit)(void*, uint64_t, uint64_t, uint32_t), void* context)
{
    if (!config || !access || !access->read || !access->write || !visit ||
        config->start_bus > config->end_bus) { return "Invalid PCI BAR sizing request"; }
    for (unsigned bus = config->start_bus; bus <= config->end_bus; ++bus) {
        for (unsigned device = 0; device < 32; ++device) {
            unsigned functions = 1;
            for (unsigned function = 0; function < functions; ++function) {
                uint32_t slot = ((bus - config->start_bus) << 20) | (device << 15) | (function << 12);
                uint32_t identity, header;
                if (!readRegister(access, slot, 0, 4, &identity)) { return "Cannot read PCI function identity"; }
                unsigned vendor = identity & 65535;
                if (vendor == 65535) { continue; }
                if (vendor == 0 || vendor == 1) { return "PCI function is not ready for BAR sizing"; }
                if (!readRegister(access, slot, 14, 1, &header)) { return "Cannot read PCI header type"; }
                if (!function && (header & 128)) { functions = 8; }
                const char* error = functionBars(access, slot, header, visit, context);
                if (error) { return error; }
            }
        }
    }
    return NULL;
}
