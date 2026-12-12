/* SPDX-License-Identifier: MPL-2.0 */
#include <uacpi/kernel_api.h>

#include "emu68/pc/timer.h"
#include "emu68/pc/acpi_work.h"
#include "spinlock.h"
#pragma GCC target("general-regs-only")

// Native firmware synchronization on the boot heap and HPET. Semaphore waits
// cooperatively resume work during discovery, preserving caller IRQ state.
// Signals are interrupt-safe. Handles must outlive every caller and waiter.
struct AcpiLock {
    spinlock_t lock;
    void* allocation;
};

struct AcpiSemaphore {
    uint64_t count;
};

struct AcpiTimeout {
    uint64_t start;
    uint64_t ticks;
    uacpi_u16 milliseconds;
};

static struct AcpiTimeout makeTimeout(uacpi_u16 milliseconds)
{
    struct AcpiTimeout timeout = {.milliseconds = milliseconds};
    if (milliseconds && milliseconds != UINT16_MAX) {
        timeout.ticks = pcTimerDelayTicks((uint32_t)milliseconds * 1000);
        timeout.start = pcTimerCount();
    }
    return timeout;
}

static int expired(const struct AcpiTimeout* timeout)
{
    if (!timeout->milliseconds) { return 1; }
    if (timeout->milliseconds == UINT16_MAX) { return 0; }
    return pcTimerCount() - timeout->start >= timeout->ticks;
}

static struct AcpiLock* createLock(void)
{
    // spinlock_t has cache-line alignment, stronger than TLSF's default.
    // Keep the original allocation alongside the aligned native object.
    const uintptr_t alignment = _Alignof(struct AcpiLock);
    void* allocation = uacpi_kernel_alloc(sizeof(struct AcpiLock) + alignment - 1);
    if (!allocation) { return NULL; }
    struct AcpiLock* lock = (void*)(((uintptr_t)allocation + alignment - 1) & ~(alignment - 1));
    lock->allocation = allocation;
    spinlock_init(&lock->lock);
    return lock;
}

static void freeLock(struct AcpiLock* lock)
{
    if (lock) { uacpi_kernel_free(lock->allocation); }
}

uacpi_handle uacpi_kernel_create_spinlock(void)
{
    return createLock();
}

void uacpi_kernel_free_spinlock(uacpi_handle handle)
{
    freeLock(handle);
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle)
{
    struct AcpiLock* lock = handle;
    uacpi_interrupt_state flags = uacpi_kernel_disable_interrupts();
    spinlock_acquire(&lock->lock);
    return flags;
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags)
{
    struct AcpiLock* lock = handle;
    spinlock_release(&lock->lock);
    uacpi_kernel_restore_interrupts(flags);
}

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units)
{
    struct AcpiSemaphore* semaphore = uacpi_kernel_alloc(sizeof(*semaphore));
    if (semaphore) {
        semaphore->count = initial_units;
    }
    return semaphore;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle)
{
    uacpi_kernel_free(handle);
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle, uacpi_u16 milliseconds)
{
    struct AcpiSemaphore* semaphore = handle;
    if (!semaphore) {
        return UACPI_STATUS_INVALID_ARGUMENT;
    }
    struct AcpiTimeout timeout = makeTimeout(milliseconds);
    do {
        uint64_t count = __atomic_load_n(&semaphore->count, __ATOMIC_RELAXED);
        if (count) {
            if (__atomic_compare_exchange_n(&semaphore->count, &count, count - 1,
                0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
                return UACPI_STATUS_OK;
            }
            // An intervening signal is not an empty semaphore. Retry while tokens
            // are available; only an observed empty counter requires waiting.
            continue;
        }
        if (expired(&timeout)) {
            return UACPI_STATUS_TIMEOUT;
        }
        pcAcpiYield();
    } while (1);
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle)
{
    struct AcpiSemaphore* semaphore = handle;
    uint64_t count = __atomic_load_n(&semaphore->count, __ATOMIC_RELAXED);
    do {
        // Never wrap a full counter into an unsignalled semaphore.
        if (count == UINT64_MAX) {
            return;
        }
    } while (!__atomic_compare_exchange_n(&semaphore->count, &count, count + 1,
        0, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

void uacpi_kernel_sleep(uacpi_u64 milliseconds)
{
    // Keep the existing exact-period delay conversion within its 32-bit input
    // range, even for AML's 64-bit sleep operand. No multiplication can wrap.
    while (milliseconds) {
        uint32_t part = milliseconds > UINT32_MAX / 1000 ? UINT32_MAX / 1000 : milliseconds;
        if (!pcAcpiWorkActive()) { pcTimerDelay(part * 1000); }
        else {
            uint64_t ticks = pcTimerDelayTicks(part * 1000);
            uint64_t start = pcTimerCount();
            while (pcTimerCount() - start < ticks) { pcAcpiYield(); }
        }
        milliseconds -= part;
    }
}
