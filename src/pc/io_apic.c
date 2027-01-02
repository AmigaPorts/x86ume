/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/io_apic.h"

#include "emu68/pc/acpi.h"
#include "support.h"

// Intel I/O APIC register interface. No FP/vector state may be touched while
// servicing an interrupt or while the guest owns the host registers.
#pragma GCC target("general-regs-only")

#define IOAPIC_ID       0x00
#define IOAPIC_VERSION  0x01
#define IOAPIC_ROUTE(n) (0x10 + 2 * (n))
#define IOAPIC_VECTOR   0xffu
#define IOAPIC_MODE     (7u << 8)
#define IOAPIC_LOGICAL  (1u << 11)
#define IOAPIC_PENDING  (1u << 12)
#define IOAPIC_REMOTE   (1u << 14)
#define IOAPIC_MASKED   (1u << 16)
#define IOAPIC_REMAP_HI (1u << 16)

static uint32_t readRegister(uintptr_t base, unsigned index)
{
    wr32le(base, index);
    return rd32le(base + 0x10);
}

static void writeRegister(uintptr_t base, unsigned index, uint32_t value)
{
    wr32le(base, index);
    wr32le(base + 0x10, value);
}

static uintptr_t lockController(struct PcIoApic* io)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    spinlock_acquire(&io->lock);
    return flags;
}

static void unlockController(struct PcIoApic* io, uintptr_t flags)
{
    spinlock_release(&io->lock);
    __asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");
}

const char* pcIoApicInit(struct PcIoApic* io, const struct PcAcpiIoApic* firmware, uintptr_t mapped_base)
{
    if (!io || !firmware || io->base) {
        return "Invalid or already initialized I/O APIC";
    }
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    if (flags & (1u << 9)) {
        return "I/O APIC initialization requires IRQs masked";
    }
    if (!mapped_base || (mapped_base & 3) || mapped_base > UINTPTR_MAX - 0x13) {
        return "Invalid I/O APIC mapping";
    }
    uint32_t id = readRegister(mapped_base, IOAPIC_ID);
    uint32_t version = readRegister(mapped_base, IOAPIC_VERSION);
    if ((id >> 24) != firmware->id || !(version & 255) || (version & 255) == 255) {
        return "I/O APIC hardware does not match firmware";
    }
    uint32_t count = ((version >> 16) & 255) + 1;
    // IOREGSEL is eight bits. Check the last high redirection register and GSI
    // arithmetic before touching any route; do not assume a 24-input device.
    if (count > PC_IO_APIC_INPUTS_MAX || firmware->gsi_base > UINT32_MAX - (count - 1)) {
        return "Invalid I/O APIC input range";
    }
    for (unsigned pin = 0; pin < count; ++pin) {
        io->owners[pin] = NULL;
        unsigned reg = IOAPIC_ROUTE(pin);
        uint32_t low = readRegister(mapped_base, reg);

        // Firmware can leave a stale vector and CPU in a disabled entry.
        // Retire that vector only during initial takeover, before any owner
        // exists. Leave live, special and interrupt-remapped routes intact.
        if ((low & (IOAPIC_MASKED | IOAPIC_PENDING | IOAPIC_REMOTE | IOAPIC_MODE | IOAPIC_LOGICAL)) == IOAPIC_MASKED &&
            (low & IOAPIC_VECTOR) && !(readRegister(mapped_base, reg + 1) & IOAPIC_REMAP_HI)) {
            low &= ~IOAPIC_VECTOR;
        }

        writeRegister(mapped_base, reg, low | IOAPIC_MASKED);
    }
    // Read back to complete posted writes before publishing the controller.
    (void)readRegister(mapped_base, IOAPIC_ROUTE(count - 1));
    io->gsi_base = firmware->gsi_base;
    io->input_count = count;
    spinlock_init(&io->lock);
    io->base = mapped_base;
    return NULL;
}

static int validGsi(const struct PcIoApic* io, uint32_t gsi)
{
    return io && io->base && gsi >= io->gsi_base && gsi - io->gsi_base < io->input_count;
}

const char* pcIoApicState(struct PcIoApic* io, uint32_t gsi, struct PcIoApicState* state)
{
    if (!validGsi(io, gsi) || !state) { return "Invalid I/O APIC state query"; }
    uintptr_t flags = lockController(io);
    unsigned reg = IOAPIC_ROUTE(gsi - io->gsi_base);
    uint32_t high = readRegister(io->base, reg + 1);
    uint32_t low = readRegister(io->base, reg);
    unlockController(io, flags);
    state->destination = high >> 24;
    state->vector = low & 255;
    state->delivery_mode = (low >> 8) & 7;
    state->logical_destination = (low >> 11) & 1;
    state->active_low = (low >> 13) & 1;
    state->level_triggered = (low >> 15) & 1;
    state->masked = (low >> 16) & 1;
    state->delivery_pending = !!(low & IOAPIC_PENDING);
    state->remote_irr = !!(low & IOAPIC_REMOTE);
    return NULL;
}

const char* pcIoApicClaim(struct PcIoApic* io, uint32_t gsi, const void* owner)
{
    if (!validGsi(io, gsi) || !owner) { return "Invalid I/O APIC claim"; }
    uintptr_t flags = lockController(io);
    unsigned pin = gsi - io->gsi_base;
    const char* error = NULL;
    if (io->owners[pin]) {
        error = "I/O APIC input is already owned";
    } else {
        uint32_t low = readRegister(io->base, IOAPIC_ROUTE(pin));
        if (!(low & IOAPIC_MASKED) || (low & (IOAPIC_PENDING | IOAPIC_REMOTE))) {
            error = "I/O APIC input is not quiescent";
        } else {
            io->owners[pin] = owner;
        }
    }
    unlockController(io, flags);
    return error;
}

const char* pcIoApicRelease(struct PcIoApic* io, uint32_t gsi, const void* owner)
{
    if (!validGsi(io, gsi) || !owner) { return "Invalid I/O APIC release"; }
    uintptr_t flags = lockController(io);
    unsigned pin = gsi - io->gsi_base;
    const char* error = NULL;
    if (io->owners[pin] != owner) {
        error = "I/O APIC input belongs to another owner";
    } else {
        uint32_t low = readRegister(io->base, IOAPIC_ROUTE(pin));
        if (!(low & IOAPIC_MASKED) || (low & (IOAPIC_PENDING | IOAPIC_REMOTE))) {
            error = "I/O APIC input is not quiescent";
        } else {
            io->owners[pin] = NULL;
        }
    }
    unlockController(io, flags);
    return error;
}

const char* pcIoApicRoute(struct PcIoApic* io, uint32_t gsi, const void* owner,
    const struct PcIoApicRoute* route)
{
    if (!validGsi(io, gsi) || !owner || !route || route->destination >= 255 || route->active_low > 1 ||
        route->level_triggered > 1 || route->nmi > 1 ||
        (route->nmi ? route->vector != 0 || route->level_triggered : route->vector < 32 || route->vector == 255)) {
        return "Invalid I/O APIC route";
    }
    uintptr_t flags = lockController(io);
    if (io->owners[gsi - io->gsi_base] != owner) {
        unlockController(io, flags);
        return "I/O APIC input belongs to another owner";
    }
    unsigned reg = IOAPIC_ROUTE(gsi - io->gsi_base);
    uint32_t low = readRegister(io->base, reg);
    writeRegister(io->base, reg, low | IOAPIC_MASKED);
    low = readRegister(io->base, reg);
    if ((low & IOAPIC_PENDING) || ((low & (1u << 15)) && (low & IOAPIC_REMOTE))) {
        unlockController(io, flags);
        return "I/O APIC input still has an outstanding interrupt";
    }
    // Mask the old entry before changing its destination or vector. Preserve
    // reserved bits; hardware owns delivery status and remote IRR.
    low = (low & ~0xafffu) | IOAPIC_MASKED | route->vector | (route->nmi ? 0x400 : 0) |
        ((uint32_t)route->active_low << 13) | ((uint32_t)route->level_triggered << 15);
    uint32_t high = readRegister(io->base, reg + 1);
    high = (high & 0x00ffffff) | (route->destination << 24);
    writeRegister(io->base, reg + 1, high);
    writeRegister(io->base, reg, low);
    (void)readRegister(io->base, reg);
    unlockController(io, flags);
    return NULL;
}

const char* pcIoApicMask(struct PcIoApic* io, uint32_t gsi, const void* owner, int masked)
{
    if (!validGsi(io, gsi) || !owner) {
        return "Invalid I/O APIC input";
    }
    uintptr_t flags = lockController(io);
    if (io->owners[gsi - io->gsi_base] != owner) {
        unlockController(io, flags);
        return "I/O APIC input belongs to another owner";
    }
    unsigned reg = IOAPIC_ROUTE(gsi - io->gsi_base);
    uint32_t low = readRegister(io->base, reg);
    unsigned delivery = (low >> 8) & 7;
    if (!masked && (low & (1u << 11) || (delivery != 0 && delivery != 4) ||
        (delivery == 0 && ((low & 255) < 32 || (low & 255) == 255)) ||
        (delivery == 4 && (low & 0x80ff)))) {
        unlockController(io, flags);
        return "I/O APIC input has no supported route";
    }
    writeRegister(io->base, reg, masked ? low | IOAPIC_MASKED : low & ~IOAPIC_MASKED);
    (void)readRegister(io->base, reg);
    unlockController(io, flags);
    return NULL;
}
