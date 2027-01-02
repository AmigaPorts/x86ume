/* SPDX-License-Identifier: MPL-2.0 */
#include <uacpi/kernel_api.h>

#include "emu68/pc/acpi.h"
#include "emu68/pc/timer.h"
#include "emu68/pc/acpi_work.h"
#include "emu68/x86_64/mmu.h"
#include "support.h"
#include "tlsf.h"
#pragma GCC target("general-regs-only")

// Firmware discovery runs after the direct physical window, native heap, HPET
// and console are initialized. These callbacks expose no guest driver service.
uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr* out_address)
{
    if (!out_address) { return UACPI_STATUS_INVALID_ARGUMENT; }
    struct PcAcpi acpi;
    const char* error = pcReadAcpi(X86_PHYS_VIRT_OFFSET, UINT64_C(0x100000000), 0, &acpi);
    if (error) {
        kprintf("[ACPI] %s\n", error);
        return UACPI_STATUS_INTERNAL_ERROR;
    }
    *out_address = acpi.rsdp_address;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char* text)
{
    const char* name;
    switch (level) {
        case UACPI_LOG_ERROR: name = "ERROR"; break;
        case UACPI_LOG_WARN: name = "WARN"; break;
        case UACPI_LOG_INFO: name = "INFO"; break;
        case UACPI_LOG_TRACE: name = "TRACE"; break;
        case UACPI_LOG_DEBUG: name = "DEBUG"; break;
        default: name = "UNKNOWN"; break;
    }
    // uACPI supplies a complete, formatted message with its configured ending.
    if (text) { kprintf("[ACPI:%s] %s", name, text); }
}

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request* request)
{
    if (!request) { return UACPI_STATUS_INVALID_ARGUMENT; }
    switch (request->type) {
        case UACPI_FIRMWARE_REQUEST_TYPE_BREAKPOINT:
            // No AML debugger is attached. Report the request without raising
            // a native INT3, which would enter the CPU exception handler.
            kprintf("[ACPI] AML breakpoint, context %p\n", request->breakpoint.ctx);
            return UACPI_STATUS_OK;
        case UACPI_FIRMWARE_REQUEST_TYPE_FATAL:
            // The interpreter ignores the callback's return status. Fatal
            // must not return and resume execution of the failing firmware.
            uacpi_kernel_disable_interrupts();
            kprintf("[ACPI] AML fatal: type %u, code %08x, argument %016llx\n",
                request->fatal.type, request->fatal.code,
                (unsigned long long)request->fatal.arg);
            for (;;) { cpu_wait(); }
        default:
            return UACPI_STATUS_INVALID_ARGUMENT;
    }
}

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void)
{
    uintptr_t flags;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state flags)
{
    __asm__ volatile("push %0; popfq" : : "r"(flags) : "memory", "cc");
}

void* uacpi_kernel_alloc(uacpi_size size)
{
    // The native boot heap stays fixed during discovery. Reject impossible
    // sizes before TLSF rounds them or calculates its bounded size-class index.
    // Exclude local interrupts while holding TLSF's lock, including calls from
    // firmware interrupt handlers; nested callers retain their original IF.
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    void* result = NULL;
    if (size && size < tlsf_get_total_size(tlsf)) { result = tlsf_malloc(tlsf, size); }
    uacpi_kernel_restore_interrupts(flags);
    return result;
}

void uacpi_kernel_free(void* memory)
{
    if (memory) {
        uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
        tlsf_free(tlsf, memory);
        uacpi_kernel_restore_interrupts(flags);
    }
}

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void)
{
    pcAcpiYield();
    return pcTimerNanoseconds();
}

void uacpi_kernel_stall(uacpi_u8 microseconds)
{
    pcTimerDelay(microseconds);
}
