
/* SPDX-License-Identifier: MPL-2.0 */
OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(_start)
KERNEL_BASE = 0xffffff8000000000;
KERNEL_PHYSICAL = 0x200000;
SECTIONS
{
    . = KERNEL_BASE + 0x80000;

    __bootstrap_start = . ;

    .text : AT(ADDR(.text) - KERNEL_BASE + KERNEL_PHYSICAL)
    {
        KEEP(*(.startup))
        . = ALIGN(4);
        PROVIDE(g_note_build_id = .);
        KEEP(*(.note.gnu.build-id))
        *(.text)
        *(.text.*)
        *(.ltext .ltext.*)
        *(.stub)
        *(.gnu.warning)
        *(.gnu.linkonce.t.*)
        . = ALIGN(2048);
        __vectors_start = . ;
        *(.vectors)
    }

    .rodata ALIGN(4096) : AT(ADDR(.rodata) - KERNEL_BASE + KERNEL_PHYSICAL)
    {
        *(.rodata)
        *(.rodata.*)
        *(.lrodata .lrodata.*)
        *(.gnu.linkonce.r.*)

        . = ALIGN(32);
        __init_start = .;
        KEEP(*(.init_array))
        KEEP(*(.init_array.*))
        KEEP(*(.init))
        QUAD(0)

        . = ALIGN(32);
        __boards_start = .;
        *(.boards.z2)
        *(.boards.z3)
        *(.boards)
        QUAD(0)
    }
    .rodata1 : AT(ADDR(.rodata1) - KERNEL_BASE + KERNEL_PHYSICAL) { *(.rodata1) }

    .sdata2 : AT(ADDR(.sdata2) - KERNEL_BASE + KERNEL_PHYSICAL) { *(.sdata2) *(.sdata2.*) *(.gnu.linkonce.s2.*) }

    .data ALIGN(0x1000) : AT(ADDR(.data) - KERNEL_BASE + KERNEL_PHYSICAL)
    {
        *core.bin.o(.data)
        *(.data)
        *(.data.*)
        *(.ldata .ldata.*)
        *(.gnu.linkonce.d.*)
    }

    .data1              : AT(ADDR(.data1) - KERNEL_BASE + KERNEL_PHYSICAL) { *(.data1) }
    .eh_frame           : AT(ADDR(.eh_frame) - KERNEL_BASE + KERNEL_PHYSICAL) { KEEP (*(.eh_frame)) }
    .gcc_except_table   : AT(ADDR(.gcc_except_table) - KERNEL_BASE + KERNEL_PHYSICAL) { *(.gcc_except_table) }

    .sdata ALIGN(0x1000) : AT(ADDR(.sdata) - KERNEL_BASE + KERNEL_PHYSICAL)
    {
        *(.sdata)
        *(.sdata.*)
        *(.gnu.linkonce.s.*)
    }

    __load_end = .;

    /* Begin of non-loaded empty sections */
    .mmu ALIGN(0x1000) (NOLOAD) : AT(ADDR(.mmu) - KERNEL_BASE + KERNEL_PHYSICAL)
    {
        __mmu_start = . ;

        *(.mmu)
    }
    __mmu_end = . ;

    __bss_start = . ;

    .sbss ALIGN(0x1000) : AT(ADDR(.sbss) - KERNEL_BASE + KERNEL_PHYSICAL)
    {
        *(.sbss)
        *(.sbss.*)
        *(.gnu.linkonce.sb.*)
        *(.scommon)
    }

    .sbss2  : AT(ADDR(.sbss2) - KERNEL_BASE + KERNEL_PHYSICAL) { *(.sbss2) *(.sbss2.*) *(.gnu.linkonce.sb2.*) }

    .bss ALIGN(0x1000) : AT(ADDR(.bss) - KERNEL_BASE + KERNEL_PHYSICAL)
    {
        *(.bss)
        *(.bss.*)
        *(.lbss .lbss.* .lcommon)
        *(.gnu.linkonce.b.*)
        *(COMMON)
    }
    . = ALIGN(0x1000);

    __bss_end = . ;

    _end = . ;

    __bootstrap_end = . ;
    /DISCARD/ : { *(.comment) *(.note.GNU-stack) }
    ASSERT(__bootstrap_end < KERNEL_BASE + __kernel_size, "Kernel leaves no TLSF heap")
    ASSERT(_secondary_end - _secondary_start <= 4096, "Secondary entry exceeds one page")
}

__mmu_size = (__mmu_end - __mmu_start);
__bss_size = (__bss_end - __bss_start);
