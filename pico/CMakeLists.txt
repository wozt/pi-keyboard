cmake_minimum_required(VERSION 3.13)

set(PICO_BOARD pico2_w)
set(PICO_PLATFORM rp2350)

if(NOT DEFINED PICO_SDK_PATH)
    if(DEFINED ENV{PICO_SDK_PATH})
        set(PICO_SDK_PATH $ENV{PICO_SDK_PATH})
    else()
        set(PICO_SDK_PATH ${CMAKE_CURRENT_LIST_DIR}/../../pi-keyboard-external/pico-sdk)
    endif()
endif()
include(${PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(pi_keyboard_pico C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
pico_sdk_init()

set(COMMON_INC ${CMAKE_CURRENT_LIST_DIR}/../common/protocol/include)
set(COMMON_SRC ${CMAKE_CURRENT_LIST_DIR}/../common/protocol/src/pk_protocol.c)
set(SHARED_INC ${CMAKE_CURRENT_LIST_DIR}/shared)
set(SHARED_SRC
    ${CMAKE_CURRENT_LIST_DIR}/shared/pk_uart.c
    ${CMAKE_CURRENT_LIST_DIR}/shared/pk_boot_control.c
    ${CMAKE_CURRENT_LIST_DIR}/shared/pk_status_led.c
)

add_executable(pk_bootloader
    bootloader/main.c
    ${COMMON_SRC}
    ${SHARED_SRC}
)
target_include_directories(pk_bootloader PRIVATE ${COMMON_INC} ${SHARED_INC})
target_compile_definitions(pk_bootloader PRIVATE
    PICO_STDIO_UART=0
    PICO_STDIO_USB=0
)
target_compile_options(pk_bootloader PRIVATE -Os)
target_link_libraries(pk_bootloader PRIVATE pico_stdlib pico_sha256 hardware_uart hardware_gpio hardware_flash pico_cyw43_arch_none)
pico_use_wifi_firmware_partition(pk_bootloader NO_EMBEDDED_PT)
pico_add_extra_outputs(pk_bootloader)

find_program(PICOTOOL_EXECUTABLE picotool REQUIRED)
# la famille uf2 'cyw43-firmware' (blob cyw43 en partition dédiée, requis
# par le bootloader pour la led) n'est reconnue que depuis picotool 2.2.0 —
# un picotool système plus ancien échoue de façon cryptique en fin de build
execute_process(
    COMMAND ${PICOTOOL_EXECUTABLE} version
    OUTPUT_VARIABLE PICOTOOL_VERSION_TEXT
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" PICOTOOL_VERSION "${PICOTOOL_VERSION_TEXT}")
if(NOT PICOTOOL_VERSION OR PICOTOOL_VERSION VERSION_LESS "2.2.0")
    message(FATAL_ERROR
        "picotool '${PICOTOOL_VERSION}' (${PICOTOOL_EXECUTABLE}) trop ancien ou "
        "version illisible: 'cyw43-firmware' exige picotool >= 2.2.0 "
        "(projet epingle 2.3.1 — voir tools/build/install-deps-debian.sh)")
endif()
message(STATUS "picotool ${PICOTOOL_VERSION} (${PICOTOOL_EXECUTABLE})")
add_custom_command(TARGET pk_bootloader POST_BUILD
    COMMAND ${PICOTOOL_EXECUTABLE} partition create
        ${CMAKE_CURRENT_LIST_DIR}/partition/main.json
        ${CMAKE_CURRENT_BINARY_DIR}/pk_bootloader_pt.elf -t elf
        ${CMAKE_CURRENT_BINARY_DIR}/pk_bootloader.elf -t elf
        --singleton --abs-block
    COMMAND ${PICOTOOL_EXECUTABLE} uf2 convert
        ${CMAKE_CURRENT_BINARY_DIR}/pk_bootloader_pt.elf
        ${CMAKE_CURRENT_BINARY_DIR}/pk_bootloader_full.uf2 --abs-block
    COMMENT "Embedding partition table into bootloader UF2"
)

function(add_pk_firmware target version_string image_major image_minor)
    add_executable(${target}
        firmware/main.c
        firmware/usb_descriptors.c
        firmware/pk_bt.c
        ${COMMON_SRC}
        ${SHARED_SRC}
    )
    target_include_directories(${target} PRIVATE ${COMMON_INC} ${SHARED_INC} ${CMAKE_CURRENT_LIST_DIR}/firmware ${CMAKE_CURRENT_LIST_DIR}/../common/hid)
    target_compile_definitions(${target} PRIVATE
        PICO_STDIO_UART=0
        PICO_STDIO_USB=0
        CYW43_LWIP=0
        PICO_PANIC_FUNCTION=pk_panic
        PICO_PANIC_FUNCTION_DOES_NOT_RETURN=1
        PICO_CORE1_STACK_SIZE=0
        PICO_CRT0_VERSION_MAJOR=${image_major}
        PICO_CRT0_VERSION_MINOR=${image_minor}
        PK_FIRMWARE_VERSION="${version_string}"
    )
    target_compile_options(${target} PRIVATE -Os)
    # arch_poll: le cyw43 pilote la led (core1) et la radio bt-pico
    # (btstack ble hogp, pollué depuis la boucle core1)
    target_link_libraries(${target} PRIVATE pico_stdlib tinyusb_device tinyusb_board hardware_uart hardware_gpio hardware_flash pico_cyw43_arch_poll pico_btstack_ble pico_btstack_cyw43 pico_multicore pico_flash)
    # rom_pick_ab_partition() exige un IMAGE_DEF "verified" (sinon
    # BOOTROM_ERROR_NOT_FOUND): ajoute un hash SHA-256 comme l'exemple OTA
    pico_hash_binary(${target})
    # l'app vit a l'offset 0x10000 (slot unique, saut vector-table du
    # bootloader — pas de chain bootrom): on la link a son adresse reelle.
    # le path override doit preceder celui genere par le sdk pour gagner.
    get_target_property(_ld_paths ${target} PICO_TARGET_LINKER_SCRIPT_OVERRIDE_PATHS)
    if(NOT _ld_paths)
        set(_ld_paths "")
    endif()
    set_target_properties(${target} PROPERTIES
        PICO_TARGET_LINKER_SCRIPT_OVERRIDE_PATHS "${CMAKE_CURRENT_LIST_DIR}/linker_app;${_ld_paths}")
    pico_add_linker_script_override_path(${target} ${CMAKE_CURRENT_LIST_DIR}/linker_app FILES pico_flash_region.ld)
    pico_add_extra_outputs(${target})
endfunction()

# single app slot at 0x10000 — the TBYB ("0001b") variant existed only
# for the A/B boot scheme and produced a UF2 that is not a standalone
# executable (picotool: "not a valid RP2 executable image")
add_pk_firmware(pk_firmware_0001a "PI-KEYBOARD 0001-A" 1 1)
