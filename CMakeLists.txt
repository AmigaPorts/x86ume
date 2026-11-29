cmake_minimum_required(VERSION 3.14.0)
project(Emu68 VERSION 1.1.0)
set(PROJECT_VERSION 1.1.0-beta.2)

option(ENABLE_DISASM "Enable disassembler" OFF)

include(cmake/verstring.cmake)
include(cmake/firmware_download.cmake)
include(cmake/devicetree.cmake)
include(cmake/bin2h.cmake)

find_program(GZIP gzip REQUIRED)

get_verstring(VERSTRING)
get_git_sha(GIT_SHA)

set(CMAKE_C_EXTENSIONS ON)
set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Preserve flags used by Emu68 m68k and PPC context
set(CONTEXT_RESERVE_FLAGS 
    -ffixed-q19 -ffixed-v19 -ffixed-d19
    -ffixed-q20 -ffixed-v20 -ffixed-d20
    -ffixed-q21 -ffixed-v21 -ffixed-d21
    -ffixed-q22 -ffixed-v22 -ffixed-d22
    -ffixed-q23 -ffixed-v23 -ffixed-d23
    -ffixed-q24 -ffixed-v24 -ffixed-d24
    -ffixed-q25 -ffixed-v25 -ffixed-d25
    -ffixed-q26 -ffixed-v26 -ffixed-d26
)

set(M68K_FIXED_REGS 
        "-ffixed-x12 -ffixed-x18 -ffixed-x19 -ffixed-x20 -ffixed-x21 \
         -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 \
         -ffixed-x13 -ffixed-x14 -ffixed-x15 -ffixed-x16 -ffixed-x17 \
         -ffixed-x27 -ffixed-x28 -ffixed-x29")

set(M68K_SAVED_TEMPS
        "-fcall-saved-x4 -fcall-saved-x5 -fcall-saved-x6 -fcall-saved-x7 \
         -fcall-saved-x8 -fcall-saved-x9 -fcall-saved-x10 -fcall-saved-x11"
)

set(SUPPORTED_TARGETS "raspi64" "pbpro" "rockpro64" "virt" "q35")
set(TARGET "raspi64" CACHE STRING "One of target machines: ${SUPPORTED_TARGETS}")
set_property(CACHE TARGET PROPERTY STRINGS ${SUPPORTED_TARGETS})

if("${TARGET}" STREQUAL "q35")
    set(TARGET_ARCH "x86_64")
else()
    set(TARGET_ARCH "aarch64")
endif()

set(SUPPORTED_VARIANTS "none" "pistorm" "pistorm-classic")
set(VARIANT "none" CACHE STRING "Compilation variant: ${SUPPORTED_VARIANTS}")
set_property(CACHE VARIANT PROPERTY STRINGS ${SUPPORTED_VARIANTS})

option(FORCE_ROM_BOOT "Use the temporary Q35 Kickstart ROM test boot instead of standalone loading" OFF)
option(AMIGA_MEMORY_LAYOUT "Provide the Amiga test memory layout to a standalone Q35 HUNK/ELF bootstrap" OFF)
option(PC_ROM_USB "Include separately licensed Poseidon and xHCI guest modules in the PC extension ROM" OFF)
if(PC_ROM_USB AND NOT (AMIGA_MEMORY_LAYOUT OR FORCE_ROM_BOOT))
    message(FATAL_ERROR "PC_ROM_USB requires an Amiga ROM test memory layout")
endif()
if((FORCE_ROM_BOOT OR AMIGA_MEMORY_LAYOUT) AND NOT "${TARGET}" STREQUAL "q35")
    message(FATAL_ERROR "Amiga ROM test memory layouts are only supported on Q35")
endif()
if(FORCE_ROM_BOOT AND AMIGA_MEMORY_LAYOUT)
    message(FATAL_ERROR "Select either native ROM loading or standalone Amiga bootstrap loading")
endif()

set(ARCH_FILES "")
set(TARGET_FILES "")
set(BASE_FILES
    src/support.c
    src/tlsf.c
    src/devicetree.c
    src/cpp_support.cpp
    src/HunkLoader.c
    src/ElfLoader.c
    src/md5.c
    src/disasm.c
    src/findtoken.c
    src/cache.c
    src/globals.c
)

set(EMU68_FILES
    src/M68k_Translator.c
    src/M68k_FPU.c
    src/M68k_SR.c
    src/M68k_MULDIV.c
    src/M68k_MOVE.c
    src/M68k_EA.c
    src/M68k_Interpreter.cpp
    src/M68k_INT_LINE0.cpp
    src/M68k_INT_LINE4.cpp
    src/M68k_INT_LINE5.cpp
    src/M68k_INT_LINE6.cpp
    src/M68k_INT_LINE7.cpp
    src/M68k_INT_LINE8.cpp
    src/M68k_INT_LINE9.cpp
    src/M68k_INT_LINEA.cpp
    src/M68k_INT_LINEB.cpp
    src/M68k_INT_LINEC.cpp
    src/M68k_INT_LINED.cpp
    src/M68k_INT_LINEE.cpp
    src/M68k_INT_LINEF.cpp
    src/M68k_INT_MOVE.cpp
    src/M68k_LINE0.c
    src/M68k_LINE4.c
    src/M68k_LINE5.c
    src/M68k_LINE6.c
    src/M68k_LINE8.c
    src/M68k_LINE9.c
    src/M68k_LINEB.c
    src/M68k_LINEC.c
    src/M68k_LINED.c
    src/M68k_LINEE.c
    src/M68k_LINEF.c
    src/M68k_Exception.c
    src/M68k_ExceptionEntry.c
    src/M68k_CC.c
    src/ExecutionLoop.c
    src/TranslatorContext.cpp
    src/PPC_Translator.cpp
    src/PPC_ExecutionLoop.cpp
    src/PPC_TranslatorContext.cpp
    src/PPC_LoadStore.cpp
    src/PPC_FPU.cpp
    src/PPC_SystemInstructions.cpp
    src/PPC_Arithmetic.cpp
    src/LRUCache.cpp
    src/ReturnStack.cpp
    
    src/math/__rem_pio2.c
    src/math/__rem_pio2_large.c
    src/math/__tan.c
    src/math/__sin.c
    src/math/__cos.c
    src/math/__expo2.c
    src/math/atan.c
    src/math/atanh.c
    src/math/acos.c
    src/math/asin.c
    src/math/tan.c
    src/math/tanh.c
    src/math/scalbn.c
    src/math/floor.c
    src/math/cosh.c
    src/math/exp.c
    src/math/exp10.c
    src/math/exp2.c
    src/math/expm1.c
    src/math/log.c
    src/math/log1p.c
    src/math/log10.c
    src/math/log2.c
    src/math/sinh.c
    src/math/pow.c
    src/math/modf.c
    src/math/sincos.c
    src/math/sin.c
    src/math/cos.c
    src/math/remquo.c
    src/math/96bit.c
)

set(OVERLAY_FILES
    src/overlays/emu68.dts
    src/overlays/diagnostic.dts
    src/overlays/unicam.dts
    src/overlays/emmc.dts
    src/overlays/sdhc.dts
    src/overlays/z2ram.dts
    src/overlays/pal.dts
    src/overlays/ntsc.dts
    src/overlays/noscsi.dts
    src/overlays/logo.dts
    src/overlays/videocore.dts
    src/overlays/pistorm.dts
    src/overlays/slowram.dts
    src/overlays/swap_df0.dts
    src/overlays/logger.dts
    src/overlays/cma.dts
)

build_devicetree(OVERLAY_FILES)

if(TARGET_ARCH STREQUAL "aarch64")
set_source_files_properties(src/math/96bit.c PROPERTIES COMPILE_FLAGS 
    "${M68K_SAVED_TEMPS} ${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})
set_source_files_properties(src/math/__rem_pio2_large.c PROPERTIES COMPILE_FLAGS
    "-Wno-error=maybe-uninitialized ${M68K_SAVED_TEMPS} ${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})
set_source_files_properties(src/math/__rem_pio2.c PROPERTIES COMPILE_FLAGS
    "-Wno-error=maybe-uninitialized ${M68K_SAVED_TEMPS} ${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})

set_source_files_properties(
    src/M68k_Interpreter.cpp 
    src/M68k_INT_LINE0.cpp 
    src/M68k_INT_LINE4.cpp 
    src/M68k_INT_LINE5.cpp 
    src/M68k_INT_LINE6.cpp 
    src/M68k_INT_LINE7.cpp 
    src/M68k_INT_LINE8.cpp 
    src/M68k_INT_LINE9.cpp 
    src/M68k_INT_LINEA.cpp 
    src/M68k_INT_LINEB.cpp 
    src/M68k_INT_LINEC.cpp 
    src/M68k_INT_LINED.cpp 
    src/M68k_INT_LINEE.cpp 
    src/M68k_INT_LINEF.cpp 
    src/M68k_INT_MOVE.cpp 
    PROPERTIES COMPILE_FLAGS 
    "${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})

# ExecutionLoop breaks the C ABI for aarch64. All m68k registers are fixed (x13-x29)
# The temporary arm code and PC are fixed too (x12, x18)
set_source_files_properties(src/ExecutionLoop.c PROPERTIES COMPILE_FLAGS 
    "${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})


# TODO: PPC need a check which regs need really to be saved here...
set_source_files_properties(src/PPC_Translator.cpp PROPERTIES COMPILE_FLAGS 
    "-fcall-used-x4 -fcall-used-x5 -fcall-used-x6 -fcall-used-x7 -fcall-used-x8 \
     -fcall-used-x9 -fcall-used-x10 -fcall-used-x11 -ffixed-x12 -ffixed-x18  \
     -ffixed-x19 -ffixed-x20 -ffixed-x21 -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 \
     -ffixed-x27 -ffixed-x28 -ffixed-x29" ${CONTEXT_RESERVE_FLAGS})

set_source_files_properties(src/PPC_ExecutionLoop.cpp PROPERTIES COMPILE_FLAGS 
    "-ffixed-x12 -ffixed-x18  \
     -ffixed-x19 -ffixed-x20 -ffixed-x21 -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 \
     -ffixed-x27 -ffixed-x28 -ffixed-x29" ${CONTEXT_RESERVE_FLAGS})


set_source_files_properties(src/LRUCache.cpp PROPERTIES COMPILE_FLAGS 
    "-ffixed-x12 -ffixed-x18  \
     -ffixed-x19 -ffixed-x20 -ffixed-x21 -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 \
     -ffixed-x27 -ffixed-x28 -ffixed-x29" ${CONTEXT_RESERVE_FLAGS})

# Exception entry may be called from translated code directly so it breaks the C ABI for aarch64. 
# All m68k registers are fixed (x13-x29)
# The temporary arm code and PC are fixed too (x12, x18)
set_source_files_properties(src/M68k_ExceptionEntry.c PROPERTIES COMPILE_FLAGS 
    "${M68K_SAVED_TEMPS} ${M68K_FIXED_REGS}" ${CONTEXT_RESERVE_FLAGS})

# ExecutionLoop breaks the C ABI for aarch64. All m68k registers are fixed (x13-x29)
# The temporary arm code and PC are fixed too (x12, x18)
set_source_files_properties(src/aarch64/vectors.c PROPERTIES COMPILE_FLAGS 
     "-ffixed-x19 -ffixed-x20 -ffixed-x21 -ffixed-x22 -ffixed-x23 -ffixed-x24 -ffixed-x25 -ffixed-x26 \
      -ffixed-x27 -ffixed-x28 -ffixed-x29" ${CONTEXT_RESERVE_FLAGS})

endif()

if (${TARGET} IN_LIST SUPPORTED_TARGETS)
    message("-- Selected target machine: ${TARGET}")
    if(${TARGET} STREQUAL "raspi64")
        list(APPEND TARGET_FILES src/raspi/start_rpi64.c)
        list(APPEND TARGET_FILES src/raspi/support_rpi.c)
        list(APPEND TARGET_FILES src/raspi/topaz.c)
        download_raspi_firmware()
        if(${VARIANT} STREQUAL "pistorm" OR ${VARIANT} STREQUAL "pistorm-classic")
            if(${VARIANT} STREQUAL "pistorm")
                bin_to_header(${CMAKE_SOURCE_DIR}/firmware/pistorm/firmware_ps16.bin.gz)
                bin_to_header(${CMAKE_SOURCE_DIR}/firmware/pistorm/firmware_ps32.bin.gz)
                install(DIRECTORY ${CMAKE_SOURCE_DIR}/firmware/pistorm DESTINATION firmware/)
            else()
                install(DIRECTORY ${CMAKE_SOURCE_DIR}/firmware/pistorm-classic DESTINATION firmware/)
            endif()
            configure_file(scripts/config_pistorm.txt scripts/config.txt @ONLY)
            install(FILES ${CMAKE_BINARY_DIR}/Emu68.img.gz DESTINATION . RENAME Emu68-${VARIANT}.gz)
            install(FILES ${CMAKE_BINARY_DIR}/scripts/config.txt DESTINATION .)
            install(FILES ${CMAKE_SOURCE_DIR}/documentation/overlays.md DESTINATION overlays/)
        else()
            install(FILES ${CMAKE_BINARY_DIR}/Emu68.img.gz DESTINATION .)
            install(FILES ${CMAKE_SOURCE_DIR}/scripts/config.txt DESTINATION .)
        endif()
        add_compile_definitions(RASPI)
    elseif(${TARGET} STREQUAL "pbpro")
        list(APPEND TARGET_FILES
            src/pine64/start_pbpro.c
            src/pine64/support_pbpro.c
        )
        install(FILES ${CMAKE_SOURCE_DIR}/blobs/rk3399-pinebookpro.dtb DESTINATION .)
        install(FILES ${CMAKE_BINARY_DIR}/Emu68.img.gz DESTINATION .)
        install(FILES ${CMAKE_SOURCE_DIR}/scripts/extlinux.conf DESTINATION extlinux/)
    elseif(${TARGET} STREQUAL "virt")
        list(APPEND TARGET_FILES
            src/virt/start_virt.c
            src/virt/support_virt.c
        )
        install(FILES ${CMAKE_BINARY_DIR}/Emu68.img.gz DESTINATION .)
    elseif(${TARGET} STREQUAL "q35")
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
            src/pc/display_boot.c
            src/pc/intc.c
            src/pc/io_apic.c
            src/pc/io_ports.c
            src/pc/memory.c
            src/pc/timer.c
        )
        if(FORCE_ROM_BOOT OR AMIGA_MEMORY_LAYOUT)
            list(APPEND TARGET_FILES src/pc/rom.c src/boards/emu68rom.c src/pc/rom_info.c src/pc/amiga.c src/pc/autoconfig.c)
        endif()
        install(FILES ${CMAKE_BINARY_DIR}/Emu68.img.gz DESTINATION .)
    endif()

    
else()
    message(FATAL_ERROR "Wrong target machine specified: ${TARGET}")
endif()

if (${VARIANT} IN_LIST SUPPORTED_VARIANTS)
    message("-- Selected variant: ${VARIANT}")
    if(${VARIANT} STREQUAL "pistorm" OR ${VARIANT} STREQUAL "pistorm-classic")
        if(${TARGET} STREQUAL "raspi64")
            add_compile_definitions(PISTORM_ANY_MODEL)
            if(${VARIANT} STREQUAL "pistorm")
                add_compile_definitions(PISTORM)
                list(APPEND BASE_FILES
                    src/pistorm/ps_protocol.c
                )
            else()
                add_compile_definitions(PISTORM_CLASSIC)
                list(APPEND BASE_FILES
                    src/pistorm/ps_classic_protocol.c
                    src/pistorm/cpld.c
                    src/pistorm/libxsvf/xsvf.c
                    src/pistorm/libxsvf/tap.c
                    src/pistorm/libxsvf/svf.c
                    src/pistorm/libxsvf/statename.c
                    src/pistorm/libxsvf/scan.c
                    src/pistorm/libxsvf/play.c
                )
            endif()
            include_directories(src/pistorm)
            list(APPEND BASE_FILES
                src/boards/z2ram.c
                src/boards/emu68rom.c
            )
        else()
            message(FATAL_ERROR "PiStorm variants are supported on raspi targets, only.")
        endif()
    endif()
else()
    message(FATAL_ERROR "Wrong variant selected: ${VARIANT}")
endif()

if(TARGET_ARCH STREQUAL "aarch64")
list(APPEND ARCH_FILES
    src/aarch64/start.c
    src/aarch64/mmu.c
    src/aarch64/RegisterAllocator64.c
    src/aarch64/vectors.c
    src/aarch64/intc.c
)

set(LINKER_SCRIPT ${CMAKE_SOURCE_DIR}/scripts/ldscript-be64.lds)
add_link_options(
    -Wl,--build-id
    -nostdlib
    -nostartfiles
    -nodefaultlibs
    -static
    -static-libgcc
    -Wl,-EB
    -Wl,-Map,${CMAKE_BINARY_DIR}/Emu68.map
    -Wl,--format=elf64-bigaarch64
    -T ${LINKER_SCRIPT}
)

add_compile_options(
    -mbig-endian
    -ffreestanding
    -O3
    -march=armv8-a+crc
    -mtune=cortex-a72
    -fomit-frame-pointer
    -fno-exceptions
    -fno-unwind-tables
    -fno-asynchronous-unwind-tables
    -fno-stack-protector
    -fno-pic
    -fno-pie
    -fno-semantic-interposition
    -falign-functions=32
    -Wall
    -Wextra
    -Werror
    -ffixed-x12
    ${CONTEXT_RESERVE_FLAGS}
)

if (CMAKE_COMPILER_IS_GNUCC AND CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL 10.0)
    add_compile_options(-mno-outline-atomics)
endif()

else()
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
        src/M68k_MOVE.c
        src/M68k_EA.c
        src/M68k_Exception.c
        src/M68k_ExceptionEntry.c
        src/M68k_CC.c
        src/ExecutionLoop.c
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
endif()

add_executable(Emu68.elf
    ${ARCH_FILES}
    ${TARGET_FILES}
    ${BASE_FILES}
    ${EMU68_FILES}
)

# Disable exceptions and RTTI for all C++ files
target_compile_options(Emu68.elf
  PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti -fno-exceptions>
)

add_custom_command(
    TARGET Emu68.elf POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} -v -O binary "${CMAKE_BINARY_DIR}/Emu68.elf" "${CMAKE_BINARY_DIR}/Emu68.img"
    COMMAND ${GZIP} -f "${CMAKE_BINARY_DIR}/Emu68.img"
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
)

if(TARGET_ARCH STREQUAL "x86_64")
    include(ExternalProject)
    include(cmake/emu68_tools.cmake)
    add_emu68_tools("${CMAKE_SOURCE_DIR}")
    if(FORCE_ROM_BOOT)
        target_compile_definitions(Emu68.elf PRIVATE FORCE_ROM_BOOT)
    endif()
    if(AMIGA_MEMORY_LAYOUT)
        target_compile_definitions(Emu68.elf PRIVATE AMIGA_MEMORY_LAYOUT)
    endif()
    if(FORCE_ROM_BOOT OR AMIGA_MEMORY_LAYOUT)
        target_pc_rom_modules(Emu68.elf)
    endif()
    if(PC_ROM_USB)
        include(cmake/emu68_usb.cmake)
        target_pc_usb_modules(Emu68.elf)
    endif()

endif()

add_subdirectory(external)

if(TARGET_ARCH STREQUAL "x86_64")
    add_library(emu68_logo STATIC src/logo.c src/raspi/topaz.c)
    target_include_directories(emu68_logo PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_BINARY_DIR}/include)
    target_link_libraries(Emu68.elf emu68_logo uacpi_headers)
endif()

set_property(TARGET Emu68.elf APPEND PROPERTY LINK_DEPENDS ${LINKER_SCRIPT})
target_link_libraries(Emu68.elf libdeflate_static)
target_include_directories(Emu68.elf PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/external/capstone/include)
target_include_directories(Emu68.elf PRIVATE ${CMAKE_BINARY_DIR}/include)
target_compile_definitions(Emu68.elf PRIVATE 
    EMU68_VERSION_MAJOR=${CMAKE_PROJECT_VERSION_MAJOR}
    EMU68_VERSION_MINOR=${CMAKE_PROJECT_VERSION_MINOR}
)

if(ENABLE_DISASM)
    target_compile_definitions(Emu68.elf PRIVATE EMU68_ENABLE_DISASM=1)
    target_link_libraries(Emu68.elf capstone_static)
endif()

# Before generating the version.h file, check if the patch version is empty and set it to 0 if it is
if("${CMAKE_PROJECT_VERSION_PATCH}" STREQUAL "")
    set(EMU68_VERSION_PATCH 0)
else()
    set(EMU68_VERSION_PATCH ${CMAKE_PROJECT_VERSION_PATCH})
endif()

configure_file(include/version.h.in include/version.h @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/.git/index)
