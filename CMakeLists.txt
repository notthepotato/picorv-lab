# PicoRV Lab - Venus-style RISC-V practice on the Pico 2 W's Hazard3 core.
#
# Builds the same way on Windows, Linux and macOS:
#   - VS Code + Raspberry Pi Pico extension: "Import Project", then Compile
#   - command line: see README.md
#
# This is an ARM build. Core 0 (Cortex-M33) runs the firmware and switches
# core 1 to RISC-V at runtime, so no RISC-V toolchain is needed.
cmake_minimum_required(VERSION 3.18)

set(PICO_BOARD pico2_w CACHE STRING "Board type")
set(PICO_PLATFORM rp2350-arm-s CACHE STRING "Must be the Arm platform")

include(pico_sdk_import.cmake)

project(picorv_lab C CXX ASM)
set(CMAKE_C_STANDARD 11)

pico_sdk_init()

if (PICO_RISCV)
    message(FATAL_ERROR "PicoRV Lab must be built for Arm (rp2350-arm-s): core 0 runs Arm "
                        "and switches core 1 to RISC-V itself. Pick the Arm toolchain / "
                        "set PICO_PLATFORM=rp2350-arm-s.")
endif()

# Optional: Wi-Fi credentials from the command line / VS Code configure args.
# (You can also put them in src/wifi_secrets.h - see src/wifi_secrets.example.h)
set(WIFI_SSID "" CACHE STRING "Home Wi-Fi network name (empty = hotspot only)")
set(WIFI_PASSWORD "" CACHE STRING "Home Wi-Fi password")

add_executable(picorv_lab
    src/main.c
    src/app.c
    src/net_http.c
    src/wifi.c
    src/dhcpd.c
    src/sha1.c
    src/rv_core1.c
    src/rv_decode.c
)

# web/index.html -> gzipped C array, regenerated whenever the page changes.
set(PICORV_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
set(PICORV_WEB_HDR ${PICORV_GEN_DIR}/web_index_gz.h)
add_custom_command(
    OUTPUT ${PICORV_WEB_HDR}
    COMMAND ${CMAKE_COMMAND}
            -DIN=${CMAKE_CURRENT_SOURCE_DIR}/web/index.html
            -DOUT=${PICORV_WEB_HDR}
            -DTMP=${CMAKE_CURRENT_BINARY_DIR}/webtmp
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_web.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/web/index.html
            ${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_web.cmake
    COMMENT "Embedding web/index.html"
    VERBATIM)
add_custom_target(picorv_web DEPENDS ${PICORV_WEB_HDR})
add_dependencies(picorv_lab picorv_web)
set_source_files_properties(src/net_http.c PROPERTIES OBJECT_DEPENDS ${PICORV_WEB_HDR})

target_include_directories(picorv_lab PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${PICORV_GEN_DIR}
)

if (WIFI_SSID)
    target_compile_definitions(picorv_lab PRIVATE
        WIFI_SSID="${WIFI_SSID}"
        WIFI_PASSWORD="${WIFI_PASSWORD}")
endif()

target_link_libraries(picorv_lab
    pico_stdlib
    pico_rand
    pico_cyw43_arch_lwip_poll
    pico_lwip_mdns
    hardware_gpio
    hardware_clocks
    hardware_sync
)

pico_set_program_name(picorv_lab "PicoRV Lab")
pico_set_program_description(picorv_lab "Venus-style RISC-V practice on the Hazard3 core")
pico_set_program_version(picorv_lab "1.0.0")

pico_enable_stdio_usb(picorv_lab 1)
pico_enable_stdio_uart(picorv_lab 0)

pico_add_extra_outputs(picorv_lab)
