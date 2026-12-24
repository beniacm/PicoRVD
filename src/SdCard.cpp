// SdCard.cpp — see SdCard.h. SD card in SPI mode + the FatFs disk functions.
#include "SdCard.h"
#include "SdLogic.h"      // sd_crc7(), sd_crc16()

#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "hardware/gpio.h"

#include "ff.h"
#include "diskio.h"

// Time limits. The SD specification allows 100 ms for a read to start, 250 ms
// (500 ms for SDXC) for a write to finish and 1 s for the card to initialise.
#define SD_READY_MS   500
#define SD_READ_MS    300
#define SD_WRITE_MS   600
#define SD_INIT_MS   1500

static void (*idle_hook)(void) = nullptr;
static bool        card_ready  = false;   // initialised and believed present
static bool        block_addr  = false;   // SDHC/SDXC: addressed in blocks
static bool        crc_on      = false;   // card checks and sends CRCs
static bool        absent      = true;
static const char* last_error  = "no card";

//------------------------------------------------------------------------------
// SPI helpers

static uint8_t xfer(uint8_t out) {
  uint8_t in = 0xFF;
  spi_write_read_blocking(SD_SPI_INST, &out, &in, 1);
  return in;
}

static void idle_tick() {
  static uint32_t last_us = 0;
  uint32_t now = time_us_32();
  if (idle_hook && now - last_us >= 1000) {
    last_us = now;
    idle_hook();
  }
}

static void deselect() {
  gpio_put(SD_PIN_CS, 1);
  xfer(0xFF);     // the card releases its data line on the next clock
}

// With the card selected: wait until it stops signalling "busy" (data line low).
static bool wait_ready(uint32_t timeout_ms) {
  uint32_t t0 = time_us_32();
  do {
    if (xfer(0xFF) == 0xFF) return true;
    idle_tick();
  } while (time_us_32() - t0 < timeout_ms * 1000);
  return false;
}

// Sends a command and returns its R1 response (0xFF: none). Leaves the card
// selected so that the caller can read what follows; end with deselect().
static uint8_t command(uint8_t index, uint32_t arg) {
  gpio_put(SD_PIN_CS, 0);
  if (index != 0 && !wait_ready(SD_READY_MS)) return 0xFF;

  uint8_t frame[6] = {
    (uint8_t)(0x40 | index), (uint8_t)(arg >> 24), (uint8_t)(arg >> 16),
    (uint8_t)(arg >> 8), (uint8_t)arg, 0
  };
  frame[5] = (uint8_t)((sd_crc7(frame, 5) << 1) | 1);
  spi_write_blocking(SD_SPI_INST, frame, 6);

  for (int i = 0; i < 10; i++) {
    uint8_t r = xfer(0xFF);
    if (!(r & 0x80)) return r;
  }
  return 0xFF;
}

static uint8_t app_command(uint8_t index, uint32_t arg) {
  uint8_t r = command(55, 0);
  deselect();
  if (r > 1) return r;
  return command(index, arg);
}

static bool fail(const char* what) {
  deselect();
  last_error = what;
  return false;
}

//------------------------------------------------------------------------------

void sd_card_setup(void (*idle)(void)) {
  idle_hook = idle;

  gpio_init(SD_PIN_CS);
  gpio_put(SD_PIN_CS, 1);
  gpio_set_dir(SD_PIN_CS, GPIO_OUT);

  // The two SDIO data lines SPI does not use must not float.
  gpio_init(SD_PIN_D1); gpio_set_dir(SD_PIN_D1, GPIO_IN); gpio_pull_up(SD_PIN_D1);
  gpio_init(SD_PIN_D2); gpio_set_dir(SD_PIN_D2, GPIO_IN); gpio_pull_up(SD_PIN_D2);

  spi_init(SD_SPI_INST, 400 * 1000);
  gpio_set_function(SD_PIN_SCK,  GPIO_FUNC_SPI);
  gpio_set_function(SD_PIN_MOSI, GPIO_FUNC_SPI);
  gpio_set_function(SD_PIN_MISO, GPIO_FUNC_SPI);
  gpio_pull_up(SD_PIN_MISO);    // reads 0xFF with no card: "no answer"
  gpio_pull_up(SD_PIN_MOSI);
}

bool sd_card_init() {
  card_ready = false;
  block_addr = false;
  crc_on = false;
  absent = true;
  last_error = "no card";

  // Card power-up: slow clock, at least 74 clocks with the card deselected.
  spi_set_baudrate(SD_SPI_INST, 400 * 1000);
  gpio_put(SD_PIN_CS, 1);
  for (int i = 0; i < 10; i++) xfer(0xFF);

  // CMD0 with chip select low puts the card in SPI mode. An empty slot gives
  // no answer at all (the pull-up reads as 0xFF) and we are done in ~3 ms.
  uint8_t r = 0xFF;
  for (int i = 0; i < 8 && r != 0x01; i++) {
    r = command(0, 0);
    deselect();
  }
  if (r == 0xFF) return fail("no card");
  absent = false;
  if (r != 0x01) return fail("CMD0");

  // CMD8: version 2 cards answer with the voltage range and our check pattern.
  bool v2 = false;
  r = command(8, 0x1AA);
  if (r == 0x01) {
    uint8_t b[4];
    spi_read_blocking(SD_SPI_INST, 0xFF, b, 4);
    deselect();
    if (b[2] != 0x01 || b[3] != 0xAA) return fail("CMD8");
    v2 = true;
  } else {
    deselect();
    if (!(r & 0x04)) return fail("CMD8");     // not "illegal command"
  }

  // From here on the card checks our CRCs and we check its.
  r = command(59, 1);
  deselect();
  crc_on = (r == 0x01);

  // ACMD41 until the card leaves the idle state.
  uint32_t t0 = time_us_32();
  for (;;) {
    r = app_command(41, v2 ? 0x40000000u : 0);
    deselect();
    if (r == 0x00) break;
    if (r != 0x01) return fail("ACMD41");
    if (time_us_32() - t0 > SD_INIT_MS * 1000) return fail("init timeout");
    idle_tick();
  }

  // CMD58: the CCS bit tells block addressing (SDHC/SDXC) from byte addressing.
  if (v2) {
    r = command(58, 0);
    if (r != 0x00) return fail("CMD58");
    uint8_t ocr[4];
    spi_read_blocking(SD_SPI_INST, 0xFF, ocr, 4);
    deselect();
    block_addr = (ocr[0] & 0x40) != 0;
  }
  if (!block_addr) {
    r = command(16, 512);
    deselect();
    if (r != 0x00) return fail("CMD16");
  }

  spi_set_baudrate(SD_SPI_INST, SD_SPI_HZ);
  card_ready = true;
  last_error = "";
  return true;
}

bool sd_card_alive() {
  if (!card_ready) return false;
  uint8_t r = command(13, 0);
  xfer(0xFF);                     // second byte of the R2 status
  deselect();
  if (r != 0x00) {                // gone, or a new card that is not initialised
    card_ready = false;
    last_error = "card removed";
  }
  return card_ready;
}

void sd_card_invalidate() { card_ready = false; }
bool sd_card_absent()     { return absent; }
const char* sd_card_error() { return last_error; }

//------------------------------------------------------------------------------
// Block I/O

enum { IO_OK, IO_FAIL, IO_CRC };

static int read_block(uint32_t lba, uint8_t* buf) {
  uint8_t r = command(17, block_addr ? lba : lba * 512);
  if (r != 0x00) { fail("CMD17"); return IO_FAIL; }

  // The data starts with a 0xFE token after some 0xFF bytes.
  uint8_t token = 0xFF;
  uint32_t t0 = time_us_32();
  do {
    token = xfer(0xFF);
    if (token != 0xFF) break;
    idle_tick();
  } while (time_us_32() - t0 < SD_READ_MS * 1000);
  if (token != 0xFE) { fail("read token"); return IO_FAIL; }

  uint8_t crc[2];
  spi_read_blocking(SD_SPI_INST, 0xFF, buf, 512);
  spi_read_blocking(SD_SPI_INST, 0xFF, crc, 2);
  deselect();
  if (crc_on && sd_crc16(buf, 512) != (uint16_t)((crc[0] << 8) | crc[1])) {
    last_error = "read CRC";
    return IO_CRC;
  }
  return IO_OK;
}

static int write_block(uint32_t lba, const uint8_t* buf) {
  uint8_t r = command(24, block_addr ? lba : lba * 512);
  if (r != 0x00) { fail("CMD24"); return IO_FAIL; }

  uint16_t crc = sd_crc16(buf, 512);
  xfer(0xFF);
  xfer(0xFE);                               // start-of-block token
  spi_write_blocking(SD_SPI_INST, buf, 512);
  xfer((uint8_t)(crc >> 8));
  xfer((uint8_t)crc);

  uint8_t resp = xfer(0xFF) & 0x1F;         // 0x05 accepted, 0x0B CRC error, 0x0D write error
  if (resp != 0x05) {
    // Let the card finish whatever it is doing before the next command.
    wait_ready(SD_WRITE_MS);
    fail(resp == 0x0B ? "write CRC" : "write refused");
    return resp == 0x0B ? IO_CRC : IO_FAIL;
  }
  if (!wait_ready(SD_WRITE_MS)) { fail("write timeout"); return IO_FAIL; }
  deselect();

  // The card reports a failed programming only in its status.
  r = command(13, 0);
  uint8_t r2 = xfer(0xFF);
  deselect();
  if (r != 0x00 || r2 != 0x00) { last_error = "write status"; return IO_FAIL; }
  return IO_OK;
}

//------------------------------------------------------------------------------
// FatFs disk functions (lib/fatfs/diskio.h)

extern "C" {

DSTATUS disk_status(BYTE pdrv) {
  return (pdrv == 0 && card_ready) ? 0 : STA_NOINIT;
}

// The card is initialised by sd_card_init() before the volume is mounted; this
// never starts an initialisation by itself, so a FatFs call on a card that was
// pulled out fails at once instead of waiting for a new card.
DSTATUS disk_initialize(BYTE pdrv) {
  return disk_status(pdrv);
}

DRESULT disk_read(BYTE pdrv, BYTE* buff, LBA_t sector, UINT count) {
  if (pdrv != 0 || !card_ready) return RES_NOTRDY;
  for (UINT i = 0; i < count; i++) {
    int res = IO_CRC;
    for (int attempt = 0; attempt < 3 && res == IO_CRC; attempt++) {
      res = read_block((uint32_t)sector + i, buff + 512 * i);
    }
    if (res != IO_OK) { card_ready = false; return RES_ERROR; }
  }
  return RES_OK;
}

DRESULT disk_write(BYTE pdrv, const BYTE* buff, LBA_t sector, UINT count) {
  if (pdrv != 0 || !card_ready) return RES_NOTRDY;
  for (UINT i = 0; i < count; i++) {
    int res = IO_CRC;
    for (int attempt = 0; attempt < 3 && res == IO_CRC; attempt++) {
      res = write_block((uint32_t)sector + i, buff + 512 * i);
    }
    if (res != IO_OK) { card_ready = false; return RES_ERROR; }
  }
  return RES_OK;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void* buff) {
  if (pdrv != 0 || !card_ready) return RES_NOTRDY;
  switch (cmd) {
    case CTRL_SYNC: {
      gpio_put(SD_PIN_CS, 0);
      bool ok = wait_ready(SD_WRITE_MS);
      deselect();
      return ok ? RES_OK : RES_ERROR;
    }
    case GET_SECTOR_SIZE:
      *(WORD*)buff = 512;
      return RES_OK;
    case GET_BLOCK_SIZE:
      *(DWORD*)buff = 1;
      return RES_OK;
    default:
      return RES_PARERR;     // GET_SECTOR_COUNT is only needed to format
  }
}

}  // extern "C"
