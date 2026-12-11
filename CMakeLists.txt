# pico-lutionX -- DevilutionX (Diablo) for RP2350 boards with HSTX video, 8 MB PSRAM,
# 16 MB flash and an SD card.
#
# The engine (DevilutionX 1.5.5 in 3rdparty/devilutionX, libdx_engine.a) is built by
# cmake/dx_engine.cmake; the RP2350 platform layer and the link step are in src/pico.
# The structure follows pico-quake2. The Linux host harness is in hosttest/.

cmake_minimum_required(VERSION 3.13)

set(CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# --- Board selection --------------------------------------------------------
# DX_BOARD names the <tag>_cflags.h header that is force-included into every
# translation unit; everything board-specific comes from that header.
#
#   fruitjam      Adafruit Fruit Jam   (HW_CONFIG 8, PIO-USB, TLV320)
#   adafruitdvisd Pico Plus 2 + Adafruit DVI and SD breakouts
#                                      (HW_CONFIG 2, native USB, PCM5100A, NES/SNES ports)
#   pizeroliupcb  Waveshare RP2350-PiZero on Liu Szuping's PCB
#                                      (HW_CONFIG 18, PIO-USB, PCM5102, NES/SNES ports)
#   picocomputer3 Pico Computer 3      (HW_CONFIG 17, native USB, PCM5102, NES/SNES ports,
#                                      Wii port)
#   murmulatorm2  Murmulator M2 with a Pico Plus 2
#                                      (HW_CONFIG 13, native USB, PCM5100A, NES/SNES ports,
#                                      Wii port)
#   olimexpicopc  Olimex RP2040-PICO-PC with a Pico Plus 2
#                                      (HW_CONFIG 15, native USB, PWM jack, one NES/SNES port)
#
set(DX_BOARD "fruitjam" CACHE STRING "Board tag: selects <tag>_cflags.h")
if (NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${DX_BOARD}_cflags.h")
    message(FATAL_ERROR "DX_BOARD=${DX_BOARD} but ${DX_BOARD}_cflags.h does not exist.")
endif()
message(STATUS "pico-lutionX board: ${DX_BOARD}")

# Version stamp recorded in the UF2's binary info (the release build passes the tag).
set(DX_RELEASE_VERSION "dev" CACHE STRING "Version stamp recorded in the UF2 binary info")

# --- Defaults, so a plain `cmake -S . -B build` works -------------------------
if (NOT PICO_BOARD)
    set(PICO_BOARD adafruit_fruit_jam CACHE STRING "Target board")
endif()
if (NOT PICO_PLATFORM)
    set(PICO_PLATFORM rp2350-arm-s CACHE STRING "RP2350 ARM secure")
endif()
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type")
endif()

if (NOT PICO_SDK_PATH)
    if (DEFINED ENV{PICO_SDK_PATH})
        set(PICO_SDK_PATH $ENV{PICO_SDK_PATH})
    else()
        message(FATAL_ERROR "Set PICO_SDK_PATH (env var or -DPICO_SDK_PATH=...)")
    endif()
endif()
get_filename_component(PICO_SDK_PATH "${PICO_SDK_PATH}" REALPATH)
set(PICO_SDK_PATH "${PICO_SDK_PATH}" CACHE PATH "Path to the Raspberry Pi Pico SDK" FORCE)

# Pico-PIO-USB (USB host via PIO). The SDK's tinyusb reads this variable in
# check_and_add_pico_pio_usb_support().
if (NOT PICO_PIO_USB_PATH AND DEFINED ENV{PICO_PIO_USB_PATH})
    set(PICO_PIO_USB_PATH $ENV{PICO_PIO_USB_PATH})
endif()

# DX_USB_LOG: TinyUSB's host log on the UART (enumeration, hub ports and every transfer),
# for finding out why a USB device does not work. Off by default: printing waits for the
# UART, and every input report is logged. The SDK's tinyusb reads LOG as it is set up.
option(DX_USB_LOG "TinyUSB host log on the UART" OFF)
if (DX_USB_LOG)
    set(LOG 2)
endif()

# Board headers the pico-sdk does not ship (waveshare_rp2350_pizero for
# HW_CONFIG 18, copied verbatim from pico_shared/boards). The SDK's own headers
# are still found by name for every other board.
list(APPEND PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/boards)

include(${PICO_SDK_PATH}/pico_sdk_init.cmake)

project(pico_lutionx C CXX ASM)

# Bootloader variant: link into the pico-bootLoader app partition (see
# cmake/BootPartition.cmake). Visible to C as BUILD_FOR_BOOTLOADER.
option(BUILD_FOR_BOOTLOADER "Link for the pico-bootLoader app partition" OFF)

# Fruit Jam Touch Deck (fruitjamtd): DX_LCD puts the picture on the Deck's ILI9341 SPI
# LCD (src/pico/dx_lcd.c and the ili9341 driver) instead of HDMI, and DX_USB_CDC_STDIO
# the console on USB CDC on the native USB port, as the Deck has a button on the UART's
# TX pin. Both are set by fruitjamtd-build*.sh, and fruitjamtd_cflags.h repeats them for
# the C code; OFF leaves every other board unchanged.
option(DX_LCD "ILI9341 SPI LCD instead of HDMI (Fruit Jam Touch Deck)" OFF)
option(DX_USB_CDC_STDIO "stdio over USB CDC on the native USB port" OFF)
# Murmulator M2 and Olimex RP2040-PICO-PC: GPIO 0/1, the UART's pins, are the M2's Wii
# port and the Olimex's PS/2 port, and the native USB port is the USB host, so there is
# no console at all (as pico-duke3D's DUKE_NO_STDIO_UART). Set by their build scripts.
option(DX_NO_STDIO_UART "no stdio at all: the UART pins are used for something else" OFF)
if (BUILD_FOR_BOOTLOADER)
    add_compile_definitions(BUILD_FOR_BOOTLOADER=1)
endif()
include(cmake/BootPartition.cmake)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS ON)
set(PICO_CXX_ENABLE_EXCEPTIONS 0)
set(PICO_CXX_ENABLE_RTTI 0)

# Force-include the board header into every C/C++ translation unit (not ASM).
set(DX_BOARD_CFLAGS "${CMAKE_CURRENT_SOURCE_DIR}/${DX_BOARD}_cflags.h")
if (NOT CMAKE_C_FLAGS MATCHES "${DX_BOARD}_cflags.h")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -include ${DX_BOARD_CFLAGS} -g3 -ggdb")
endif()
if (NOT CMAKE_CXX_FLAGS MATCHES "${DX_BOARD}_cflags.h")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -include ${DX_BOARD_CFLAGS} -g3 -ggdb")
endif()

pico_sdk_init()

# --- Vendored pico_shared drivers (3rdparty/pico_shared_drivers) -------------
# i2c_bus_recovery before tlv320dac3100, which links it
add_subdirectory(3rdparty/pico_shared_drivers/drivers/i2c_bus_recovery)
add_subdirectory(3rdparty/pico_shared_drivers/drivers/tlv320dac3100)
add_subdirectory(3rdparty/pico_shared_drivers/drivers/pico_audio_i2s)
add_subdirectory(3rdparty/pico_shared_drivers/drivers/pico_hdmi)
add_subdirectory(3rdparty/pico_shared_drivers/drivers/ili9341)   # Fruit Jam Touch Deck LCD (DX_LCD)
add_subdirectory(3rdparty/pico_shared_drivers/drivers/pico_fatfs)
add_subdirectory(3rdparty/pico_shared_drivers/drivers/pico_psram)

# USB host input (keyboard, mouse, gamepads incl. XInput) on Pico-PIO-USB. The call
# inside tinyusb's family.cmake ran before pico_sdk_init() and did nothing; this one
# creates tinyusb_pico_pio_usb.
check_and_add_pico_pio_usb_support()
if (NOT TARGET tinyusb_pico_pio_usb)
    message(FATAL_ERROR "tinyusb_pico_pio_usb is missing: set PICO_PIO_USB_PATH (now '${PICO_PIO_USB_PATH}')")
endif()
add_subdirectory(3rdparty/tusb_xinput)
add_subdirectory(3rdparty/pico_shared_drivers/usb_hid)
# NES/SNES controller ports. Linked on every board: dx_nespad.cpp only uses it when the
# board header defines NES_PIN_CLK, and the linker drops it otherwise.
add_subdirectory(3rdparty/pico_shared_drivers/nespad)
# Wii extension pad (Fruit Jam); dx_wiipad.cpp compiles to nothing without WII_PIN_SDA.
add_subdirectory(3rdparty/pico_shared_drivers/wiipad)
# The PWM audio jack of the Olimex RP2040-PICO-PC. Linked on every board: pwm_audio.c
# compiles to nothing when the board header does not set PWM_AUDIO_PIN_L.
add_subdirectory(3rdparty/pico_shared_drivers/pwm_audio)

include(cmake/dx_engine.cmake)

add_subdirectory(src/pico)
