cmake_minimum_required(VERSION 3.13)

set(PICO_SDK_FETCH_FROM_GIT on)
include(pico_sdk_import.cmake)

project(PicoRVD C CXX ASM)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)

# option(INCLUDE_BLINKY_BINARY "Include Blinky binary in PicoRVD" ON) 

pico_sdk_init()
add_executable(
  picorvd
  src/main.cpp
  src/PicoSWIO.cpp
  src/RVDebug.cpp
  src/WCHFlash.cpp
  src/SoftBreak.cpp
  src/Packet.cpp
  src/Console.cpp
  src/GDBServer.cpp
  src/UartMon.cpp
  src/Display.cpp
  src/SdLogic.cpp
  src/HostIo.cpp
  src/SdCard.cpp
  src/Button.cpp
  src/SdFlasher.cpp
  lib/fatfs/ff.c
  lib/fatfs/ffunicode.c
  src/utils.cpp
  src/usb_config.cpp
  test/picorvd_tests.cpp
  bin/singlewire.pio.h
)

pico_generate_pio_header(picorvd ${CMAKE_CURRENT_SOURCE_DIR}/src/singlewire.pio)

#target_compile_definitions(picorvd PRIVATE PICO_STDIO_USB_CONNECT_WAIT_TIMEOUT_MS=100) # wait for USB connect
target_compile_definitions(picorvd PRIVATE PARAM_ASSERTIONS_ENABLE_ALL=1)

# SWIO pin, overridable from the build script with -DPIN_SWIO=n. Without this the
# compiler never saw the flag and main.cpp's #ifndef default (28) always won.
if(DEFINED PIN_SWIO)
  target_compile_definitions(picorvd PRIVATE PIN_SWIO=${PIN_SWIO})
endif()

if(INCLUDE_BLINKY_BINARY)
    add_definitions(-DINCLUDE_BLINKY_BINARY)
endif(INCLUDE_BLINKY_BINARY)

# The SD flasher's own files are built with warnings on.
set_source_files_properties(
  src/SdLogic.cpp src/HostIo.cpp src/SdCard.cpp src/Button.cpp src/SdFlasher.cpp
  PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra"
)

target_include_directories(picorvd PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  # FatFs (ChaN), with this project's ffconf.h
  ${CMAKE_CURRENT_SOURCE_DIR}/lib/fatfs
  # This directory is required so that TinyUSB can find src/tusb_config.h
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

pico_enable_stdio_usb(picorvd 0)
pico_enable_stdio_uart(picorvd 1)
pico_add_extra_outputs(picorvd)

target_link_libraries(picorvd
  pico_stdlib
  pico_bootsel_via_double_reset
  hardware_pio
  hardware_uart
  hardware_spi
  tinyusb_device
)
