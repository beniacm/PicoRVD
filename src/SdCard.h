// SdCard.h — micro SD card of the RP2350-GEEK in SPI mode, as the block device
// under FatFs (lib/fatfs).
//
// The TF slot is wired for SDIO; the same pins give plain SPI (RP2350-GEEK
// schematic, "SD_Card" net table):
//
//   GP18  SDIO_SCK = SD_SCK   -> SPI0 SCK
//   GP19  SDIO_CMD = SD_MOSI  -> SPI0 TX
//   GP20  SDIO_D0  = SD_MISO  -> SPI0 RX
//   GP21  SDIO_D1             -> input, pulled up
//   GP22  SDIO_D2             -> input, pulled up
//   GP23  SDIO_D3  = SD_CS    -> chip select (plain GPIO)
//
// The slot has no card-detect line to the MCU and no pull-up resistors, so the
// internal pull-ups are used and a card is found by trying to talk to it.
//
// Speed is not the point (the files are 16 KB): the bus runs at 4 MHz, every
// command and every data block is CRC-checked (CMD59), and every wait has a
// time limit, so a card that is pulled out gives an error, never a hang.
#pragma once
#include <stdint.h>

#define SD_SPI_INST   spi0
#define SD_PIN_SCK    18
#define SD_PIN_MOSI   19
#define SD_PIN_MISO   20
#define SD_PIN_D1     21
#define SD_PIN_D2     22
#define SD_PIN_CS     23
#define SD_SPI_HZ     (4 * 1000 * 1000)

// Sets up the pins and SPI0. No card access. `idle` (may be null) is called
// about once a millisecond while the driver waits for the card, to keep USB
// alive.
void sd_card_setup(void (*idle)(void));

// Finds and initialises a card. Fast (a few ms) when the slot is empty.
bool sd_card_init();
// Is the initialised card still there and still initialised? (CMD13)
bool sd_card_alive();
// Forget the card: all block I/O fails until the next sd_card_init().
void sd_card_invalidate();
// True when the last sd_card_init() found nothing answering at all.
bool sd_card_absent();
// Short text for the last error ("no card", "ACMD41", "read CRC", ...).
const char* sd_card_error();
