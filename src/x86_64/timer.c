/*
    Copyright © 2019-2025 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/
#include "emu68/x86_64/timer.h"

#include "emu68/pc/timer.h"
#include "emu68/x86_64/mmu.h"
#include "support.h"

// Preserve the timer behavior in PPC_SystemInstructions.cpp and the CPU-3
// branch of aarch64/vectors.c. The APIC schedules interrupts; guest-visible
// values and expiry decisions always use the shared physical counter.
#pragma GCC target("general-regs-only")

#define APIC_EOI           0x0b0
#define APIC_TIMER_LVT     0x320
#define APIC_TIMER_INITIAL 0x380
#define APIC_TIMER_CURRENT 0x390
#define APIC_TIMER_DIVIDE  0x3e0
#define APIC_MASKED        0x10000

static unsigned timer_vector;
static unsigned x2apic;
static uint32_t apic_ticks;
static uint64_t counter_ticks;
static volatile uint64_t compare_value;
static volatile enum { TIMER_IDLE, TIMER_COUNTDOWN, TIMER_FULL_COMPARE } timer_state;

static uint64_t readMsr(uint32_t index)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(index));
    return ((uint64_t)high << 32) | low;
}

static uint32_t readApic(unsigned offset)
{
    if (x2apic) {
        return readMsr(0x800 + (offset >> 4));
    }
    return rd32le(X86_APIC_VIRT_BASE + offset);
}

static void writeApic(unsigned offset, uint32_t value)
{
    if (x2apic) {
        __asm__ volatile("wrmsr" : : "c"(0x800 + (offset >> 4)), "a"(value), "d"(0) : "memory");
    } else {
        wr32le(X86_APIC_VIRT_BASE + offset, value);
    }
}

const char* ppcTimerInit(unsigned vector)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags));
    if (timer_vector) {
        return "PPC timer is already initialized";
    }
    if (flags & (1u << 9)) {
        return "PPC timer initialization requires IRQs masked";
    }
    if (vector < 32 || vector >= 255) {
        return "Invalid PPC timer vector";
    }
    uint64_t apic = readMsr(0x1b);
    if (!(apic & (1u << 11)) || !pcTimerFrequency()) {
        return "PPC timer requires the local APIC and shared counter";
    }
    x2apic = !!(apic & (1u << 10));
    writeApic(APIC_TIMER_LVT, vector | APIC_MASKED);
    writeApic(APIC_TIMER_DIVIDE, 3); // Divide the APIC clock by 16.
    writeApic(APIC_TIMER_INITIAL, UINT32_MAX);
    uint64_t start = pcTimerCount();
    uint32_t initial = readApic(APIC_TIMER_CURRENT);
    pcTimerDelay(10000);
    uint32_t current = readApic(APIC_TIMER_CURRENT);
    uint64_t end = pcTimerCount();
    writeApic(APIC_TIMER_INITIAL, 0);
    if (!current || current >= initial || end <= start) {
        return "PPC timer calibration failed";
    }
    apic_ticks = initial - current;
    counter_ticks = end - start;
    timer_vector = vector;

    // The local APIC is in one-shot mode. It is stopped until the next
    // initial-count write, which also replaces any outstanding countdown.
    writeApic(APIC_TIMER_LVT, vector);
    return NULL;
}

static void scheduleTimer(uint64_t now, uint64_t deadline)
{
    uint64_t count = 1;
    // CNTP's comparison is unsigned. In particular, a negative TVAL written
    // near counter zero can underflow CVAL and must not expire immediately.
    if (now < deadline) {
        uint64_t remaining = deadline - now;
        if (remaining > UINT64_MAX / apic_ticks) {
            count = UINT32_MAX;
        } else {
            uint64_t product = remaining * apic_ticks;
            count = product / counter_ticks + (product % counter_ticks != 0);
            if (count > UINT32_MAX) {
                count = UINT32_MAX;
            }
        }
    }
    writeApic(APIC_TIMER_INITIAL, count);
}

void ppcStopDecrementer(void)
{
    writeApic(APIC_TIMER_INITIAL, 0);
    // Ignore any already queued vector until the guest writes DEC again.
    timer_state = TIMER_IDLE;
}

void ppcWriteDecrementer(uint32_t value)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");

    uint64_t now = pcTimerCount();
    uint64_t deadline = now + (int64_t)(int32_t)value;
    compare_value = deadline;

    // Keep the full unsigned comparison for negative writes and when
    // the counter could wrap during the following half counter period.
    timer_state = value <= INT32_MAX && now <= INT64_MAX ? TIMER_COUNTDOWN : TIMER_FULL_COMPARE;
    scheduleTimer(now, deadline);

    __asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");
}

uintptr_t ppcTimerCompareAddress(void)
{
    return (uintptr_t)&compare_value;
}

uint32_t ppcReadDecrementer(void)
{
    // TVAL is the low 32 bits of the difference, even across a rollover.
    return (uint32_t)compare_value - rd32le(pcTimerCounterAddress());
}

static int timerExpired(void)
{
    // Both gates run with interrupts masked on the PPC CPU. The countdown
    // cannot be reprogrammed while we check or rearm this deadline.
    unsigned state = timer_state;
    if (state == TIMER_IDLE) {
        return 0;
    }

    // A nonnegative TVAL fits in 31 bits. Until expiry the low word
    // of CVAL - now must be positive, even across a low-word rollover.
    if (state == TIMER_COUNTDOWN && (int32_t)ppcReadDecrementer() <= 0) {
        return 1;
    }

    // A positive reading can also be a very late interrupt. Resolve it
    // and negative writes (possible CVAL underflow) at full precision.
    uint64_t now = pcTimerCount();
    uint64_t deadline = compare_value;
    if (now < deadline) {
        scheduleTimer(now, deadline);
        return 0;
    }
    return 1;
}

static void ppcServiceTimer(void) __attribute__((used));
static void ppcServiceTimer(void)
{
    if (timerExpired()) {
        // Keep CVAL unchanged: reads continue through negative values.
        timer_state = TIMER_IDLE;
        void PPCReportInterrupt(int interrupt);
        PPCReportInterrupt(0x900);
    }
    writeApic(APIC_EOI, 0);
}

// Save the SysV caller-saved registers plus RBX (entry kind) and RBP
// (unaligned stack). All callees preserve R12-R15. The guest owns EOI for external devices.
__asm__(
".text\n.global ppcExternalInterrupt\n.type ppcExternalInterrupt, @function\n"
"ppcExternalInterrupt:\n"
"    push %rbx\n    mov $0x500, %ebx\n    jmp 1f\n"
".size ppcExternalInterrupt, .-ppcExternalInterrupt\n"
".global ppcUnexpectedInterrupt\n.type ppcUnexpectedInterrupt, @function\n"
"ppcUnexpectedInterrupt:\n"
"    push %rbx\n    mov $-1, %ebx\n    jmp 1f\n"
".size ppcUnexpectedInterrupt, .-ppcUnexpectedInterrupt\n"
".global ppcTimerInterrupt\n.type ppcTimerInterrupt, @function\n"
"ppcTimerInterrupt:\n"
"    push %rbx\n    xor %ebx, %ebx\n"
"1:  push %rax\n    push %rcx\n    push %rdx\n"
"    push %rsi\n    push %rdi\n    push %rbp\n"
"    push %r8\n    push %r9\n    push %r10\n    push %r11\n"
"    cld\n    mov %rsp, %rbp\n    sub $896, %rsp\n    and $-64, %rsp\n"
"    mov %rsp, %rdi\n    call cpuSaveFpState\n"
"    fninit\n    movl $0x1f80, 832(%rsp)\n    ldmxcsr 832(%rsp)\n"
"    test %ebx, %ebx\n    jz 2f\n    js 4f\n"
"    mov %ebx, %edi\n    call PPCReportInterrupt\n    jmp 3f\n"
"4:  call cpuEndInterrupt\n    jmp 3f\n"
"2:  call ppcServiceTimer\n"
"3:  mov %rsp, %rdi\n    call cpuRestoreFpState\n    mov %rbp, %rsp\n"
"    pop %r11\n    pop %r10\n    pop %r9\n    pop %r8\n"
"    pop %rbp\n    pop %rdi\n    pop %rsi\n"
"    pop %rdx\n    pop %rcx\n    pop %rax\n    pop %rbx\n    iretq\n"
".size ppcTimerInterrupt, .-ppcTimerInterrupt\n"
);
