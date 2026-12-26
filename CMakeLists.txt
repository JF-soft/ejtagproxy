project (ejtagproxy C)
cmake_minimum_required (VERSION 3.5)

#
# Extract Git revision number
#
FIND_PACKAGE(Git)
EXECUTE_PROCESS(
    COMMAND ${GIT_EXECUTABLE} rev-list HEAD --count
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE GITCOUNT
    OUTPUT_STRIP_TRAILING_WHITESPACE
)

message ("Build ejtagproxy revision r${GITCOUNT} on ${CMAKE_SYSTEM_NAME}")
message ("Compiler is ${CMAKE_C_COMPILER}")

# Compilation flags
set (CMAKE_C_FLAGS_DEBUG "-Wall")
#set (CMAKE_BUILD_TYPE DEBUG)
set (CMAKE_BUILD_TYPE release)

#
# Mac OS X: need IOKit
#
if (APPLE)
    set (HID_SRC hidapi/hid-mac.c)
    find_library (IOKIT_LIB IOKit)
    find_library (COREFOUNDATION_LIB CoreFoundation)
    message (STATUS "Found IOKit framework: ${IOKIT_LIB}")
#
# Linux: need libusb-1.0
#
elseif (UNIX)
    set (HID_SRC hidapi/hid-libusb.c)
    find_library (USB_LIB usb-1.0)
    find_library (PTHREAD_LIB pthread)
    message (STATUS "Found USB library: ${USB_LIB}")
endif()

#
# FT2232-based adapters: Olimex ARM-USB-Tiny and others.
# Need legacy libusb-0.1 library.
#
find_path (USBLEGACY_H
    NAMES usb.h
    PATHS /usr/include /opt/local/include/libusb-legacy
)
find_library (USBLEGACY_LIB
    NAMES usb usb-legacy
    PATHS /usr/lib /opt/local/lib/libusb-legacy
)
if (USBLEGACY_LIB AND USBLEGACY_H)
    add_definitions (-DUSE_MPSSE)
    set (MPSSE_SRC adapter-mpsse.c)
    message (STATUS "Found legacy USB library: ${USBLEGACY_LIB}")
else()
    message (STATUS "Legacy USB library not found: support for FTDI adapters disabled")
endif()

#
# Configure the target executable
#
include_directories (${CMAKE_CURRENT_SOURCE_DIR}/hidapi)
if (USBLEGACY_H)
    include_directories (${USBLEGACY_H})
endif()

add_executable (ejtagproxy
    gdbproxy.c
    rpmisc.c
    target-ejtag.c
    ${HID_SRC}
    proxy-mips.c
    adapter-pickit2.c
    adapter-skde.c
    ${MPSSE_SRC}
)

target_compile_definitions (ejtagproxy PRIVATE GITCOUNT="${GITCOUNT}")

set (EXTRA_LIBS)
if (USBLEGACY_LIB)
    list (APPEND EXTRA_LIBS ${USBLEGACY_LIB})
endif()
target_link_libraries (ejtagproxy
    ${USB_LIB}
    ${EXTRA_LIBS}
    ${PTHREAD_LIB}
    ${IOKIT_LIB}
    ${COREFOUNDATION_LIB}
)
