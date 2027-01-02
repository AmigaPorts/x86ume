# SPDX-License-Identifier: MPL-2.0
include(ExternalProject)

function(add_emu68_tools source_dir)
    set(EMU68_TOOLS_BINARY_DIR "${CMAKE_BINARY_DIR}/emu68-tools-prefix/src/emu68-tools-build")
    set(PC_ROM_MODULES devicetree.resource apic.intc pcie.library draco.resource dracomouse.resource cia.resource timer.device battclock.resource graphics.library vesa-graphics.card sata.device)
    if(AMIGA_MEMORY_LAYOUT OR FORCE_ROM_BOOT)
        list(APPEND PC_ROM_MODULES powerpc.library)
    endif()
    set(PC_ROM_HEADERS "${EMU68_TOOLS_BINARY_DIR}/apic.intc/interrupt.library.h")
    foreach(module IN LISTS PC_ROM_MODULES)
        list(APPEND PC_ROM_HEADERS "${EMU68_TOOLS_BINARY_DIR}/${module}/${module}.h")
    endforeach()

    list(APPEND PC_ROM_HEADERS "${EMU68_TOOLS_BINARY_DIR}/AROSBootstrap/bootstrap_modules_rom.h")

    list(APPEND PC_ROM_HEADERS "${EMU68_TOOLS_BINARY_DIR}/Emu68rom/pc_emu68rom.h")

    set(BOARD_RESIDENTS OFF)
    if(AMIGA_MEMORY_LAYOUT OR FORCE_ROM_BOOT)
        set(BOARD_RESIDENTS ON)
        list(TRANSFORM PC_ROM_MODULES APPEND "_header" OUTPUT_VARIABLE PC_ROM_TARGETS)
        set(TOOLS_BUILD_ARGS --target AROSBootstrap bootstrap_modules_rom_header pc_emu68rom_header interrupt.library_header ${PC_ROM_TARGETS})
    endif()

    ExternalProject_Add(
        emu68-tools
        BINARY_DIR "${EMU68_TOOLS_BINARY_DIR}"
        SOURCE_DIR "${source_dir}/tools"
        CMAKE_COMMAND "${source_dir}/build-scripts/build-m68k-amigaos-cmake"
        CMAKE_ARGS
            -DM68K_CPU=custom
            -DM68K_FPU=custom
            -DM68K_CRT=custom
            -DCMAKE_BUILD_TYPE=Release
            "-DCMAKE_C_FLAGS=-fomit-frame-pointer -finline-stringops=memcpy"
            -DEMU68_BOARD_RESIDENTS=${BOARD_RESIDENTS}
            "-DCMAKE_INSTALL_PREFIX=${CMAKE_BINARY_DIR}/emu68-tools"
        BUILD_COMMAND "${source_dir}/build-scripts/build-m68k-amigaos-cmake"
            --build <BINARY_DIR> ${TOOLS_BUILD_ARGS}
        BUILD_IN_SOURCE 0
        BUILD_ALWAYS TRUE
        BUILD_BYPRODUCTS ${PC_ROM_HEADERS}
        INSTALL_COMMAND ""
    )
endfunction()

function(target_pc_rom_modules target)
    # Build both halves of powerpc.library from the same checkout.
    set(PC_PPC_TOOLCHAIN_FILE "${CMAKE_SOURCE_DIR}/toolchains/ppc-linux-gnu.cmake" CACHE FILEPATH
        "Cross toolchain for the PowerPC firmware")
    ExternalProject_Add(
        pc-ppc-rom
        SOURCE_DIR "${CMAKE_SOURCE_DIR}/tools/powerpc.library/ppc"
        CMAKE_ARGS "-DCMAKE_TOOLCHAIN_FILE=${PC_PPC_TOOLCHAIN_FILE}" -DPPC_REQUIRE_MAPPINGS=ON
        BUILD_ALWAYS TRUE
        BUILD_BYPRODUCTS <BINARY_DIR>/ppc_rom.h
        INSTALL_COMMAND ""
    )
    ExternalProject_Get_Property(pc-ppc-rom BINARY_DIR)
    set_property(SOURCE src/x86_64/PPC_ExecutionLoop.cpp APPEND PROPERTY INCLUDE_DIRECTORIES "${BINARY_DIR}")
    add_dependencies(${target} pc-ppc-rom)

    ExternalProject_Get_Property(emu68-tools BINARY_DIR)
    set_property(SOURCE src/boards/emu68rom.c APPEND PROPERTY INCLUDE_DIRECTORIES "${BINARY_DIR}/powerpc.library")
    foreach(module devicetree.resource apic.intc pcie.library draco.resource dracomouse.resource cia.resource timer.device battclock.resource graphics.library vesa-graphics.card sata.device)
        target_include_directories(${target} PRIVATE "${BINARY_DIR}/${module}")
    endforeach()
    target_include_directories(${target} PRIVATE "${BINARY_DIR}/AROSBootstrap")
    target_include_directories(${target} PRIVATE "${BINARY_DIR}/Emu68rom")
    add_dependencies(${target} emu68-tools)
endfunction()
