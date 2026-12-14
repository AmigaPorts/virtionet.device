# SPDX-License-Identifier: MPL-2.0
add_executable(virtionet.device
    resident.c
    callbacks.c
    ../main.c
    ../beginio.c
    ../hardware.c
    ../pcie.c
    ../transport.c
    ../unit.c
    ../sana.c
)
target_include_directories(virtionet.device PRIVATE "${PROJECT_SOURCE_DIR}/include/private")
target_compile_definitions(virtionet.device PRIVATE
    __USE_INLINE__ __NOGLOBALIFACE__ __USE_OLD_TIMEVAL__
    VERSION_STRING="${VERSTRING}"
    LIBRARY_VERSION=${PROJECT_VERSION_MAJOR}
    LIBRARY_REVISION=${PROJECT_VERSION_MINOR}
    LIBRARY_NAME="${PROJECT_NAME}"
)
target_compile_options(virtionet.device PRIVATE -O2 -ffreestanding -fno-common -fno-pic -msdata=none
    -fno-unwind-tables -fno-asynchronous-unwind-tables -Wall -Wextra -Werror)
target_link_options(virtionet.device PRIVATE -nostdlib -nostartfiles -Wl,--emit-relocs,-e,doNotExecute)
target_link_libraries(virtionet.device PRIVATE pcie gcc)
install(TARGETS virtionet.device RUNTIME DESTINATION Devs/Networks)
install(FILES "${PROJECT_SOURCE_DIR}/NetInterfaces/VirtioNet" DESTINATION Storage/NetInterfaces)
install(FILES "${PROJECT_SOURCE_DIR}/README.md" "${PROJECT_SOURCE_DIR}/SOURCES.md" "${PROJECT_SOURCE_DIR}/LICENSE"
    DESTINATION Documentation/virtionet.device)
