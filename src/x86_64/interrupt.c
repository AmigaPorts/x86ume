/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/x86_64/interrupt.h"

#include "emu68/pc/timer.h"
#include "emu68/pc/serial.h"
#include "emu68/x86_64/mmu.h"
#include "mmu.h"
#include "support.h"

#pragma GCC target("general-regs-only")

#define APIC_MASKED 0x10000
#define APIC_IDLE_VECTOR 0x20

static uint64_t mapped_address;
static unsigned bsp_initialized;

static uint64_t readMsr(uint32_t index)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(index));
    return ((uint64_t)high << 32) | low;
}

static uint32_t readApic(unsigned x2apic, unsigned offset)
{
    if (x2apic) {
        return readMsr(0x800 + (offset >> 4));
    }
    return rd32le(X86_APIC_VIRT_BASE + offset);
}

static void writeApic(unsigned x2apic, unsigned offset, uint32_t value)
{
    if (x2apic) {
        __asm__ volatile("wrmsr" : : "c"(0x800 + (offset >> 4)), "a"(value), "d"(0) : "memory");
    } else {
        wr32le(X86_APIC_VIRT_BASE + offset, value);
    }
}

const char* cpuInitInterrupts(uint64_t physical_address, uint32_t apic_id,
    uint8_t nmi_inputs, uint8_t active_low)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    if (flags & (1u << 9)) {
        return "Local APIC initialization requires IRQs masked";
    }
    if ((nmi_inputs | active_low) & ~3u || (active_low & ~nmi_inputs)) {
        return "Invalid local APIC NMI inputs";
    }
    uint64_t apic = readMsr(0x1b);
    if (!physical_address || physical_address != (apic & X86_PAGE_ADDRESS)) {
        return "Local APIC address does not match firmware";
    }
    if (!(apic & (1u << 11))) {
        // Preserve the hardware-enable operation formerly owned by TLB setup.
        uint64_t enabled = apic | (1u << 11);
        __asm__ volatile("wrmsr" : : "c"(0x1b), "a"((uint32_t)enabled),
            "d"((uint32_t)(enabled >> 32)) : "memory");
    }
    unsigned x2apic = !!(apic & (1u << 10));
    if (!x2apic) {
        if (!mapped_address) {
            if (!(apic & (1u << 8))) {
                return "BSP must map the local APIC first";
            }
            mmu_map(physical_address, X86_APIC_VIRT_BASE, 4096, MMU_ACCESS | MMU_ATTR_DEVICE, 0);
            // The original platform exposes peripheral MMIO to guest drivers.
            // Keep the firmware address used by devicetree.resource and the
            // same uncached memory type as the native alias. x2APIC has no
            // MMIO interface and never reaches this mapping path.
            if (physical_address <= UINT64_C(0x100000000) - 4096) {
                mmu_map(physical_address, physical_address, 4096,
                    MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
            }
            mapped_address = physical_address;
        } else if (mapped_address != physical_address) {
            return "Local APIC mapping differs between CPUs";
        }
    }
    uint32_t actual_id = readApic(x2apic, 0x20);
    if (!x2apic) {
        actual_id >>= 24;
    }
    if (apic_id != actual_id || apic_id == (x2apic ? UINT32_MAX : 255)) {
        return "Local APIC identity does not match firmware";
    }
    uint32_t version = readApic(x2apic, 0x30);
    unsigned max_lvt = (version >> 16) & 255;
    if ((version & 255) < 0x10 || max_lvt < 3) {
        return "An integrated local APIC is required";
    }
    // Use a valid, masked fixed vector even for unused sources; vector zero
    // can report an illegal-vector error when merely written into an LVT entry.
    writeApic(x2apic, 0x370, APIC_MASKED | APIC_IDLE_VECTOR);
    writeApic(x2apic, 0x320, APIC_MASKED | APIC_IDLE_VECTOR);
    writeApic(x2apic, 0x380, 0);
    writeApic(x2apic, 0x350, APIC_MASKED | APIC_IDLE_VECTOR);
    writeApic(x2apic, 0x360, APIC_MASKED | APIC_IDLE_VECTOR);
    if (max_lvt >= 4) {
        writeApic(x2apic, 0x340, APIC_MASKED | APIC_IDLE_VECTOR);
    }
    if (max_lvt >= 5) {
        writeApic(x2apic, 0x330, APIC_MASKED | APIC_IDLE_VECTOR);
    }
    if (max_lvt >= 6) {
        writeApic(x2apic, 0x2f0, APIC_MASKED | APIC_IDLE_VECTOR);
    }
    // Quiesce local sources before inspecting pending state so an inherited
    // timer cannot add an IRQ between the check and its masking. The caller
    // must quiesce external sources and send no IPIs during initialization.
    for (unsigned i = 0; i < 8; ++i) {
        if (readApic(x2apic, 0x100 + 16 * i) || readApic(x2apic, 0x200 + 16 * i)) {
            return "Local APIC has pending or in-service interrupts";
        }
    }
    writeApic(x2apic, 0x280, 0);
    (void)readApic(x2apic, 0x280);
    // Physical routing needs no logical-destination or destination-format write
    // (those registers are read-only or absent in x2APIC mode).
    uint32_t svr = readApic(x2apic, 0xf0);
    writeApic(x2apic, 0xf0, (svr & ~0x13ffu) | 0x1ff);
    writeApic(x2apic, 0x80, 0);
    for (unsigned lint = 0; lint < 2; ++lint) {
        if (nmi_inputs & (1u << lint)) {
            // NMI delivery is edge-sensitive regardless of the LINT trigger bit.
            writeApic(x2apic, 0x350 + 16 * lint, 0x400 | (((active_low >> lint) & 1u) << 13));
        }
    }
    if (apic & (1u << 8)) {
        bsp_initialized = 1;
    }
    return NULL;
}

static const char* waitIpi(void)
{
    uint64_t start = pcTimerCount();
    uint64_t timeout = ((uint64_t)pcTimerFrequency() + 999) / 1000;
    while (readApic(0, 0x300) & 0x1000) {
        if (pcTimerCount() - start >= timeout) {
            return "Local APIC IPI delivery timed out";
        }
        __asm__ volatile("pause");
    }
    return NULL;
}

static const char* sendStartupIpi(unsigned x2apic, uint32_t apic_id, uint32_t command)
{
    if (!x2apic) {
        const char* error = waitIpi();
        if (error) {
            return error;
        }
    }
    // Writing ESR latches and clears the internal error state. Discard errors
    // from earlier commands before sending this one, then latch its result.
    writeApic(x2apic, 0x280, 0);
    (void)readApic(x2apic, 0x280);
    if (x2apic) {
        // Unlike ordinary WRMSR, an x2APIC write is not serializing. Publish
        // the bootstrap, page tables and stack data before notifying the AP.
        __asm__ volatile("mfence; lfence; wrmsr"
            : : "c"(0x830), "a"(command), "d"(apic_id) : "memory");
    } else {
        // The uncached APIC writes order prior stores in hardware; keep the
        // compiler from moving bootstrap data past the notification as well.
        __asm__ volatile("" : : : "memory");
        writeApic(0, 0x310, apic_id << 24);
        writeApic(0, 0x300, command);
        const char* error = waitIpi();
        if (error) {
            return error;
        }
    }
    writeApic(x2apic, 0x280, 0);
    if (readApic(x2apic, 0x280)) {
        return "Local APIC reported a startup IPI error";
    }
    return NULL;
}

const char* cpuStartSecondary(uint32_t apic_id, uintptr_t physical_entry)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    if (flags & (1u << 9)) {
        return "Secondary CPU startup requires IRQs masked";
    }
    uint64_t apic = readMsr(0x1b);
    if (!(apic & (1u << 8))) {
        return "Only the BSP may start secondary CPUs";
    }
    if (!bsp_initialized || !(apic & (1u << 11))) {
        return "Initialize the BSP local APIC before starting secondary CPUs";
    }
    if (!pcTimerFrequency()) {
        return "Initialize the shared timer before starting secondary CPUs";
    }
    unsigned x2apic = !!(apic & (1u << 10));
    uint32_t self = readApic(x2apic, 0x20);
    if (!x2apic) {
        self >>= 24;
    }
    if (apic_id == self || apic_id >= (x2apic ? UINT32_MAX : 255)) {
        return "Invalid secondary CPU APIC identity";
    }
    if ((physical_entry & 4095) || physical_entry >= 0x100000) {
        return "Secondary CPU entry must be aligned below 1 MiB";
    }
    // Intel's integrated-APIC startup sequence: INIT, wait 10 ms, then two
    // SIPIs separated by at least 200 us. All commands use physical routing
    // without shorthand, so firmware IDs need not be consecutive.
    const char* error = sendStartupIpi(x2apic, apic_id, 0x4500);
    if (error) {
        return error;
    }
    pcTimerDelay(10000);
    uint32_t startup = 0x4600 | (physical_entry >> 12);
    error = sendStartupIpi(x2apic, apic_id, startup);
    if (error) {
        return error;
    }
    pcTimerDelay(200);
    return sendStartupIpi(x2apic, apic_id, startup);
}

__asm__(
".text\n.global cpuSpuriousInterrupt\n.type cpuSpuriousInterrupt, @function\n"
"cpuSpuriousInterrupt:\n    iretq\n"
".size cpuSpuriousInterrupt, .-cpuSpuriousInterrupt\n"
);

static void cpuServiceSerial(void) __attribute__((used));
static void cpuServiceSerial(void)
{
    pcServiceSerial();
    writeApic(!!(readMsr(0x1b) & (1u << 10)), 0xb0, 0);
}

// The complete call chain uses general registers only; preserve them and the
// interrupted flags, including DF, without touching live guest FP/vector state.
__asm__(
".text\n.global cpuSerialInterrupt\n.type cpuSerialInterrupt, @function\n"
"cpuSerialInterrupt:\n"
"    push %rax\n    push %rbx\n    push %rcx\n    push %rdx\n"
"    push %rsi\n    push %rdi\n    push %rbp\n"
"    push %r8\n    push %r9\n    push %r10\n    push %r11\n"
"    push %r12\n    push %r13\n    push %r14\n    push %r15\n"
"    cld\n    mov %rsp, %rbp\n    and $-16, %rsp\n    call cpuServiceSerial\n    mov %rbp, %rsp\n"
"    pop %r15\n    pop %r14\n    pop %r13\n    pop %r12\n"
"    pop %r11\n    pop %r10\n    pop %r9\n    pop %r8\n"
"    pop %rbp\n    pop %rdi\n    pop %rsi\n"
"    pop %rdx\n    pop %rcx\n    pop %rbx\n    pop %rax\n    iretq\n"
".size cpuSerialInterrupt, .-cpuSerialInterrupt\n"
);

void cpuEndInterrupt(void)
{
    writeApic(!!(readMsr(0x1b) & (1u << 10)), 0xb0, 0);
}
