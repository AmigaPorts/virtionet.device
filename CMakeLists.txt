# SPDX-License-Identifier: MPL-2.0
cmake_minimum_required(VERSION 3.14.0)
project(virtionet.device LANGUAGES C VERSION 1.0)

set(CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(CPM-init)

if(NOT TARGET pcie)
    CPMGetPackage(pcie.library)
endif()

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "${CMAKE_SOURCE_DIR}/install" CACHE PATH "Install path" FORCE)
endif()

get_verstring(VERSTRING)

if(AMIGAOS4)
    add_subdirectory(src/os4)
    return()
endif()

add_library(hardware_virtioinfo OBJECT src/hardware.c)
target_include_directories(hardware_virtioinfo PUBLIC include/private)
target_link_libraries(hardware_virtioinfo PUBLIC pcie)
target_compile_options(hardware_virtioinfo PRIVATE -Os -m68040 -fomit-frame-pointer -ffreestanding -fno-builtin -Wall -Wextra -Werror)

add_executable(VirtioNetInfo src/info.c)
target_link_libraries(VirtioNetInfo PRIVATE hardware_virtioinfo)
target_compile_options(VirtioNetInfo PRIVATE -Os -m68040 -Wall -Wextra -Werror)
target_link_options(VirtioNetInfo PRIVATE -m68040)
install(TARGETS VirtioNetInfo RUNTIME DESTINATION Utilities)

add_executable(virtionet.device
    src/main.c
    src/beginio.c
    src/pcie.c
    src/transport.c
    src/reset.c
    src/unit.c
    src/sana.c
)

set_source_files_properties(src/beginio.c PROPERTIES
    COMPILE_OPTIONS "-fcall-saved-d1;-fcall-saved-a0;-fcall-saved-a1")

target_include_directories(virtionet.device PRIVATE include/private)
target_compile_definitions(virtionet.device PRIVATE
    VERSION_STRING="${VERSTRING}"
    LIBRARY_VERSION=${PROJECT_VERSION_MAJOR}
    LIBRARY_REVISION=${PROJECT_VERSION_MINOR}
    LIBRARY_NAME="${PROJECT_NAME}"
)
target_compile_options(virtionet.device PRIVATE -Os -m68040 -fomit-frame-pointer
    -ffreestanding -fno-builtin -fno-common -Wall -Wextra -Werror)
set_property(TARGET virtionet.device APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/ldscript.lds")
target_link_options(virtionet.device PRIVATE -m68020 -nostdlib -nostartfiles -s
    "-Wl,-T${CMAKE_CURRENT_SOURCE_DIR}/ldscript.lds"
    "-Wl,-Map,${CMAKE_CURRENT_BINARY_DIR}/virtionet.device.map")
target_link_libraries(virtionet.device PRIVATE hardware_virtioinfo pcie gcc)

check_rom(virtionet.device virtionet.device)
bin_to_header(virtionet.device)

add_project_info(
    "virtionet.device for AmigaOS 3.x"
    "1274906+sidick@users.noreply.github.com (Simon Dick)"
    "driver/net"
    "m68k-amigaos"
)
add_aminet_readme_generator(virtionet.device "virtionet.device.readme")

install(PROGRAMS ${CMAKE_CURRENT_BINARY_DIR}/virtionet.device DESTINATION Devs/Networks)
install(FILES NetInterfaces/VirtioNet DESTINATION Storage/NetInterfaces)
install(FILES README.md SOURCES.md LICENSE DESTINATION Documentation/virtionet.device)
