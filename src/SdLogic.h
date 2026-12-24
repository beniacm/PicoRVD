// SdLogic.h — the parts of the SD-card flasher that need no hardware.
//
// Everything in here is plain C++ with no Pico SDK or FatFs dependency, so it
// also compiles on a PC: see test/host/ for the tests. SdFlasher.cpp (the part
// that talks to the card, the button and the target chip) is built on top.
#pragma once
#include <stddef.h>
#include <stdint.h>

//------------------------------------------------------------------------------
// Checksums

// CRC-32 as in zlib (polynomial 0xEDB88320). Start with crc = 0 and feed the
// data in any number of pieces.
uint32_t crc32_update(uint32_t crc, const void* data, size_t len);
// Continues a CRC-32 over `count` bytes of the same value.
uint32_t crc32_fill(uint32_t crc, uint8_t value, size_t count);

// The "flash ID" of an image file: the CRC-32 of the file padded with 0xFF up
// to the size of the chip's flash, so a chip that holds the image has the same
// ID as the image. (A file longer than the flash: CRC-32 of the file as it is.)
uint32_t flash_image_id(const void* data, size_t len, size_t flash_size);

bool all_ff(const void* data, size_t len);

// SD card (SPI mode) checksums: CRC-7 of a command frame, CRC-16 of a data block.
uint8_t  sd_crc7(const uint8_t* data, size_t len);
uint16_t sd_crc16(const uint8_t* data, size_t len);

//------------------------------------------------------------------------------
// Identity of a Forth image (project rvpc-forth).
//
// At an address A that is a multiple of 64 the four bytes before it are the
// magic "RVF1"; A..A+15 is the program's name (printable ASCII padded with
// 0xFF, all 0xFF = no name) and from A+16 runs the chain of saved blocks: each
// block starts with a 16-bit little-endian cell that holds the address of the
// next one; a 0 cell is a "seal" (go on at the next multiple of 64). Every
// block counts as one version.

#define FORTH_NAME_MAX 16

struct ForthIdent {
  bool     found;                     // the flash holds a Forth image
  uint32_t addr;                      // A
  char     name[FORTH_NAME_MAX + 1];  // "forth" when the name field is blank
  uint32_t version;                   // number of saved blocks
};

bool forth_ident(const uint8_t* flash, size_t flash_size, ForthIdent& out);

//------------------------------------------------------------------------------
// Where things are on the card. Nothing of ours lives in the root: the card
// may be a general one with unrelated *.bin files and folders on it.
#define SD_IMAGE_DIR   "/ch32"            // the images: *.bin directly in here
#define SD_BACKUP_DIR  "/ch32/backup"     // backups of chip content, and the log
#define SD_LOG_PATH    "/ch32/backup/log.txt"

// Image list: the *.bin files of the folder SD_IMAGE_DIR, sorted by name.

#define SD_MAX_IMAGES 64
#define SD_NAME_MAX   48    // longest stored file name + 1 (longer: 8.3 alias)

enum : uint8_t {
  IMG_ID_VALID = 1,   // id (and forth_*) are known
  IMG_ERROR    = 2,   // could not be read
  IMG_FORTH    = 4,   // carries a Forth identity
};

struct SdImage {
  char     name[SD_NAME_MAX];
  uint32_t size;
  uint32_t id;
  uint8_t  flags;
  char     forth_name[FORTH_NAME_MAX + 1];
  uint32_t forth_version;
};

struct SdImageList {
  SdImage item[SD_MAX_IMAGES];
  int     count;
  int     dropped;    // *.bin files that did not fit in the list
};

void sd_list_clear(SdImageList& list);
bool sd_is_bin_name(const char* name);            // "*.bin", any case, not ".*"
int  sd_name_cmp(const char* a, const char* b);   // case-insensitive order
// Sorted insert. Returns the index, or -1 when the list is full and the name
// sorts after everything in it (the list keeps the first SD_MAX_IMAGES names).
int  sd_list_insert(SdImageList& list, const char* name, uint32_t size);
int  sd_list_find_name(const SdImageList& list, const char* name);
// First image that can be flashed and has this ID, or -1.
int  sd_list_find_id(const SdImageList& list, uint32_t id, uint32_t flash_size);
bool sd_image_flashable(const SdImage& im, uint32_t flash_size);

//------------------------------------------------------------------------------
// Text for the LCD

// Shortens a file name to at most `width` characters: the ".bin" goes first,
// then the middle of the name ("tetris-n~v12"). `out` needs width + 1 bytes.
void sd_shorten_name(const char* name, char* out, size_t width);
// "16K", "3.1K", "512B", "2M" — at most 6 characters.
void sd_fmt_size(uint32_t bytes, char* out, size_t n);

enum SdSelNote { SEL_NONE, SEL_EQ_CHIP, SEL_TOO_BIG, SEL_EMPTY, SEL_PENDING, SEL_ERROR };
// ">2/5 name 16K = chip", at most `width` characters (out: width + 1 bytes).
void sd_fmt_sel_row(char* out, size_t width, int index, int count,
                    const char* name, uint32_t size, SdSelNote note);
// "ID 1A2B3C4D note" or, for a Forth image, "PADDLE v6 1A2B3C4D note". The
// note is cut to the room that is left; `note_is_file` shortens it as a file
// name. have_id false: "ID -------- note" (unknown: "ID ???????? note").
void sd_fmt_id_row(char* out, size_t width, bool have_id, bool unknown, uint32_t id,
                   const ForthIdent* ident, const char* note, bool note_is_file);

//------------------------------------------------------------------------------
// Backups

enum SdOutcome : uint8_t {
  OUT_NONE,      // nothing decided yet
  OUT_BLANK,     // flash is all 0xFF
  OUT_IMAGE,     // same ID as an image of the card
  OUT_KNOWN,     // a backup with this ID was already on the card
  OUT_SAVED,     // backup written now
  OUT_UNSAVED,   // could not be saved (no card, card error)
};
inline bool sd_outcome_allows_flash(SdOutcome o) {
  return o == OUT_BLANK || o == OUT_IMAGE || o == OUT_KNOWN || o == OUT_SAVED;
}

enum SdBackupAction { BK_SKIP_BLANK, BK_SKIP_IMAGE, BK_SKIP_KNOWN, BK_WRITE };
// What to do with a chip's content: `image_index` is the image with the
// same ID (-1: none), `backup_found` says a file for this ID with the right
// size is already in the backup folder.
SdBackupAction sd_backup_decide(bool blank, int image_index, bool backup_found);

// "/ch32/backup/1A2B3C4D.bin", or "/ch32/backup/PADDLE-v6-1A2B3C4D.bin" for a
// Forth image.
void sd_backup_path(uint32_t id, const ForthIdent* ident, char* out, size_t n);
// Is `fname` (a name in the backup folder) a backup of this ID? True for any name that
// ends in "<ID>.bin".
bool sd_backup_name_matches(const char* fname, uint32_t id);
// "saved", "known", "image <name>", "blank", "not saved".
void sd_outcome_text(SdOutcome o, const char* image_name, char* out, size_t n);
// "PADDLE-v6", or "-" when there is no Forth identity.
void sd_ident_token(const ForthIdent* ident, char* out, size_t n);

// log.txt: one line per identified chip, "<n> <ID> <size> <ident> <status>".
// Finds the number for the next line from the end of the existing file:
// `tail` is the last `len` bytes of it, `whole_file` says they are all of it.
// *needs_newline is set when the file does not end in a line feed.
uint32_t sd_log_next_number(const char* tail, size_t len, bool whole_file, bool* needs_newline);
int      sd_log_format(char* out, size_t n, uint32_t number, uint32_t id, uint32_t size,
                       const char* ident_token, const char* status);

//------------------------------------------------------------------------------
// The one button. Feed it the raw button level at a steady 20..50 Hz.

enum BtnEvent {
  BTN_NONE,
  BTN_DOWN,     // pressed (debounced)
  BTN_SHORT,    // released within short_max_ms
  BTN_HOLD,     // still down after short_max_ms: a long press has begun
  BTN_LONG,     // still down after long_ms (reported once)
  BTN_CANCEL,   // released after BTN_HOLD but before BTN_LONG
};

struct ButtonFsm {
  uint32_t short_max_ms = 500;
  uint32_t long_ms      = 1500;
  uint8_t  debounce     = 2;      // equal samples needed to accept a change

  BtnEvent update(bool raw, uint32_t now_ms);
  // Time the button has been down, 0 when it is up or locked out.
  uint32_t held_ms(uint32_t now_ms) const;
  // Forget the current press: nothing is reported until the button has been
  // seen released again.
  void lockout();

 private:
  bool     pressed   = false;   // debounced level
  bool     armed     = false;   // released since start / lockout()
  uint8_t  run       = 0;
  uint32_t t_down    = 0;
  bool     hold_sent = false;
  bool     long_sent = false;
};
