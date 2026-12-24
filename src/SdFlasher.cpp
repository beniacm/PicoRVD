// SdFlasher.cpp — see SdFlasher.h.
//
// Everything here runs from the main loop. Long operations (reading the chip,
// writing a backup, flashing) do not return to the main loop until they are
// done; they call service() often instead, which keeps USB (and with it the
// 1200-baud reboot into the boot loader) and the LCD alive. Because the gdb
// server is not run in the meantime, the SWIO bus never has two users.
#include "SdFlasher.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "tusb.h"
#include "ff.h"

#include "Button.h"
#include "Display.h"
#include "RVDebug.h"
#include "SdCard.h"
#include "WCHFlash.h"

#define SD_FLASH_MAX   (16 * 1024)
#define ROW_COLS       30                 // narrow LCD rows

static const uint32_t ADDR_FLASH       = 0x08000000;   // user flash, whatever is mapped at 0
static const uint32_t ADDR_ESIG_FLACAP = 0x1FFFF7E0;   // flash size in KB, 16 bits
static const int      HOST_FD          = 3;            // the one Host I/O file

// FatFs objects and the big buffers are static: the main stack is small.
static FATFS   fatfs;
static FIL     fil;          // images, backups, log
static FIL     host_fil;     // the file gdb has open
static DIR     dir;
static FILINFO fno;
alignas(4) static uint8_t  chip_buf[SD_FLASH_MAX];   // last content read from the chip
alignas(4) static uint8_t  img_buf[SD_FLASH_MAX];    // image being examined / flashed
alignas(4) static uint32_t chunk[256];               // one 1 KB read from the chip

static uint32_t now_ms() { return to_ms_since_boot(get_absolute_time()); }

static bool dm_sane(uint32_t dmstatus) { return dmstatus != 0 && dmstatus != 0xFFFFFFFF; }

static const char* fresult_name(int fr) {
  static const char* const names[] = {
    "OK", "DISK_ERR", "INT_ERR", "NOT_READY", "NO_FILE", "NO_PATH", "INVALID_NAME",
    "DENIED", "EXIST", "INVALID_OBJECT", "WRITE_PROTECTED", "INVALID_DRIVE",
    "NOT_ENABLED", "NO_FILESYSTEM", "MKFS_ABORTED", "TIMEOUT", "LOCKED",
    "NOT_ENOUGH_CORE", "TOO_MANY_OPEN_FILES", "INVALID_PARAMETER",
  };
  if (fr < 0 || fr >= (int)(sizeof(names) / sizeof(names[0]))) return "?";
  return names[fr];
}

// Errors after which the volume cannot be trusted any more.
static bool fresult_fatal(int fr) {
  return fr == FR_DISK_ERR || fr == FR_INT_ERR || fr == FR_NOT_READY || fr == FR_INVALID_OBJECT ||
         fr == FR_NOT_ENABLED || fr == FR_NO_FILESYSTEM || fr == FR_INVALID_DRIVE || fr == FR_TIMEOUT;
}

namespace {
struct Text {
  char* buf;
  int   max;
  int   len;
  Text(char* b, int m) : buf(b), max(m), len(0) { if (max > 0) buf[0] = 0; }
  int room() const { return max - 1 - len; }
  void add(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
    if (room() <= 0) return;
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf + len, (size_t)(max - len), fmt, args);
    va_end(args);
    if (n > room()) n = room();
    if (n > 0) len += n;
  }
};
}  // namespace

//------------------------------------------------------------------------------

SdFlasher::SdFlasher(RVDebug* rvd, WCHFlash* flash, void (*service)(), void (*usb_idle)())
    : rvd(rvd), flash(flash), service(service) {
  fsize = (uint32_t)flash->get_flash_size();
  if (fsize > SD_FLASH_MAX) fsize = SD_FLASH_MAX;
  sd_card_setup(usb_idle);
}

void SdFlasher::init() {
  refresh_ui();
}

void SdFlasher::begin_op(const char* label, uint32_t total) {
  g_status.flash_written = 0;
  g_status.flash_total = total;
  status_set_op(label);
  ui_dirty = true;
}

void SdFlasher::end_op(const char* label, bool error) {
  g_status.flash_total = 0;
  g_status.flash_written = 0;
  status_set_op(label, error);
  ui_dirty = true;
}

//------------------------------------------------------------------------------
// Main-loop entry points

void SdFlasher::on_probe(bool present, bool gdb) {
  if (present) { absent_run = 0; if (present_run < 100) present_run++; }
  else         { present_run = 0; if (absent_run < 100) absent_run++; }

  // Gone: three probes (1.2 s) without an answer, so that one bad read of a
  // running chip is not taken for a new chip (which would reset it).
  if (chip_state != CHIP_ABSENT && absent_run >= 3) {
    chip_state = CHIP_ABSENT;
    chip_outcome = OUT_NONE;
    chip_decided = false;
    if (result_showing) { result_showing = false; status_set_op("idle"); }
    ui_dirty = true;
  }
  // There: two probes in a row.
  else if (chip_state == CHIP_ABSENT && present_run >= 2) {
    chip_state = gdb ? CHIP_STALE : CHIP_PENDING;
    ui_dirty = true;
  }
}

void SdFlasher::poll(bool gdb) {
  uint32_t now = now_ms();

  if (gdb && !gdb_prev) {
    // gdb owns the chip from here on: whatever we knew about its flash may
    // change behind our back, and the button is off.
    btn.lockout();
    if (holding) { holding = false; g_status.flash_total = 0; }
    result_showing = false;
    if (chip_state != CHIP_ABSENT) chip_state = CHIP_STALE;
    ui_dirty = true;
  }
  if (!gdb && gdb_prev && host_open) {
    hostio_close(HOST_FD);      // the host went away without closing its file
  }
  gdb_prev = gdb;

  sd_poll(now, gdb);

  if (!gdb) {
    if (chip_state == CHIP_PENDING) {
      // A new chip: read it, and re-read the card's image list.
      if (identify(true, false, 0) && sd_state != SD_NONE) sd_state = SD_LIST;
    }
    else if (chip_state == CHIP_READ && !chip_decided && sd_state == SD_READY && backup_tries < 3) {
      decide_backup();
    }
    button_poll(now);
  }

  if (ui_dirty || now - ui_ms >= 250) refresh_ui();
}

//------------------------------------------------------------------------------
// SD card: mount, list, IDs

void SdFlasher::sd_poll(uint32_t now, bool gdb) {
  switch (sd_state) {
    case SD_NONE:
      if ((int32_t)(now - next_mount_ms) >= 0) sd_mount(now);
      break;
    case SD_LIST:
      if (!host_open) sd_list();
      break;
    case SD_IDS:
      // One file per call; with gdb connected leave it most of the time.
      if (host_open || (gdb && now - last_id_ms < 100)) break;
      last_id_ms = now;
      sd_id_step();
      break;
    case SD_READY:
      if (now - last_alive_ms >= 1000) {
        last_alive_ms = now;
        if (!sd_card_alive()) {
          sd_lost("card removed");
          next_mount_ms = now;      // look at once: most likely the slot is empty
        }
      }
      break;
  }
}

void SdFlasher::sd_mount(uint32_t now) {
  ui_dirty = true;
  if (!sd_card_init()) {
    if (sd_card_absent()) {
      mount_failures = 0;
      snprintf(sd_msg, sizeof(sd_msg), "no card");
    } else {
      mount_failures++;
      snprintf(sd_msg, sizeof(sd_msg), "card error: %s", sd_card_error());
    }
  } else {
    FRESULT fr = f_mount(&fatfs, "", 1);
    if (fr == FR_OK) {
      mount_failures = 0;
      fat_type = fatfs.fs_type;
      sd_msg[0] = 0;
      sd_state = SD_LIST;
      last_alive_ms = now;
      return;
    }
    mount_failures++;
    sd_card_invalidate();
    snprintf(sd_msg, sizeof(sd_msg), "mount error: %s", fresult_name(fr));
  }
  // An empty slot costs 3 ms per try. A card that is there but does not work
  // can cost over a second, so it is tried less often.
  next_mount_ms = now + (mount_failures >= 3 ? 10000 : 2000);
}

void SdFlasher::sd_lost(const char* why) {
  if (selected < list.count) strcpy(keep_name, list.item[selected].name);
  f_mount(nullptr, "", 0);
  sd_card_invalidate();
  sd_state = SD_NONE;
  host_open = false;
  sd_list_clear(list);
  selected = 0;
  snprintf(sd_msg, sizeof(sd_msg), "error: %s", why);
  next_mount_ms = now_ms() + 2000;
  ui_dirty = true;
}

bool SdFlasher::sd_error(int fr) {
  if (!fresult_fatal(fr)) return false;
  sd_lost(fr == FR_DISK_ERR ? sd_card_error() : fresult_name(fr));
  return true;
}

void SdFlasher::sd_list() {
  if (selected < list.count) strcpy(keep_name, list.item[selected].name);
  sd_list_clear(list);
  selected = 0;
  ui_dirty = true;

  // No folder: no images. It is not made here; a card is left as it is until
  // something is stored on it.
  FRESULT fr = f_opendir(&dir, SD_IMAGE_DIR);
  if (fr == FR_NO_PATH || fr == FR_NO_FILE) { id_cursor = 0; sd_state = SD_IDS; return; }
  if (fr != FR_OK) { sd_lost(fresult_name(fr)); return; }
  for (int n = 1; ; n++) {
    fr = f_readdir(&dir, &fno);
    if (fr != FR_OK) { sd_lost(fresult_name(fr)); return; }
    if (!fno.fname[0]) break;
    if ((n & 15) == 0) service();
    if (fno.fattrib & (AM_DIR | AM_HID | AM_SYS)) continue;
    if (!sd_is_bin_name(fno.fname)) continue;
    // A name too long for the list goes in by its 8.3 alias, which opens the
    // same file.
    const char* name = (strlen(fno.fname) < SD_NAME_MAX) ? fno.fname : fno.altname;
    if (name[0]) sd_list_insert(list, name, (uint32_t)fno.fsize);
  }
  f_closedir(&dir);

  int keep = sd_list_find_name(list, keep_name);
  selected = keep >= 0 ? keep : 0;
  id_cursor = 0;
  sd_state = SD_IDS;
}

void SdFlasher::sd_id_step() {
  while (id_cursor < list.count) {
    SdImage& im = list.item[id_cursor++];
    if (im.size == 0 || im.size > fsize) continue;   // cannot be flashed: no ID
    load_image(im);
    ui_dirty = true;
    return;                                          // one file per call
  }
  if (sd_state == SD_IDS) { sd_state = SD_READY; ui_dirty = true; }
}

void SdFlasher::finish_scan() {
  while (sd_state == SD_LIST || sd_state == SD_IDS) {
    if (sd_state == SD_LIST) sd_list(); else sd_id_step();
    service();
  }
}

// Reads an image into img_buf (padded with 0xFF to the flash size) and fills
// in its ID and Forth identity. False: the file could not be read as listed.
bool SdFlasher::load_image(SdImage& im) {
  char path[SD_NAME_MAX + 8];
  snprintf(path, sizeof(path), SD_IMAGE_DIR "/%s", im.name);
  im.flags = IMG_ERROR;
  if (im.size == 0 || im.size > fsize) return false;

  FRESULT fr = f_open(&fil, path, FA_READ);
  if (fr != FR_OK) { sd_error(fr); return false; }

  bool ok = (f_size(&fil) == im.size);       // still the size that was listed?
  uint32_t off = 0;
  while (ok && off < im.size) {
    UINT want = (im.size - off > 4096) ? 4096 : (UINT)(im.size - off);
    UINT got = 0;
    fr = f_read(&fil, img_buf + off, want, &got);
    if (fr != FR_OK) { sd_error(fr); return false; }
    if (got != want) ok = false;
    off += got;
    service();
  }
  fr = f_close(&fil);
  if (fr != FR_OK) { sd_error(fr); return false; }
  if (!ok) return false;

  memset(img_buf + im.size, 0xFF, fsize - im.size);
  im.id = crc32_update(0, img_buf, fsize);
  ForthIdent fi;
  forth_ident(img_buf, fsize, fi);
  strcpy(im.forth_name, fi.name);
  im.forth_version = fi.version;
  im.flags = (uint8_t)(IMG_ID_VALID | (fi.found ? IMG_FORTH : 0));
  return true;
}

//------------------------------------------------------------------------------
// Backups and the log

// Is a backup of this ID on the card? 1 yes, 0 no, -1 card error.
int SdFlasher::find_backup(uint32_t id) {
  FRESULT fr = f_opendir(&dir, SD_BACKUP_DIR);
  if (fr == FR_NO_PATH || fr == FR_NO_FILE) return 0;
  if (fr != FR_OK) { sd_error(fr); return -1; }
  int found = 0;
  for (int n = 1; ; n++) {
    fr = f_readdir(&dir, &fno);
    if (fr != FR_OK) { sd_error(fr); return -1; }
    if (!fno.fname[0]) break;
    if ((n & 31) == 0) service();
    if (fno.fattrib & AM_DIR) continue;
    if (fno.fsize == fsize && sd_backup_name_matches(fno.fname, id)) { found = 1; break; }
  }
  f_closedir(&dir);
  return found;
}

// Makes /ch32 and /ch32/backup if they are not there yet. Only called when
// something is about to be stored.
bool SdFlasher::make_backup_dir() {
  FRESULT fr = f_mkdir(SD_IMAGE_DIR);
  if (fr == FR_OK || fr == FR_EXIST) fr = f_mkdir(SD_BACKUP_DIR);
  if (fr == FR_OK || fr == FR_EXIST) return true;
  sd_error(fr);
  return false;
}

// Stores chip_buf as `path`, then reads the file back and compares the CRC.
bool SdFlasher::write_backup(const char* path) {
  begin_op("BACKUP", fsize * 2);

  if (!make_backup_dir()) { end_op("SD ERR mkdir", true); return false; }

  FRESULT fr = f_open(&fil, path, FA_WRITE | FA_CREATE_ALWAYS);
  if (fr != FR_OK) { sd_error(fr); end_op("SD ERR open", true); return false; }

  bool ok = true;
  for (uint32_t off = 0; ok && off < fsize; off += 4096) {
    UINT want = (fsize - off > 4096) ? 4096 : (UINT)(fsize - off);
    UINT put = 0;
    fr = f_write(&fil, chip_buf + off, want, &put);
    if (fr != FR_OK || put != want) ok = false;
    g_status.flash_written = off + put;
    service();
  }
  if (ok) {
    fr = f_close(&fil);
    ok = (fr == FR_OK);
  } else {
    FRESULT keep = fr;
    f_close(&fil);
    fr = keep;
  }
  if (!ok) {
    bool lost = sd_error(fr);
    if (!lost) f_unlink(path);
    end_op(fr == FR_OK ? "SD FULL" : "SD ERR write", true);    // FR_OK: short write
    return false;
  }

  // Read it back from the card.
  uint32_t crc = 0;
  uint32_t total = 0;
  fr = f_open(&fil, path, FA_READ);
  if (fr == FR_OK) {
    for (;;) {
      UINT got = 0;
      fr = f_read(&fil, chunk, sizeof(chunk), &got);
      if (fr != FR_OK || got == 0) break;
      crc = crc32_update(crc, chunk, got);
      total += got;
      g_status.flash_written = fsize + total;
      service();
      if (total > fsize) break;
    }
    FRESULT fc = f_close(&fil);
    if (fr == FR_OK) fr = fc;
  }
  if (fr != FR_OK || total != fsize || crc != chip_id) {
    bool lost = (fr != FR_OK) && sd_error(fr);
    if (!lost) f_unlink(path);
    end_op("SD ERR verify", true);
    return false;
  }
  return true;
}

// Appends "<n> <ID> <size> <ident> <status>" to /ch32/backup/log.txt.
bool SdFlasher::append_log(const char* status) {
  static char tail[512];
  char line[160], token[40];

  if (!make_backup_dir()) return false;
  FRESULT fr = f_open(&fil, SD_LOG_PATH, FA_READ | FA_WRITE | FA_OPEN_ALWAYS);
  if (fr != FR_OK) { sd_error(fr); return false; }

  uint32_t size = (uint32_t)f_size(&fil);
  UINT tail_len = (size > sizeof(tail)) ? (UINT)sizeof(tail) : (UINT)size;
  UINT got = 0;
  fr = f_lseek(&fil, size - tail_len);
  if (fr == FR_OK) fr = f_read(&fil, tail, tail_len, &got);

  UINT put = 0, want = 0;
  if (fr == FR_OK) {
    bool needs_newline = false;
    uint32_t number = sd_log_next_number(tail, got, got == size, &needs_newline);
    sd_ident_token(&chip_ident, token, sizeof(token));
    int n = 0;
    if (needs_newline) line[n++] = '\n';
    n += sd_log_format(line + n, sizeof(line) - (size_t)n, number, chip_id, fsize, token, status);
    if (n > (int)sizeof(line) - 1) n = (int)sizeof(line) - 1;
    want = (UINT)n;
    fr = f_lseek(&fil, size);
    if (fr == FR_OK) fr = f_write(&fil, line, want, &put);
  }
  FRESULT fc = f_close(&fil);
  if (fr == FR_OK) fr = fc;
  if (fr != FR_OK) { sd_error(fr); return false; }
  return put == want;
}

// Decides what happens to the content in chip_buf (already on the card or
// not), stores it if needed and writes the log line. Needs SD_READY.
void SdFlasher::decide_backup() {
  backup_tries++;
  ui_dirty = true;

  int img = sd_list_find_id(list, chip_id, fsize);
  int found = 0;
  if (!chip_blank && img < 0) {
    found = find_backup(chip_id);
    if (found < 0) {
      chip_outcome = OUT_UNSAVED;
      remember_chip("not saved (SD error)");
      end_op("SD ERR read", true);
      return;
    }
  }

  SdOutcome outcome = OUT_NONE;
  switch (sd_backup_decide(chip_blank, img, found > 0)) {
    case BK_SKIP_BLANK: outcome = OUT_BLANK; break;
    case BK_SKIP_IMAGE: outcome = OUT_IMAGE; strcpy(chip_image_name, list.item[img].name); break;
    case BK_SKIP_KNOWN: outcome = OUT_KNOWN; break;
    case BK_WRITE: {
      char path[64];
      sd_backup_path(chip_id, &chip_ident, path, sizeof(path));
      if (!write_backup(path)) {            // the error is on the LCD
        chip_outcome = OUT_UNSAVED;
        remember_chip("not saved (SD error)");
        return;
      }
      outcome = OUT_SAVED;
      break;
    }
  }

  chip_outcome = outcome;
  chip_decided = true;

  char status[SD_NAME_MAX + 8];
  sd_outcome_text(outcome, chip_image_name, status, sizeof(status));
  remember_chip(status);
  if (!append_log(status)) { end_op("SD ERR log", true); return; }

  char op[20];
  snprintf(op, sizeof(op), "CHIP %.12s", outcome == OUT_IMAGE ? "= image" : status);
  end_op(op);
}

//------------------------------------------------------------------------------
// Target chip

bool SdFlasher::chip_halted() {
  uint32_t ds = rvd->get_dmstatus();
  return dm_sane(ds) && Reg_DMSTATUS(ds).ALLHALTED;
}

// Halted, and the last abstract command went through.
bool SdFlasher::chip_ok() {
  if (!chip_halted()) return false;
  Reg_ABSTRACTCS cs = rvd->get_abstractcs();
  return !cs.CMDER && !cs.BUSY;
}

// Lets the chip run from reset, the way `monitor reset` + detach leaves it.
void SdFlasher::restore_run() {
  uint32_t ds = rvd->get_dmstatus();
  if (dm_sane(ds)) {
    rvd->reset();               // leaves the core halted at the reset vector
    service();
    rvd->resume();
  } else {
    // Nobody answers. In case the chip is there after all, ask it to run and
    // forget what we think is in its debug module.
    rvd->set_dmcontrol(0x40000001);
    rvd->set_dmcontrol(0x00000001);
    rvd->init();
  }
  ds = rvd->get_dmstatus();
  g_status.halted = dm_sane(ds) && Reg_DMSTATUS(ds).ALLHALTED;
}

// Reads the whole flash of the halted chip once, 1 KB at a time. The data goes
// to `dst` (if given) and is compared with `cmp` (if given).
SdFlasher::ReadResult SdFlasher::read_pass(uint8_t* dst, const uint8_t* cmp, uint32_t* crc_out,
                                           uint32_t progress_base, bool abortable) {
  uint32_t crc = 0;
  for (uint32_t off = 0; off < fsize; off += sizeof(chunk)) {
    rvd->get_block_aligned(ADDR_FLASH + off, chunk, sizeof(chunk));
    if (!chip_ok()) return R_LOST;        // a chip that went away reads as all ones
    if (dst) memcpy(dst + off, chunk, sizeof(chunk));
    if (cmp && memcmp(cmp + off, chunk, sizeof(chunk)) != 0) return R_DIFF;
    crc = crc32_update(crc, chunk, sizeof(chunk));
    g_status.flash_written = progress_base + off + sizeof(chunk);
    service();
    if (abortable && tud_cdc_n_connected(0)) return R_ABORT;   // gdb wants the bus
  }
  *crc_out = crc;
  return R_OK;
}

// Checks the flash size and reads the flash of the halted chip into `buf`,
// twice (the second time to compare), unless the first CRC is the expected
// one.
SdFlasher::ReadResult SdFlasher::read_flash_checked(uint8_t* buf, uint32_t* crc, bool have_expect,
                                                    uint32_t expect, bool abortable) {
  if (rvd->get_abstractcs().CMDER) rvd->clear_err();
  reported_kb = rvd->get_mem_u32(ADDR_ESIG_FLACAP) & 0xFFFF;
  if (!chip_ok()) return R_LOST;
  g_status.flash_kb = reported_kb;
  if (reported_kb * 1024 != fsize) return R_SIZE;    // not the chip WCHFlash knows

  ReadResult result = read_pass(buf, nullptr, crc, 0, abortable);
  if (result == R_OK && !(have_expect && *crc == expect)) {
    uint32_t crc2 = 0;
    result = read_pass(nullptr, buf, &crc2, fsize, abortable);
  }
  return result;
}

void SdFlasher::remember_chip(const char* what) {
  Text t(last_chip, sizeof(last_chip));
  t.add("%08lX %lu ", (unsigned long)chip_id, (unsigned long)fsize);
  if (chip_ident.found) t.add("%s v%lu ", chip_ident.name, (unsigned long)chip_ident.version);
  t.add("%s", what);
}

bool SdFlasher::read_failed(const char* op_text) {
  chip_state = CHIP_FAILED;
  chip_fail_note = "read failed";
  snprintf(last_chip, sizeof(last_chip), "error %s", op_text);
  end_op(op_text, true);
  return false;
}

// Halts the chip, reads its flash into chip_buf, lets it run again from reset.
// On success chip_state is CHIP_READ and the backup decision is still open.
bool SdFlasher::identify(bool abortable, bool have_expect, uint32_t expect) {
  begin_op("READ CHIP", fsize * 2);
  chip_state = CHIP_FAILED;
  chip_outcome = OUT_NONE;
  chip_decided = false;
  backup_tries = 0;
  chip_ident.found = false;
  chip_image_name[0] = 0;
  refresh_ui();

  rvd->init();                  // nothing cached is valid for a chip we did not halt
  rvd->halt();
  if (!chip_halted()) {
    restore_run();
    return read_failed("READ ERR halt");
  }
  g_status.halted = true;
  g_status.pc = rvd->get_dpc();

  uint32_t crc = 0;
  ReadResult result = read_flash_checked(chip_buf, &crc, have_expect, expect, abortable);
  restore_run();

  switch (result) {
    case R_OK:
      break;
    case R_ABORT:               // gdb connected in the middle: it is gdb's chip now
      chip_state = CHIP_STALE;
      end_op("idle");
      return false;
    case R_SIZE:
      read_failed("READ ERR size");
      snprintf(last_chip, sizeof(last_chip), "error READ ERR size (flash %luK)", (unsigned long)reported_kb);
      return false;
    case R_DIFF:
      return read_failed("READ ERR differ");
    default:
      return read_failed("READ ERR lost");
  }

  chip_id = crc;
  chip_blank = all_ff(chip_buf, fsize);
  forth_ident(chip_buf, fsize, chip_ident);
  chip_state = CHIP_READ;
  chip_outcome = chip_blank ? OUT_BLANK : OUT_UNSAVED;
  remember_chip(chip_blank ? "blank" : "not saved");
  end_op(chip_blank ? "CHIP blank" : "CHIP not saved");
  return true;
}

//------------------------------------------------------------------------------
// Button and flashing

void SdFlasher::button_poll(uint32_t now) {
  if (now - last_btn_ms < 25) return;        // 40 Hz
  last_btn_ms = now;

  switch (btn.update(bootsel_button_pressed(), now)) {
    case BTN_DOWN:
      // The first press after a flash only takes the result off the screen.
      swallow_short = result_showing;
      if (result_showing) { result_showing = false; end_op("idle"); }
      break;

    case BTN_SHORT:
      if (!swallow_short && (sd_state == SD_IDS || sd_state == SD_READY) && list.count > 0) {
        selected = (selected + 1) % list.count;
        ui_dirty = true;
      }
      break;

    case BTN_HOLD: {
      finish_scan();
      const char* why = flash_refusal();
      if (why) {
        end_op(why, true);
        btn.lockout();
      } else {
        holding = true;
        begin_op("HOLD TO FLASH", btn.long_ms - btn.short_max_ms);
      }
      break;
    }

    case BTN_LONG:
      if (holding) {
        holding = false;
        do_flash();
        btn.lockout();          // the button is still down: wait for its release
        last_btn_ms = now_ms();
      }
      break;

    case BTN_CANCEL:
      if (holding) { holding = false; end_op("CANCELLED"); }
      break;

    default:
      break;
  }

  if (holding) {
    uint32_t held = btn.held_ms(now_ms());
    g_status.flash_written = held > btn.short_max_ms ? held - btn.short_max_ms : 0;
  }
}

// Why the selected image cannot be flashed now (null: it can).
const char* SdFlasher::flash_refusal() {
  if (sd_state != SD_READY || list.count == 0) return "NO IMAGE";
  const SdImage& im = list.item[selected];
  if (im.size == 0) return "IMAGE EMPTY";
  if (im.size > fsize) return "IMAGE TOO BIG";
  if (!(im.flags & IMG_ID_VALID)) return "SD ERR read";
  if (chip_state == CHIP_ABSENT) return "NO CHIP";
  return nullptr;
}

void SdFlasher::flash_failed(const char* op_text, const char* image_name) {
  chip_state = CHIP_FAILED;
  chip_fail_note = "flash failed";
  snprintf(last_flash, sizeof(last_flash), "%s %s", op_text, image_name);
  end_op(op_text, true);
  result_showing = true;
}

void SdFlasher::do_flash() {
  finish_scan();
  const char* why = flash_refusal();
  if (why) { end_op(why, true); return; }
  const SdImage im = list.item[selected];     // a copy: the list may be re-read

  // 1. The image, read now. It must still be what the list says it is.
  begin_op("LOAD IMAGE", 0);
  bool loaded = load_image(list.item[selected]);
  if (sd_state == SD_NONE) { end_op("SD ERR read", true); return; }
  if (!loaded || list.item[selected].id != im.id) {
    sd_state = SD_LIST;
    end_op("IMAGE CHANGED", true);
    return;
  }

  // 2. The chip, read now: it may be another chip than the one identified, or
  //    its program may have rewritten its flash since. Whatever is there must
  //    be on the card (or blank) before it is erased.
  bool had = (chip_state == CHIP_READ && chip_decided && sd_outcome_allows_flash(chip_outcome));
  uint32_t had_id = chip_id;
  SdOutcome had_outcome = chip_outcome;
  char had_name[SD_NAME_MAX];
  strcpy(had_name, chip_image_name);

  if (!identify(false, had, had_id)) return;          // the error is on the LCD
  if (had && chip_id == had_id) {
    chip_outcome = had_outcome;
    chip_decided = true;
    strcpy(chip_image_name, had_name);
  } else if (sd_state == SD_READY) {
    decide_backup();
  }
  if (!chip_decided || !sd_outcome_allows_flash(chip_outcome)) {
    backup_tries = 3;           // no more tries by itself: this message stays
    end_op("NOT BACKED UP", true);
    return;
  }

  // 3. Erase, program, verify.
  begin_op("ERASE", fsize * 3);
  rvd->halt();
  if (!chip_halted()) {
    restore_run();
    flash_failed("FLASH ERR halt", im.name);
    return;
  }
  g_status.halted = true;
  chip_state = CHIP_FAILED;                   // until the verify says otherwise
  chip_fail_note = "flash failed";
  refresh_ui();

  const uint32_t sector = (uint32_t)flash->get_sector_size();
  for (uint32_t addr = 0; addr < fsize; addr += sector) {
    flash->wipe_sector(addr);
    if (!chip_halted()) { restore_run(); flash_failed("FLASH ERR erase", im.name); return; }
    g_status.flash_written = addr + sector;
    service();
  }

  status_set_op("PROGRAM");
  const uint32_t page = (uint32_t)flash->get_page_size();
  for (uint32_t addr = 0; addr < fsize; addr += page) {
    if (!all_ff(img_buf + addr, page)) {      // erased pages already read 0xFF
      flash->write_flash(addr, img_buf + addr, (int)page);
      if (!chip_halted()) { restore_run(); flash_failed("FLASH ERR write", im.name); return; }
    }
    g_status.flash_written = fsize + addr + page;
    if ((addr / page) % 4 == 3) service();
  }

  status_set_op("VERIFY");
  if (rvd->get_abstractcs().CMDER) rvd->clear_err();
  uint32_t crc = 0;
  ReadResult r = read_pass(nullptr, nullptr, &crc, fsize * 2, false);
  restore_run();
  if (r != R_OK) { flash_failed("FLASH ERR read", im.name); return; }
  if (crc != im.id) { flash_failed("VERIFY FAILED", im.name); return; }

  // The chip now holds the image; nothing new to back up.
  memcpy(chip_buf, img_buf, fsize);
  chip_id = im.id;
  chip_blank = all_ff(chip_buf, fsize);
  forth_ident(chip_buf, fsize, chip_ident);
  chip_state = CHIP_READ;
  chip_outcome = chip_blank ? OUT_BLANK : OUT_IMAGE;
  chip_decided = true;
  strcpy(chip_image_name, im.name);

  char status[SD_NAME_MAX + 8], op[20];
  sd_outcome_text(chip_outcome, chip_image_name, status, sizeof(status));
  remember_chip(status);
  snprintf(last_flash, sizeof(last_flash), "OK %08lX %s", (unsigned long)chip_id, im.name);
  snprintf(op, sizeof(op), "OK %08lX", (unsigned long)chip_id);
  end_op(op);
  result_showing = true;
}

//------------------------------------------------------------------------------
// LCD text

void SdFlasher::refresh_ui() {
  ui_dirty = false;
  ui_ms = now_ms();

  // Title row: the card.
  switch (sd_state) {
    case SD_NONE:
      if (sd_card_absent()) { snprintf(g_sdui.sd, sizeof(g_sdui.sd), "no SD"); g_sdui.sd_color = UI_DIM; }
      else                  { snprintf(g_sdui.sd, sizeof(g_sdui.sd), "SD err"); g_sdui.sd_color = UI_BAD; }
      break;
    case SD_LIST:
    case SD_IDS:
      snprintf(g_sdui.sd, sizeof(g_sdui.sd), "SD ...");
      g_sdui.sd_color = UI_INFO;
      break;
    case SD_READY:
      snprintf(g_sdui.sd, sizeof(g_sdui.sd), "SD %d%s", list.count, list.dropped ? "+" : "");
      g_sdui.sd_color = UI_GOOD;
      break;
  }

  // What the chip holds.
  char* row = g_sdui.id_row;
  switch (chip_state) {
    case CHIP_ABSENT:
      sd_fmt_id_row(row, ROW_COLS, false, false, 0, nullptr, "no chip", false);
      g_sdui.id_color = UI_DIM;
      break;
    case CHIP_PENDING:
      sd_fmt_id_row(row, ROW_COLS, false, false, 0, nullptr, "reading", false);
      g_sdui.id_color = UI_DIM;
      break;
    case CHIP_STALE:
      sd_fmt_id_row(row, ROW_COLS, false, true, 0, nullptr, "not read (gdb)", false);
      g_sdui.id_color = UI_WARN;
      break;
    case CHIP_FAILED:
      sd_fmt_id_row(row, ROW_COLS, false, true, 0, nullptr, chip_fail_note, false);
      g_sdui.id_color = UI_BAD;
      break;
    case CHIP_READ: {
      int img = sd_list_find_id(list, chip_id, fsize);
      const char* note = "";
      bool is_file = false;
      if (chip_blank)                        note = "blank";
      else if (img >= 0)                     { note = list.item[img].name; is_file = true; }
      else if (chip_outcome == OUT_IMAGE)    { note = chip_image_name; is_file = true; }
      else if (chip_outcome == OUT_SAVED)    note = "saved";
      else if (chip_outcome == OUT_KNOWN)    note = "known";
      else                                   note = "NOT SAVED";
      sd_fmt_id_row(row, ROW_COLS, true, false, chip_id, &chip_ident, note, is_file);
      g_sdui.id_color = (chip_blank || sd_outcome_allows_flash(chip_outcome)) ? UI_GOOD : UI_WARN;
      break;
    }
  }

  // The selected image.
  row = g_sdui.sel_row;
  g_sdui.sel_color = UI_DIM;
  if (sd_state == SD_NONE) {
    snprintf(row, sizeof(g_sdui.sel_row), "> no SD card");
  } else if (sd_state == SD_LIST) {
    snprintf(row, sizeof(g_sdui.sel_row), "> reading card");
  } else if (list.count == 0) {
    snprintf(row, sizeof(g_sdui.sel_row), "> no " SD_IMAGE_DIR "/*.bin");
  } else {
    const SdImage& im = list.item[selected];
    SdSelNote note = SEL_NONE;
    g_sdui.sel_color = UI_TEXT;
    if (im.size == 0)                    { note = SEL_EMPTY;   g_sdui.sel_color = UI_BAD; }
    else if (im.size > fsize)            { note = SEL_TOO_BIG; g_sdui.sel_color = UI_BAD; }
    else if (im.flags & IMG_ERROR)       { note = SEL_ERROR;   g_sdui.sel_color = UI_BAD; }
    else if (!(im.flags & IMG_ID_VALID)) { note = SEL_PENDING; }
    else if (chip_state == CHIP_READ && im.id == chip_id) { note = SEL_EQ_CHIP; g_sdui.sel_color = UI_GOOD; }
    sd_fmt_sel_row(row, ROW_COLS, selected, list.count, im.name, im.size, note);
  }
}

//------------------------------------------------------------------------------
// `monitor sd ...`

int SdFlasher::monitor_status(char* out, int max) {
  Text t(out, max);
  static const char* const fat_names[] = { "?", "FAT12", "FAT16", "FAT32", "exFAT" };

  if (sd_state == SD_NONE) {
    t.add("SD: not mounted (%s)\n", sd_msg);
  } else {
    t.add("SD: mounted %s, %d images%s\n", fat_names[fat_type >= 0 && fat_type <= 4 ? fat_type : 0],
          list.count, sd_state == SD_READY ? "" : " (scanning)");
  }

  for (int i = 0; i < list.count; i++) {
    if (t.room() < 400) { t.add("... %d more images\n", list.count - i); break; }
    const SdImage& im = list.item[i];
    t.add("%c%d %s %lu ", i == selected ? '*' : ' ', i + 1, im.name, (unsigned long)im.size);
    if (im.flags & IMG_ID_VALID) {
      t.add("%08lX", (unsigned long)im.id);
      if (im.flags & IMG_FORTH) t.add(" %s v%lu", im.forth_name, (unsigned long)im.forth_version);
      if (chip_state == CHIP_READ && im.id == chip_id) t.add(" = chip");
    } else {
      t.add("--------");
      if (im.size == 0)               t.add(" empty");
      else if (im.size > fsize)       t.add(" too big");
      else if (im.flags & IMG_ERROR)  t.add(" read error");
      else                            t.add(" pending");
    }
    t.add("\n");
  }
  if (list.dropped) t.add("+%d more .bin files not listed (limit %d)\n", list.dropped, SD_MAX_IMAGES);

  if (list.count > 0) t.add("selected: %d %s\n", selected + 1, list.item[selected].name);
  else                t.add("selected: none\n");

  const char* state = "";
  if (strcmp(last_chip, "none") != 0 && strncmp(last_chip, "error", 5) != 0) {
    state = chip_state == CHIP_READ ? " (current)" : chip_state == CHIP_ABSENT ? " (gone)" : " (stale)";
  }
  t.add("chip: %s%s\n", last_chip, state);
  t.add("flash: %s\n", last_flash);
  return t.len;
}

// Reads the flash now and prints its ID. Read-only. A chip that gdb has halted
// stays halted and keeps its registers; a running one runs again from reset.
int SdFlasher::monitor_id(char* out, int max) {
  Text t(out, max);
  uint32_t ds = rvd->get_dmstatus();
  if (!dm_sane(ds)) { t.add("ERR no chip\n"); return t.len; }
  bool was_halted = Reg_DMSTATUS(ds).ALLHALTED;

  begin_op("READ CHIP", fsize * 2);
  uint32_t crc = 0;
  ReadResult result = R_LOST;
  bool halted = was_halted;
  if (!halted) {
    rvd->halt();
    halted = chip_halted();
  }
  if (halted) result = read_flash_checked(img_buf, &crc, false, 0, false);
  if (!was_halted) {
    // Leave it as it was found: running on, not reset (gdb is attached).
    if (halted) rvd->resume();
    g_status.halted = chip_halted();
  }

  if (!halted || result != R_OK) {
    if (!halted)                 t.add("ERR halt\n");
    else if (result == R_SIZE)   t.add("ERR flash size %luK not supported\n", (unsigned long)reported_kb);
    else if (result == R_DIFF)   t.add("ERR two reads differ\n");
    else                         t.add("ERR chip lost\n");
    end_op("READ ERR", true);
    return t.len;
  }
  ForthIdent fi;
  forth_ident(img_buf, fsize, fi);
  t.add("ID %08lX size %lu", (unsigned long)crc, (unsigned long)fsize);
  if (fi.found) t.add(" name %s version %lu", fi.name, (unsigned long)fi.version);
  if (all_ff(img_buf, fsize)) t.add(" blank");
  t.add("\n");
  char op[20];
  snprintf(op, sizeof(op), "ID %08lX", (unsigned long)crc);
  end_op(op);
  return t.len;
}

int SdFlasher::monitor_ls(const char* path, char* out, int max) {
  Text t(out, max);
  char clean[HOSTIO_PATH_MAX + 2];
  if (sd_state == SD_NONE) { t.add("SD: not mounted (%s)\n", sd_msg); return t.len; }
  if (!hostio_clean_path(path, clean, sizeof(clean), nullptr, nullptr)) { t.add("ERR bad path\n"); return t.len; }

  FRESULT fr = f_opendir(&dir, clean);
  if (fr != FR_OK) {
    sd_error(fr);
    t.add("ERR %s: %s\n", clean, fresult_name(fr));
    return t.len;
  }
  int count = 0, hidden = 0;
  for (;;) {
    fr = f_readdir(&dir, &fno);
    if (fr != FR_OK) { sd_error(fr); t.add("ERR %s\n", fresult_name(fr)); return t.len; }
    if (!fno.fname[0]) break;
    count++;
    if (t.room() < 300) { hidden++; continue; }
    if (fno.fattrib & AM_DIR) t.add("%s/\n", fno.fname);
    else                      t.add("%s %lu\n", fno.fname, (unsigned long)fno.fsize);
  }
  f_closedir(&dir);
  if (hidden) t.add("... %d more\n", hidden);
  t.add("%d entries in %s\n", count, clean);
  return t.len;
}

//------------------------------------------------------------------------------
// Host I/O: the file gdb reads or writes with `remote get` / `remote put`.

static int host_errno(int fr) {
  switch (fr) {
    case FR_NO_FILE:
    case FR_NO_PATH:          return FILEIO_ENOENT;
    case FR_INVALID_NAME:     return FILEIO_EINVAL;
    case FR_DENIED:           return FILEIO_EACCES;
    case FR_EXIST:            return FILEIO_EEXIST;
    case FR_WRITE_PROTECTED:  return FILEIO_EROFS;
    case FR_DISK_ERR:
    case FR_NOT_READY:
    case FR_NO_FILESYSTEM:
    case FR_NOT_ENABLED:      return FILEIO_ENODEV;
    default:                  return FILEIO_EUNKNOWN;
  }
}

int SdFlasher::hostio_open(const char* path, uint32_t flags) {
  if (sd_state == SD_NONE) return -FILEIO_ENODEV;
  if (host_open) return -FILEIO_EMFILE;

  char clean[HOSTIO_PATH_MAX + 2];
  bool is_root = false;
  if (!hostio_clean_path(path, clean, sizeof(clean), &is_root, nullptr) || is_root) return -FILEIO_EINVAL;

  uint32_t access = flags & 3;
  bool writing = (access != FILEIO_O_RDONLY);
  BYTE mode = FA_READ;
  if (writing) {
    mode = FA_WRITE | (access == FILEIO_O_RDWR ? FA_READ : 0);
    if (flags & FILEIO_O_CREAT) {
      if (flags & FILEIO_O_EXCL)       mode |= FA_CREATE_NEW;
      else if (flags & FILEIO_O_TRUNC) mode |= FA_CREATE_ALWAYS;
      else                             mode |= FA_OPEN_ALWAYS;
    }
  }

  FRESULT fr = f_open(&host_fil, clean, mode);
  if (fr == FR_NO_PATH && writing && (flags & FILEIO_O_CREAT)) {
    // A new file in a folder that is not there (the first image put on a
    // card): make the folders, as far as HOSTIO_MKDIR_LEVELS goes.
    int parents = hostio_parent_count(clean);
    if (parents >= 1 && parents <= HOSTIO_MKDIR_LEVELS) {
      char folder[HOSTIO_PATH_MAX + 2];
      FRESULT made = FR_OK;
      for (int i = 0; i < parents && (made == FR_OK || made == FR_EXIST); i++) {
        made = hostio_parent_dir(clean, i, folder, sizeof(folder)) ? f_mkdir(folder) : FR_INVALID_NAME;
      }
      fr = (made == FR_OK || made == FR_EXIST) ? f_open(&host_fil, clean, mode) : made;
    }
  }
  if (fr == FR_OK && writing && (flags & FILEIO_O_TRUNC) && !(flags & FILEIO_O_CREAT)) {
    fr = f_truncate(&host_fil);
    if (fr != FR_OK) f_close(&host_fil);
  }
  if (fr != FR_OK) { sd_error(fr); return -host_errno(fr); }

  host_open = true;
  host_writing = writing;
  host_in_images = hostio_path_in_dir(clean, SD_IMAGE_DIR);
  return HOST_FD;
}

int SdFlasher::hostio_close(int fd) {
  if (!host_open || fd != HOST_FD) return -FILEIO_EBADF;
  host_open = false;
  FRESULT fr = f_close(&host_fil);
  if (fr != FR_OK) { sd_error(fr); return -host_errno(fr); }
  // A new or changed file in the image folder may be an image.
  if (host_writing && host_in_images && sd_state != SD_NONE) { sd_state = SD_LIST; ui_dirty = true; }
  return 0;
}

int SdFlasher::hostio_pread(int fd, uint32_t offset, uint8_t* buf, uint32_t count) {
  if (!host_open || fd != HOST_FD) return -FILEIO_EBADF;
  FRESULT fr = FR_OK;
  if (f_tell(&host_fil) != offset) fr = f_lseek(&host_fil, offset);
  UINT got = 0;
  if (fr == FR_OK) fr = f_read(&host_fil, buf, (UINT)count, &got);
  if (fr != FR_OK) { sd_error(fr); return -host_errno(fr); }
  return (int)got;
}

int SdFlasher::hostio_pwrite(int fd, uint32_t offset, const uint8_t* data, uint32_t count) {
  if (!host_open || fd != HOST_FD) return -FILEIO_EBADF;
  if (!host_writing) return -FILEIO_EBADF;
  FRESULT fr = FR_OK;
  if (f_tell(&host_fil) != offset) fr = f_lseek(&host_fil, offset);
  UINT put = 0;
  if (fr == FR_OK) fr = f_write(&host_fil, data, (UINT)count, &put);
  if (fr != FR_OK) { sd_error(fr); return -host_errno(fr); }
  if (put == 0 && count > 0) return -FILEIO_ENOSPC;
  return (int)put;
}

int SdFlasher::hostio_unlink(const char* path) {
  if (sd_state == SD_NONE) return -FILEIO_ENODEV;
  if (host_open) return -FILEIO_EACCES;       // not while a file is open

  char clean[HOSTIO_PATH_MAX + 2];
  bool is_root = false;
  if (!hostio_clean_path(path, clean, sizeof(clean), &is_root, nullptr) || is_root) return -FILEIO_EINVAL;

  FRESULT fr = f_unlink(clean);
  if (fr != FR_OK) { sd_error(fr); return -host_errno(fr); }
  if (hostio_path_in_dir(clean, SD_IMAGE_DIR) && sd_state != SD_NONE) { sd_state = SD_LIST; ui_dirty = true; }
  return 0;
}
