cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

# Chemins explicites vers le SDK 2.3.0, la toolchain et pioasm
set(PICO_SDK_PATH "C:/Users/pc/.pico-sdk/sdk/2.3.0")
set(PICO_TOOLCHAIN_PATH "C:/Users/pc/.pico-sdk/toolchain/13_3_Rel1")
file(GLOB_RECURSE PIOASM_CFG "C:/Users/pc/.pico-sdk/tools/2.3.0/*/pioasmConfig.cmake")
get_filename_component(pioasm_DIR "${PIOASM_CFG}" DIRECTORY)


include(${PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(tsdz8_swd_logger C CXX ASM)
pico_sdk_init()

add_executable(tsdz8_swd_logger
    main.cpp
    usb_descriptors.c
    msc_disk.c
)

# Ajout du programme PIO pour la LED WS2812 du RP2040-Zero
pico_generate_pio_header(tsdz8_swd_logger ${CMAKE_CURRENT_LIST_DIR}/ws2812.pio)

target_include_directories(tsdz8_swd_logger PRIVATE ${CMAKE_CURRENT_LIST_DIR})

target_link_libraries(tsdz8_swd_logger
    pico_stdlib
    hardware_flash
    hardware_sync
    hardware_pio
    tinyusb_device
    tinyusb_board
)

pico_add_extra_outputs(tsdz8_swd_logger)

# Copie automatique du .uf2 dans le répertoire source (à côté de main.c) après chaque build
add_custom_command(TARGET tsdz8_swd_logger POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_BINARY_DIR}/tsdz8_swd_logger.uf2"
        "${CMAKE_CURRENT_SOURCE_DIR}/tsdz8_swd_logger.uf2"
    COMMENT "Copie du fichier .uf2 vers ${CMAKE_CURRENT_SOURCE_DIR}"
)
