# SPDX-License-Identifier: MPL-2.0
cmake_minimum_required(VERSION 3.14)
project(PC-ROM LANGUAGES C)

# Build only the 68k modules loaded by the PC extension ROM.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(EMU68_BOARD_RESIDENTS ON CACHE BOOL "Publish the PC board Residents")
set(tools "${CMAKE_CURRENT_SOURCE_DIR}/../../tools")

set(PC_INTERRUPT_SOURCE "${tools}/interrupt.library")
set(modules devicetree.resource apic.intc pcie.library draco.resource
    dracomouse.resource cia.resource timer.device battclock.resource
    graphics.library vesa-graphics.card sata.device powerpc.library)
foreach(module IN LISTS modules)
    if(module STREQUAL "vesa-graphics.card")
        add_subdirectory("${tools}/common" common)
    endif()
    add_subdirectory("${tools}/${module}" "${module}")
    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/${module}/${module}.h" DESTINATION include COMPONENT pc_headers)
endforeach()

install(FILES "${CMAKE_CURRENT_BINARY_DIR}/apic.intc/interrupt.library.h" DESTINATION include COMPONENT pc_headers)
add_subdirectory("${tools}/Emu68rom" Emu68rom)
add_subdirectory("${tools}/AROSBootstrap" AROSBootstrap)
# The USB driver stack needs the mailbox SDK headers, even on PC.
add_subdirectory("${tools}/mailbox.resource" mailbox.resource EXCLUDE_FROM_ALL)
list(TRANSFORM modules APPEND "_header")
add_custom_target(pc_modules DEPENDS ${modules} interrupt.library_header AROSBootstrap
    bootstrap_modules_rom_header pc_emu68rom_header mailbox)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/AROSBootstrap/bootstrap_modules_rom.h"
    "${CMAKE_CURRENT_BINARY_DIR}/Emu68rom/pc_emu68rom.h" DESTINATION include COMPONENT pc_headers)

# Run the driver's register models as standalone 68k programs. Keep them
# outside the extension ROM and the installed PC files.
set(pci "${tools}/pcie.library")
foreach(test IN ITEMS bridge_probe readonly_bars)
    add_executable(${test} pci_test.c "${pci}/tests/${test}.c"
        "${pci}/src/probe.c" "${pci}/src/capability.c" "${pci}/src/resource.c")
    target_include_directories(${test} PRIVATE "${pci}/include" "${pci}/include/private")
    target_compile_options(${test} PRIVATE -O2 -m68040 -ffreestanding -fno-builtin -Wall -Wextra -Werror)
    target_link_options(${test} PRIVATE -m68040 -nostdlib -nostartfiles)
    target_link_libraries(${test} PRIVATE gcc)
    add_dependencies(pc_modules ${test})
endforeach()
target_sources(readonly_bars PRIVATE "${pci}/src/device.c" "${pci}/src/prepare.c"
    "${pci}/src/msi.c" "${pci}/src/board.c" "${pci}/src/mapping.c" "${pci}/src/find.c")
