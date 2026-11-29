# SPDX-License-Identifier: MPL-2.0
include(ExternalProject)

function(target_pc_usb_modules target)
    set(USB_BINARY_DIR "${CMAKE_BINARY_DIR}/usb-rom")
    set(USB_HEADERS)
    foreach(module poseidon.library usbromstart hub.class hubss.class hid.class
        bootkeyboard.class bootmouse.class massstorage.class xhci.device)
        list(APPEND USB_HEADERS "${USB_BINARY_DIR}/${module}.h")
    endforeach()
    set(USB_DRIVER_STACK_SOURCE_DIR "" CACHE PATH "Existing unchanged USB driver-stack checkout (optional)")
    ExternalProject_Add(emu68-usb
        SOURCE_DIR "${CMAKE_SOURCE_DIR}/tools/rondoval"
        BINARY_DIR "${USB_BINARY_DIR}"
        CMAKE_COMMAND "${CMAKE_SOURCE_DIR}/build-scripts/build-rondoval-cmake"
        CMAKE_GENERATOR "Unix Makefiles"
        CMAKE_ARGS "-DDRIVER_STACK_SOURCE_DIR=${USB_DRIVER_STACK_SOURCE_DIR}"
        BUILD_COMMAND "${CMAKE_SOURCE_DIR}/build-scripts/build-rondoval-cmake" --build <BINARY_DIR>
        BUILD_ALWAYS TRUE
        BUILD_BYPRODUCTS ${USB_HEADERS}
        INSTALL_COMMAND "")
    target_include_directories(${target} PRIVATE "${USB_BINARY_DIR}")
    target_compile_definitions(${target} PRIVATE PC_ROM_USB)
    add_dependencies(${target} emu68-usb)
endfunction()
