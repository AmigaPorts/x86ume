# SPDX-License-Identifier: MPL-2.0
option(FORCE_ROM_BOOT "Use the temporary Q35 Kickstart ROM test boot instead of standalone loading" OFF)
option(AMIGA_MEMORY_LAYOUT "Provide the Amiga test memory layout to a standalone Q35 HUNK/ELF bootstrap" OFF)
option(PC_ROM_USB "Include separately licensed Poseidon and xHCI guest modules in the PC extension ROM" OFF)
set(PC_ROM_HEADERS_DIR "" CACHE PATH "Guest headers built separately by the PC release toolchains")
if(PC_ROM_USB AND NOT (AMIGA_MEMORY_LAYOUT OR FORCE_ROM_BOOT))
    message(FATAL_ERROR "PC_ROM_USB requires an Amiga ROM test memory layout")
endif()
if(FORCE_ROM_BOOT AND AMIGA_MEMORY_LAYOUT)
    message(FATAL_ERROR "Select either native ROM loading or standalone Amiga bootstrap loading")
endif()

include(external/uacpi/uacpi.cmake)
list(APPEND TARGET_FILES ${UACPI_SOURCES}
    src/pc/acpi_interpreter.c
    src/pc/acpi_devicetree.c
    src/pc/start_pc.c
    src/pc/support_pc.c
    src/pc/boot_info.c
    src/pc/devicetree.c
    src/pc/pci_resources.c
    src/pc/pci_routing.c
    src/pc/pci_host.c
    src/pc/pci_mapping.c
    src/pc/pci_layout.c
    src/pc/pci_bars.c
    src/pc/pci_bar_probe.c
    src/pc/pci_setup.c
    src/pc/acpi_io.c
    src/pc/acpi_support.c
    src/pc/acpi_work.c
    src/x86_64/acpi_work.c
    src/pc/acpi_sync.c
    src/pc/acpi_interrupt.c
    src/x86_64/acpi_interrupt.c
    src/pc/acpi_mapping.c
    src/pc/acpi.c
    src/pc/pci.c
    src/pc/display.c
    src/pc/display_timing.c
    src/pc/display_tree.c
    src/pc/intc.c
    src/pc/io_apic.c
    src/pc/io_ports.c
    src/pc/memory.c
    src/pc/timer.c
)
if(FORCE_ROM_BOOT OR AMIGA_MEMORY_LAYOUT)
    list(APPEND TARGET_FILES src/pc/rom.c src/boards/emu68rom.c src/pc/rom_info.c src/pc/amiga.c src/pc/autoconfig.c)
endif()

list(APPEND BASE_FILES src/image.c src/cmdline.c src/config.c src/mmu.c)
list(APPEND EMU68_FILES src/M68k_Context.c src/M68k_LRU.c src/M68k_ReturnStack.c src/PPC_Context.cpp)
list(FILTER EMU68_FILES EXCLUDE REGEX "/M68k_(Interpreter|INT_)")
add_link_options(-Wl,--build-id -nostdlib -nostartfiles -static)
add_compile_options(-fno-exceptions -fno-unwind-tables -fno-stack-protector -fno-asynchronous-unwind-tables -fno-pic -fno-pie -no-pie -ffreestanding -Wall -Wextra -Werror)
list(APPEND ARCH_FILES
    src/x86_64/start.c
    src/x86_64/mmu.c
    src/x86_64/cpu.c
    src/x86_64/memory_type.c
    src/x86_64/descriptor.c
    src/x86_64/vectors.c
    src/x86_64/interrupt.c
    src/x86_64/timer.c
    src/x86_64/tlb.c
    src/x86_64/cache.c
    src/x86_64/checksum.c
    src/x86_64/RegisterAllocator.cpp
    src/x86_64/gpr_allocator.cpp
    src/x86_64/fpr_allocator.cpp
)

list(REMOVE_ITEM BASE_FILES src/md5.c)

# The original opcode tables remain shared. Replace only host implementations.
list(REMOVE_ITEM EMU68_FILES
    src/M68k_MMULog.c
    src/PPC_CodeFetch.cpp
    src/M68k_MOVE.c
    src/M68k_EA.c
    src/M68k_Exception.c
    src/M68k_ExceptionEntry.c
    src/M68k_CC.c
    src/ExecutionLoop.c
    src/M68k_MMULoop.c
    src/M68k_MMU040.c
    src/M68k_Fetch.c
    src/M68k_AccessFault.c
    src/PPC_ExecutionLoop.cpp
    src/PPC_TranslatorContext.cpp
    src/PPC_LoadStore.cpp
    src/PPC_Arithmetic.cpp
    src/PPC_FPU.cpp
    src/PPC_SystemInstructions.cpp
)
list(APPEND EMU68_FILES
    src/x86_64/M68k_Translator.cpp
    src/x86_64/M68k_TranslatorContext.cpp
    src/x86_64/M68k_Cache.c
    src/x86_64/M68k_ExecutionLoop.c
    src/x86_64/M68k_ExitBlock.cpp
    src/x86_64/M68k_EA.cpp
    src/x86_64/M68k_Exception.cpp
    src/x86_64/M68k_CC.cpp
    src/x86_64/M68k_MOVE.cpp
    src/x86_64/M68k_MULDIV.cpp
    src/x86_64/M68k_LINE0.cpp
    src/x86_64/M68k_LINE4.cpp
    src/x86_64/M68k_LINE5.cpp
    src/x86_64/M68k_LINE6.cpp
    src/x86_64/M68k_LINE8.cpp
    src/x86_64/M68k_LINE9.cpp
    src/x86_64/M68k_LINEB.cpp
    src/x86_64/M68k_LINEC.cpp
    src/x86_64/M68k_LINED.cpp
    src/x86_64/M68k_LINEE.cpp
    src/x86_64/M68k_LINEF.cpp
    src/x86_64/PPC_ExecutionLoop.cpp
    src/x86_64/PPC_Translator.cpp
    src/x86_64/PPC_TranslatorContext.cpp
    src/x86_64/PPC_LoadStore.cpp
    src/x86_64/PPC_Arithmetic.cpp
    src/x86_64/PPC_FPU.cpp
    src/x86_64/PPC_SystemInstructions.cpp
    src/x86_64/PPC_ExitBlock.cpp
)

# Host compiler probes discover libc/libgcc dependencies. This freestanding
# C/C++ image supplies its own runtime and links with -nostdlib.
set(CMAKE_C_IMPLICIT_LINK_LIBRARIES "")
set(CMAKE_CXX_IMPLICIT_LINK_LIBRARIES "")
set(LINKER_SCRIPT ${CMAKE_SOURCE_DIR}/scripts/ldscript-x86_64.lds)
add_link_options(-no-pie -Wl,-Map -Wl,${CMAKE_BINARY_DIR}/Emu68.map -T ${LINKER_SCRIPT})
add_compile_options(-mno-red-zone -mcmodel=large -fomit-frame-pointer -mpopcnt -O3)
# The guest math helpers rely on fused multiply/add, as on AArch64.
foreach(source IN LISTS EMU68_FILES)
    if(source MATCHES "^src/math/")
        set_property(SOURCE ${source} APPEND PROPERTY COMPILE_OPTIONS -mfma -ffp-contract=fast)
    endif()
endforeach()

function(target_q35 target)
    if(AMIGA_MEMORY_LAYOUT OR FORCE_ROM_BOOT)
        bin_to_header(${CMAKE_SOURCE_DIR}/modules/68040.library)
        add_dependencies(${target} 68040.library_header)
    endif()
    if(NOT PC_ROM_HEADERS_DIR)
        include(cmake/emu68_tools.cmake)
        add_emu68_tools("${CMAKE_SOURCE_DIR}")
    endif()
    if(FORCE_ROM_BOOT)
        target_compile_definitions(${target} PRIVATE FORCE_ROM_BOOT)
    endif()
    if(AMIGA_MEMORY_LAYOUT)
        target_compile_definitions(${target} PRIVATE AMIGA_MEMORY_LAYOUT)
    endif()
    if(PC_ROM_HEADERS_DIR)
        if(NOT AMIGA_MEMORY_LAYOUT OR NOT PC_ROM_USB)
            message(FATAL_ERROR "The staged PC release requires AMIGA_MEMORY_LAYOUT and PC_ROM_USB")
        endif()
        target_include_directories(${target} PRIVATE "${PC_ROM_HEADERS_DIR}")
        target_compile_definitions(${target} PRIVATE PC_ROM_USB PC_ROM_USB_NEPTUNE)
    elseif(FORCE_ROM_BOOT OR AMIGA_MEMORY_LAYOUT)
        target_pc_rom_modules(${target})
    endif()
    if(PC_ROM_USB AND NOT PC_ROM_HEADERS_DIR)
        include(cmake/emu68_usb.cmake)
        target_pc_usb_modules(${target})
    endif()

    add_library(emu68_logo STATIC src/logo.c src/raspi/topaz.c)
    target_include_directories(emu68_logo PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_BINARY_DIR}/include)
    target_link_libraries(${target} emu68_logo uacpi_headers)
endfunction()
