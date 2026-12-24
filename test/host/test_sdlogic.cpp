// Host tests for SdLogic and HostIo (run with test/host/run.sh).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

#include "HostIo.h"
#include "SdLogic.h"

static int checks = 0;
static int failures = 0;

#define CHECK(cond)                                                        \
  do {                                                                     \
    checks++;                                                              \
    if (!(cond)) {                                                         \
      failures++;                                                          \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
    }                                                                      \
  } while (0)

#define CHECK_STR(got, want)                                               \
  do {                                                                     \
    checks++;                                                              \
    std::string g_ = (got), w_ = (want);                                   \
    if (g_ != w_) {                                                        \
      failures++;                                                          \
      printf("FAIL %s:%d: got \"%s\", want \"%s\"\n", __FILE__, __LINE__,  \
             g_.c_str(), w_.c_str());                                      \
    }                                                                      \
  } while (0)

static const size_t FLASH = 16384;

//------------------------------------------------------------------------------

static void test_crc() {
  CHECK(crc32_update(0, "123456789", 9) == 0xCBF43926u);
  CHECK(crc32_update(0, "", 0) == 0);

  // In pieces gives the same as in one go.
  uint32_t c = crc32_update(0, "1234", 4);
  c = crc32_update(c, "56789", 5);
  CHECK(c == 0xCBF43926u);

  // 16384 bytes of 0xFF: zlib.crc32(b"\xff" * 16384) == 0x690B37D3.
  std::vector<uint8_t> blank(FLASH, 0xFF);
  CHECK(crc32_update(0, blank.data(), FLASH) == 0x690B37D3u);
  CHECK(crc32_fill(0, 0xFF, FLASH) == 0x690B37D3u);
  CHECK(all_ff(blank.data(), FLASH));
  blank[FLASH - 1] = 0xFE;
  CHECK(!all_ff(blank.data(), FLASH));

  // The ID of an image is that of the flash that holds it.
  // zlib.crc32(b"abc" + b"\xff" * 16381) == 0x9E11689C.
  CHECK(flash_image_id("abc", 3, FLASH) == 0x9E11689Cu);
  std::vector<uint8_t> padded(FLASH, 0xFF);
  memcpy(padded.data(), "abc", 3);
  CHECK(flash_image_id("abc", 3, FLASH) == crc32_update(0, padded.data(), FLASH));
  // An empty file is a blank flash, a full-size file is itself.
  CHECK(flash_image_id("", 0, FLASH) == 0x690B37D3u);
  CHECK(flash_image_id(padded.data(), FLASH, FLASH) == 0x9E11689Cu);
  // Longer than the flash: no padding.
  CHECK(flash_image_id("123456789", 9, 4) == 0xCBF43926u);

  // SD card command frames: CMD0 ends in 0x95, CMD8(0x1AA) in 0x87.
  const uint8_t cmd0[5] = {0x40, 0, 0, 0, 0};
  const uint8_t cmd8[5] = {0x48, 0, 0, 0x01, 0xAA};
  CHECK(((sd_crc7(cmd0, 5) << 1) | 1) == 0x95);
  CHECK(((sd_crc7(cmd8, 5) << 1) | 1) == 0x87);
  // CRC-16/XMODEM: "123456789" -> 0x31C3; a block of 512 x 0xFF -> 0x7FA1.
  CHECK(sd_crc16((const uint8_t*)"123456789", 9) == 0x31C3);
  std::vector<uint8_t> block(512, 0xFF);
  CHECK(sd_crc16(block.data(), 512) == 0x7FA1);
}

//------------------------------------------------------------------------------

static void put16(std::vector<uint8_t>& f, size_t at, unsigned v) {
  f[at] = (uint8_t)(v & 0xFF);
  f[at + 1] = (uint8_t)(v >> 8);
}

static void put_magic(std::vector<uint8_t>& f, size_t a) { memcpy(&f[a - 4], "RVF1", 4); }

static void test_forth_ident() {
  ForthIdent id;

  // No magic at all.
  {
    std::vector<uint8_t> f(FLASH, 0xFF);
    CHECK(!forth_ident(f.data(), FLASH, id));
    CHECK(!id.found);
    std::vector<uint8_t> z(FLASH, 0x00);
    CHECK(!forth_ident(z.data(), FLASH, id));
  }

  // Magic, blank name, empty chain: "forth", version 0.
  {
    std::vector<uint8_t> f(FLASH, 0xFF);
    put_magic(f, 0x400);
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK(id.found && id.addr == 0x400);
    CHECK_STR(id.name, "forth");
    CHECK(id.version == 0);
  }

  // A name and several blocks, with a seal in between.
  {
    std::vector<uint8_t> f(FLASH, 0xFF);
    put_magic(f, 0x800);
    memcpy(&f[0x800], "PADDLE", 6);
    put16(f, 0x810, 0x900);     // block 1: 0x810 -> 0x900
    put16(f, 0x900, 0);         // seal: go on at 0x940
    put16(f, 0x940, 0xA00);     // block 2: 0x940 -> 0xA00
    put16(f, 0xA00, 0xA04);     // block 3: the shortest possible
    put16(f, 0xA04, 0xFFFF);    // end
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK_STR(id.name, "PADDLE");
    CHECK(id.version == 3);
    CHECK(id.addr == 0x800);
  }

  // Seals: one at a page boundary skips a whole page; several in a row.
  {
    std::vector<uint8_t> f(FLASH, 0xFF);
    put_magic(f, 0x40);
    memcpy(&f[0x40], "T", 1);
    put16(f, 0x50, 0);          // seal at 0x50 -> 0x80
    put16(f, 0x80, 0);          // seal on a boundary -> 0xC0
    put16(f, 0xC0, 0x100);      // block 1
    put16(f, 0x100, 0);         // seal -> 0x140
    put16(f, 0x140, 0x3FFC);    // block 2
    put16(f, 0x3FFC, 0x4000);   // block 3 ends exactly at the end of the flash
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK_STR(id.name, "T");
    CHECK(id.version == 3);
  }

  // A broken chain ends the count, whatever comes after.
  {
    std::vector<uint8_t> f(FLASH, 0xFF);
    put_magic(f, 0x800);
    memcpy(&f[0x800], "X", 1);
    put16(f, 0x810, 0x900);     // block 1
    put16(f, 0x900, 0x8F0);     // points backwards
    put16(f, 0x8F0, 0x1000);
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK(id.version == 1);

    put16(f, 0x900, 0x902);     // not a multiple of 4
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK(id.version == 1);

    put16(f, 0x900, 0x4004);    // beyond the flash
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK(id.version == 1);

    put16(f, 0x900, 0x900);     // points at itself
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK(id.version == 1);

    put16(f, 0x900, 0xA00);     // repaired
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK(id.version == 2);
  }

  // "RVF1" at a place that is not 4 below a multiple of 64 does not count.
  {
    std::vector<uint8_t> f(FLASH, 0xFF);
    memcpy(&f[0x123], "RVF1", 4);
    memcpy(&f[0x800], "RVF1", 4);      // at a multiple of 64, not before one
    memcpy(&f[0x7F8], "RVF1", 4);      // 8 below
    CHECK(!forth_ident(f.data(), FLASH, id));
  }

  // Magic in the right place but a first cell that cannot be a chain: not
  // this one. The next candidate is taken; of two good ones the lowest.
  {
    std::vector<uint8_t> f(FLASH, 0xFF);
    put_magic(f, 0x400);
    put16(f, 0x410, 0x1235);           // not a multiple of 4
    CHECK(!forth_ident(f.data(), FLASH, id));
    put16(f, 0x410, 0x0100);           // points backwards
    CHECK(!forth_ident(f.data(), FLASH, id));

    put_magic(f, 0xC00);
    memcpy(&f[0xC00], "SECOND", 6);
    put16(f, 0xC10, 0xD00);
    put_magic(f, 0x1000);
    memcpy(&f[0x1000], "THIRD", 5);
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK(id.addr == 0xC00);
    CHECK_STR(id.name, "SECOND");
    CHECK(id.version == 1);
  }

  // Names: all 16 characters used; padding after the name.
  {
    std::vector<uint8_t> f(FLASH, 0xFF);
    put_magic(f, 0x40);
    memcpy(&f[0x40], "ABCDEFGHIJKLMNOP", 16);
    put16(f, 0x50, 0);
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK_STR(id.name, "ABCDEFGHIJKLMNOP");
    CHECK(id.version == 0);

    memset(&f[0x40], 0xFF, 16);
    memcpy(&f[0x40], "a!~", 3);
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK_STR(id.name, "a!~");
  }

  // The last possible A, and a flash too small to hold anything.
  {
    std::vector<uint8_t> f(FLASH, 0xFF);
    put_magic(f, FLASH - 64);
    CHECK(forth_ident(f.data(), FLASH, id));
    CHECK(id.addr == FLASH - 64);
    CHECK(!forth_ident(f.data(), 64, id));
    CHECK(!forth_ident(f.data(), 0, id));
  }

  // Garbage must never hang or read outside: every cell pattern, small flash.
  {
    std::vector<uint8_t> f(256, 0x00);
    put_magic(f, 64);
    for (unsigned v = 0; v < 0x10000; v += 7) {
      for (size_t i = 80; i + 1 < f.size(); i += 2) put16(f, i, v);
      forth_ident(f.data(), f.size(), id);
      CHECK(id.version <= 64);
    }
  }
}

//------------------------------------------------------------------------------

static void test_image_list() {
  CHECK(sd_is_bin_name("a.bin"));
  CHECK(sd_is_bin_name("TETRIS.BIN"));
  CHECK(sd_is_bin_name("My Game v2.Bin"));
  CHECK(!sd_is_bin_name(".bin"));
  CHECK(!sd_is_bin_name("._paddle.bin"));     // macOS resource fork
  CHECK(!sd_is_bin_name("paddle.bin.txt"));
  CHECK(!sd_is_bin_name("paddlebin"));
  CHECK(!sd_is_bin_name(""));

  CHECK(sd_name_cmp("a.bin", "b.bin") < 0);
  CHECK(sd_name_cmp("B.bin", "a.bin") > 0);   // case does not decide the order
  CHECK(sd_name_cmp("a.bin", "A.BIN") != 0);
  CHECK(sd_name_cmp("a.bin", "a.bin") == 0);
  CHECK(sd_name_cmp("a", "ab") < 0);

  static SdImageList list;
  sd_list_clear(list);
  CHECK(sd_list_insert(list, "tetris.bin", 100) == 0);
  CHECK(sd_list_insert(list, "Paddle.bin", 200) == 0);
  CHECK(sd_list_insert(list, "zz.bin", 0) == 2);
  CHECK(sd_list_insert(list, "forth.bin", 16384) == 0);
  CHECK(sd_list_insert(list, "big.bin", 20000) == 0);
  CHECK(list.count == 5);
  CHECK_STR(list.item[0].name, "big.bin");
  CHECK_STR(list.item[1].name, "forth.bin");
  CHECK_STR(list.item[2].name, "Paddle.bin");
  CHECK_STR(list.item[3].name, "tetris.bin");
  CHECK_STR(list.item[4].name, "zz.bin");
  CHECK(list.item[2].size == 200);
  CHECK(sd_list_find_name(list, "tetris.bin") == 3);
  CHECK(sd_list_find_name(list, "nope.bin") == -1);

  // IDs: only an image that can be flashed is "the same as the chip".
  CHECK(sd_list_find_id(list, 0, FLASH) == -1);
  list.item[0].id = 0x1111; list.item[0].flags = IMG_ID_VALID;    // too big
  list.item[1].id = 0x2222; list.item[1].flags = IMG_ID_VALID;
  list.item[3].id = 0x2222; list.item[3].flags = IMG_ID_VALID;    // same content
  list.item[4].id = 0x4444; list.item[4].flags = IMG_ID_VALID;    // empty file
  CHECK(sd_list_find_id(list, 0x1111, FLASH) == -1);
  CHECK(sd_list_find_id(list, 0x2222, FLASH) == 1);
  CHECK(sd_list_find_id(list, 0x4444, FLASH) == -1);
  CHECK(sd_list_find_id(list, 0, FLASH) == -1);                   // item 2 has no ID yet
  CHECK(!sd_image_flashable(list.item[0], FLASH));
  CHECK(sd_image_flashable(list.item[1], FLASH));
  list.item[1].flags |= IMG_ERROR;
  CHECK(sd_list_find_id(list, 0x2222, FLASH) == 3);

  // More than 64: the first 64 by name stay, whatever the order they come in.
  sd_list_clear(list);
  for (int i = 99; i >= 0; i--) {
    char name[16];
    snprintf(name, sizeof(name), "img%02d.bin", (i * 37) % 100);   // scrambled
    sd_list_insert(list, name, (uint32_t)i);
  }
  CHECK(list.count == SD_MAX_IMAGES);
  CHECK(list.dropped == 100 - SD_MAX_IMAGES);
  CHECK_STR(list.item[0].name, "img00.bin");
  CHECK_STR(list.item[63].name, "img63.bin");
  bool sorted = true;
  for (int i = 1; i < list.count; i++) sorted = sorted && sd_name_cmp(list.item[i - 1].name, list.item[i].name) < 0;
  CHECK(sorted);
  CHECK(sd_list_insert(list, "zzz.bin", 1) == -1);
  CHECK(sd_list_insert(list, "aaa.bin", 1) == 0);
  CHECK(list.count == SD_MAX_IMAGES);
  CHECK_STR(list.item[63].name, "img62.bin");

  // A name longer than the list stores is cut, not overrun.
  sd_list_clear(list);
  std::string longname(200, 'x');
  sd_list_insert(list, longname.c_str(), 1);
  CHECK(strlen(list.item[0].name) == SD_NAME_MAX - 1);
}

//------------------------------------------------------------------------------

static std::string shorten(const char* name, size_t width) {
  char out[64];
  sd_shorten_name(name, out, width);
  return out;
}

static std::string size_text(uint32_t n) {
  char out[16];
  sd_fmt_size(n, out, sizeof(out));
  return out;
}

static void test_text() {
  CHECK_STR(shorten("paddle.bin", 12), "paddle.bin");
  CHECK_STR(shorten("paddle.bin", 10), "paddle.bin");
  CHECK_STR(shorten("paddle.bin", 8), "paddle");            // the .bin goes first
  CHECK_STR(shorten("tetris-ntsc-v12.bin", 15), "tetris-ntsc-v12");
  CHECK_STR(shorten("tetris-ntsc-v12.bin", 12), "tetris-n~v12");
  CHECK_STR(shorten("tetris-ntsc-v12.bin", 8), "tetr~v12");
  CHECK_STR(shorten("tetris-ntsc-v12.bin", 5), "tetr~");
  CHECK_STR(shorten("tetris-ntsc-v12.bin", 1), "~");
  CHECK_STR(shorten("tetris-ntsc-v12.bin", 0), "");
  CHECK_STR(shorten("readme-long-name.txt", 10), "readme~txt");
  for (size_t w = 0; w < 40; w++) CHECK(shorten("a-very-long-image-file-name-v3.bin", w).size() <= w);

  CHECK_STR(size_text(0), "0B");
  CHECK_STR(size_text(999), "999B");
  CHECK_STR(size_text(1000), "0.9K");
  CHECK_STR(size_text(1024), "1K");
  CHECK_STR(size_text(3200), "3.1K");
  CHECK_STR(size_text(16384), "16K");
  CHECK_STR(size_text(16000), "15.6K");
  CHECK_STR(size_text(70000), "68.3K");
  CHECK_STR(size_text(500000), "488K");
  CHECK_STR(size_text(5u * 1024 * 1024), "5M");
  CHECK_STR(size_text(0xFFFFFFFFu), "4095M");

  char row[64];
  sd_fmt_sel_row(row, 30, 1, 5, "paddle.bin", 16384, SEL_EQ_CHIP);
  CHECK_STR(row, ">2/5 paddle.bin 16K = chip");
  sd_fmt_sel_row(row, 30, 0, 1, "paddle.bin", 3200, SEL_NONE);
  CHECK_STR(row, ">1/1 paddle.bin 3.1K");
  sd_fmt_sel_row(row, 30, 11, 64, "tetris-ntsc-v12.bin", 70000, SEL_TOO_BIG);
  CHECK_STR(row, ">12/64 tetri~v12 68.3K too big");
  CHECK(strlen(row) == 30);
  sd_fmt_sel_row(row, 30, 0, 3, "empty.bin", 0, SEL_EMPTY);
  CHECK_STR(row, ">1/3 empty.bin 0B empty");
  sd_fmt_sel_row(row, 30, 2, 3, "new.bin", 1024, SEL_PENDING);
  CHECK_STR(row, ">3/3 new.bin 1K ...");
  sd_fmt_sel_row(row, 30, 63, 64, "a-very-long-image-file-name-v3.bin", 16384, SEL_EQ_CHIP);
  CHECK_STR(row, ">64/64 a-very-l~-v3 16K = chip");
  CHECK(strlen(row) == 30);

  ForthIdent none = {};
  ForthIdent paddle = {};
  paddle.found = true;
  strcpy(paddle.name, "PADDLE");
  paddle.version = 6;

  sd_fmt_id_row(row, 30, true, false, 0x1A2B3C4Du, &none, "tetris.bin", true);
  CHECK_STR(row, "ID 1A2B3C4D tetris.bin");
  sd_fmt_id_row(row, 30, true, false, 0x690B37D3u, nullptr, "blank", false);
  CHECK_STR(row, "ID 690B37D3 blank");
  sd_fmt_id_row(row, 30, true, false, 0x1A2B3C4Du, &paddle, "saved", false);
  CHECK_STR(row, "PADDLE v6 1A2B3C4D saved");
  sd_fmt_id_row(row, 30, true, false, 0x1A2B3C4Du, &paddle, "paddle-v6.bin", true);
  CHECK_STR(row, "PADDLE v6 1A2B3C4D paddle-v6");       // 11 columns left
  sd_fmt_id_row(row, 30, true, false, 0x0000ABCDu, &paddle, "", false);
  CHECK_STR(row, "PADDLE v6 0000ABCD");
  sd_fmt_id_row(row, 30, false, false, 0, nullptr, "no chip", false);
  CHECK_STR(row, "ID -------- no chip");
  sd_fmt_id_row(row, 30, false, true, 0, &paddle, "not read (gdb)", false);
  CHECK_STR(row, "ID ???????? not read (gdb)");

  // The longest name and a long version: the ID is still whole, the file
  // name is left out when there is no room worth using.
  ForthIdent longest = {};
  longest.found = true;
  strcpy(longest.name, "ABCDEFGHIJKLMNOP");
  longest.version = 12;
  sd_fmt_id_row(row, 30, true, false, 0x1A2B3C4Du, &longest, "paddle.bin", true);
  CHECK_STR(row, "ABCDEFGHIJKLMNOP v12 1A2B3C4D");
  longest.version = 1234;
  sd_fmt_id_row(row, 30, true, false, 0x1A2B3C4Du, &longest, "x.bin", true);
  CHECK(strlen(row) <= 30);
}

//------------------------------------------------------------------------------

static void test_backup() {
  // Blank wins, then an image of the card, then an existing backup.
  CHECK(sd_backup_decide(true, -1, false) == BK_SKIP_BLANK);
  CHECK(sd_backup_decide(true, 3, true) == BK_SKIP_BLANK);
  CHECK(sd_backup_decide(false, 0, false) == BK_SKIP_IMAGE);
  CHECK(sd_backup_decide(false, 2, true) == BK_SKIP_IMAGE);
  CHECK(sd_backup_decide(false, -1, true) == BK_SKIP_KNOWN);
  CHECK(sd_backup_decide(false, -1, false) == BK_WRITE);

  CHECK(sd_outcome_allows_flash(OUT_BLANK));
  CHECK(sd_outcome_allows_flash(OUT_IMAGE));
  CHECK(sd_outcome_allows_flash(OUT_KNOWN));
  CHECK(sd_outcome_allows_flash(OUT_SAVED));
  CHECK(!sd_outcome_allows_flash(OUT_UNSAVED));
  CHECK(!sd_outcome_allows_flash(OUT_NONE));

  char path[64];
  ForthIdent none = {};
  sd_backup_path(0x1A2B3C4Du, &none, path, sizeof(path));
  CHECK_STR(path, "/ch32/backup/1A2B3C4D.bin");
  sd_backup_path(0x00000ABCu, nullptr, path, sizeof(path));
  CHECK_STR(path, "/ch32/backup/00000ABC.bin");

  ForthIdent f = {};
  f.found = true;
  strcpy(f.name, "PADDLE");
  f.version = 6;
  sd_backup_path(0x1A2B3C4Du, &f, path, sizeof(path));
  CHECK_STR(path, "/ch32/backup/PADDLE-v6-1A2B3C4D.bin");
  strcpy(f.name, "a/b:c*d?e.f g");
  f.version = 0;
  sd_backup_path(0x1A2B3C4Du, &f, path, sizeof(path));
  CHECK_STR(path, "/ch32/backup/a_b_c_d_e_f_g-v0-1A2B3C4D.bin");
  strcpy(f.name, "Tetris-2_x+y");
  f.version = 123;
  sd_backup_path(0xFFFFFFFFu, &f, path, sizeof(path));
  CHECK_STR(path, "/ch32/backup/Tetris-2_x+y-v123-FFFFFFFF.bin");
  strcpy(f.name, "ABCDEFGHIJKLMNOP");
  f.version = 65535;
  sd_backup_path(0x1A2B3C4Du, &f, path, sizeof(path));
  CHECK_STR(path, "/ch32/backup/ABCDEFGHIJKLMNOP-v65535-1A2B3C4D.bin");

  // "Already stored" goes by the CRC at the end of the name alone.
  CHECK(sd_backup_name_matches("1A2B3C4D.bin", 0x1A2B3C4Du));
  CHECK(sd_backup_name_matches("1a2b3c4d.BIN", 0x1A2B3C4Du));
  CHECK(sd_backup_name_matches("PADDLE-v6-1A2B3C4D.bin", 0x1A2B3C4Du));
  CHECK(sd_backup_name_matches("anything1A2B3C4D.bin", 0x1A2B3C4Du));
  CHECK(!sd_backup_name_matches("PADDLE-v6-1A2B3C4E.bin", 0x1A2B3C4Du));
  CHECK(!sd_backup_name_matches("1A2B3C4D.bin.txt", 0x1A2B3C4Du));
  CHECK(!sd_backup_name_matches("A2B3C4D.bin", 0x1A2B3C4Du));
  CHECK(!sd_backup_name_matches("log.txt", 0x1A2B3C4Du));
  CHECK(!sd_backup_name_matches("", 0x1A2B3C4Du));
  CHECK(sd_backup_name_matches("00000ABC.bin", 0xABCu));
  CHECK(!sd_backup_name_matches("ABC.bin", 0xABCu));

  char text[80];
  sd_outcome_text(OUT_SAVED, nullptr, text, sizeof(text));       CHECK_STR(text, "saved");
  sd_outcome_text(OUT_KNOWN, nullptr, text, sizeof(text));       CHECK_STR(text, "known");
  sd_outcome_text(OUT_BLANK, nullptr, text, sizeof(text));       CHECK_STR(text, "blank");
  sd_outcome_text(OUT_IMAGE, "tetris.bin", text, sizeof(text));  CHECK_STR(text, "image tetris.bin");
  sd_outcome_text(OUT_UNSAVED, nullptr, text, sizeof(text));     CHECK_STR(text, "not saved");

  strcpy(f.name, "PADDLE");
  f.version = 6;
  sd_ident_token(&f, text, sizeof(text));       CHECK_STR(text, "PADDLE-v6");
  sd_ident_token(&none, text, sizeof(text));    CHECK_STR(text, "-");
  sd_ident_token(nullptr, text, sizeof(text));  CHECK_STR(text, "-");
}

static uint32_t next_number(const std::string& tail, bool whole, bool* nl = nullptr) {
  return sd_log_next_number(tail.data(), tail.size(), whole, nl);
}

static void test_log() {
  char line[160];
  int n = sd_log_format(line, sizeof(line), 17, 0x1A2B3C4Du, 16384, "-", "image tetris.bin");
  CHECK_STR(line, "17 1A2B3C4D 16384 - image tetris.bin\n");
  CHECK(n == (int)strlen(line));
  sd_log_format(line, sizeof(line), 18, 0x00C0FFEEu, 16384, "PADDLE-v6", "saved");
  CHECK_STR(line, "18 00C0FFEE 16384 PADDLE-v6 saved\n");

  bool nl = true;
  CHECK(next_number("", true, &nl) == 1);
  CHECK(!nl);
  CHECK(next_number("1 1A2B3C4D 16384 - saved\n", true, &nl) == 2);
  CHECK(!nl);
  CHECK(next_number("1 1A2B3C4D 16384 - saved\n2 690B37D3 16384 - blank\n", true) == 3);
  CHECK(next_number("1 1A2B3C4D 16384 - saved\r\n41 690B37D3 16384 - blank\r\n", true) == 42);
  // Our own lines round-trip.
  std::string log;
  for (uint32_t i = 1; i <= 300; i++) {
    CHECK(next_number(log, true) == i);
    sd_log_format(line, sizeof(line), next_number(log, true), i * 0x01010101u, 16384, "forth-v3", "known");
    log += line;
    // ... also when only the end of the file is looked at.
    std::string tail = log.size() > 512 ? log.substr(log.size() - 512) : log;
    CHECK(next_number(tail, tail.size() == log.size()) == i + 1);
  }

  // No line feed at the end (a write that was cut): continue on a new line.
  CHECK(next_number("7 1A2B3C4D 16384 - saved", true, &nl) == 8);
  CHECK(nl);
  // A cut last line is skipped, the one before counts.
  CHECK(next_number("7 1A2B3C4D 16384 - saved\n8 1A2B", true, &nl) == 8);
  CHECK(nl);
  // Lines someone else wrote are skipped.
  CHECK(next_number("5 1A2B3C4D 16384 - saved\nhello\n\n# note\n", true) == 6);
  CHECK(next_number("hello\nworld\n", true, &nl) == 1);
  CHECK(!nl);
  CHECK(next_number("12 not-an-id 1\n", true) == 1);
  CHECK(next_number("12 1a2b3c4d 16384 - saved\n", true) == 1);   // IDs are upper case
  // The first line of a window that starts in the middle of the file may be
  // the end of a longer line: it only counts when the window is the file.
  CHECK(next_number("44 1A2B3C4D 16384 - saved\n", false) == 1);
  CHECK(next_number("44 1A2B3C4D 16384 - saved\n", true) == 45);
  CHECK(next_number("4D 16384 - saved\n9 1A2B3C4D 16384 - known\n", false) == 10);
  // Blank lines at the end.
  CHECK(next_number("3 1A2B3C4D 16384 - saved\n\n\n", true) == 4);
}

//------------------------------------------------------------------------------

struct Press {
  ButtonFsm btn;
  uint32_t  t = 0;
  std::string seen;

  // Holds the raw level for `ms` (sampled every 25 ms) and notes the events.
  void hold(bool level, uint32_t ms) {
    for (uint32_t n = ms / 25; n > 0; n--, t += 25) note(btn.update(level, t));
  }
  void note(BtnEvent e) {
    static const char* const names[] = {"", "D", "S", "H", "L", "C"};
    seen += names[e];
  }
};

static void test_button() {
  { // Short press: selected on release.
    Press p;
    p.hold(false, 200); p.hold(true, 300);
    CHECK_STR(p.seen, "D");
    p.hold(false, 200);
    CHECK_STR(p.seen, "DS");
  }
  { // Just under the limit is still short, just over is not.
    Press p;
    p.hold(false, 100); p.hold(true, 475); p.hold(false, 100);
    CHECK_STR(p.seen, "DS");
    Press q;
    q.hold(false, 100); q.hold(true, 600); q.hold(false, 100);
    CHECK_STR(q.seen, "DHC");
  }
  { // Long press: flash at 1.5 s, once, and nothing on release.
    Press p;
    p.hold(false, 100); p.hold(true, 1400);
    CHECK_STR(p.seen, "DH");
    CHECK(p.btn.held_ms(p.t) >= 1300 && p.btn.held_ms(p.t) <= 1400);
    p.hold(true, 200);
    CHECK_STR(p.seen, "DHL");
    p.hold(true, 3000);
    p.hold(false, 500);
    CHECK_STR(p.seen, "DHL");
    CHECK(p.btn.held_ms(p.t) == 0);
  }
  { // Released before the bar is full: cancelled, no flash.
    Press p;
    p.hold(false, 100); p.hold(true, 1300); p.hold(false, 300);
    CHECK_STR(p.seen, "DHC");
    p.hold(true, 100); p.hold(false, 100);          // and the next press is normal
    CHECK_STR(p.seen, "DHCDS");
  }
  { // Bounce: single odd samples change nothing.
    Press p;
    p.hold(false, 100);
    p.hold(true, 25); p.hold(false, 100);           // a spike
    CHECK_STR(p.seen, "");
    p.hold(true, 200);
    p.hold(false, 25); p.hold(true, 100);           // a drop-out while held
    p.hold(false, 100);
    CHECK_STR(p.seen, "DS");
  }
  { // A drop-out must not restart or end a long press.
    Press p;
    p.hold(false, 100); p.hold(true, 1000); p.hold(false, 25); p.hold(true, 800); p.hold(false, 100);
    CHECK_STR(p.seen, "DHL");
  }
  { // Down at start (or after lockout): ignored until it has been released.
    Press p;
    p.hold(true, 3000);
    CHECK_STR(p.seen, "");
    p.hold(false, 100); p.hold(true, 100); p.hold(false, 100);
    CHECK_STR(p.seen, "DS");
  }
  { // lockout() in the middle of a press swallows the rest of it.
    Press p;
    p.hold(false, 100); p.hold(true, 700);
    CHECK_STR(p.seen, "DH");
    p.btn.lockout();
    CHECK(p.btn.held_ms(p.t) == 0);
    p.hold(true, 3000); p.hold(false, 100);
    CHECK_STR(p.seen, "DH");
    p.hold(true, 2000);
    CHECK_STR(p.seen, "DHDHL");
  }
  { // A main loop that stood still: the hold is announced before the flash.
    Press p;
    p.hold(false, 100); p.hold(true, 100);
    CHECK_STR(p.seen, "D");
    p.t += 5000;
    p.note(p.btn.update(true, p.t));
    CHECK_STR(p.seen, "DH");
    p.t += 25;
    p.note(p.btn.update(true, p.t));
    CHECK_STR(p.seen, "DHL");
  }
  { // The millisecond counter wrapping around does not matter.
    Press p;
    p.t = 0xFFFFFF00u;
    p.hold(false, 100); p.hold(true, 2000);
    CHECK_STR(p.seen, "DHL");
  }
}

//------------------------------------------------------------------------------

static std::string hex(const std::string& s) {
  static const char digits[] = "0123456789abcdef";
  std::string out;
  for (unsigned char c : s) { out += digits[c >> 4]; out += digits[c & 15]; }
  return out;
}

static VFileRequest parse(const std::string& body) {
  VFileRequest rq;
  vfile_parse(body.data(), body.size(), rq);
  return rq;
}

static void test_vfile_parse() {
  VFileRequest rq = parse("setfs:0");
  CHECK(rq.op == VFileRequest::SETFS);

  rq = parse("open:" + hex("paddle.bin") + ",601,1c0");
  CHECK(rq.op == VFileRequest::OPEN);
  CHECK_STR(rq.path, "paddle.bin");
  CHECK(rq.flags == (FILEIO_O_WRONLY | FILEIO_O_CREAT | FILEIO_O_TRUNC));
  CHECK(rq.mode == 0x1c0);

  rq = parse("open:" + hex("backup/log.txt") + ",0,0");
  CHECK(rq.op == VFileRequest::OPEN);
  CHECK_STR(rq.path, "backup/log.txt");
  CHECK(rq.flags == FILEIO_O_RDONLY);

  CHECK(parse("open:" + hex("a") + ",0").op == VFileRequest::BAD);            // no mode
  CHECK(parse("open:,0,0").op == VFileRequest::BAD);                          // no name
  CHECK(parse("open:" + hex("a") + "z,0,0").op == VFileRequest::BAD);         // not hex
  CHECK(parse("open:616,0,0").op == VFileRequest::BAD);                       // odd digits
  CHECK(parse("open:" + hex("a") + ",0,0,0").op == VFileRequest::BAD);        // too much
  CHECK(parse("open:" + hex(std::string("a\0b", 3)) + ",0,0").op == VFileRequest::BAD);
  CHECK(parse("open:" + hex(std::string(HOSTIO_PATH_MAX - 1, 'x')) + ",0,0").op == VFileRequest::OPEN);
  CHECK(parse("open:" + hex(std::string(HOSTIO_PATH_MAX, 'x')) + ",0,0").op == VFileRequest::BAD);

  rq = parse("close:3");
  CHECK(rq.op == VFileRequest::CLOSE && rq.fd == 3);
  CHECK(parse("close:").op == VFileRequest::BAD);
  CHECK(parse("close:3,4").op == VFileRequest::BAD);

  rq = parse("pread:3,1000,2f00");
  CHECK(rq.op == VFileRequest::PREAD && rq.fd == 3 && rq.count == 0x1000 && rq.offset == 0x2f00);
  CHECK(parse("pread:3,1000").op == VFileRequest::BAD);
  CHECK(parse("pread:3,100000000,0").op == VFileRequest::BAD);                // 9 digits

  // pwrite: everything after the second comma is data, any bytes at all.
  std::string data;
  for (int i = 0; i < 256; i++) data += (char)i;
  data += ",,#$}*";
  std::string packet = "pwrite:3,40," + data;     // rq.data points into it
  vfile_parse(packet.data(), packet.size(), rq);
  CHECK(rq.op == VFileRequest::PWRITE && rq.fd == 3 && rq.offset == 0x40);
  CHECK(rq.data_len == data.size());
  CHECK(rq.data_len == data.size() && memcmp(rq.data, data.data(), data.size()) == 0);
  rq = parse("pwrite:3,0,");
  CHECK(rq.op == VFileRequest::PWRITE && rq.data_len == 0);
  CHECK(parse("pwrite:3,0").op == VFileRequest::BAD);

  rq = parse("unlink:" + hex("old.bin"));
  CHECK(rq.op == VFileRequest::UNLINK);
  CHECK_STR(rq.path, "old.bin");
  CHECK(parse("unlink:").op == VFileRequest::BAD);

  CHECK(parse("fstat:3").op == VFileRequest::UNSUPPORTED);
  CHECK(parse("readlink:" + hex("a")).op == VFileRequest::UNSUPPORTED);
  CHECK(parse("").op == VFileRequest::UNSUPPORTED);
  CHECK(parse("openx").op == VFileRequest::UNSUPPORTED);
}

static std::string clean(const char* in, bool* ok = nullptr, bool* is_root = nullptr, bool* in_root = nullptr) {
  char out[HOSTIO_PATH_MAX + 2] = "?";
  bool r = hostio_clean_path(in, out, sizeof(out), is_root, in_root);
  if (ok) *ok = r;
  return r ? out : "<rejected>";
}

static std::string parent(const char* clean_path, int i) {
  char out[HOSTIO_PATH_MAX + 2] = "?";
  return hostio_parent_dir(clean_path, i, out, sizeof(out)) ? out : "<none>";
}

static void test_folders() {
  // Which files are images: those directly in /ch32.
  CHECK(hostio_path_in_dir("/ch32/paddle.bin", SD_IMAGE_DIR));
  CHECK(hostio_path_in_dir("/CH32/Paddle.BIN", SD_IMAGE_DIR));      // FAT ignores case
  CHECK(!hostio_path_in_dir("/ch32/backup/1A2B3C4D.bin", SD_IMAGE_DIR));
  CHECK(!hostio_path_in_dir("/paddle.bin", SD_IMAGE_DIR));          // the root is not ours
  CHECK(!hostio_path_in_dir("/ch32", SD_IMAGE_DIR));
  CHECK(!hostio_path_in_dir("/ch32/", SD_IMAGE_DIR));
  CHECK(!hostio_path_in_dir("/ch32x/paddle.bin", SD_IMAGE_DIR));
  CHECK(!hostio_path_in_dir("/ch3", SD_IMAGE_DIR));
  CHECK(!hostio_path_in_dir("/", SD_IMAGE_DIR));
  CHECK(!hostio_path_in_dir("/backup/ch32/x.bin", SD_IMAGE_DIR));
  CHECK(hostio_path_in_dir("/ch32/backup/log.txt", SD_BACKUP_DIR));
  CHECK_STR(SD_LOG_PATH, std::string(SD_BACKUP_DIR) + "/log.txt");
  CHECK(hostio_path_in_dir(SD_BACKUP_DIR, SD_IMAGE_DIR));           // the backups are a subfolder

  // The folders above a path, for making them when a file is created.
  CHECK(hostio_parent_count("/") == 0);
  CHECK(hostio_parent_count("/x.bin") == 0);
  CHECK(hostio_parent_count("/ch32/x.bin") == 1);
  CHECK(hostio_parent_count("/ch32/backup/x.bin") == 2);
  CHECK(hostio_parent_count("/a/b/c/x.bin") == 3);
  CHECK(HOSTIO_MKDIR_LEVELS == 2);
  CHECK_STR(parent("/x.bin", 0), "<none>");
  CHECK_STR(parent("/ch32/x.bin", 0), "/ch32");
  CHECK_STR(parent("/ch32/x.bin", 1), "<none>");
  CHECK_STR(parent("/ch32/backup/log.txt", 0), "/ch32");
  CHECK_STR(parent("/ch32/backup/log.txt", 1), "/ch32/backup");
  CHECK_STR(parent("/ch32/backup/log.txt", 2), "<none>");
  CHECK_STR(parent("/ch32/backup/log.txt", -1), "<none>");
  char small[6];
  CHECK(hostio_parent_dir("/ch32/x.bin", 0, small, sizeof(small)));
  CHECK_STR(small, "/ch32");
  CHECK(!hostio_parent_dir("/ch32/x.bin", 0, small, 5));            // does not fit
}

static void test_paths() {
  bool ok, is_root, in_root;
  CHECK_STR(clean("paddle.bin", &ok, &is_root, &in_root), "/paddle.bin");
  CHECK(ok && !is_root && in_root);
  CHECK_STR(clean("/paddle.bin"), "/paddle.bin");
  CHECK_STR(clean("backup/log.txt", &ok, &is_root, &in_root), "/backup/log.txt");
  CHECK(ok && !is_root && !in_root);
  CHECK_STR(clean("//backup///log.txt/"), "/backup/log.txt");
  CHECK_STR(clean("./backup/./log.txt"), "/backup/log.txt");
  CHECK_STR(clean("My Game v2.bin"), "/My Game v2.bin");
  CHECK_STR(clean("", &ok, &is_root, &in_root), "/");
  CHECK(ok && is_root && !in_root);
  CHECK_STR(clean("/", &ok, &is_root), "/");
  CHECK(is_root);
  CHECK_STR(clean("."), "/");

  CHECK_STR(clean(".."), "<rejected>");
  CHECK_STR(clean("../x.bin"), "<rejected>");
  CHECK_STR(clean("backup/../../x.bin"), "<rejected>");
  CHECK_STR(clean("backup/.."), "<rejected>");
  CHECK_STR(clean("a\\b.bin"), "<rejected>");
  CHECK_STR(clean("0:x.bin"), "<rejected>");          // FatFs volume prefix
  CHECK_STR(clean("x*.bin"), "<rejected>");
  CHECK_STR(clean("x?.bin"), "<rejected>");
  CHECK_STR(clean("x\n.bin"), "<rejected>");
  CHECK_STR(clean("..bin"), "/..bin");                // a name, not a parent
  CHECK_STR(clean("a..b"), "/a..b");

  std::string longest(HOSTIO_PATH_MAX, 'x');
  CHECK_STR(clean(longest.c_str()), "/" + longest);
  std::string too_long(HOSTIO_PATH_MAX + 1, 'x');
  CHECK_STR(clean(too_long.c_str()), "<rejected>");
}

static void test_escape() {
  const uint8_t plain[] = {'a', 'b', 0, 0xFF, '+', '-'};
  CHECK(gdb_escaped_len(plain, sizeof(plain)) == sizeof(plain));
  const uint8_t special[] = {'#', '$', '}', '*', 'x'};
  CHECK(gdb_escaped_len(special, sizeof(special)) == 9);

  CHECK(gdb_fit_escaped(special, sizeof(special), 100) == 5);
  CHECK(gdb_fit_escaped(special, sizeof(special), 9) == 5);
  CHECK(gdb_fit_escaped(special, sizeof(special), 8) == 4);
  CHECK(gdb_fit_escaped(special, sizeof(special), 7) == 3);   // "*" would be cut in two
  CHECK(gdb_fit_escaped(special, sizeof(special), 1) == 0);
  CHECK(gdb_fit_escaped(special, sizeof(special), 0) == 0);
  CHECK(gdb_fit_escaped(plain, sizeof(plain), 3) == 3);

  char text[16];
  CHECK(hex_decode("7364206c73", 10, text, sizeof(text)) == 5);
  CHECK_STR(text, "sd ls");
  CHECK(hex_decode("7364", 4, text, sizeof(text)) == 2);
  CHECK_STR(text, "sd");
  CHECK(hex_decode("", 0, text, sizeof(text)) == 0);
  CHECK(hex_decode("736", 3, text, sizeof(text)) == -1);
  CHECK(hex_decode("zz", 2, text, sizeof(text)) == -1);
  CHECK(hex_decode("7364206c73", 10, text, 5) == -1);          // does not fit
}

//------------------------------------------------------------------------------

int main(int argc, char** argv) {
  // `--id FILE FLASHSIZE`: print the flash ID of a file (for run.sh's
  // comparison with Python's zlib).
  if (argc == 4 && strcmp(argv[1], "--id") == 0) {
    FILE* f = fopen(argv[2], "rb");
    if (!f) return 2;
    std::vector<uint8_t> data;
    uint8_t buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.insert(data.end(), buf, buf + n);
    fclose(f);
    printf("%08lX\n", (unsigned long)flash_image_id(data.data(), data.size(), (size_t)atol(argv[3])));
    return 0;
  }

  test_crc();
  test_forth_ident();
  test_image_list();
  test_text();
  test_backup();
  test_log();
  test_button();
  test_vfile_parse();
  test_paths();
  test_folders();
  test_escape();

  printf("test_sdlogic: %d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
