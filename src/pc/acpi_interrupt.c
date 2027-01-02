/* SPDX-License-Identifier: MPL-2.0 */
#include <uacpi/kernel_api.h>

#include "emu68/pc/acpi.h"
#include "emu68/pc/acpi_interrupt.h"
#include "emu68/pc/acpi_work.h"
#include "emu68/pc/intc.h"
#include "emu68/pc/io_apic.h"
#include "emu68/x86_64/acpi_interrupt.h"
#include "emu68/x86_64/interrupt.h"
#include "emu68/x86_64/mmu.h"
#include "support.h"
#pragma GCC target("general-regs-only")

struct AcpiInterrupt {
    struct AcpiInterrupt* next;
    struct PcIoApic* controller;
    uacpi_interrupt_handler handler;
    uacpi_handle context;
    uint32_t gsi;
    unsigned claimed;
};

static struct AcpiInterrupt* interrupts;
static struct PcAcpiSci sci;
static struct PcAcpiMadt madt;
static unsigned active, servicing;

int pcAcpiInterruptsActive(void) { return active; }
int pcAcpiInInterrupt(void) { return servicing != 0; }

const struct PcAcpiSci* pcAcpiCurrentSci(void)
{
    return active ? &sci : NULL;
}

int pcAcpiHasInterruptHandlers(void)
{
    for (struct AcpiInterrupt* entry = interrupts; entry; entry = entry->next) {
        if (entry->handler) { return 1; }
    }
    return 0;
}

static int bootContext(void)
{
    return mmuIsBootstrapOnly() && pcCpuId(0) < 255;
}

const char* pcAcpiBeginInterrupts(const struct PcAcpi* acpi)
{
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    const char* error;
    if ((flags & 512) || active || !bootContext()) {
        error = "ACPI interrupts require the initialized BSP, masked IRQs and inactive ownership";
    } else {
        error = pcReadAcpiSci(acpi, &sci);
        if (!error) { error = pcReadAcpiMadt(acpi, &madt); }
        if (!error && !pcIoApicForGsi(sci.gsi)) { error = "ACPI SCI has no I/O APIC input"; }
        if (!error) { error = cpuBeginAcpiInterrupts(); }
        if (!error) { active = 1; }
    }
    uacpi_kernel_restore_interrupts(flags);
    return error;
}

// Uninstalled entries retain only native ownership until delivered interrupts
// have been acknowledged. Never retain a callable pointer into freed uACPI
// state, even when uninstall is called with IRQs masked. Storage stays resident
// until the complete firmware phase ends; stale handles cannot alias new ones.
static const char* releaseInterrupt(struct AcpiInterrupt* entry)
{
    if (!entry->claimed) { return NULL; }
    const char* error = pcIoApicRelease(entry->controller, entry->gsi, entry);
    if (!error) { entry->claimed = 0; }
    return error;
}

uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 irq,
    uacpi_interrupt_handler handler, uacpi_handle context, uacpi_handle* out_handle)
{
    if (!handler || !out_handle) { return UACPI_STATUS_INVALID_ARGUMENT; }
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    uacpi_status status = UACPI_STATUS_DENIED;
    if (!active || servicing || !bootContext()) { goto done; }
    // SCI_INT is a legacy source subject to MADT overrides. Separately
    // installed GPE-block interrupts are GSIs, with ACPI level/low signaling.
    uint32_t gsi = irq == sci.source ? sci.gsi : irq;
    struct PcIoApic* controller = pcIoApicForGsi(gsi);
    status = UACPI_STATUS_NOT_FOUND;
    if (!controller) { goto done; }
    status = UACPI_STATUS_DENIED;
    for (uint32_t i = 0; i < madt.nmi_source_count; ++i) {
        struct PcAcpiNmiSource nmi;
        if (!pcAcpiNmiSource(&madt, i, &nmi)) { status = UACPI_STATUS_INTERNAL_ERROR; goto done; }
        if (nmi.gsi == gsi) { goto done; }
    }
    status = UACPI_STATUS_ALREADY_EXISTS;
    for (struct AcpiInterrupt* entry = interrupts; entry; entry = entry->next) {
        if (entry->gsi != gsi || !entry->claimed) { continue; }
        if (entry->handler || cpuAcpiInterruptPending() || releaseInterrupt(entry)) { goto done; }
    }
    struct AcpiInterrupt* entry = uacpi_kernel_alloc(sizeof(*entry));
    status = UACPI_STATUS_OUT_OF_MEMORY;
    if (!entry) { goto done; }
    *entry = (struct AcpiInterrupt){.controller = controller, .gsi = gsi};
    const char* error = pcIoApicClaim(controller, gsi, entry);
    if (error) {
        uacpi_kernel_free(entry);
        status = UACPI_STATUS_DENIED;
        goto done;
    }
    entry->claimed = 1;
    entry->next = interrupts;
    interrupts = entry;
    struct PcIoApicRoute route = {
        .destination = pcCpuId(0), .vector = X86_ACPI_VECTOR,
        .active_low = irq == sci.source ? sci.active_low : 1,
        .level_triggered = irq == sci.source ? sci.level_triggered : 1
    };
    error = pcIoApicRoute(controller, gsi, entry, &route);
    if (!error) {
        entry->handler = handler;
        entry->context = context;
        error = pcIoApicMask(controller, gsi, entry, 0);
    }
    if (error) {
        entry->handler = NULL;
        entry->context = NULL;
        (void)releaseInterrupt(entry);
        status = UACPI_STATUS_INTERNAL_ERROR;
    } else {
        *out_handle = entry;
        status = UACPI_STATUS_OK;
    }
done:
    uacpi_kernel_restore_interrupts(flags);
    return status;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler handler, uacpi_handle handle)
{
    if (!handler || !handle) { return UACPI_STATUS_INVALID_ARGUMENT; }
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    uacpi_status status = UACPI_STATUS_DENIED;
    if (!active || servicing || !bootContext()) { goto done; }
    status = UACPI_STATUS_INVALID_ARGUMENT;
    for (struct AcpiInterrupt* entry = interrupts; entry; entry = entry->next) {
        if (entry != handle || entry->handler != handler) { continue; }
        if (pcIoApicMask(entry->controller, entry->gsi, entry, 1)) {
            status = UACPI_STATUS_INTERNAL_ERROR;
            break;
        }
        entry->handler = NULL;
        entry->context = NULL;
        status = UACPI_STATUS_OK;
        break;
    }
done:
    uacpi_kernel_restore_interrupts(flags);
    return status;
}

void pcServiceAcpiInterrupt(void)
{
    ++servicing;
    // One native vector may coalesce several level sources. Poll every
    // registered firmware handler before EOI; each identifies/clears its own
    // status. The removed entries are deliberately ignored during draining.
    for (struct AcpiInterrupt* entry = interrupts; entry; entry = entry->next) {
        if (entry->handler) { entry->handler(entry->context); }
    }
    cpuEndInterrupt();
    --servicing;
}

const char* pcAcpiEndInterrupts(void)
{
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    const char* error = NULL;
    if ((flags & 512) || !active || servicing || !bootContext()) {
        error = "ACPI interrupt teardown requires the BSP, masked IRQs and ownership";
        goto done;
    }
    if (pcAcpiWorkActive()) { error = "ACPI work still owns the firmware IDT"; goto done; }
    if (pcAcpiHasInterruptHandlers()) { error = "ACPI interrupt handlers are still installed"; goto done; }
    if (cpuAcpiInterruptPending()) { error = "ACPI interrupts still need draining"; goto done; }
    for (struct AcpiInterrupt* entry = interrupts; entry; entry = entry->next) {
        error = releaseInterrupt(entry);
        if (error) { goto done; }
    }
    error = cpuEndAcpiInterrupts();
    if (error) { goto done; }
    while (interrupts) {
        struct AcpiInterrupt* entry = interrupts;
        interrupts = entry->next;
        uacpi_kernel_free(entry);
    }
    active = 0;
done:
    uacpi_kernel_restore_interrupts(flags);
    return error;
}
