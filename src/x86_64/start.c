/*
    Copyright © 2019 Michal Schulz <michal.schulz@gmx.de>
    https://github.com/michalsc

    This Source Code Form is subject to the terms of the
    Mozilla Public License, v. 2.0. If a copy of the MPL was not distributed
    with this file, You can obtain one at http://mozilla.org/MPL/2.0/.
*/

#include "globals.h"
#include "address_space.h"
#include <stdint.h>
#include "libdeflate.h"
#include "config.h"
#include "cmdline.h"
#include "support.h"
#include "mmu.h"
#include "tlsf.h"
#include "devicetree.h"
#include "guest_tree.h"
#include "M68k.h"
#include "ElfLoader.h"
#include "image.h"
#include "DuffCopy.h"
#include "disasm.h"
#include "version.h"
#include "cache.h"
#include "spinlock.h"
#include "intc.h"
#include "emu68/pc/rom.h"
#include "emu68/pc/boot_info.h"
#include "emu68/pc/memory.h"
#include "emu68/pc/intc.h"
#include "emu68/pc/devicetree.h"
#include "emu68/pc/pci_setup.h"
#include "emu68/pc/timer.h"
#include "emu68/x86_64/cpu.h"
#include "emu68/x86_64/descriptor.h"
#include "emu68/x86_64/interrupt.h"
#include "emu68/x86_64/mmu.h"
#include "emu68/x86_64/timer.h"
#include "emu68/x86_64/vectors.h"
#include "emu68/x86_64/M68k_Cache.h"

void _start(void);
void _boot(void);
void boot(void* dtree);
void secondary_boot(void);
void M68K_StartEmu(void* addr, void* fdt);
void MainLoop(void);
void InitPPC(void);
void StartupPPC(void);
extern spinlock_t PPCStart;
extern uint32_t ppc_boot_addr;
extern const int debug_cnt;
extern int __bootstrap_end;
extern const struct BuildID g_note_build_id;

// The loader reserves through the end of the kernel, including the future TLSF heap.
// The resident bootstrap stack is inside that reservation and moves with it.
static uint8_t bootstrap_stack[524288] __attribute__((used, aligned(16)));
static struct CpuTables cpu_tables[4];
static uint32_t guest_interrupt_vectors[4][8];
static struct PcCpuCache cpu_caches[4];
static uint8_t nmi_stacks[4][16384] __attribute__((aligned(16)));
static uint8_t fault_stacks[4][16384] __attribute__((aligned(16)));
static uintptr_t secondary_memory;
static volatile unsigned secondary_cpu;
volatile uint64_t temp_stack;
volatile uint8_t boot_lock;

// Bootstrap-only directories: uncached low addresses and cached direct RAM.
// mmu_init replaces the latter with the complete original physical window.
static struct MmuPage initial_user_L2[4] __attribute__((used, section(".mmu"), aligned(4096)));
static struct MmuPage initial_physical_L2[4] __attribute__((used, section(".mmu"), aligned(4096)));

static const char bootstrapName[] = "Emu68 runtime/x86_64 LittleEndian";

uintptr_t vid_base;
uintptr_t unicam_base;
uintptr_t unicam_size;
void* firmware_file;
uint32_t firmware_size;
struct M68KState* __m68k_state;

static __attribute__((noreturn)) void startupFailure(const char* reason)
{
    setup_serial();
    kprintf("[BOOT] Startup failed: %s\n", reason);
    for (;;) { cpu_wait(); }
}

void print_build_id(void)
{
    const uint8_t* build_id_data = &g_note_build_id.bid_Data[g_note_build_id.bid_NameLen];
    kprintf("[BOOT] Build ID: ");
    for (unsigned i = 0; i < g_note_build_id.bid_DescLen; ++i) {
        kprintf("%02x", build_id_data[i]);
    }
    kprintf("\n");
}

// This is the loader adapter only; the original boot(void *dtree) retains
// configuration, allocator setup, image preservation and the full lifecycle.
static __attribute__((used, noreturn)) void bootNative(uint32_t magic, uint32_t address, const char* cpu_error)
{
    if (cpu_error) { startupFailure(cpu_error); }
    struct PcBootInfo info;
    const char* error = pcReadBootInfo(magic, address, X86_PHYS_VIRT_OFFSET, UINT64_C(0x100000000), &info);
    if (error) { startupFailure(error); }
    pcSetBootDisplay(&info.framebuffer);
    uintptr_t kernel_start = mmu_virt2phys((uintptr_t)_boot) & ~UINT64_C(0x1fffff);
    error = pcCheckBootDmaReservations(&info, kernel_start, KERNEL_SYS_PAGES << 21);
    if (error) {
        startupFailure(error);
    }

    error = pcFindSecondaryMemory(&info, kernel_start, KERNEL_SYS_PAGES << 21, &secondary_memory);
    if (error) { startupFailure(error); }
    void* tree;
    error = pcPrepareDeviceTree(&info, kernel_start, KERNEL_SYS_PAGES << 21, &tree);
    if (error) { startupFailure(error); }
    boot(tree);
    for (;;) { cpu_wait(); }
}

static void initCpuTables(unsigned cpu, uintptr_t stack)
{
    struct CpuVector vectors[256];
    for (unsigned i = 0; i < 256; ++i) {
        vectors[i] = (struct CpuVector) { cpuExceptionVectors[i], 0 };
    }
    if (cpu == 0) {
        for (unsigned i = 32; i < 255; ++i) { vectors[i].handler = m68kInterrupt; }
    }

    vectors[2].handler = mmuTlbInterrupt;
    vectors[255].handler = cpuSpuriousInterrupt;
    if (cpu == 3 && globals.ppc_enable) {
        // The guest owns device acknowledgement. Only offer priority classes
        // below the local timer, which must be able to interrupt a pending EOI.
        for (unsigned i = 32; i < PPC_TIMER_VECTOR; ++i) {
            vectors[i].handler = ppcExternalInterrupt;
        }
        vectors[PPC_TIMER_VECTOR].handler = ppcTimerInterrupt;
        for (unsigned i = PPC_TIMER_VECTOR + 1; i < 255; ++i) {
            vectors[i].handler = ppcUnexpectedInterrupt;
        }
    }
    const char* error = cpuInitTables(&cpu_tables[cpu], vectors, stack,
        (uintptr_t)(nmi_stacks[cpu] + sizeof(nmi_stacks[cpu])),
        (uintptr_t)(fault_stacks[cpu] + sizeof(fault_stacks[cpu])));
    if (error) { startupFailure(error); }
    error = cpuLoadTables(&cpu_tables[cpu]);
    if (error) { startupFailure(error); }
    // Describe actual installed guest entries; native services remain excluded.
    // The BSP publishes these rows after every CPU has completed initialization.
    for (unsigned i = 0; i < 256; ++i) {
        if (vectors[i].handler == m68kInterrupt || vectors[i].handler == ppcExternalInterrupt) {
            guest_interrupt_vectors[cpu][i / 32] |= UINT32_C(1) << (i & 31);
        }
    }
}

void secondary_boot(void)
{
    unsigned cpu_id = secondary_cpu;
    const char* error = cpuInit();
    if (error) { startupFailure(error); }
    cpu_caches[cpu_id].block_size = cpuCacheBlockSize();
    initCpuTables(cpu_id, temp_stack);
    error = pcInitCpuInterrupts(cpu_id);
    if (error) { startupFailure(error); }
    kprintf("[BOOT] Started CPU%d\n", cpu_id);

    if (cpu_id == 3 && globals.ppc_enable) { InitPPC(); }
    // Idle roles also accept native device IRQs. The active PPC role enables
    // them in its execution loop after initializing its masked local timer.
    if (cpu_id != 3 || !globals.ppc_enable) { __asm__ volatile("sti" : : : "memory"); }
    __atomic_clear(&boot_lock, __ATOMIC_RELEASE);
    if (cpu_id == 3 && globals.ppc_enable) { StartupPPC(); }
    for (;;) { cpu_wait(); }
}

extern uint8_t _secondary_start[], _secondary_end[], secondary_cr3[];
extern uint8_t secondary_gdt_pointer[], secondary_protected_pointer[], secondary_long_pointer[];

static void prepareSecondary(void)
{
    uint8_t* entry = (void*)(X86_PHYS_VIRT_OFFSET + secondary_memory);
    uintptr_t size = _secondary_end - _secondary_start;
    if (size > 4096) { startupFailure("Secondary entry exceeds one page"); }
    memcpy(entry, _secondary_start, size);
    *(uint32_t*)(entry + (secondary_gdt_pointer - _secondary_start) + 2) += secondary_memory;
    *(uint32_t*)(entry + (secondary_protected_pointer - _secondary_start)) += secondary_memory;
    *(uint32_t*)(entry + (secondary_long_pointer - _secondary_start)) += secondary_memory;
    uintptr_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    *(uint64_t*)(entry + (secondary_cr3 - _secondary_start)) = cr3;
    mmu_map(secondary_memory, secondary_memory, 4096, MMU_ACCESS | MMU_ATTR_CACHED, 0);
    memcpy(entry + 4096, (void*)(X86_PHYS_VIRT_OFFSET + (cr3 & X86_PAGE_ADDRESS)), 4096);
    arm_flush_icache_for_jit((uintptr_t)entry, size);
}

static void startSecondary(unsigned cpu)
{
    while (__atomic_test_and_set(&boot_lock, __ATOMIC_ACQUIRE)) { __asm__ volatile("pause"); }
    kprintf("[BOOT] Waking up CPU %d\n", cpu);
    void* stack = tlsf_malloc_aligned(tlsf, 65536, 16);
    if (!stack) { startupFailure("Unable to allocate secondary stack"); }
    temp_stack = (uintptr_t)stack + 65536;
    secondary_cpu = cpu;
    clear_entire_dcache();
    kprintf("[BOOT] Boot address set to %p, stack at %p\n", (void*)secondary_memory, (void*)temp_stack);
    const char* error = cpuStartSecondary(pcCpuId(cpu), secondary_memory);
    if (error) { startupFailure(error); }
}

static void* my_malloc(size_t size) { return tlsf_malloc(tlsf, size); }
static void my_free(void* ptr) { tlsf_free(tlsf, ptr); }
void move_kernel(intptr_t from, intptr_t to);

__asm__(
".set KERNEL_BASE, 0xffffff8000000000\n"
".set KERNEL_PHYSICAL, 0x200000\n"
".global __kernel_size\n.set __kernel_size, " xstr(KERNEL_SYS_PAGES << 21) "\n"
".section .startup, \"ax\"\n.balign 4\n"
".global _boot, _start\n.type _start, @function\n_boot:\n"
"    .long 0x1badb002, 0x10007, -(0x1badb002 + 0x10007)\n"
"    .long _boot - KERNEL_BASE + KERNEL_PHYSICAL\n"
"    .long _boot - KERNEL_BASE + KERNEL_PHYSICAL\n"
"    .long __load_end - KERNEL_BASE + KERNEL_PHYSICAL\n"
"    .long KERNEL_PHYSICAL + " xstr(KERNEL_SYS_PAGES << 21) "\n"
"    .long _start - KERNEL_BASE + KERNEL_PHYSICAL\n"
"    .long 0, 0, 0, 16\n" // Linear graphics, firmware dimensions, RGB565.
".byte 0\n.balign 16\n.global _verstring_object\n_verstring_object:\n"
".string \"" VERSION_STRING "\"\n.byte 0\n.balign 32\n.code32\n"
"_start:\n    cli\n    cld\n    mov %eax, %esi\n    mov %ebx, %ebp\n"
"    lgdt boot_gdt_pointer - KERNEL_BASE + KERNEL_PHYSICAL\n"
"    ljmp $8, $(boot_protected - KERNEL_BASE + KERNEL_PHYSICAL)\n"
"boot_protected:\n    mov $16, %eax\n    mov %ax, %ds\n    mov %ax, %es\n    mov %ax, %ss\n"
"    xor %eax, %eax\n    mov $(__mmu_start - KERNEL_BASE + KERNEL_PHYSICAL), %edi\n"
"    mov $__mmu_size, %ecx\n    rep stosb\n"
"    mov $(__bss_start - KERNEL_BASE + KERNEL_PHYSICAL), %edi\n"
"    mov $__bss_size, %ecx\n    rep stosb\n"
"    mov $(mmu_user_L1 - KERNEL_BASE + KERNEL_PHYSICAL + 7), %eax\n"
"    mov %eax, mmu_root - KERNEL_BASE + KERNEL_PHYSICAL\n"
"    mov $(mmu_kernel_L1 - KERNEL_BASE + KERNEL_PHYSICAL + 7), %eax\n"
"    mov %eax, mmu_root - KERNEL_BASE + KERNEL_PHYSICAL + 511*8\n"
"    mov $(mmu_kernel_L2 - KERNEL_BASE + KERNEL_PHYSICAL + 7), %eax\n"
"    mov %eax, mmu_kernel_L1 - KERNEL_BASE + KERNEL_PHYSICAL\n"
"    mov $(initial_user_L2 - KERNEL_BASE + KERNEL_PHYSICAL + 7), %eax\n"
"    mov $(initial_physical_L2 - KERNEL_BASE + KERNEL_PHYSICAL + 3), %edx\n"
"    mov $(mmu_user_L1 - KERNEL_BASE + KERNEL_PHYSICAL), %edi\n    mov $4, %ecx\n"
"1:  mov %eax, (%edi)\n    add $4096, %eax\n    add $8, %edi\n    loop 1b\n"
"    mov $(mmu_kernel_L1 - KERNEL_BASE + KERNEL_PHYSICAL + 64*8), %edi\n    mov $4, %ecx\n"
"1:  mov %edx, (%edi)\n    add $4096, %edx\n    add $8, %edi\n    loop 1b\n"
"    mov $(initial_user_L2 - KERNEL_BASE + KERNEL_PHYSICAL), %edi\n"
"    mov $0x19b, %eax\n    mov $2048, %ecx\n"
"1:  mov %eax, (%edi)\n    add $0x200000, %eax\n    add $8, %edi\n    loop 1b\n"
"    mov $(initial_physical_L2 - KERNEL_BASE + KERNEL_PHYSICAL), %edi\n"
"    mov $0x183, %eax\n    mov $2048, %ecx\n"
"1:  mov %eax, (%edi)\n    add $0x200000, %eax\n    add $8, %edi\n    loop 1b\n"
"    mov $(mmu_kernel_L2 - KERNEL_BASE + KERNEL_PHYSICAL), %edi\n"
"    mov $(KERNEL_PHYSICAL + 0x183), %eax\n    mov $" xstr(KERNEL_SYS_PAGES) ", %ecx\n"
"1:  mov %eax, (%edi)\n    add $0x200000, %eax\n    add $8, %edi\n    loop 1b\n"
"    mov %cr4, %eax\n    or $0x6a0, %eax\n    mov %eax, %cr4\n"
"    mov $(mmu_root - KERNEL_BASE + KERNEL_PHYSICAL), %eax\n    mov %eax, %cr3\n"
"    mov $0xc0000080, %ecx\n    rdmsr\n    or $0x100, %eax\n    wrmsr\n"
"    mov %cr0, %eax\n    and $0x9ffffff3, %eax\n    or $0x80010022, %eax\n    mov %eax, %cr0\n"
"    ljmp $24, $(boot_long - KERNEL_BASE + KERNEL_PHYSICAL)\n.code64\n"
"boot_long:\n    movabs $(bootstrap_stack + 524288), %rsp\n"
"    mov %esi, %r12d\n    mov %ebp, %r13d\n"
"    movabs $cpuInit, %rax\n    call *%rax\n    mov %rax, %rdx\n"
"    mov %r12d, %edi\n    mov %r13d, %esi\n"
"    movabs $bootNative, %rax\n    call *%rax\n"
"1:  hlt\n    jmp 1b\n.balign 8\n"
"boot_gdt:\n    .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff, 0x00af9a000000ffff\n"
"boot_gdt_pointer:\n    .word 31\n    .long boot_gdt - KERNEL_BASE + KERNEL_PHYSICAL\n"
".section .text._secondary_start, \"ax\", @progbits\n"
".balign 16\n.code16\n.global _secondary_start\n.type _secondary_start, @function\n_secondary_start:\n"
"    cli\n    cld\n    xor %ebx, %ebx\n    mov %cs, %bx\n    shl $4, %ebx\n"
"    lgdtl %cs:(secondary_gdt_pointer - _secondary_start)\n"
"    mov %cr0, %eax\n    or $1, %eax\n    mov %eax, %cr0\n"
"    ljmpl *%cs:(secondary_protected_pointer - _secondary_start)\n.code32\n"
"secondary_protected:\n    mov $16, %eax\n    mov %ax, %ds\n    mov %ax, %es\n    mov %ax, %ss\n"
"    mov $0x6a0, %eax\n    mov %eax, %cr4\n"
"    lea 4096(%ebx), %eax\n    mov %eax, %cr3\n"
"    mov $0xc0000080, %ecx\n    rdmsr\n    or $0x900, %eax\n    wrmsr\n"
"    mov %cr0, %eax\n    and $0x9ffffff3, %eax\n    or $0x80010022, %eax\n    mov %eax, %cr0\n"
"    ljmp *(secondary_long_pointer - _secondary_start)(%ebx)\n.code64\n"
"secondary_long:\n    mov secondary_cr3(%rip), %rax\n    mov %rax, %cr3\n"
"    movabs $temp_stack, %rax\n    mov (%rax), %rsp\n"
"    movabs $secondary_boot, %rax\n    call *%rax\n"
"1:  hlt\n    jmp 1b\n.balign 8\n"
"secondary_gdt:\n    .quad 0, 0x00cf9a000000ffff, 0x00cf92000000ffff, 0x00af9a000000ffff\n"
".global secondary_gdt_pointer, secondary_protected_pointer, secondary_long_pointer\n"
"secondary_gdt_pointer:\n    .word 31\n    .long secondary_gdt - _secondary_start\n"
"secondary_protected_pointer:\n    .long secondary_protected - _secondary_start\n    .word 8\n"
"secondary_long_pointer:\n    .long secondary_long - _secondary_start\n    .word 24\n"
".balign 8\n.global secondary_cr3, _secondary_end\nsecondary_cr3: .quad 0\n_secondary_end:\n"
".size _secondary_start, .-_secondary_start\n"
".text\n"
);

__asm__(
".text\n"
".global move_kernel\n.type move_kernel, @function\n"
"move_kernel:\n"
"    push %rbx\n    push %rbp\n    push %r12\n    push %r13\n    push %r14\n    push %r15\n"
"    sub $8, %rsp\n"
"    mov %rdi, %r12\n    mov %rsi, %r13\n    mov %rsp, %r14\n    mov %cr4, %r15\n"
"    movabs $0xffffff9000000000, %rax\n"
"    lea (%rdi, %rax), %rsi\n    lea (%r13, %rax), %rdi\n"
"    mov $" xstr(KERNEL_SYS_PAGES << 18) ", %ecx\n    rep movsq\n"
"    movabs $0xffffff8000000000, %rdx\n"
"    sub %rdx, %rsp\n    add %r13, %rsp\n    add %rax, %rsp\n"
"    mov %r12, %rdi\n    mov %r13, %rsi\n    call mmuRelocateTables\n"
"    mov %r15, %rcx\n    and $-129, %rcx\n    mov %rcx, %cr4\n"
"    mov %rax, %cr3\n    mov %r15, %cr4\n    mov %r14, %rsp\n"
"    add $8, %rsp\n"
"    pop %r15\n    pop %r14\n    pop %r13\n    pop %r12\n    pop %rbp\n    pop %rbx\n    ret\n"
".size move_kernel, .-move_kernel\n"
);

void boot(void *dtree)
{
    extern uint32_t powerpc_rom_size;
    extern uint32_t powerpc_stack_size;
    uintptr_t kernel_top_virt = ((uintptr_t)boot + (KERNEL_SYS_PAGES << 21)) & ~((1 << 21)-1);
    uintptr_t pool_size = kernel_top_virt - (uintptr_t)&__bootstrap_end;
    uintptr_t top_of_ram = 0;
    of_property_t *p = NULL;
    of_node_t *e = NULL;
    void *initramfs_loc = NULL;
    uintptr_t initramfs_size = 0;
    boot_lock = 0;

    cpu_caches[0].block_size = cpuCacheBlockSize(); // cpuInit already validated CLFLUSH.
    globals.dcache_mask_bits = __builtin_ctz(cpu_caches[0].block_size);

    /* PC framebuffer storage is supplied by firmware or the PCI device. */
    vid_memory = 0;

    addressSpaceInit();

    /* Initialize tlsf */
    tlsf = tlsf_init_with_memory(&__bootstrap_end, pool_size);

    /* Main tlsf is multithreaded */
    tlsf_set_flags(tlsf, TLSF_MULTITHREADING);

    /* Initialize memory management for libdeflate */
    libdeflate_set_memory_allocator(my_malloc, my_free);

    /* Parse device tree */
    dt_parse((void*)dtree);

    configureEmu68();

    const bool powerpc_enabled = !!dt_find_property(dt_find_node("/emu68"), "enable-ppc");

    if (powerpc_enabled) {
        addressSpaceAllocFixed(0xfff00000 - powerpc_stack_size, powerpc_stack_size, "PowerPC Stack");
        addressSpaceAllocFixed(0xfff00000, powerpc_rom_size, "PowerPC Kernel");
    }

    addressSpaceAllocFixed(0xdeadbeef, 4, "Debug port");
    addressSpaceAllocFixed(PC_ROM_BOARD_ADDRESS, PC_ROM_BOARD_SIZE, "Boot ROM");
    addressSpaceAllocFixed(0xff000000, 65536, "Zorro3 Config");

    if (powerpc_enabled) {
        addressSpaceAllocFixed(0xff010000, 0xfff00000 - powerpc_stack_size - 0xff010000, "Reserved");
        addressSpaceAllocFixed(0xfff00000 + powerpc_rom_size, 0x100000000ULL - 0xfff00000 - powerpc_rom_size, "Reserved");
    } else {
        addressSpaceAllocFixed(0xff010000, 0xff0000, "Reserved");
    }

    /*
        At this place we have local memory manager but no MMU set up yet.
        Nevertheless, attempt to copy initrd image to safe location since it is not guarded in RAM
    */
    e = dt_find_node("/chosen");

    if (e)
    {
        void *image_start, *image_end;
        of_property_t *p = dt_find_property(e, "linux,initrd-start");

        if (p)
        {
            image_start = (void*)(intptr_t)BE32(*(uint32_t*)p->op_value);
            p = dt_find_property(e, "linux,initrd-end");
            image_end = (void*)(intptr_t)BE32(*(uint32_t*)p->op_value);

            initramfs_size = (uintptr_t)image_end - (uintptr_t)image_start;
            initramfs_loc = tlsf_malloc(tlsf, (initramfs_size + 3) & ~3);

            /* Align the length of image up to nearest 4 byte boundary */
            DuffCopy(initramfs_loc, (void*)(0xffffff9000000000 + (uintptr_t)image_start), (initramfs_size + 3)/ 4);
        }
    }

#ifndef PISTORM_ANY_MODEL
    const char* module_error = preserveStandaloneModules(0xffffff9000000000ULL);
    if (module_error) {
        kprintf("[BOOT] %s\n", module_error);
        for (;;) { cpu_wait(); }
    }
    pcReleaseBootModules(dt_fdt_base());
#endif

    /* Prepare MMU */
    mmu_init();

    /* Setup platform (peripherals etc) */
    platform_init();

    /* Leave the same guard below the first reserved address as on AArch64.
       PCI discovery runs after relocation and must preserve this RAM map. */
    pcPeripheralBase = (addressSpaceLowestAllocated() - 0x00200000 - 1) & 0xffe00000;

    /* Setup debug console on serial port */
    setup_serial();

    kprintf("\033[2J[BOOT] Booting %s\n", bootstrapName);
    p = dt_find_property(dt_find_node("/"), "model");
    if (p) {
        kprintf("[BOOT] Machine: %s\n", p->op_value);
    }
    kprintf("[BOOT] Boot address is %p\n", _start);

    print_build_id();

    kprintf("[BOOT] Native stack top at %p\n", bootstrap_stack + sizeof(bootstrap_stack));
    kprintf("[BOOT] Bootstrap ends at %p\n", &__bootstrap_end);

    kprintf("[BOOT] Kernel args (%p)\n", dtree);

#if defined(EMU68_ENABLE_DISASM)
    disasm_init();
#endif

    e = dt_find_node("/memory");

    if (e)
    {
        of_property_t *p = dt_find_property(e, "reg");
        uint32_t *range = p->op_value;
        int size_cells = dt_get_property_value_u32(e, "#size-cells", 1, TRUE);
        int address_cells = dt_get_property_value_u32(e, "#address-cells", 1, TRUE);
        int block_size = 4 * (size_cells + address_cells);
        int block_count = p->op_length / block_size;
        int block_top = 0;

        top_of_ram = 0;

        for (int block=0; block < block_count; block++)
        {
            if (sys_memory[block].mb_Base + sys_memory[block].mb_Size > top_of_ram)
            {
                block_top = block;
                top_of_ram = sys_memory[block].mb_Base + sys_memory[block].mb_Size;
            }

            range += block_size / 4;
        }

        intptr_t kernel_new_loc = top_of_ram - (KERNEL_RSRVD_PAGES << 21);
        intptr_t kernel_old_loc = mmu_virt2phys((intptr_t)_boot) & ~UINT64_C(0x1fffff);
        // The native table relocation helper needs disjoint physical images.
        // Detect an unsupported placement before overwriting live code/stack.
        if (kernel_new_loc != kernel_old_loc &&
            kernel_new_loc < kernel_old_loc + (KERNEL_SYS_PAGES << 21) &&
            kernel_old_loc < kernel_new_loc + (KERNEL_SYS_PAGES << 21)) {
            startupFailure("Kernel relocation overlaps the initial image");
        }

        sys_memory[block_top].mb_Size -= (KERNEL_RSRVD_PAGES << 21);

        range = p->op_value;
        top_of_ram = 0;
        for (int block=0; block < block_count; block++)
        {
            uintptr_t size = sys_memory[block].mb_Size;

            for (int i=0; i < size_cells; i++)
            {
                range[address_cells + size_cells - 1 - i] = BE32(size);
                size >>= 32;
            }

            range += block_size / 4;

            kprintf("[BOOT] System memory: %p-%p (%d MiB)\n",
                    sys_memory[block].mb_Base,
                    sys_memory[block].mb_Base + sys_memory[block].mb_Size - 1,
                    sys_memory[block].mb_Size >> 20);

            const uint32_t top_limit = limit_2g ? 0x80000000u : pcPeripheralBase;
            if (sys_memory[block].mb_Base < top_limit)
            {
                uint64_t size = sys_memory[block].mb_Size;
                if (size > top_limit - sys_memory[block].mb_Base)
                {
                    size = top_limit - sys_memory[block].mb_Base;
                }

                mmu_map(sys_memory[block].mb_Base, sys_memory[block].mb_Base, size,
                        MMU_ACCESS | MMU_ISHARE | MMU_ATTR_CACHED, 0);

                if (sys_memory[block].mb_Base + size > top_of_ram)
                {
                    top_of_ram = sys_memory[block].mb_Base + size;
                }

                sys_memory[block].mb_SizeMapped = size;
            }
            else
            {
                sys_memory[block].mb_SizeMapped = 0;
            }
        }

        /* Make a hole for 0xdeadbeef */
        mmu_map(0xdeadbeef & ~4095, 0xdeadbeef & ~4095, 4096, 0, 0);

        uint32_t m68k_jit_size = dt_get_property_value_u32(dt_find_node("/emu68"), "m68k-jit-size", 0, FALSE) << 20;
        uint32_t ppc_jit_size = dt_get_property_value_u32(dt_find_node("/emu68"), "ppc-jit-size", 0, FALSE) << 20;

        globals.m68k_jit_virt_base = (void*)0xffffffe000000000ULL;
        globals.m68k_jit_size = m68k_jit_size;
        mmu_map((uintptr_t)globals.m68k_jit_phys_base, (uintptr_t)globals.m68k_jit_virt_base, m68k_jit_size, MMU_ACCESS | MMU_ISHARE | MMU_ATTR_CACHED, 0);
        mmu_map((uintptr_t)globals.m68k_jit_phys_base, (uintptr_t)globals.m68k_jit_virt_base | 0x0000001000000000ULL, m68k_jit_size, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);

        jit_tlsf = tlsf_init_with_memory((void*)globals.m68k_jit_virt_base, m68k_jit_size);

        /* If PPC was enabled, create proper MMU map here */
        if (powerpc_enabled)
        {
            globals.ppc_jit_virt_base = (void*)0xffffffe200000000ULL;
            mmu_map((uintptr_t)globals.ppc_jit_phys_base, (uintptr_t)globals.ppc_jit_virt_base, ppc_jit_size, MMU_ACCESS | MMU_ISHARE | MMU_ATTR_CACHED, 0);
            mmu_map((uintptr_t)globals.ppc_jit_phys_base, (uintptr_t)globals.ppc_jit_virt_base | 0x0000001000000000ULL, ppc_jit_size, MMU_ACCESS | MMU_ISHARE | MMU_ALLOW_EL0 | MMU_READ_ONLY | MMU_ATTR_CACHED, 0);
        }

        /* If user requests scsi.device to be disabled, do it now */
        if (dt_find_property(dt_find_node("/emu68"), "disable-scsi"))
        {
            globals.scsi_disable = 1;
        }

        /* Check if PAL/NTSC overrides are set */
        of_node_t *emu = dt_find_node("/emu68");
        if (dt_find_property(emu, "beamcon0-pal-clear")) {
            globals.beamcon0_pal_clear = 1;
        }
        else if (dt_find_property(emu, "beamcon0-pal-set")) {
            globals.beamcon0_pal_set = 1;
        }

        kprintf("[BOOT] Local memory pools:\n");
        kprintf("[BOOT]    SYS:        %p - %p (size: %5d KiB)\n", &__bootstrap_end, kernel_top_virt - 1, pool_size / 1024);
        kprintf("[BOOT]    JIT (m68k): %p - %p (size: %5d KiB)\n", globals.m68k_jit_virt_base,
                    globals.m68k_jit_virt_base + m68k_jit_size - 1, m68k_jit_size / 1024);
        if (globals.ppc_jit_virt_base) {
            kprintf("[BOOT]    JIT (ppc):  %p - %p (size: %5d KiB)\n", globals.ppc_jit_virt_base,
                    globals.ppc_jit_virt_base + ppc_jit_size - 1, ppc_jit_size / 1024);
        }

        kprintf("[BOOT] Moving kernel from %p to %p\n", (void*)kernel_old_loc, (void*)kernel_new_loc);
        kprintf("[BOOT] Top of RAM (32bit): %08x\n", top_of_ram);

        /*
            Copy the kernel memory block from origin to new destination, use the top of
            the kernel space which is the cached direct physical window
        */
        arm_flush_cache((uintptr_t)_boot & 0xffffff8000000000, KERNEL_SYS_PAGES << 21);

        /*
            We use routine in assembler here, because we will move both kernel code *and* stack.
            Playing with C code without knowledge what will happen to the stack after move is ready
            can result in funny Heisenbugs...
        */
        if (kernel_new_loc != kernel_old_loc) {
            move_kernel(kernel_old_loc, kernel_new_loc);
        }

        kprintf("[BOOT] Kernel moved, MMU tables updated\n");

        uintptr_t cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
        kprintf("[BOOT] MMU root at %p\n", (void*)cr3);
        mmuInvalidateTlb();

        kprintf("[BOOT] TLB invalidated\n");
    }

    extern void (*__init_start)();
    void (**InitFunctions)() = &__init_start;
    while(*InitFunctions)
    {
        kprintf("[BOOT] Calling init function @ %p\n", *InitFunctions);
        (*InitFunctions)();
        InitFunctions++;
    }

    initCpuTables(0, (uintptr_t)(bootstrap_stack + sizeof(bootstrap_stack)));
    intc_global_init();
    const char* pci_error = pcSetupPci();
    if (pci_error) { startupFailure(pci_error); }

    prepareSecondary();
    startSecondary(1);
    startSecondary(2);
    startSecondary(3);
    while (__atomic_test_and_set(&boot_lock, __ATOMIC_ACQUIRE)) {
        __asm__ volatile("pause");
    }
    __atomic_clear(&boot_lock, __ATOMIC_RELEASE);

    const char* interrupt_error = pcDescribeInterruptVectors(guest_interrupt_vectors, 4);
    if (interrupt_error) { startupFailure(interrupt_error); }
    uint32_t common_cache_block_size = cpu_caches[0].block_size;
    for (unsigned i = 0; i < 4; ++i) {
        cpu_caches[i].apic_id = pcCpuId(i);
        if (cpu_caches[i].block_size != cpu_caches[0].block_size) {
            common_cache_block_size = 0;
        }
    }
    const char* cache_error = pcDescribeCpuCaches(cpu_caches, 4);
    if (cache_error) { startupFailure(cache_error); }
    cpuSetCommonCacheBlockSize(common_cache_block_size);

    kprintf("[BOOT] IDT set to %p\n", cpu_tables[0].idt);
    kprintf("[BOOT] Timer frequency: %d kHz\n", ((uint64_t)pcTimerFrequency() + 500) / 1000);
    if (debug_cnt) {
        kprintf("[BOOT] Performance counting requested\n");
    }

    platform_post_init();

    guestTreeSetMemory();
    guestTreeMarkComplete();

#ifndef FORCE_ROM_BOOT
    if (initramfs_loc != NULL && initramfs_size != 0)
    {
        void *fdt;

        if (initramfs_loc)
        {
            uint32_t memory_offset;
            void *ptr = loadStandaloneImage(initramfs_loc, initramfs_size, &top_of_ram, &fdt, &memory_offset);

            if (ptr) {
                if (GetELFMachine() == 20) {
                    /* Fire PPC */
                    extern spinlock_t PPCStart;
                    extern uint32_t ppc_boot_addr;
                    ppc_boot_addr = (uint32_t)(uintptr_t)ptr;
                    spinlock_release(&PPCStart);
                }
                else
                {
#ifdef AMIGA_MEMORY_LAYOUT
                    const char* error = pcPrepareAmigaMemory(ptr, &fdt, &top_of_ram, memory_offset);
                    if (error) { startupFailure(error); }
#endif
                    M68K_StartEmu(ptr, fdt);
                }
            }

            while (1) { cpu_wait(); }
        }
        else
        {
            dt_dump_tree();
            kprintf("[BOOT] No executable to run...\n");
        }
    }
#else
    const char* error = pcLoadRom(initramfs_loc, initramfs_size);
    if (error) { startupFailure(error); }
    tlsf_free(tlsf, initramfs_loc);
#endif

    of_node_t* diag = dt_find_node("/emu68/diag");
    if (dt_find_property(diag, "enable-debug")) {
        globals.debug = true;
    }
    if (dt_find_property(diag, "enable-disassemble")) {
        globals.disasm = true;
    }
    if (dt_find_property(diag, "debug-not-implemented")) {
        globals.debug_not_implemented = true;
    }

    if (dt_find_property(diag, "dump-device-tree")) {
        dt_dump_tree();
    }

#ifdef FORCE_ROM_BOOT
    M68K_StartEmu(0, NULL);
#endif

    while (1) { cpu_wait(); }
}

static uint64_t readCycleCounter(void)
{
    uint32_t low, high;
    __asm__ volatile("lfence; rdtsc" : "=a"(low), "=d"(high) : : "memory");
    return ((uint64_t)high << 32) | low;
}

void M68K_StartEmu(void* addr, void* fdt)
{
    struct M68KState m68k;
    cache_setup();
    M68K_InitializeCache();

    addressSpaceDump();

    M68K_InitContext(&m68k, addr, fdt);
    kprintf("[JIT]\n");
    M68K_PrintContext(&m68k);
    kprintf("[JIT] Let it go...\n");
    clear_entire_dcache();
    mmuInvalidateTlb();

    uint64_t t1 = pcTimerCount();
    uint64_t cnt1 = readCycleCounter();
    m68k_last_pc = UINT32_MAX;
    spinlock_release(&PPCStart);
    // MainLoop's native call boundary owns context load/save and cached host
    // registers. M68K_InitContext has published the original context pointer.
    MainLoop();
    uint64_t t2 = pcTimerCount();
    uint64_t frq = pcTimerFrequency();
    uint64_t cnt2 = readCycleCounter();
    kprintf("[JIT] Time spent in m68k mode: %lld us\n", 1000000 * (t2 - t1) / frq);
    kprintf("[JIT] Back from translated code.\n");
    kprintf("[JIT]\n");
    M68K_PrintContext(&m68k);
    M68K_DumpStats();
    kprintf("[JIT] Number of m68k instructions executed (rough): %lld\n", m68k.INSN_COUNT);
    // TSC is the native host counter already exposed by MOVEC; its ticks are
    // not a measurement of frequency-dependent core cycles.
    kprintf("[JIT] Number of x86_64 TSC ticks consumed: %lld\n", cnt2 - cnt1);
    if (debug_cnt & 1) {
        kprintf("[JIT] Number of m68k instructions executed: %lld\n", (uint64_t)m68k_debug_instructions);
    }
    if (debug_cnt & 2) {
        kprintf("[JIT] Number of m68k JIT blocks executed: %lld\n", (uint64_t)m68k_debug_blocks);
    }
}
