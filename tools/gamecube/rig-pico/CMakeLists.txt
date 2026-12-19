# Firmware for the rig's Waveshare RP2350-POE-ETH (W6300), built on its own
# with the Pico SDK, not part of the main build. See README.md.
cmake_minimum_required(VERSION 3.13)

set(PICO_BOARD pico2 CACHE STRING "")
include($ENV{PICO_SDK_PATH}/external/pico_sdk_import.cmake)

project(gc_rig C CXX ASM)
pico_sdk_init()

# Waveshare's W6300 port of WIZnet's ioLibrary, from their example
include(FetchContent)
FetchContent_Declare(
  waveshare_poe_eth
  GIT_REPOSITORY https://github.com/waveshareteam/RP2350-POE-ETH
  GIT_TAG 2d06df956236cf95ac1413b1afd291016f874be9
  SOURCE_SUBDIR none
)
FetchContent_MakeAvailable(waveshare_poe_eth)
set(WS_LIB ${waveshare_poe_eth_SOURCE_DIR}/examples/C/01-MQTT/lib)
add_subdirectory(${WS_LIB}/Config ws_config)
add_subdirectory(${WS_LIB}/ethchip ws_ethchip)

add_executable(gc_rig main.c gecko.c joybus.c)
pico_generate_pio_header(gc_rig ${CMAKE_CURRENT_LIST_DIR}/joybus.pio)
pico_generate_pio_header(gc_rig ${CMAKE_CURRENT_LIST_DIR}/gecko.pio)
target_include_directories(gc_rig PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_link_libraries(gc_rig
  pico_stdlib
  pico_multicore
  pico_unique_id
  hardware_clocks
  hardware_dma
  hardware_pio
  hardware_vreg
  ethchip
  DHCP_FILES
  PORT_COMMON_FILES
  PORT_ETHCHIP_FILES
  TIMER_FILES
  Config
)
pico_enable_stdio_usb(gc_rig 1)
pico_enable_stdio_uart(gc_rig 0)
pico_add_extra_outputs(gc_rig)
