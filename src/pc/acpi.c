/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/acpi.h"

#include <stddef.h>

// Wire layouts from ACPI 6.5, sections 5.2.3, 5.2.5-5.2.9 and 5.2.12.
// Read fields explicitly: XSDT entries and MADT records can be unaligned.
static uint16_t read16(const uint8_t* data)
{
    return data[0] | ((uint16_t)data[1] << 8);
}

static uint32_t read32(const uint8_t* data)
{
    return data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static uint64_t read64(const uint8_t* data)
{
    return read32(data) | ((uint64_t)read32(data + 4) << 32);
}

static int matches(const uint8_t* data, const char* signature, unsigned size)
{
    for (unsigned i = 0; i < size; ++i) {
        if (data[i] != (uint8_t)signature[i]) {
            return 0;
        }
    }
    return 1;
}

static int checksum(const uint8_t* data, uint32_t size)
{
    uint8_t sum = 0;
    for (uint32_t i = 0; i < size; ++i) {
        sum += data[i];
    }
    return sum == 0;
}

static const uint8_t* physicalData(const struct PcAcpi* acpi, uint64_t address, uint64_t size)
{
    if (address >= acpi->window_size || size > acpi->window_size - address ||
        address > UINTPTR_MAX - acpi->physical_window ||
        (size && size - 1 > UINTPTR_MAX - (acpi->physical_window + address))) {
        return NULL;
    }
    return (const uint8_t*)(acpi->physical_window + address);
}

static const uint8_t* readRsdp(const struct PcAcpi* acpi, uint64_t address)
{
    const uint8_t* data = physicalData(acpi, address, 20);
    if (!data || !matches(data, "RSD PTR ", 8) || !checksum(data, 20)) {
        return NULL;
    }
    if (data[15] >= 2) {
        data = physicalData(acpi, address, 36);
        if (!data || read32(data + 20) < 36) {
            return NULL;
        }
        uint32_t size = read32(data + 20);
        data = physicalData(acpi, address, size);
        if (!data || !checksum(data, size)) {
            return NULL;
        }
    } else if (data[15] != 0) {
        return NULL;
    }
    return data;
}

static uint64_t searchRsdp(const struct PcAcpi* acpi, uint32_t start, uint32_t end)
{
    for (uint32_t address = start; address < end; address += 16) {
        if (readRsdp(acpi, address)) {
            return address;
        }
    }
    return 0;
}

static const char* readTable(const struct PcAcpi* acpi, uint64_t address,
    const uint8_t** table, uint32_t* size)
{
    const uint8_t* data = physicalData(acpi, address, 36);
    if (!address || !data || read32(data + 4) < 36) {
        return "Invalid ACPI table header";
    }
    uint32_t length = read32(data + 4);
    data = physicalData(acpi, address, length);
    if (!data) {
        return "ACPI table is outside the physical window";
    }
    if (!checksum(data, length)) {
        return "Invalid ACPI table checksum";
    }
    *table = data;
    *size = length;
    return NULL;
}

const char* pcReadAcpi(uintptr_t physical_window, uint64_t window_size,
    uint64_t rsdp_address, struct PcAcpi* result)
{
    *result = (struct PcAcpi) { .physical_window = physical_window, .window_size = window_size };
    if (!rsdp_address) {
        const uint8_t* ebda_pointer = physicalData(result, 0x40e, 2);
        if (ebda_pointer) {
            uint32_t ebda = (ebda_pointer[0] | ((uint32_t)ebda_pointer[1] << 8)) << 4;
            if (ebda && ebda <= 0xa0000 - 1024) {
                rsdp_address = searchRsdp(result, ebda, ebda + 1024);
            }
        }
        if (!rsdp_address) {
            rsdp_address = searchRsdp(result, 0xe0000, 0x100000);
        }
    }
    const uint8_t* rsdp = readRsdp(result, rsdp_address);
    if (!rsdp_address || !rsdp) {
        return "ACPI RSDP is missing or invalid";
    }
    uint64_t root_address = read32(rsdp + 16);
    uint32_t entry_size = 4;
    if (rsdp[15] >= 2 && read64(rsdp + 24)) {
        root_address = read64(rsdp + 24);
        entry_size = 8;
    }
    const uint8_t* root;
    uint32_t size;
    const char* error = readTable(result, root_address, &root, &size);
    if (error) {
        return error;
    }
    if (!matches(root, entry_size == 8 ? "XSDT" : "RSDT", 4) || (size - 36) % entry_size) {
        return "Invalid ACPI root table";
    }
    result->rsdp_address = rsdp_address;
    result->root = root;
    result->root_size = size;
    result->entry_size = entry_size;
    return NULL;
}

const char* pcFindAcpiTable(const struct PcAcpi* acpi, const char* signature,
    const uint8_t** table, uint32_t* size)
{
    *table = NULL;
    *size = 0;
    for (uint32_t offset = 36; offset < acpi->root_size; offset += acpi->entry_size) {
        uint64_t address = acpi->entry_size == 8 ? read64(acpi->root + offset) : read32(acpi->root + offset);
        const uint8_t* data;
        uint32_t length;
        const char* error = readTable(acpi, address, &data, &length);
        if (error) {
            return error;
        }
        if (matches(data, signature, 4)) {
            if (*table) {
                return "Duplicate ACPI table";
            }
            *table = data;
            *size = length;
        }
    }
    return NULL;
}

static int readCpu(const uint8_t* entry, struct PcAcpiCpu* result)
{
    if (entry[0] == 0 && (read32(entry + 4) & 1)) {
        result->apic_id = entry[3];
        result->uid = entry[2];
        return 1;
    }
    if (entry[0] == 9 && (read32(entry + 8) & 1)) {
        result->apic_id = read32(entry + 4);
        result->uid = read32(entry + 12);
        return 1;
    }
    return 0;
}

static int validInterruptFlags(uint16_t flags)
{
    // ACPI MPS INTI flags: 0 conforms to the bus, 1 is high/edge, 3 low/level.
    // Encoding 2 is reserved in either field. Ignore reserved upper bits.
    return (flags & 3) != 2 && ((flags >> 2) & 3) != 2;
}

static const char* checkInterrupt(const uint8_t* table, uint32_t offset)
{
    const uint8_t* entry = table + offset;
    uint16_t flags = 0;
    switch (entry[0]) {
        case 1:
            if (!read32(entry + 4) || (read32(entry + 4) & 3)) {
                return "Invalid ACPI I/O APIC address";
            }
            break;
        case 2:
            if (entry[2] != 0 || entry[3] > 15) {
                return "Invalid ACPI ISA interrupt override";
            }
            flags = read16(entry + 8);
            break;
        case 3:
            flags = read16(entry + 2);
            break;
        case 4:
        case 10:
            if (entry[entry[0] == 4 ? 5 : 8] > 1) {
                return "Invalid ACPI local NMI input";
            }
            flags = read16(entry + (entry[0] == 4 ? 3 : 2));
            break;
        default:
            return NULL;
    }
    if (!validInterruptFlags(flags)) {
        return "Invalid ACPI interrupt polarity or trigger";
    }
    for (uint32_t previous = 44; previous < offset; previous += table[previous + 1]) {
        const uint8_t* other = table + previous;
        if (other[0] != entry[0]) {
            continue;
        }
        if (entry[0] == 1 && (other[2] == entry[2] || read32(other + 4) == read32(entry + 4) ||
            read32(other + 8) == read32(entry + 8))) {
            return "Duplicate ACPI I/O APIC";
        }
        if (entry[0] == 2 && other[3] == entry[3]) {
            return "Duplicate ACPI ISA interrupt override";
        }
        if (entry[0] == 3 && read32(other + 4) == read32(entry + 4)) {
            return "Duplicate ACPI NMI source";
        }
    }
    return NULL;
}

const char* pcReadAcpiMadt(const struct PcAcpi* acpi, struct PcAcpiMadt* result)
{
    *result = (struct PcAcpiMadt) { 0 };
    const uint8_t* table;
    uint32_t size;
    const char* error = pcFindAcpiTable(acpi, "APIC", &table, &size);
    if (error) {
        return error;
    }
    if (!table || size < 44) {
        return "ACPI MADT is missing or truncated";
    }
    uint64_t address = read32(table + 36);
    unsigned override = 0;
    uint32_t count = 0;
    uint32_t io_apics = 0, overrides = 0, nmi_sources = 0, local_nmis = 0;
    for (uint32_t offset = 44; offset < size;) {
        const uint8_t* entry = table + offset;
        if (size - offset < 2 || entry[1] < 2 || entry[1] > size - offset) {
            return "Invalid ACPI MADT record size";
        }
        unsigned minimum = 2;
        switch (entry[0]) {
            case 0: minimum = 8; break;
            case 1: minimum = 12; break;
            case 2: minimum = 10; break;
            case 3: minimum = 8; break;
            case 4: minimum = 6; break;
            case 5: minimum = 12; break;
            case 9: minimum = 16; break;
            case 10: minimum = 12; break;
        }
        if (entry[1] < minimum) {
            return "Truncated ACPI MADT record";
        }
        error = checkInterrupt(table, offset);
        if (error) {
            return error;
        }
        io_apics += entry[0] == 1;
        overrides += entry[0] == 2;
        nmi_sources += entry[0] == 3;
        local_nmis += entry[0] == 4 || entry[0] == 10;
        if (entry[0] == 5) {
            if (override++) {
                return "Duplicate ACPI local APIC address override";
            }
            address = read64(entry + 4);
        }
        struct PcAcpiCpu cpu;
        if (readCpu(entry, &cpu)) {
            for (uint32_t previous = 44; previous < offset; previous += table[previous + 1]) {
                struct PcAcpiCpu other;
                if (readCpu(table + previous, &other) && (other.apic_id == cpu.apic_id || other.uid == cpu.uid)) {
                    return "Duplicate ACPI processor";
                }
            }
            ++count;
        }
        offset += entry[1];
    }
    if (!address || (address & 4095) || !count) {
        return "Invalid ACPI local APIC configuration";
    }
    *result = (struct PcAcpiMadt) {
        .table = table, .size = size, .cpu_count = count,
        .io_apic_count = io_apics, .override_count = overrides,
        .nmi_source_count = nmi_sources, .local_nmi_count = local_nmis,
        .local_apic_address = address, .flags = read32(table + 40)
    };
    return NULL;
}

int pcAcpiCpu(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiCpu* result)
{
    if (index >= madt->cpu_count) {
        return 0;
    }
    for (uint32_t offset = 44; offset < madt->size; offset += madt->table[offset + 1]) {
        struct PcAcpiCpu cpu;
        if (readCpu(madt->table + offset, &cpu) && index-- == 0) {
            *result = cpu;
            return 1;
        }
    }
    return 0;
}

static const uint8_t* interruptRecord(const struct PcAcpiMadt* madt, uint32_t index,
    uint8_t type, uint8_t alternate)
{
    for (uint32_t offset = 44; offset < madt->size; offset += madt->table[offset + 1]) {
        const uint8_t* entry = madt->table + offset;
        if ((entry[0] == type || entry[0] == alternate) && index-- == 0) {
            return entry;
        }
    }
    return NULL;
}

int pcAcpiIoApic(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiIoApic* result)
{
    const uint8_t* entry = interruptRecord(madt, index, 1, 1);
    if (!entry) {
        return 0;
    }
    *result = (struct PcAcpiIoApic) { .address = read32(entry + 4), .gsi_base = read32(entry + 8), .id = entry[2] };
    return 1;
}

int pcAcpiOverride(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiOverride* result)
{
    const uint8_t* entry = interruptRecord(madt, index, 2, 2);
    if (!entry) {
        return 0;
    }
    *result = (struct PcAcpiOverride) { .gsi = read32(entry + 4), .flags = read16(entry + 8), .source = entry[3] };
    return 1;
}

int pcAcpiNmiSource(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiNmiSource* result)
{
    const uint8_t* entry = interruptRecord(madt, index, 3, 3);
    if (!entry) {
        return 0;
    }
    *result = (struct PcAcpiNmiSource) { .gsi = read32(entry + 4), .flags = read16(entry + 2) };
    return 1;
}

int pcAcpiLocalNmi(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiLocalNmi* result)
{
    const uint8_t* entry = interruptRecord(madt, index, 4, 10);
    if (!entry) {
        return 0;
    }
    uint32_t uid = entry[0] == 4 ? entry[2] : read32(entry + 4);
    *result = (struct PcAcpiLocalNmi) {
        .uid = uid, .flags = read16(entry + (entry[0] == 4 ? 3 : 2)),
        .lint = entry[entry[0] == 4 ? 5 : 8], .x2apic = entry[0] == 10,
        .all_cpus = uid == (entry[0] == 4 ? UINT8_MAX : UINT32_MAX)
    };
    return 1;
}

const char* pcAcpiCpuNmi(const struct PcAcpiMadt* madt, uint32_t index, struct PcAcpiCpuNmi* result)
{
    struct PcAcpiCpu cpu;
    if (!pcAcpiCpu(madt, index, &cpu)) {
        return "Invalid ACPI processor index";
    }
    struct PcAcpiCpuNmi config = { 0 };
    for (uint32_t i = 0; i < madt->local_nmi_count; ++i) {
        struct PcAcpiLocalNmi route;
        if (!pcAcpiLocalNmi(madt, i, &route)) {
            return "Invalid ACPI local NMI index";
        }
        if (!route.all_cpus && route.uid != cpu.uid) {
            continue;
        }
        // ACPI 6.5, 5.2.12.7 and 5.2.12.13: even an x2APIC global
        // description covers CPUs represented by Processor Local APIC records.
        // Neither global nor processor-specific entries override one another.
        uint8_t input = 1u << route.lint;
        uint8_t low = (route.flags & 3) == 3 ? input : 0;
        if ((config.inputs & input) && (config.active_low & input) != low) {
            return "Conflicting ACPI local NMI polarity";
        }
        config.inputs |= input;
        config.active_low |= low;
    }
    *result = config;
    return NULL;
}

const char* pcReadAcpiSci(const struct PcAcpi* acpi, struct PcAcpiSci* result)
{
    if (!acpi || !result) { return "Invalid ACPI SCI query"; }
    const uint8_t* table;
    uint32_t size;
    const char* error = pcFindAcpiTable(acpi, "FACP", &table, &size);
    if (error) { return error; }
    if (!table || size < 116) { return "ACPI FADT is missing or truncated"; }
    if (read32(table + 112) & (1u << 20)) { return "Hardware-reduced ACPI has no SCI"; }
    struct PcAcpiSci sci = {
        .source = read16(table + 46), .active_low = 1, .level_triggered = 1
    };
    sci.gsi = sci.source;
    struct PcAcpiMadt madt;
    error = pcReadAcpiMadt(acpi, &madt);
    if (error) { return error; }
    for (uint32_t i = 0; i < madt.override_count; ++i) {
        struct PcAcpiOverride entry;
        if (!pcAcpiOverride(&madt, i, &entry)) { return "ACPI SCI override is unavailable"; }
        if (entry.source != sci.source) { continue; }
        sci.gsi = entry.gsi;
        unsigned polarity = entry.flags & 3, trigger = (entry.flags >> 2) & 3;
        if (polarity) { sci.active_low = polarity == 3; }
        if (trigger) { sci.level_triggered = trigger == 3; }
    }
    for (uint32_t i = 0; i < madt.nmi_source_count; ++i) {
        struct PcAcpiNmiSource entry;
        if (!pcAcpiNmiSource(&madt, i, &entry)) { return "ACPI NMI source is unavailable"; }
        if (entry.gsi == sci.gsi) { return "ACPI SCI conflicts with an NMI source"; }
    }
    *result = sci;
    return NULL;
}

const char* pcReadAcpiTimer(const struct PcAcpi* acpi, struct PcAcpiTimer* result)
{
    *result = (struct PcAcpiTimer) { 0 };
    const uint8_t* table;
    uint32_t size;
    const char* error = pcFindAcpiTable(acpi, "FACP", &table, &size);
    if (error) {
        return error;
    }
    if (!table || size < 116) {
        return "ACPI FADT is missing or truncated";
    }
    uint32_t flags = read32(table + 112);
    if (flags & (1u << 20)) {
        return "Hardware-reduced ACPI has no PM timer";
    }
    uint64_t address = read32(table + 76);
    uint8_t address_space = 1;
    if (size >= 220) {
        const uint8_t* gas = table + 208;
        uint64_t extended = read64(gas + 4);
        if (extended && gas[0] <= 1 && gas[1] == 32 && !gas[2] && (!gas[3] || gas[3] == 3) &&
            extended <= (gas[0] == 1 ? UINT16_MAX - 3 : UINT64_MAX - 3)) {
            address = extended;
            address_space = gas[0];
        }
    }
    if (!address || table[91] != 4 || (address_space == 1 && address > UINT16_MAX - 3)) {
        return "ACPI PM timer is missing or invalid";
    }
    *result = (struct PcAcpiTimer) {
        .address = address, .address_space = address_space,
        .mask = flags & (1u << 8) ? UINT32_MAX : 0xffffff
    };
    return NULL;
}

const char* pcReadAcpiRtc(const struct PcAcpi* acpi, uint8_t* century)
{
    *century = 0;
    const uint8_t* table;
    uint32_t size;
    const char* error = pcFindAcpiTable(acpi, "FACP", &table, &size);
    if (error) { return error; }
    if (!table || size < 116) { return "ACPI FADT is missing or truncated"; }
    if ((read32(table + 112) & (1u << 20)) || (read16(table + 109) & (1u << 5))) {
        return "ACPI reports no CMOS RTC";
    }
    if (table[108] < 0x0e || table[108] > 0x7f) { return "ACPI RTC century register is unavailable"; }
    *century = table[108];
    return NULL;
}

const char* pcReadAcpiHpet(const struct PcAcpi* acpi, struct PcAcpiHpet* result)
{
    *result = (struct PcAcpiHpet) { 0 };
    for (uint32_t offset = 36; offset < acpi->root_size; offset += acpi->entry_size) {
        uint64_t address = acpi->entry_size == 8 ? read64(acpi->root + offset) : read32(acpi->root + offset);
        const uint8_t* table;
        uint32_t size;
        const char* error = readTable(acpi, address, &table, &size);
        if (error) {
            return error;
        }
        if (!matches(table, "HPET", 4)) {
            continue;
        }
        // HPET specification 1.0a, section 3.2.4. This GAS describes a block,
        // not an individual register; its bit width does not select MMIO size.
        if (size < 56 || table[8] != 1) {
            return "Invalid ACPI HPET table";
        }
        address = read64(table + 44);
        if (table[40] != 0 || table[42] != 0 || !address || (address & 1023) ||
            address > UINT64_MAX - 0x4ff) {
            return "Invalid ACPI HPET address";
        }
        *result = (struct PcAcpiHpet) {
            .address = address, .block_id = read32(table + 36),
            .minimum_tick = table[53] | ((uint16_t)table[54] << 8),
            .number = table[52], .page_protection = table[55] & 15
        };
        return NULL;
    }
    return "ACPI HPET is missing";
}

int pcAcpiConfig(const struct PcAcpiMcfg* mcfg, uint32_t index, struct PcAcpiConfig* result)
{
    if (index >= mcfg->count) { return 0; }
    const uint8_t* entry = mcfg->table + 44 + 16 * index;
    *result = (struct PcAcpiConfig) {
        .address = read64(entry), .segment = read16(entry + 8),
        .start_bus = entry[10], .end_bus = entry[11]
    };
    return 1;
}

const char* pcReadAcpiMcfg(const struct PcAcpi* acpi, struct PcAcpiMcfg* result)
{
    *result = (struct PcAcpiMcfg) {0};
    const uint8_t* table;
    uint32_t size;
    const char* error = pcFindAcpiTable(acpi, "MCFG", &table, &size);
    if (error || !table) { return error; }
    // PCI Firmware Specification: 44-byte header, 16-byte allocations.
    if (size < 60 || (size - 44) % 16 || table[8] != 1) {
        return "Invalid ACPI MCFG table";
    }
    struct PcAcpiMcfg mcfg = {table, (size - 44) / 16};
    for (uint32_t i = 0; i < mcfg.count; ++i) {
        struct PcAcpiConfig current;
        pcAcpiConfig(&mcfg, i, &current);
        uint64_t end = ((uint64_t)current.end_bus + 1) << 20;
        if (!current.address || (current.address & 0xfffff) || current.start_bus > current.end_bus ||
            current.address > UINT64_MAX - end) {
            return "Invalid ACPI MCFG range";
        }
        uint64_t start = current.address + ((uint64_t)current.start_bus << 20);
        end += current.address;
        for (uint32_t j = 0; j < i; ++j) {
            struct PcAcpiConfig previous;
            pcAcpiConfig(&mcfg, j, &previous);
            uint64_t previous_start = previous.address + ((uint64_t)previous.start_bus << 20);
            uint64_t previous_end = previous.address + (((uint64_t)previous.end_bus + 1) << 20);
            if ((current.segment == previous.segment && current.start_bus <= previous.end_bus &&
                    previous.start_bus <= current.end_bus) ||
                (start < previous_end && previous_start < end)) {
                return "Overlapping ACPI MCFG ranges";
            }
        }
    }
    *result = mcfg;
    return NULL;
}
