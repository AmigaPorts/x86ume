/* SPDX-License-Identifier: MPL-2.0 */
#include <uacpi/acpi.h>
#include <uacpi/event.h>
#include <uacpi/tables.h>
#include <uacpi/utilities.h>

#include "emu68/pc/acpi_interpreter.h"
#include "emu68/pc/acpi_interrupt.h"
#include "emu68/pc/acpi_mapping.h"
#include "emu68/pc/acpi_work.h"
#include "emu68/pc/pci.h"
#include "support.h"

static unsigned active;
static uacpi_thread_id owner;

static const char* interpreterError(const char* operation, uacpi_status status)
{
    kprintf("[ACPI] %s: %s\n", operation, uacpi_status_to_string(status));
    return operation;
}

static uacpi_status maskGpes(unsigned first, unsigned count)
{
    for (unsigned index = first; index < first + count; ++index) {
        uacpi_event_info info;
        uacpi_status status = uacpi_gpe_info(NULL, index, &info);
        // Sanitized FADT ranges may include a block that uACPI did not install.
        if (status == UACPI_STATUS_NOT_FOUND) { continue; }
        if (status != UACPI_STATUS_OK) { return status; }
        if (!(info & UACPI_EVENT_INFO_MASKED)) {
            status = uacpi_mask_gpe(NULL, index);
            if (status != UACPI_STATUS_OK) { return status; }
        }
        status = uacpi_gpe_info(NULL, index, &info);
        if (status != UACPI_STATUS_OK) { return status; }
        if (info & UACPI_EVENT_INFO_HW_ENABLED) { return UACPI_STATUS_HARDWARE_TIMEOUT; }
    }
    return UACPI_STATUS_OK;
}

const char* pcAcpiShutdown(void)
{
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    unsigned valid = active && (flags & 512) && pcAcpiWorkActive() &&
        !pcAcpiInInterrupt() && uacpi_kernel_get_thread_id() == owner;
    uacpi_kernel_restore_interrupts(flags);
    if (!valid) { return "ACPI shutdown requires its owning BSP context with IRQs enabled"; }

    if (uacpi_get_current_init_level() >= UACPI_INIT_LEVEL_NAMESPACE_LOADED) {
        struct acpi_fadt* fadt;
        uacpi_status status = uacpi_table_fadt(&fadt);
        if (status != UACPI_STATUS_OK) { return interpreterError("Read FADT for shutdown", status); }
        // Only the FADT blocks are installed during discovery. Hard masking
        // prevents queued GPE completion from re-enabling them. Keep SCI and
        // global-lock delivery alive while draining work that can wait on AML.
        status = maskGpes(0, (fadt->gpe0_blk_len / 2) * 8);
        if (status == UACPI_STATUS_OK) {
            status = maskGpes(fadt->gpe1_base, (fadt->gpe1_blk_len / 2) * 8);
        }
        if (status != UACPI_STATUS_OK) { return interpreterError("Mask firmware GPEs", status); }
    }
    uacpi_status status = uacpi_kernel_wait_for_work_completion();
    if (status != UACPI_STATUS_OK) { return interpreterError("Drain firmware work", status); }
    // Initialization/load errors already reset the interpreter. Do not invoke
    // namespace teardown twice on that path. Reset requires working callbacks.
    if (uacpi_get_current_init_level() != UACPI_INIT_LEVEL_EARLY) { uacpi_state_reset(); }
    status = uacpi_kernel_wait_for_work_completion();
    if (status != UACPI_STATUS_OK) { return interpreterError("Drain retired firmware interrupts", status); }
    uacpi_kernel_disable_interrupts();
    const char* error = pcAcpiEndWork();
    if (!error) { error = pcAcpiEndInterrupts(); }
    if (!error) { error = pcAcpiEndMappings(); }
    if (!error) { active = 0; owner = NULL; }
    return error;
}

const char* pcAcpiInitialize(const struct PcAcpi* acpi)
{
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    uacpi_kernel_restore_interrupts(flags);
    if (!acpi || active || (flags & 512)) { return "ACPI initialization requires inactive ownership and IF=0"; }
    const char* error = pcInitPci();
    if (error) { return error; }
    error = pcAcpiBeginMappings();
    if (error) { return error; }
    error = pcAcpiBeginInterrupts(acpi);
    if (error) {
        const char* cleanup = pcAcpiEndMappings();
        return cleanup ? cleanup : error;
    }
    error = pcAcpiBeginWork();
    if (error) {
        const char* cleanup = pcAcpiEndInterrupts();
        if (!cleanup) { cleanup = pcAcpiEndMappings(); }
        return cleanup ? cleanup : error;
    }
    active = 1;
    owner = uacpi_kernel_get_thread_id();
    __asm__ volatile("sti" : : : "memory");
    const char* operation = "Initialize firmware interpreter";
    uacpi_status status = uacpi_initialize(0);
    if (status == UACPI_STATUS_OK) {
        operation = "Load firmware namespace";
        status = uacpi_namespace_load();
    }
    if (status == UACPI_STATUS_OK) {
        operation = "Select firmware I/O APIC routing";
        status = uacpi_set_interrupt_model(UACPI_INTERRUPT_MODEL_IOAPIC);
    }
    if (status == UACPI_STATUS_OK) {
        operation = "Initialize firmware namespace";
        status = uacpi_namespace_initialize();
    }
    if (status == UACPI_STATUS_OK) { return NULL; }
    error = interpreterError(operation, status);
    const char* cleanup = pcAcpiShutdown();
    return cleanup ? cleanup : error;
}
