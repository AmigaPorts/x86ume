# SPDX-License-Identifier: MPL-2.0
include(ExternalProject)

function(target_pc_usb_modules target)
    set(USB_BINARY_DIR "${CMAKE_BINARY_DIR}/usb-rom")
    set(PC_USB_STACK_SOURCE_DIR "${CMAKE_SOURCE_DIR}/tools/rondoval/poseidon" CACHE PATH "USB stack sources")
    set(PC_USB_XHCI_SOURCE_DIR "${CMAKE_SOURCE_DIR}/tools/rondoval/xhci" CACHE PATH "xHCI guest driver sources")
    if(EXISTS "${PC_USB_STACK_SOURCE_DIR}/neptune.library/CMakeLists.txt")
        set(USB_LIBRARY neptune.library)
        set(USB_CLASS_SUFFIX usbclass)
        target_compile_definitions(${target} PRIVATE PC_ROM_USB_NEPTUNE)
    else()
        set(USB_LIBRARY poseidon.library)
        set(USB_CLASS_SUFFIX class)
    endif()
    set(USB_HEADERS)
    foreach(module ${USB_LIBRARY} usbromstart hub.${USB_CLASS_SUFFIX} hubss.${USB_CLASS_SUFFIX}
        hid.${USB_CLASS_SUFFIX} bootkeyboard.${USB_CLASS_SUFFIX} bootmouse.${USB_CLASS_SUFFIX}
        massstorage.${USB_CLASS_SUFFIX} xhci.device)
        list(APPEND USB_HEADERS "${USB_BINARY_DIR}/${module}.h")
    endforeach()
    set(USB_DRIVER_STACK_SOURCE_DIR "" CACHE PATH "Existing unchanged USB driver-stack checkout (optional)")
    ExternalProject_Add(emu68-usb
        SOURCE_DIR "${CMAKE_SOURCE_DIR}/tools/rondoval"
        BINARY_DIR "${USB_BINARY_DIR}"
        CMAKE_COMMAND "${CMAKE_SOURCE_DIR}/build-scripts/build-rondoval-cmake"
        CMAKE_GENERATOR "Unix Makefiles"
        CMAKE_ARGS
            "-DDRIVER_STACK_SOURCE_DIR=${USB_DRIVER_STACK_SOURCE_DIR}"
            "-DUSB_STACK_SOURCE_DIR=${PC_USB_STACK_SOURCE_DIR}"
            "-DUSB_XHCI_SOURCE_DIR=${PC_USB_XHCI_SOURCE_DIR}"
        BUILD_COMMAND "${CMAKE_SOURCE_DIR}/build-scripts/build-rondoval-cmake" --build <BINARY_DIR>
        BUILD_ALWAYS TRUE
        BUILD_BYPRODUCTS ${USB_HEADERS}
        INSTALL_COMMAND "")
    target_include_directories(${target} PRIVATE "${USB_BINARY_DIR}")
    target_compile_definitions(${target} PRIVATE PC_ROM_USB)
    add_dependencies(${target} emu68-usb)
endfunction()
