/* SPDX-License-Identifier: MPL-2.0 */
#include "emu68/pc/acpi_work.h"

#include <uacpi/kernel_api.h>

#include "emu68/pc/acpi_interrupt.h"
#include "emu68/x86_64/acpi_interrupt.h"
#include "emu68/x86_64/acpi_work.h"
#include "emu68/x86_64/cpu.h"
#include "emu68/x86_64/mmu.h"
#include "support.h"
#pragma GCC target("general-regs-only")

#define ACPI_WORK_STACK_SIZE (128 * 1024)

struct AcpiWork {
    struct CpuFpState fp;
    struct AcpiWork* next;
    void* allocation;
    uintptr_t stack;
    uacpi_work_handler handler;
    uacpi_handle context;
    uacpi_work_type type;
    unsigned complete;
};

static struct AcpiWork main_work;
static struct AcpiWork* current;
static struct AcpiWork* tail;
static const char interrupt_identity;
static unsigned active;

static __attribute__((noreturn)) void workFailure(const char* error)
{
    uacpi_kernel_disable_interrupts();
    kprintf("[ACPI] %s\n", error);
    for (;;) { cpu_wait(); }
}

int pcAcpiWorkActive(void)
{
    return active && mmuIsBootstrapOnly();
}

const char* pcAcpiBeginWork(void)
{
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    const char* error = NULL;
    if ((flags & 512) || active || !mmuIsBootstrapOnly() ||
        !pcAcpiInterruptsActive() || pcAcpiInInterrupt()) {
        error = "ACPI work requires the BSP, masked IRQs and an active firmware IDT";
    } else {
        main_work.next = &main_work;
        main_work.complete = 0;
        current = tail = &main_work;
        active = 1;
    }
    uacpi_kernel_restore_interrupts(flags);
    return error;
}

// Only a different stack may reclaim a completed context. IRQ exclusion also
// serializes appends from SCI handlers, without a lock held across a switch.
static void reapWork(void)
{
    struct AcpiWork* previous = &main_work;
    struct AcpiWork* work = previous->next;
    while (work != &main_work) {
        struct AcpiWork* next = work->next;
        if (work->complete && work != current) {
            previous->next = next;
            if (tail == work) { tail = previous; }
            uacpi_kernel_free(work->allocation);
        } else { previous = work; }
        work = next;
    }
}

void pcAcpiYield(void)
{
    if (!active) { __asm__ volatile("pause"); return; }
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    if ((flags & 512) && mmuIsBootstrapOnly() && !pcAcpiInInterrupt()) {
        // Save before allocator calls as well as the actual stack change.
        // Heap implementation details must not leak into a context's FP state.
        cpuSaveFpState(&current->fp);
        reapWork();
        // GPE methods can block independently. Notifications run to completion
        // in enqueue order, including across waits: uACPI queues GPE re-enable
        // as a notification after its earlier Notify callbacks.
        struct AcpiWork* notification = NULL;
        for (struct AcpiWork* work = main_work.next; work != &main_work; work = work->next) {
            if (!work->complete && work->type == UACPI_WORK_NOTIFICATION) { notification = work; break; }
        }
        struct AcpiWork* next = current->next;
        while (next != current && (next->complete ||
            (next != &main_work && next->type == UACPI_WORK_NOTIFICATION && next != notification))) {
            next = next->next;
        }
        if (next != current) {
            struct AcpiWork* previous = current;
            current = next;
            cpuSwitchAcpiWork(&previous->stack, next->stack);
            // Resumed on this context's original stack. Its locals, FP state
            // and caller's IF belong to this invocation, not the other one.
            reapWork();
        }
        cpuRestoreFpState(&current->fp);
    }
    uacpi_kernel_restore_interrupts(flags);
    __asm__ volatile("pause");
}

static __attribute__((noreturn)) void runWork(void)
{
    // A fresh work item is first entered only from a yield with incoming IF=1.
    // IRQs stayed masked across changing current, FP state and the native stack.
    cpuRestoreFpState(&current->fp);
    __asm__ volatile("sti" : : : "memory");
    current->handler(current->context);
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    if (!(flags & 512)) { workFailure("Firmware work returned with interrupts masked"); }
    current->complete = 1;
    uacpi_kernel_restore_interrupts(flags);
    pcAcpiYield();
    workFailure("Completed firmware work resumed");
}

uacpi_thread_id uacpi_kernel_get_thread_id(void)
{
    if (!pcAcpiWorkActive()) { workFailure("Firmware thread identity requested outside its lifetime"); }
    // IRQ callbacks must not inherit the interrupted context's recursive-lock
    // identity. Work is never switched or run by the native interrupt entry.
    if (pcAcpiInInterrupt()) { return (void*)&interrupt_identity; }
    return current;
}

uacpi_status uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_work_handler handler, uacpi_handle context)
{
    if (!handler || (type != UACPI_WORK_GPE_EXECUTION && type != UACPI_WORK_NOTIFICATION)) {
        return UACPI_STATUS_INVALID_ARGUMENT;
    }
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    uacpi_status status = UACPI_STATUS_DENIED;
    if (!pcAcpiWorkActive() || !pcAcpiInterruptsActive()) { goto done; }
    // Reserve the complete context before accepting work, including from IRQ.
    // Allocation failure cannot leave an accepted item that later lacks a stack.
    const uintptr_t alignment = _Alignof(struct AcpiWork);
    void* allocation = uacpi_kernel_alloc(sizeof(struct AcpiWork) + ACPI_WORK_STACK_SIZE + alignment - 1);
    status = UACPI_STATUS_OUT_OF_MEMORY;
    if (!allocation) { goto done; }
    struct AcpiWork* work = (void*)(((uintptr_t)allocation + alignment - 1) & ~(alignment - 1));
    // This call chain uses general registers only. New contexts begin with
    // architectural initial FP state; XRSTOR also needs a valid MXCSR field.
    for (unsigned i = 0; i < sizeof(*work); ++i) { ((uint8_t*)work)[i] = 0; }
    work->fp.data[24] = 0x80;
    work->fp.data[25] = 0x1f;
    work->allocation = allocation;
    work->handler = handler;
    work->context = context;
    work->type = type;
    work->stack = cpuPrepareAcpiWork((uintptr_t)(work + 1) + ACPI_WORK_STACK_SIZE, runWork);
    work->next = &main_work;
    tail->next = work;
    tail = work;
    status = UACPI_STATUS_OK;
done:
    uacpi_kernel_restore_interrupts(flags);
    return status;
}

uacpi_status uacpi_kernel_wait_for_work_completion(void)
{
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    if (!(flags & 512) || !pcAcpiWorkActive() || current != &main_work || pcAcpiInInterrupt()) {
        uacpi_kernel_restore_interrupts(flags);
        return UACPI_STATUS_DENIED;
    }
    uacpi_kernel_restore_interrupts(flags);
    for (;;) {
        // All firmware IRQs target this CPU, so none is concurrently executing
        // here. Drain queued APIC deliveries before resuming any deferred work.
        while (cpuAcpiInterruptPending()) { __asm__ volatile("pause"); }
        flags = uacpi_kernel_disable_interrupts();
        reapWork();
        unsigned complete = main_work.next == &main_work && !cpuAcpiInterruptPending();
        uacpi_kernel_restore_interrupts(flags);
        if (complete) { return UACPI_STATUS_OK; }
        pcAcpiYield();
    }
}

const char* pcAcpiEndWork(void)
{
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    const char* error = NULL;
    if ((flags & 512) || !pcAcpiWorkActive() || current != &main_work || pcAcpiInInterrupt()) {
        error = "ACPI work teardown requires the owning BSP with IRQs masked";
    } else {
        reapWork();
        if (main_work.next != &main_work || cpuAcpiInterruptPending() || pcAcpiHasInterruptHandlers()) {
            error = "ACPI work, interrupt handlers or deliveries are still outstanding";
        } else {
            active = 0;
            current = tail = NULL;
        }
    }
    uacpi_kernel_restore_interrupts(flags);
    return error;
}
