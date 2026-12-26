/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "support.h"

#include "emu68/pc/acpi.h"
#include "emu68/pc/devicetree.h"
#include "emu68/pc/display.h"
#include "emu68/pc/timer.h"
#include "emu68/x86_64/mmu.h"
#include "EmuLogo.h"
#include "mmu.h"

#define PC_HPET_VIRT_BASE (X86_APIC_VIRT_BASE + 0x1000)

static __attribute__((noreturn)) void platformFailure(const char* reason)
{
    // boot() normally opens the serial console after platform_init(). Make
    // initialization failures visible before waiting, as for other boot errors.
    setup_serial();
    kprintf("[BOOT] Platform initialization failed: %s\n", reason);
    for (;;) { cpu_wait(); }
}

void platform_init(void)
{
    // The bootstrap's direct window covers the original first 4 GiB. ACPI
    // reads are bounded by that mapping; the firmware tables remain intact.
    struct PcAcpi acpi;
    struct PcAcpiHpet hpet;
    const char* error = pcReadAcpi(X86_PHYS_VIRT_OFFSET, UINT64_C(0x100000000), 0, &acpi);
    if (error) { platformFailure(error); }
    error = pcReadAcpiHpet(&acpi, &hpet);
    if (error) { platformFailure(error); }

    struct PcAcpiMadt madt;
    error = pcReadAcpiMadt(&acpi, &madt);
    if (error) { platformFailure(error); }
    error = pcDescribeInterrupts(&madt);
    if (error) { platformFailure(error); }

    // Map the complete register block even when firmware puts it across a
    // page boundary. The shared clock must run before secondary CPU startup.
    unsigned register_bytes = ((hpet.address & 4095) + 0x500 + 4095) & ~4095u;
    mmu_map(hpet.address & ~UINT64_C(4095), PC_HPET_VIRT_BASE, register_bytes,
        MMU_ACCESS | MMU_ATTR_DEVICE, 0);
    error = pcTimerInit(&hpet, PC_HPET_VIRT_BASE + (hpet.address & 4095));
    if (error) {
        setup_serial();
        uintptr_t registers = PC_HPET_VIRT_BASE + (hpet.address & 4095);
        kprintf("[BOOT] HPET @ %p: ACPI ID %08x, hardware ID %08x, period %u fs\n",
            (void*)hpet.address, hpet.block_id, rd32le(registers), rd32le(registers + 4));
        platformFailure(error);
    }

    // Firmware may underreport the timer count; use the probed capabilities
    // already validated by pcTimerInit (the R230 exposes eight, ACPI says three).
    unsigned comparators = ((rd32le(PC_HPET_VIRT_BASE + (hpet.address & 4095)) >> 8) & 31) + 1;
    unsigned hpet_size = 0x100 + 0x20 * comparators;
    error = pcDescribeHpet(&hpet, comparators);
    if (error) { platformFailure(error); }
    // Expose actual hardware as uncached MMIO, as the original platform does
    // for its peripheral windows. The 68k driver obtains this address from the
    // device tree; neither a trapped register page nor a service ABI is needed.
    if (hpet.address <= UINT64_C(0x100000000) - hpet_size) {
        uintptr_t page = hpet.address & ~UINT64_C(4095);
        unsigned mapped_size = ((hpet.address & 4095) + hpet_size + 4095) & ~4095u;
        mmu_map(page, page, mapped_size, MMU_ACCESS | MMU_ALLOW_EL0 | MMU_ATTR_DEVICE, 0);
    }

    // Firmware framebuffer information or VGA BARs provide display mappings. As on
    // the original platform, the logo and mode selection belong to post-init.
    error = pcInitDisplay();
    if (error) { platformFailure(error); }
}

void platform_post_init(void)
{
    kprintf("[BOOT] Platform post init\n");
    display_logo();
    struct PcDisplayInfo display;
    if (!pcGetDisplayInfo(&display)) { platformFailure("Missing active framebuffer"); }
    const char* error = pcDescribeFramebuffer(&display);
    if (error) { platformFailure(error); }
}
