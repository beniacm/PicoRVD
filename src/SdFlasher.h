// SdFlasher.h — stand-alone reflashing from the RP2350-GEEK's micro SD card.
//
// With no gdb host on the USB port the stick works by itself:
//
//  * a chip that appears on the SWIO pin is halted, its whole flash is read,
//    and it runs again. The CRC-32 of the content is its "flash ID"; a Forth
//    image (project rvpc-forth) also gives a name and a version;
//  * content that is not yet on the card is stored in /ch32/backup, and
//    every identified chip gets a line in /ch32/backup/log.txt;
//  * a short press of BOOT selects the next *.bin of the card's folder
//    /ch32, holding BOOT for 1.5 s flashes it (erase, program, verify).
//
// Nothing is read from or written to the card's root directory, and the two
// folders are only made when something is first stored in them.
//
// With gdb connected none of that runs and the button does nothing; the card
// is then reachable from the PC: `monitor sd`, `monitor sd id`,
// `monitor sd ls [dir]`, and gdb's `remote put` / `remote get` /
// `remote delete` (see HostIo.h).
//
// The logic that needs no hardware is in SdLogic.{h,cpp} and HostIo.{h,cpp}
// and is tested on the PC (test/host/).
#pragma once
#include <stdint.h>

#include "HostIo.h"
#include "SdLogic.h"

struct RVDebug;
struct WCHFlash;

class SdFlasher : public SdService {
 public:
  // `service` is called often during long operations and must keep USB alive
  // (tud_task, the 1200-baud reboot check) and may redraw the LCD. `usb_idle`
  // is called while waiting for the card inside a FatFs call: tud_task only.
  SdFlasher(RVDebug* rvd, WCHFlash* flash, void (*service)(), void (*usb_idle)());

  void init();                             // pins only; the card is found in poll()
  void on_probe(bool present, bool gdb);   // result of each periodic chip probe
  void poll(bool gdb);                     // every main-loop iteration

  // SdService: monitor commands and Host I/O for the gdb server.
  int monitor_status(char* out, int max) override;
  int monitor_id(char* out, int max) override;
  int monitor_ls(const char* dir, char* out, int max) override;
  int hostio_open(const char* path, uint32_t flags) override;
  int hostio_close(int fd) override;
  int hostio_pread(int fd, uint32_t offset, uint8_t* buf, uint32_t count) override;
  int hostio_pwrite(int fd, uint32_t offset, const uint8_t* data, uint32_t count) override;
  int hostio_unlink(const char* path) override;

 private:
  enum SdState   { SD_NONE, SD_LIST, SD_IDS, SD_READY };
  enum ChipState { CHIP_ABSENT, CHIP_PENDING, CHIP_STALE, CHIP_FAILED, CHIP_READ };
  enum ReadResult { R_OK, R_LOST, R_DIFF, R_SIZE, R_ABORT };

  // SD card
  void sd_poll(uint32_t now, bool gdb);
  void sd_mount(uint32_t now);
  void sd_list();
  void sd_id_step();
  void sd_lost(const char* why);
  bool sd_error(int fresult);              // true: the card was given up
  void finish_scan();
  bool load_image(SdImage& im);
  int  find_backup(uint32_t id);
  bool make_backup_dir();
  bool write_backup(const char* path);
  bool append_log(const char* status);
  void decide_backup();

  // Target chip
  bool chip_halted();
  bool chip_ok();
  void restore_run();
  ReadResult read_pass(uint8_t* dst, const uint8_t* cmp, uint32_t* crc, uint32_t progress_base, bool abortable);
  ReadResult read_flash_checked(uint8_t* buf, uint32_t* crc, bool have_expect, uint32_t expect,
                                bool abortable);
  bool identify(bool abortable, bool have_expect, uint32_t expect);
  bool read_failed(const char* op_text);
  void remember_chip(const char* what);

  // Button, flashing
  void button_poll(uint32_t now);
  const char* flash_refusal();
  void do_flash();
  void flash_failed(const char* op_text, const char* image_name);

  // UI
  void begin_op(const char* label, uint32_t total);
  void end_op(const char* label, bool error = false);
  void refresh_ui();

  RVDebug*  rvd;
  WCHFlash* flash;
  void (*service)();
  uint32_t  fsize;                 // size of the chip's flash in bytes
  uint32_t  reported_kb = 0;       // flash size the last chip reported (KB)

  // SD card state
  SdState     sd_state = SD_NONE;
  uint32_t    next_mount_ms = 0;
  uint32_t    last_alive_ms = 0;
  uint32_t    last_id_ms = 0;
  int         mount_failures = 0;
  char        sd_msg[40] = "no card";    // why there is no card, for `monitor sd`
  int         fat_type = 0;
  SdImageList list = {};
  int         selected = 0;
  int         id_cursor = 0;
  char        keep_name[SD_NAME_MAX] = "";   // selection to restore after a re-read

  // Host I/O
  bool host_open = false;
  bool host_writing = false;
  bool host_in_images = false;     // the open file lies directly in /ch32

  // Chip state
  ChipState   chip_state = CHIP_ABSENT;
  int         present_run = 0;
  int         absent_run = 0;
  uint32_t    chip_id = 0;
  bool        chip_blank = false;
  ForthIdent  chip_ident = {};
  SdOutcome   chip_outcome = OUT_NONE;
  bool        chip_decided = false;          // backup decision made and logged
  int         backup_tries = 0;
  char        chip_image_name[SD_NAME_MAX] = "";
  const char* chip_fail_note = "read failed";

  // For `monitor sd`
  char last_chip[112] = "none";
  char last_flash[80] = "none";

  // Button
  ButtonFsm btn;
  uint32_t  last_btn_ms = 0;
  bool      holding = false;
  bool      result_showing = false;
  bool      swallow_short = false;

  bool      gdb_prev = false;
  bool      ui_dirty = true;
  uint32_t  ui_ms = 0;
};
