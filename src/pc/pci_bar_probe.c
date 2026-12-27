/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/pci_bars.h"
#include "emu68/pc/display.h"
#include <stddef.h>

struct BarSpan {
    uint64_t address, size;
    uint32_t flags;
};

struct ProbeRegisters {
    unsigned device_status, power_control, msi, msix, shpc;
};

struct BarSnapshot {
    const struct PcPciBarAccess* access;
    const uint64_t* sizes;
    uint32_t slot, identity, header, command, disabled;
    uint32_t fixed_class_revision, sata_layout;
    uint32_t bars[6], rom;
    uint32_t forwarding[7], bridge_routing;
    unsigned forwarding_count;
    unsigned count, rom_offset, power_state;
    struct ProbeRegisters registers;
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

// Permit a second read during recovery only when the first read failed.
// Never retry a successful read that showed a different value.
static int readConfigField(const struct PcPciBarAccess* access, uint32_t slot, unsigned offset,
    unsigned width, uint32_t* value, int retry)
{
    return readRegister(access, slot, offset, width, value) ||
        (retry && readRegister(access, slot, offset, width, value));
}

static int matches(const struct PcPciBarAccess* access, uint32_t slot, unsigned offset,
    unsigned width, uint32_t value)
{
    uint32_t observed;

    return readConfigField(access, slot, offset, width, &observed, 1) && observed == value;
}

static int sameFunction(const struct BarSnapshot* saved, uint32_t command)
{
    return matches(saved->access, saved->slot, 0, 4, saved->identity) &&
        matches(saved->access, saved->slot, 14, 1, saved->header) &&
        matches(saved->access, saved->slot, 4, 2, command);
}

// A secondary bus in reset can hide active children from the scan. Track
// ISA Enable, VGA Enable and VGA 16-bit Decode, ignoring unrelated status.
static int readBridgeRouting(const struct PcPciBarAccess* access, uint32_t slot, uint32_t* routing, int retry)
{
    uint32_t control;

    if (!readConfigField(access, slot, 0x3e, 2, &control, retry) || (control & 0x40)) {
        return 0;
    }

    *routing = control & 0x1c;
    return 1;
}

static int sameBridgeRouting(const struct BarSnapshot* saved, int retry)
{
    uint32_t routing;

    return !saved->forwarding_count ||
        (readBridgeRouting(saved->access, saved->slot, &routing, retry) && routing == saved->bridge_routing);
}

// Between the two writes to a 64-bit BAR, the low dword must still
// return the first mask. Every other assignment must remain unchanged.
static int checkAssignments(const struct BarSnapshot* saved, uint32_t command,
    unsigned mask_offset, uint32_t mask)
{
    for (unsigned i = 0; i < saved->count; ++i) {
        unsigned offset = 0x10 + 4 * i;
        uint32_t expected = offset == mask_offset ? mask : saved->bars[i];

        if (!matches(saved->access, saved->slot, offset, 4, expected)) {
            return 0;
        }
    }

    for (unsigned i = 0; i < saved->forwarding_count; ++i) {
        unsigned offset = 0x18 + 4 * i;

        if (!matches(saved->access, saved->slot, offset, offset == 0x1c ? 2 : 4, saved->forwarding[i])) {
            return 0;
        }
    }

    return matches(saved->access, saved->slot, saved->rom_offset, 4, saved->rom) && sameFunction(saved, command);
}

static int sameAssignments(const struct BarSnapshot* saved, uint32_t command)
{
    return sameBridgeRouting(saved, 1) && checkAssignments(saved, command, 0, 0);
}

static int restoreBar(const struct BarSnapshot* saved, unsigned offset, uint32_t value,
    const uint32_t* mask)
{
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if ((mask && !matches(saved->access, saved->slot, offset, 4, *mask)) ||
            !sameFunction(saved, saved->disabled)) {
            return 0;
        }

        int written = writeRegister(saved->access, saved->slot, offset, 4, value);
        if (matches(saved->access, saved->slot, offset, 4, value)) {
            return written && !attempt;
        }
        if (!mask && written) {
            return 0;
        }
    }

    return 0;
}

// PCIe Device Status bit 5 can remain set after bus mastering stops. A
// pending completion blocks new probes, never restoration of an earlier write.
static int requestsIdle(const struct PcPciBarAccess* access, uint32_t slot, unsigned device_status)
{
    uint32_t status;

    return !device_status ||
        (readRegister(access, slot, device_status, 2, &status) && !(status & 0x20));
}

// Only PMCSR PowerState must stay stable. Leave PME status, enables and
// power transitions to firmware and the device driver.
static int readPowerState(const struct BarSnapshot* saved, unsigned* state)
{
    uint32_t value;

    if (!readRegister(saved->access, saved->slot, saved->registers.power_control, 2, &value) ||
        value == UINT16_MAX) {
        return 0;
    }

    *state = value & 3;
    return 1;
}

static int samePower(const struct BarSnapshot* saved)
{
    unsigned state;

    return !saved->registers.power_control || (readPowerState(saved, &state) && state == saved->power_state);
}

// Read the ID and Message Control together. Function Mask does not
// relinquish an enabled MSI-X table. A failed sample cannot permit writes.
static int messageState(const struct PcPciBarAccess* access, uint32_t slot, const struct ProbeRegisters* regs)
{
    uint32_t msi = 0, msix = 0;

    if ((regs->msi && (!readRegister(access, slot, regs->msi, 4, &msi) || (msi & 255) != 0x05)) ||
        (regs->msix && (!readRegister(access, slot, regs->msix, 4, &msix) || (msix & 255) != 0x11))) {
        return -1;
    }

    return (msi & 0x00010000) || (msix & 0x80000000);
}

static int sameCapabilities(const struct BarSnapshot* saved, int restoring);

// Firmware can resize another BAR while decoding is off, including
// between the two mask writes for a 64-bit BAR.
static int canProbe(const struct BarSnapshot* saved, unsigned mask_offset, uint32_t mask)
{
    const struct PcPciBarAccess* access = saved->access;
    uint32_t slot = saved->slot;

    return requestsIdle(access, slot, saved->registers.device_status) && samePower(saved) &&
        sameCapabilities(saved, 0) && !messageState(access, slot, &saved->registers) &&
        sameBridgeRouting(saved, 0) && checkAssignments(saved, saved->disabled, mask_offset, mask);
}

static int probe(const struct BarSnapshot* saved, unsigned offset,
    uint32_t low, uint32_t high, int wide, uint32_t probe_value,
    uint32_t* mask_low, uint32_t* mask_high)
{
    const struct PcPciBarAccess* access = saved->access;
    uint32_t slot = saved->slot;
    uint32_t disabled = saved->disabled;

    if (!sameAssignments(saved, disabled) || !canProbe(saved, 0, 0)) {
        return 0;
    }

    // Keep the first response as the condition for restoring the low
    // dword, even if the upper write or a later status check fails.
    int have_low = writeRegister(access, slot, offset, 4, probe_value) &&
        readRegister(access, slot, offset, 4, mask_low);
    int good = have_low;
    int high_attempted = 0;

    if (good && wide) {
        // Some devices expose both sizing masks on the low write. Leave
        // an already visible upper mask untouched and verify it below.
        uint32_t observed;

        if (!readRegister(access, slot, offset + 4, 4, &observed) || !sameFunction(saved, disabled)) {
            good = 0;
        } else if (observed == high) {
            high_attempted = canProbe(saved, offset, *mask_low);
            good = high_attempted && writeRegister(access, slot, offset + 4, 4, UINT32_MAX);
        } else if (observed != UINT32_MAX) {
            good = 0;
        }
    }

    int have_high = good && wide && readRegister(access, slot, offset + 4, 4, mask_high);
    good = good && (!wide || have_high);

    // Recover only registers touched by this probe. Never rewrite a different
    // assignment just because it no longer agrees with the snapshot.
    if (high_attempted && !restoreBar(saved, offset + 4, high, have_high ? mask_high : NULL)) {
        good = 0;
    }

    if (!restoreBar(saved, offset, low, have_low ? mask_low : NULL)) {
        good = 0;
    }

    // A changed address can look like a mask. The original upper dword
    // must reappear with the low assignment before we accept the pair.
    if (good && wide && !high_attempted) {
        return *mask_high == UINT32_MAX && matches(access, slot, offset + 4, 4, high);
    }

    return good;
}

// Links can run backwards. Check every dword through the status register
// against the complete set of conventional capability headers.
static int containsRegister(uint64_t seen, unsigned start, unsigned offset)
{
    for (unsigned i = start + 4; i <= start + offset; i += 4) {
        if (i >= 256 || (seen & (UINT64_C(1) << (i >> 2)))) {
            return 0;
        }
    }

    return 1;
}

static int findStatusRegisters(const struct PcPciBarAccess* access, uint32_t slot,
    struct ProbeRegisters* regs, int restoring)
{
    uint32_t status, next;
    uint64_t seen = 0;
    unsigned power = 0, express = 0, shpc = 0;

    *regs = (struct ProbeRegisters){0};

    if (!readConfigField(access, slot, 6, 2, &status, restoring) || status == UINT16_MAX) {
        return 0;
    }
    if (!(status & 16)) {
        return 1;
    }
    if (!readConfigField(access, slot, 0x34, 1, &next, restoring) || !next) {
        return 0;
    }

    while (next) {
        uint32_t header;

        if (next < 0x40 || next > 0xfc || (next & 3)) {
            return 0;
        }

        uint64_t bit = UINT64_C(1) << (next >> 2);
        if ((seen & bit) || !readConfigField(access, slot, next, 2, &header, restoring) ||
            (header & 255) == 255) {
            return 0;
        }
        if ((header & 255) == 0x10) {
            if (express) {
                return 0;
            }
            express = next;
        } else if ((header & 255) == 0x01) {
            if (power) {
                return 0;
            }
            power = next;
        } else if ((header & 255) == 0x05) {
            if (regs->msi) {
                return 0;
            }
            regs->msi = next;
        } else if ((header & 255) == 0x0c) {
            // Ignore duplicate SHPC capabilities for fixed-size discovery.
            shpc = shpc ? UINT32_MAX : next;
        } else if ((header & 255) == 0x11) {
            if (regs->msix) {
                return 0;
            }
            regs->msix = next;
        }

        seen |= bit;
        next = header >> 8;
    }

    if ((express && !containsRegister(seen, express, 10)) ||
        (power && !containsRegister(seen, power, 4))) {
        return 0;
    }

    regs->device_status = express ? express + 10 : 0;
    regs->power_control = power ? power + 4 : 0;
    if (shpc && shpc != UINT32_MAX && containsRegister(seen, shpc, 4)) {
        regs->shpc = shpc;
    }

    return 1;
}

// Discovery and the read-only bridge check must visit the same functions.
// Slots are relative to the host's first bus, even for a nested bridge.
static const char* readFunction(const struct PcPciBarAccess* access, uint32_t slot,
    unsigned* functions, uint32_t* identity, uint32_t* header)
{
    if (!readRegister(access, slot, 0, 4, identity)) {
        return "Cannot read PCI function identity";
    }

    unsigned vendor = *identity & 65535;
    if (vendor == 65535) {
        return NULL;
    }
    if (vendor <= 1) {
        return "PCI function is not ready for BAR sizing";
    }
    if (!readRegister(access, slot, 14, 1, header)) {
        return "Cannot read PCI header type";
    }
    if (!(slot & 0x7000) && (*header & 128)) {
        *functions = 8;
    }

    return NULL;
}

// A bridge's decode bits also control forwarding. Check all buses in its
// live interval, including devices whose own BARs need no native mapping.
static int checkBridge(const struct PcAcpiConfig* config, struct BarSnapshot* saved, int* downstream_master)
{
    const struct PcPciBarAccess* access = saved->access;
    uint32_t current;

    if (!readBridgeRouting(access, saved->slot, &saved->bridge_routing, 0)) {
        return 0;
    }

    // Type 1 bus numbers and forwarding windows. Exclude Secondary Status.
    saved->forwarding_count = sizeof(saved->forwarding) / sizeof(saved->forwarding[0]);
    for (unsigned i = 0; i < saved->forwarding_count; ++i) {
        unsigned offset = 0x18 + 4 * i;

        if (!readRegister(access, saved->slot, offset, offset == 0x1c ? 2 : 4, &saved->forwarding[i])) {
            return 0;
        }
    }

    if (!(saved->command & 3)) {
        return 1;
    }

    uint32_t numbers = saved->forwarding[0];
    unsigned primary = numbers & 255;
    unsigned secondary = (numbers >> 8) & 255;
    unsigned subordinate = (numbers >> 16) & 255;

    if ((secondary || subordinate) && (primary != config->start_bus + (saved->slot >> 20) ||
        primary >= secondary || secondary > subordinate || subordinate > config->end_bus)) {
        return 0;
    }

    for (unsigned bus = secondary; bus && bus <= subordinate; ++bus) {
        for (unsigned device = 0; device < 32; ++device) {
            unsigned functions = 1;
            uint32_t base = ((bus - config->start_bus) << 20) | (device << 15);

            for (unsigned i = 0; i < functions; ++i) {
                uint32_t slot = base + (i << 12);
                uint32_t identity, header, command, routing;
                struct ProbeRegisters regs;

                if (readFunction(access, slot, &functions, &identity, &header)) {
                    return 0;
                }
                if ((identity & 65535) == 65535) {
                    continue;
                }
                if ((header & 127) > 1 || !readRegister(access, slot, 4, 2, &command) || command == UINT16_MAX ||
                    !findStatusRegisters(access, slot, &regs, 0) || !requestsIdle(access, slot, regs.device_status) ||
                    messageState(access, slot, &regs) ||
                    ((header & 127) == 1 && !readBridgeRouting(access, slot, &routing, 0)) ||
                    !matches(access, slot, 0, 4, identity) || !matches(access, slot, 14, 1, header) ||
                    !matches(access, slot, 4, 2, command)) {
                    return 0;
                }

                if (command & 4) {
                    *downstream_master = 1;
                }
            }
        }
    }

    return readRegister(access, saved->slot, 0x18, 4, &current) && current == numbers;
}

static int capabilityHeader(const uint32_t* seen, unsigned offset)
{
    unsigned word = offset / 4;
    return (seen[word / 32] & (UINT32_C(1) << (word % 32))) != 0;
}

// PCI Express Base Specification, Resizable BAR capability (0015h).
// Read the current size, never the largest supported size. Each entry
// describes the lower dword of a memory BAR, in arbitrary index order.
// A missing capability leaves the zeroed sizes intact. An invalid table
// cannot justify falling back to sizing writes.
static int readResizableBars(const struct BarSnapshot* saved, uint64_t* sizes, int restoring)
{
    uint32_t seen[32] = {0};
    unsigned capability = 0;
    unsigned entries = 0;

    for (unsigned next = 0x100; next;) {
        uint32_t header;

        if (next < 0x100 || (next & 3) || capabilityHeader(seen, next) ||
            !readConfigField(saved->access, saved->slot, next, 4, &header, restoring) ||
            header == UINT32_MAX) {
            return 0;
        }
        if (!header) {
            return next == 0x100;
        }

        unsigned word = next / 4;
        seen[word / 32] |= UINT32_C(1) << (word % 32);

        if ((header & 65535) == 0x15) {
            if (capability || ((header >> 16) & 15) != 1) {
                return 0;
            }
            capability = next;
        }
        next = header >> 20;
    }

    if (!capability) {
        return 1;
    }

    unsigned memory = 0;
    for (unsigned i = 0; i < saved->count; ++i) {
        uint32_t bar = saved->bars[i];
        if (!(bar & 1) && (bar & 6) != 2) {
            memory |= 1u << i;
            if ((bar & 6) == 4) {
                ++i;
            }
        }
    }

    unsigned offset = capability + 4;
    do {
        uint32_t supported, control;

        if (offset > 4096 - 8 || capabilityHeader(seen, offset) || capabilityHeader(seen, offset + 4) ||
            !readRegister(saved->access, saved->slot, offset, 4, &supported) ||
            !readRegister(saved->access, saved->slot, offset + 4, 4, &control)) {
            return 0;
        }

        if (!entries) {
            entries = (control >> 5) & 7;
            if (!entries || entries > saved->count) {
                return 0;
            }
        }

        unsigned index = control & 7;
        unsigned size = (control >> 8) & 63;
        // The first size bitmap covers 1 MiB through 128 TiB, already
        // beyond the physical window supported by this platform.
        if (!(memory & (1u << index)) || size >= 28 || !(supported & (UINT32_C(1) << (4 + size)))) {
            return 0;
        }
        memory &= ~(1u << index);
        sizes[index] = UINT64_C(0x100000) << size;
        offset += 8;
    } while (--entries);

    return 1;
}

// Intel 100 Series/C230 PCH-H, 332691-001EN sections 14.1.10-13,
// 14.1.26, 15.1.9-10, 18.1.11 and 20.1.12-13. Only describe assigned
// memory for the native mapping pass. Leave port decoding and ownership alone.
static int readPchSizes(struct BarSnapshot* snapshot, uint64_t* sizes)
{
    const uint32_t* bars = snapshot->bars;

    if ((snapshot->slot >> 20) || snapshot->count != 6 || snapshot->rom) {
        return 1;
    }

    uint32_t expected_class;
    switch (snapshot->identity) {
        case 0xa1028086:
            expected_class = 0x010601;
            break;
        case 0xa1218086:
            expected_class = 0x058000;
            break;
        case 0xa1238086:
            expected_class = 0x0c0500;
            break;
        case 0xa12f8086:
            expected_class = 0x0c0330;
            break;
        case 0xa1318086:
            expected_class = 0x118000;
            break;
        case 0xa13a8086:
        case 0xa13b8086:
            expected_class = 0x078000;
            break;
        default:
            return 1;
    }

    uint32_t revision;
    if (!readRegister(snapshot->access, snapshot->slot, 8, 4, &revision)) {
        return 0;
    }

    if ((revision >> 8) != expected_class) {
        return 1;
    }

    if (snapshot->identity == 0xa1218086) {
        // PM_DATA_BAR is a 32-bit memory BAR with bits 13:4 fixed at zero.
        if (!bars[0] || (bars[0] & 15) || bars[1] || bars[2] || bars[3] || bars[4] || bars[5]) {
            return 1;
        }

        sizes[0] = 16384;
    } else if (snapshot->identity == 0xa1238086) {
        // SMBMBAR implements bits 63:8. SBA at 0x20 is a separate I/O BAR.
        if ((bars[0] & 15) != 4 || bars[2] || bars[3] || (bars[4] & 0xffff001f) != 1 || bars[5]) {
            return 1;
        }

        sizes[0] = 256;
    } else if (snapshot->identity != 0xa1028086) {
        if ((bars[0] & 15) != 4 || bars[2] || bars[3] || bars[4] || bars[5]) {
            return 1;
        }

        // The xHCI MBAR spans 64 KiB, the thermal and MEI BARs span 4 KiB.
        sizes[0] = snapshot->identity == 0xa12f8086 ? 65536 : 4096;
    } else {
        if (!bars[0] || !bars[1] || !bars[5] ||
            ((bars[0] | bars[1] | bars[5]) & 15) || (bars[2] & 3) != 1 ||
            (bars[3] & 3) != 1 || (bars[4] & 0xffff001f) != 1) {
            return 1;
        }

        uint32_t control;
        if (!readRegister(snapshot->access, snapshot->slot, 0x9c, 4, &control)) {
            return 0;
        }

        // SATAGC.SMS selects AHCI. MSS and ASSEL select the MSI-X
        // table and AHCI register lengths independently.
        unsigned table = (control >> 3) & 3;
        unsigned abar = control & 7;
        if ((control & 0x10000) || table == 3 || abar == 7) {
            return 0;
        }

        snapshot->sata_layout = control & 31;
        sizes[0] = 32768u >> table;
        sizes[1] = 256;
        sizes[5] = abar ? 8192u << abar : 2048;
    }

    snapshot->fixed_class_revision = revision;
    return 1;
}

// QEMU pci-bridge 1b36:0001 revision 0 exposes its 31-slot SHPC in a
// 256-byte BAR0. The SHPC capability alone gives no size on other bridges.
static int readQemuBridgeSize(struct BarSnapshot* snapshot, uint64_t* sizes)
{
    const struct ProbeRegisters* regs = &snapshot->registers;
    if (snapshot->identity != 0x00011b36 || snapshot->count != 2 || snapshot->rom ||
        !regs->shpc || regs->device_status || (snapshot->bars[0] & 15) != 4) {
        return 1;
    }

    uint32_t revision;
    if (!readRegister(snapshot->access, snapshot->slot, 8, 4, &revision)) {
        return 0;
    }
    if (revision == 0x06040000) {
        snapshot->fixed_class_revision = revision;
        sizes[0] = 256;
    }

    return 1;
}

static int sameCapabilities(const struct BarSnapshot* saved, int restoring)
{
    // A newly visible register invalidates the snapshot just like a moved
    // one. In either case we have no valid status sample at that offset.
    struct ProbeRegisters regs;
    if (!findStatusRegisters(saved->access, saved->slot, &regs, restoring) ||
        regs.device_status != saved->registers.device_status || regs.power_control != saved->registers.power_control ||
        regs.msi != saved->registers.msi || regs.msix != saved->registers.msix) {
        return 0;
    }
    if (saved->fixed_class_revision) {
        uint32_t current;
        if (regs.shpc != saved->registers.shpc ||
            !readRegister(saved->access, saved->slot, 8, 4, &current) || current != saved->fixed_class_revision) {
            return 0;
        }

        return saved->identity != 0xa1028086 ||
            (readRegister(saved->access, saved->slot, 0x9c, 4, &current) &&
                (current & 0x1001f) == saved->sata_layout);
    }
    if (!regs.device_status) {
        return 1;
    }

    // An initially empty size table must stay empty throughout the probe.
    uint64_t current[6] = {0};
    if (!readResizableBars(saved, current, restoring)) {
        return 0;
    }

    for (unsigned i = 0; i < saved->count; ++i) {
        if (saved->sizes[i] != current[i]) {
            return 0;
        }
    }

    return 1;
}

static int describeBar(uint32_t low, uint32_t high, uint64_t size, struct BarSpan* result)
{
    unsigned type = low & 6;
    uint64_t limit = type == 4 ? UINT64_MAX : type == 2 ? UINT64_C(0xfffff) : UINT32_MAX;
    uint64_t address = (low & ~UINT64_C(15)) | (type == 4 ? (uint64_t)high << 32 : 0);

    if (!size || (size & (size - 1)) || address > limit ||
        (address & (size - 1)) || size - 1 > limit - address) {
        return 0;
    }

    *result = (struct BarSpan){address, size,
        (type == 4 ? UINT32_C(0x03000000) : UINT32_C(0x02000000)) |
        (low & 8 ? UINT32_C(0x40000000) : 0)};
    return 1;
}

static int decode(uint32_t low, uint32_t high, uint32_t mask_low, uint32_t mask_high,
    struct BarSpan* result)
{
    unsigned type = low & 6;
    uint64_t limit = type == 4 ? UINT64_MAX : type == 2 ? UINT64_C(0xfffff) : UINT32_MAX;
    uint64_t mask = (mask_low & ~UINT64_C(15)) | (type == 4 ? (uint64_t)mask_high << 32 : 0);

    if ((mask_low & 15) != (low & 15) || (mask & ~limit)) {
        return 0;
    }

    return describeBar(low, high, ((~mask) & limit) + 1, result);
}

static const char* readSnapshot(struct BarSnapshot* snapshot)
{
    const struct PcPciBarAccess* access = snapshot->access;
    uint32_t slot = snapshot->slot;

    if (!readRegister(access, slot, 4, 2, &snapshot->command) ||
        !readRegister(access, slot, snapshot->rom_offset, 4, &snapshot->rom)) {
        return "Cannot read PCI command or ROM BAR";
    }

    for (unsigned i = 0; i < snapshot->count; ++i) {
        if (!readRegister(access, slot, 0x10 + 4 * i, 4, &snapshot->bars[i])) {
            return "Cannot snapshot PCI BAR";
        }
    }

    return NULL;
}

static const char* sizeBars(const struct PcAcpiConfig* config, struct BarSnapshot snapshot,
    unsigned* selected, int check_only, struct BarSpan* spans)
{
    const struct PcPciBarAccess* access = snapshot.access;
    uint32_t slot = snapshot.slot;
    unsigned count = snapshot.count;
    unsigned rom_offset = snapshot.rom_offset;
    uint32_t rom = snapshot.rom;
    int rom_selected = selected[count];
    const uint32_t* saved = snapshot.bars;
    uint32_t command = snapshot.command;
    uint32_t disabled = command;
    const char* error = NULL;
    uint64_t sizes[6] = {0};
    unsigned probes_left = rom_selected != 0;

    // Validate live sizes before deciding whether to touch decoding,
    // even when bus mastering is off.
    const struct ProbeRegisters* regs = &snapshot.registers;
    if (!findStatusRegisters(access, slot, &snapshot.registers, 0)) {
        return "Cannot determine PCI status registers for BAR sizing";
    }
    snapshot.sizes = sizes;
    if (regs->device_status && !readResizableBars(&snapshot, sizes, 0)) {
        return "Cannot read PCIe Resizable BAR sizes";
    }
    if (config && !regs->device_status && !readPchSizes(&snapshot, sizes)) {
        return "Cannot determine Intel PCH BAR sizes";
    }

    int messages = messageState(access, slot, regs);
    if (messages < 0) {
        return "Cannot read PCI message interrupt state for BAR sizing";
    }
    if (!(command & 4) && !messages && !readQemuBridgeSize(&snapshot, sizes)) {
        return "Cannot determine PCI bridge BAR size";
    }

    for (unsigned i = 0; i < count; ++i) {
        if (!selected[i]) {
            continue;
        }
        int wide = (saved[i] & 6) == 4;
        uint32_t high = wide ? saved[i + 1] : 0;

        if (!sizes[i] && ((command & 4) || messages) && wide && access->cover) {
            uint64_t address = ((uint64_t)high << 32) | (saved[i] & ~UINT32_C(15));
            error = access->cover(access->context, address);
            if (error) {
                return error;
            }

            selected[i] = 0;
            continue;
        }

        if (!sizes[i]) {
            ++probes_left;
            continue;
        }

        if (!describeBar(saved[i], high, sizes[i], &spans[i])) {
            if (count == 2 && snapshot.fixed_class_revision) {
                return "Invalid PCI bridge BAR size";
            }
            return snapshot.fixed_class_revision ? "Invalid Intel PCH BAR size" : "Invalid PCIe Resizable BAR size";
        }
        if (access->check) {
            error = access->check(access->context, spans[i].address, spans[i].size, spans[i].flags);
            if (error) {
                return error;
            }
        }
    }

    // Keep checking forwarding and downstream requests in both passes
    // even when the bridge's own BAR needs no sizing writes.
    int check_handoff = probes_left || (count == 2 && snapshot.fixed_class_revision);
    int check_power = check_handoff && regs->power_control;
    int check_messages = check_handoff && (regs->msi || regs->msix);
    int downstream_master = 0;

    if (check_handoff) {
        if (command & 4) {
            return "Cannot size PCI bus master without firmware handoff";
        }
        if (messages) {
            return "Cannot size PCI BARs with message interrupts enabled";
        }

        if (check_power && !readPowerState(&snapshot, &snapshot.power_state)) {
            return "Cannot read PCI power state for BAR sizing";
        }

        if (count == 2 && !checkBridge(config, &snapshot, &downstream_master)) {
            return "Cannot disable PCI bridge forwarding for BAR sizing";
        }

        if (downstream_master && probes_left) {
            // A wide BAR occupies both bridge slots. Cover it without
            // interrupting forwarding or reporting the bound as a size.
            if (!access->cover || rom_selected || (saved[0] & 7) != 4) {
                return "Cannot size PCI bridge BAR with downstream bus mastering enabled";
            }

            uint64_t address = ((uint64_t)saved[1] << 32) | (saved[0] & ~UINT32_C(15));
            error = access->cover(access->context, address);
            if (error) {
                return error;
            }

            // Record the read-only choice in both preflight and collection.
            selected[0] = 0;
            probes_left = 0;
        } else if (probes_left) {
            // Only memory BARs and the expansion ROM are selected. Keep port
            // I/O live, including any downstream I/O window on a bridge.
            disabled &= ~2u;
        }
        snapshot.disabled = disabled;

        if (access->prepare) {
            struct PcPciProbeState state = {
                .slot = slot, .identity = snapshot.identity, .header = snapshot.header,
                .command = command, .rom = rom, .device_status = regs->device_status,
                .power_control = regs->power_control, .power_state = snapshot.power_state,
                .msi = regs->msi, .msix = regs->msix,
                .bridge_routing = snapshot.bridge_routing,
                .selected = (rom_selected != 0) << count
            };

            for (unsigned i = 0; i < count; ++i) {
                state.bars[i] = saved[i];
                state.sizes[i] = sizes[i];
                state.selected |= selected[i] << i;
            }
            for (unsigned i = 0; i < snapshot.forwarding_count; ++i) {
                state.forwarding[i] = snapshot.forwarding[i];
            }

            error = access->prepare(access->context, &state);
            if (error) {
                return error;
            }
        }
    }

    // A fully described function needs a second sample even in the
    // read-only pass. Mixed functions are checked at each write below.
    if ((check_only && !probes_left && !downstream_master && !sameCapabilities(&snapshot, 0)) ||
        !sameAssignments(&snapshot, command)) {
        return "PCI configuration changed before BAR sizing";
    }

    // The read-only pass also checks devices with decoding already off.
    // They will go straight to a mask write in the sizing pass.
    if (downstream_master || disabled != command || (check_only && probes_left)) {
        if (!requestsIdle(access, slot, regs->device_status)) {
            return "Cannot confirm PCIe requests completed before BAR sizing";
        }
        if (!samePower(&snapshot) || !sameCapabilities(&snapshot, 0) || messageState(access, slot, regs) ||
            !sameAssignments(&snapshot, command)) {
            return "PCI configuration changed before disabling decoding";
        }
    }

    if (check_only || downstream_master) {
        return NULL;
    }

    if (disabled != command && !writeRegister(access, slot, 4, 2, disabled)) {
        error = "Cannot exclude PCI decoding for BAR sizing";
    }

    for (unsigned i = 0; i < count && !error; ++i) {
        if (!selected[i] || sizes[i]) {
            continue;
        }

        int wide = (saved[i] & 6) == 4;
        uint32_t high = wide ? saved[i + 1] : 0;
        uint32_t low_mask = 0, high_mask = 0;

        --probes_left;
        if (!probe(&snapshot, 0x10 + 4 * i, saved[i], high, wide,
            UINT32_MAX, &low_mask, &high_mask)) {
            error = "Cannot size and restore assigned PCI BAR";
        } else if (!decode(saved[i], high, low_mask, high_mask, &spans[i])) {
            error = "Invalid assigned PCI BAR size";
        } else if (probes_left && access->check) {
            // Stop before touching another BAR or the ROM. Leave command
            // restoration to the common path even if this span is invalid.
            error = access->check(access->context, spans[i].address, spans[i].size, spans[i].flags);
        }
    }
    // Disabled ROMs do not need a CPU mapping. Never set the ROM enable bit
    // in the sizing value, including when restoring an enabled firmware ROM.
    if (!error && rom_selected) {
        uint32_t mask = 0, unused = 0;
        uint32_t address = rom & UINT32_C(0xfffff800);
        if (!probe(&snapshot, rom_offset, rom, 0, 0, UINT32_C(0xfffff800), &mask, &unused)) {
            error = "Cannot size and restore assigned PCI ROM";
        } else {
            mask &= UINT32_C(0xfffff800);
            uint64_t size = (uint64_t)(~mask) + 1;
            if (!size || (size & (size - 1)) || size > UINT32_MAX ||
                (address & (size - 1)) || size > UINT64_C(0x100000000) - address) {
                error = "Invalid assigned PCI ROM size";
            } else {
                spans[count] = (struct BarSpan){address, size, UINT32_C(0x02000000)};
            }
        }
    }

    // Discard sizes on a power change, but still recover our command if
    // the function and all of its original assignments can be verified.
    if (!error && check_power && !samePower(&snapshot)) {
        error = "PCI power state changed during BAR sizing";
    }
    if (!error && check_messages && messageState(access, slot, regs)) {
        error = "PCI message interrupt state changed during BAR sizing";
    }
    if (!sameCapabilities(&snapshot, disabled != command)) {
        return "Cannot confirm PCI capabilities during BAR sizing";
    }

    // A changed function or assignment invalidates our saved command too.
    // Do not re-enable decoding until every original address is verified.
    if (!sameAssignments(&snapshot, disabled)) {
        return "PCI configuration changed during BAR sizing";
    }

    if (disabled != command) {
        if (!writeRegister(access, slot, 4, 2, command) || !matches(access, slot, 4, 2, command)) {
            error = "PCI command restoration failed";
            if (sameCapabilities(&snapshot, 1) && sameAssignments(&snapshot, disabled)) {
                writeRegister(access, slot, 4, 2, command);
            }
        }
        if (!samePower(&snapshot) || !sameCapabilities(&snapshot, 0) || messageState(access, slot, regs) ||
            !sameAssignments(&snapshot, command)) {
            return "PCI configuration changed after BAR sizing";
        }
    }
    return error;
}

static int validVgaBar(uint32_t bar)
{
    // Only the prefetch bit may be set below the first page address bit.
    uint32_t base = bar & ~UINT32_C(8);
    return base && !(base & 4095);
}

const char* pcReadVgaBars(const struct PcPciBarAccess* access, uint32_t identity,
    uint16_t* command, struct PcDisplayMemory* memory)
{
    struct BarSnapshot snapshot = {.access = access, .identity = identity, .count = 6, .rom_offset = 0x30};
    const char* invalid = "Display requires firmware-assigned 32-bit memory BARs";

    if (!access || !access->read || !access->write || !memory || !command ||
        !readRegister(access, 0, 14, 1, &snapshot.header) || (snapshot.header & 0x7f)) {
        return invalid;
    }

    const char* error = readSnapshot(&snapshot);
    if (error) {
        return error;
    }
    if (snapshot.command & 4) {
        return "Cannot size VGA bus master without firmware handoff";
    }

    // BAR2 must not be the upper half of BAR1. Both regions must be
    // assigned independently and accommodate at least one aligned page.
    const uint32_t* bars = snapshot.bars;
    if ((bars[1] & 7) == 4 || !validVgaBar(bars[0]) || !validVgaBar(bars[2]) ||
        (bars[0] >> 12) == (bars[2] >> 12)) {
        return invalid;
    }

    // Both first pages are required even before the masks are known.
    // sizeBars checks the measured framebuffer before probing BAR2.
    if (access->check) {
        for (unsigned i = 0; i <= 2; i += 2) {
            struct BarSpan page;
            if (!describeBar(bars[i], 0, 4096, &page)) {
                return invalid;
            }

            error = access->check(access->context, page.address, page.size, page.flags);
            if (error) {
                return error;
            }
        }
    }

    unsigned selected[7] = {1, 0, 1};
    struct BarSpan spans[7];
    error = sizeBars(NULL, snapshot, selected, 0, spans);
    if (error) {
        return error;
    }
    if (spans[0].size < 4096 || spans[2].size < 4096) {
        return invalid;
    }
    if (spans[0].address < spans[2].address + spans[2].size &&
        spans[2].address < spans[0].address + spans[0].size) {
        return "Display PCI resources overlap";
    }

    *command = snapshot.command;
    *memory = (struct PcDisplayMemory){spans[0].address, spans[0].size, spans[2].address, spans[2].size};
    return NULL;
}

static const char* functionBars(const struct PcAcpiConfig* config, const struct PcPciBarAccess* access, uint32_t slot,
    uint32_t identity, uint32_t header,
    const char* (*visit)(void*, uint64_t, uint64_t, uint32_t), void* context)
{
    unsigned count = (header & 0x7f) == 0 ? 6 : (header & 0x7f) == 1 ? 2 : 0;
    if (!count) { return NULL; }

    struct BarSnapshot snapshot = {
        .access = access, .slot = slot, .identity = identity, .header = header,
        .count = count, .rom_offset = count == 6 ? 0x30 : 0x38
    };
    const char* error = readSnapshot(&snapshot);
    if (error) {
        return error;
    }

    uint32_t* saved = snapshot.bars;
    uint32_t rom = snapshot.rom;
    int rom_selected = (rom & 1) && (rom & UINT32_C(0xfffff800));
    if (rom_selected && access->select) {
        rom_selected = access->select(access->context, rom & UINT32_C(0xfffff800), UINT32_C(0x02000000));
        if (rom_selected < 0) { return "Assigned PCI ROM is outside firmware apertures"; }
    }
    unsigned selected[7] = {0};
    selected[count] = rom_selected;
    int needed = rom_selected;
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

    struct BarSpan spans[7];
    error = sizeBars(config, snapshot, selected, !visit, spans);
    if (error || !visit) {
        return error;
    }

    for (unsigned i = 0; i <= count; ++i) {
        if (selected[i]) {
            error = visit(context, spans[i].address, spans[i].size, spans[i].flags);
            if (error) {
                return error;
            }
        }
    }
    return NULL;
}

static const char* scanBars(const struct PcAcpiConfig* config,
    const struct PcPciBarAccess* access,
    const char* (*visit)(void*, uint64_t, uint64_t, uint32_t), void* context)
{
    if (!config || !access || !access->read ||
        config->start_bus > config->end_bus) { return "Invalid PCI BAR sizing request"; }
    for (unsigned bus = config->start_bus; bus <= config->end_bus; ++bus) {
        for (unsigned device = 0; device < 32; ++device) {
            unsigned functions = 1;
            for (unsigned function = 0; function < functions; ++function) {
                uint32_t slot = ((bus - config->start_bus) << 20) | (device << 15) | (function << 12);
                uint32_t identity, header;
                const char* error = readFunction(access, slot, &functions, &identity, &header);

                if (error) {
                    return error;
                }
                if ((identity & 65535) == 65535) {
                    continue;
                }
                if (access->function) {
                    access->function(access->context, slot, header);
                }

                error = functionBars(config, access, slot, identity, header, visit, context);
                if (error) { return error; }
            }
        }
    }
    return NULL;
}

const char* pcCheckPciMemoryBars(const struct PcAcpiConfig* config, const struct PcPciBarAccess* access)
{
    return scanBars(config, access, NULL, NULL);
}

const char* pcVisitPciMemoryBars(const struct PcAcpiConfig* config,
    const struct PcPciBarAccess* access,
    const char* (*visit)(void*, uint64_t, uint64_t, uint32_t), void* context)
{
    if (!access || !access->write || !visit) {
        return "Invalid PCI BAR sizing request";
    }

    return scanBars(config, access, visit, context);
}
