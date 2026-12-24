// Simulation test for the SD flasher: the real SdFlasher.cpp, SdCard.cpp and
// FatFs run on the PC against
//   * a simulated SD card (SPI mode, CRC-checked) that holds a real FAT image
//     made with mkfs.vfat + mcopy, and
//   * a simulated CH32V003 behind stand-ins for RVDebug and WCHFlash.
// The test plays a session: card in and out, chips coming and going, button
// presses, a flash, faults in the middle of things, and file transfer as the
// gdb server does it. Afterwards run.sh checks the card image with fsck.vfat
// and compares the files on it with what this test says they must be.
//
// The card is a general one: its root holds an unrelated other.bin and a
// folder Backup, which must be neither used nor touched. The images are in
// /ch32. If the card has no /ch32, the test puts the images there itself the
// way `remote put` does (FILES_DIR holds them in both cases).
//
//   test_sdflasher_sim CARD.img FILES_DIR OUT_A.img OUT_B.img EXPECT.txt
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <deque>
#include <string>
#include <vector>

#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "tusb.h"

#include "Button.h"
#include "Display.h"
#include "RVDebug.h"
#include "SdCard.h"
#include "SdFlasher.h"
#include "WCHFlash.h"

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

#define CHECK_HAS(text, part)                                              \
  do {                                                                     \
    checks++;                                                              \
    std::string t_ = (text), p_ = (part);                                  \
    if (t_.find(p_) == std::string::npos) {                                \
      failures++;                                                          \
      printf("FAIL %s:%d: \"%s\" not in:\n%s\n", __FILE__, __LINE__,       \
             p_.c_str(), t_.c_str());                                      \
    }                                                                      \
  } while (0)

static const uint32_t FLASH = 16384;

//------------------------------------------------------------------------------
// Time: owned by the test. Every look at the clock moves it a little, so that
// loops that wait for a time limit end.

static uint64_t now_us = 1000000;
uint32_t time_us_32() { now_us += 2; return (uint32_t)now_us; }
absolute_time_t get_absolute_time() { return now_us; }
uint32_t to_ms_since_boot(absolute_time_t t) { return (uint32_t)(t / 1000); }

//------------------------------------------------------------------------------
// The simulated SD card.

struct SimCard {
  std::vector<uint8_t> img;
  bool inserted = false;
  bool cs_high = true;
  bool spi_mode = false;
  bool ready = false;
  bool crc = false;
  bool app = false;
  int  acmd41_left = 0;
  std::deque<uint8_t> out;
  uint8_t cmd[6];
  int  cmd_n = 0;
  enum { IDLE, WAIT_TOKEN, DATA } wstate = IDLE;
  uint32_t wlba = 0;
  std::vector<uint8_t> wbuf;

  // Faults
  int pull_after_writes = -1;     // the card is pulled out before this many more writes
  int corrupt_reads = 0;          // flip a bit in the next n blocks sent
  int reject_writes = 0;          // answer "CRC error" to the next n blocks received
  const std::vector<uint8_t>* spoil = nullptr;   // blocks of this content are stored with a wrong bit
  long reads = 0, writes = 0, crc_errors_seen = 0;

  void insert() { inserted = true; spi_mode = ready = crc = app = false; out.clear(); cmd_n = 0; wstate = IDLE; }
  void pull()   { inserted = false; }

  void r1(uint8_t v) { out.push_back(0xFF); out.push_back(v); }

  void execute() {
    uint8_t idx = cmd[0] & 0x3F;
    uint32_t arg = ((uint32_t)cmd[1] << 24) | ((uint32_t)cmd[2] << 16) | ((uint32_t)cmd[3] << 8) | cmd[4];
    bool crc_ok = (uint8_t)((sd_crc7(cmd, 5) << 1) | 1) == cmd[5];
    uint8_t idle = ready ? 0x00 : 0x01;
    bool was_app = app;
    app = false;

    if (idx == 0) {
      if (!crc_ok) return;
      spi_mode = true; ready = false; crc = false; acmd41_left = 3;
      r1(0x01);
      return;
    }
    if (!spi_mode) return;                       // not talking SPI yet
    if ((crc || idx == 8) && !crc_ok) { crc_errors_seen++; r1(idle | 0x08); return; }

    switch (idx) {
      case 8:  r1(idle); out.push_back(0); out.push_back(0); out.push_back(1); out.push_back(arg & 0xFF); break;
      case 59: crc = arg & 1; r1(idle); break;
      case 55: app = true; r1(idle); break;
      case 41:
        if (!was_app) { r1(idle | 0x04); break; }
        if (--acmd41_left <= 0) ready = true;
        r1(ready ? 0x00 : 0x01);
        break;
      case 58: r1(idle); out.push_back(0xC0); out.push_back(0xFF); out.push_back(0x80); out.push_back(0x00); break;
      case 16: r1(idle); break;
      case 13: r1(idle); out.push_back(0x00); break;
      case 17: {
        if (!ready) { r1(0x05); break; }
        if ((uint64_t)arg * 512 + 512 > img.size()) { r1(0x40); break; }
        reads++;
        r1(0x00);
        out.push_back(0xFF);
        out.push_back(0xFE);
        const uint8_t* p = &img[(size_t)arg * 512];
        uint16_t c = sd_crc16(p, 512);
        for (int i = 0; i < 512; i++) out.push_back(p[i]);
        if (corrupt_reads > 0) { corrupt_reads--; out[out.size() - 200] ^= 0x10; }
        out.push_back((uint8_t)(c >> 8));
        out.push_back((uint8_t)c);
        break;
      }
      case 24:
        if (!ready) { r1(0x05); break; }
        if (pull_after_writes == 0) { pull(); pull_after_writes = -1; return; }
        if (pull_after_writes > 0) pull_after_writes--;
        if ((uint64_t)arg * 512 + 512 > img.size()) { r1(0x40); break; }
        r1(0x00);
        wstate = WAIT_TOKEN;
        wlba = arg;
        break;
      default: r1(idle | 0x04); break;           // illegal command
    }
  }

  uint8_t xfer(uint8_t mosi) {
    if (!inserted || cs_high) return 0xFF;
    uint8_t miso = 0xFF;
    if (!out.empty()) { miso = out.front(); out.pop_front(); }

    if (wstate == WAIT_TOKEN) {
      if (mosi == 0xFE) { wstate = DATA; wbuf.clear(); }
      return miso;
    }
    if (wstate == DATA) {
      wbuf.push_back(mosi);
      if (wbuf.size() == 514) {
        wstate = IDLE;
        uint16_t c = (uint16_t)((wbuf[512] << 8) | wbuf[513]);
        bool ok = !crc || sd_crc16(wbuf.data(), 512) == c;
        if (reject_writes > 0) { reject_writes--; ok = false; }
        if (ok) {
          memcpy(&img[(size_t)wlba * 512], wbuf.data(), 512);
          for (size_t off = 0; spoil && off + 512 <= spoil->size(); off += 512) {
            if (memcmp(wbuf.data(), spoil->data() + off, 512) == 0) { img[(size_t)wlba * 512 + 100] ^= 0x01; break; }
          }
          writes++;
          out.push_back(0xE5);                   // data accepted
          for (int i = 0; i < 5; i++) out.push_back(0x00);   // busy
        } else {
          out.push_back(0xEB);                   // CRC error
        }
      }
      return miso;
    }
    if (cmd_n == 0) {
      if ((mosi & 0xC0) == 0x40) { cmd[0] = mosi; cmd_n = 1; }
      return miso;
    }
    cmd[cmd_n++] = mosi;
    if (cmd_n == 6) { cmd_n = 0; execute(); }
    return miso;
  }
};

static SimCard card;

unsigned spi_init(spi_inst_t*, unsigned baud) { return baud; }
unsigned spi_set_baudrate(spi_inst_t*, unsigned baud) { return baud; }
int spi_write_read_blocking(spi_inst_t*, const uint8_t* src, uint8_t* dst, size_t len) {
  for (size_t i = 0; i < len; i++) dst[i] = card.xfer(src[i]);
  now_us += 2 * len;
  return (int)len;
}
int spi_write_blocking(spi_inst_t*, const uint8_t* src, size_t len) {
  for (size_t i = 0; i < len; i++) card.xfer(src[i]);
  now_us += 2 * len;
  return (int)len;
}
int spi_read_blocking(spi_inst_t*, uint8_t tx, uint8_t* dst, size_t len) {
  for (size_t i = 0; i < len; i++) dst[i] = card.xfer(tx);
  now_us += 2 * len;
  return (int)len;
}

void gpio_init(uint) {}
void gpio_set_dir(uint, bool) {}
void gpio_pull_up(uint) {}
void gpio_set_function(uint, int) {}
void gpio_put(uint pin, bool value) { if (pin == SD_PIN_CS) card.cs_high = value; }

//------------------------------------------------------------------------------
// The simulated chip, behind the RVDebug / WCHFlash calls SdFlasher makes.

struct SimChip {
  bool present = false;
  bool halted = false;
  uint8_t flash[FLASH];
  int resets = 0;
  int halts = 0;
  long writes = 0, erases = 0;
  int vanish_after_reads = -1;    // the chip goes away after this many more block reads
  int vanish_after_writes = -1;
  int drop_write = -1;            // this many writes from now, one page does not take the data
  int flip_reads = 0;             // one wrong bit in each of the next n block reads
  uint32_t reported_kb = 16;
  bool wrote_while_running = false;
} chip;

RVDebug::RVDebug(Bus* dmi, int reg_count) : dmi(dmi), reg_count(reg_count) {}
RVDebug::~RVDebug() {}
void RVDebug::init() {}
bool RVDebug::halt() { if (chip.present) { chip.halted = true; chip.halts++; } now_us += 500; return true; }
bool RVDebug::resume() { if (chip.present) chip.halted = false; return true; }
bool RVDebug::reset() { if (chip.present) { chip.halted = true; chip.resets++; } now_us += 2000; return true; }
bool RVDebug::clear_err() { return true; }
uint32_t RVDebug::get_dpc() { return 0x00000123; }
void RVDebug::set_dmcontrol(Reg_DMCONTROL r) { if (chip.present && r.RESUMEREQ) chip.halted = false; }
Reg_DMSTATUS RVDebug::get_dmstatus() {
  if (!chip.present) return Reg_DMSTATUS(0xFFFFFFFF);
  Reg_DMSTATUS s(0);
  s.VERSION = 2;
  s.AUTHENTICATED = 1;
  s.ANYHALTED = s.ALLHALTED = chip.halted;
  s.ANYRUNNING = s.ALLRUNNING = !chip.halted;
  return s;
}
Reg_ABSTRACTCS RVDebug::get_abstractcs() {
  return Reg_ABSTRACTCS(chip.present ? 0x08000002 : 0xFFFFFFFF);
}
uint32_t RVDebug::get_mem_u32(uint32_t addr) {
  if (!chip.present || !chip.halted) return 0xFFFFFFFF;
  if (addr == 0x1FFFF7E0) return 0xFFFF0000u | chip.reported_kb;
  return 0;
}
void RVDebug::get_block_aligned(uint32_t addr, void* data, int size) {
  now_us += 20000;                // about what 1 KB over SWIO takes
  if (chip.vanish_after_reads == 0) { chip.present = false; chip.vanish_after_reads = -1; }
  if (chip.vanish_after_reads > 0) chip.vanish_after_reads--;
  if (!chip.present || !chip.halted || addr < 0x08000000 || addr - 0x08000000 + (uint32_t)size > FLASH) {
    memset(data, 0xFF, (size_t)size);
    return;
  }
  memcpy(data, chip.flash + (addr - 0x08000000), (size_t)size);
  if (chip.flip_reads > 0) { chip.flip_reads--; ((uint8_t*)data)[7] ^= 0x04; }
}

WCHFlash::WCHFlash(RVDebug* rvd, int flash_size) : rvd(rvd), flash_size(flash_size) {}
void WCHFlash::wipe_sector(uint32_t addr) {
  now_us += 3000;
  if (!chip.present) return;
  if (!chip.halted) { chip.wrote_while_running = true; return; }
  memset(chip.flash + addr, 0xFF, 1024);
  chip.erases++;
}
void WCHFlash::write_flash(uint32_t addr, void* blob, int size) {
  now_us += 5000;
  if (chip.vanish_after_writes == 0) { chip.present = false; chip.vanish_after_writes = -1; }
  if (chip.vanish_after_writes > 0) chip.vanish_after_writes--;
  if (!chip.present) return;
  if (!chip.halted) { chip.wrote_while_running = true; return; }
  if (chip.drop_write >= 0 && chip.drop_write-- == 0) return;
  for (int i = 0; i < size; i++) chip.flash[addr + (uint32_t)i] &= ((uint8_t*)blob)[i];   // flash only clears bits
  chip.writes++;
}

//------------------------------------------------------------------------------
// The rest of the firmware SdFlasher touches.

volatile ChipStatus g_status = {};
SdUiStatus g_sdui = {};
void status_set_op(const char* label, bool error) {
  strncpy((char*)g_status.op, label, sizeof(g_status.op) - 1);
  g_status.op_error = error;
  g_status.op_seq = g_status.op_seq + 1;
}
void status_target_seen(bool present) { g_status.target_present = present; }

static bool button_down = false;
bool bootsel_button_pressed() { return button_down; }

static bool gdb = false;
bool tud_cdc_n_connected(uint8_t) { return gdb; }

static long service_calls = 0;
static long connect_at_call = -1;       // gdb connects at this call of service()
static uint32_t max_bar_pct = 0;
static void service() {
  service_calls++;
  if (service_calls == connect_at_call) gdb = true;
  if (g_status.flash_total) {
    uint32_t pct = g_status.flash_written * 100 / g_status.flash_total;
    if (pct > max_bar_pct) max_bar_pct = pct;
  }
}
static void usb_idle() {}

//------------------------------------------------------------------------------
// Driving it the way main.cpp does.

static SdFlasher* sdf = nullptr;
static int probe_div = 0;

static void run_ms(int ms) {
  for (int i = 0; i < ms; i++) {
    now_us += 1000;
    if (++probe_div >= 400) {
      probe_div = 0;
      status_target_seen(chip.present);
      sdf->on_probe(chip.present, gdb);
    }
    sdf->poll(gdb);
  }
}

static std::string op() { return (const char*)g_status.op; }
static std::string status() {
  static char text[1984];
  sdf->monitor_status(text, sizeof(text));
  return text;
}
static void press(int ms) {
  button_down = true;
  run_ms(ms);
  button_down = false;
  run_ms(300);
}

static std::vector<uint8_t> read_file(const std::string& path) {
  std::vector<uint8_t> data;
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) { printf("cannot read %s\n", path.c_str()); exit(2); }
  uint8_t buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.insert(data.end(), buf, buf + n);
  fclose(f);
  return data;
}

static void write_file(const std::string& path, const std::vector<uint8_t>& data) {
  FILE* f = fopen(path.c_str(), "wb");
  if (!f || fwrite(data.data(), 1, data.size(), f) != data.size()) { printf("cannot write %s\n", path.c_str()); exit(2); }
  fclose(f);
}

static std::vector<uint8_t> padded(std::vector<uint8_t> data) {
  data.resize(FLASH, 0xFF);
  return data;
}

static std::vector<uint8_t> noise(uint32_t seed) {
  std::vector<uint8_t> data(FLASH);
  for (auto& b : data) { seed = seed * 1664525u + 1013904223u; b = (uint8_t)(seed >> 24); }
  return data;
}

static uint32_t id_of(const std::vector<uint8_t>& content) { return crc32_update(0, content.data(), content.size()); }

static std::string hex8(uint32_t v) {
  char s[16];
  snprintf(s, sizeof(s), "%08lX", (unsigned long)v);
  return s;
}

// A chip with this content is connected (after any other was taken away).
static void attach(const std::vector<uint8_t>& content) {
  chip.present = false;
  run_ms(2000);
  memcpy(chip.flash, content.data(), FLASH);
  chip.halted = false;
  chip.present = true;
}

static bool chip_holds(const std::vector<uint8_t>& content) { return memcmp(chip.flash, content.data(), FLASH) == 0; }

// What must be on the card at the end, for run.sh to check: "path crc32 size".
static std::vector<std::string> expect_files;
static std::vector<std::string> expect_log;
static void expect_backup(const std::string& name, const std::vector<uint8_t>& content) {
  char line[160];
  snprintf(line, sizeof(line), "file backup/%s %08lX %u", name.c_str(), (unsigned long)id_of(content), (unsigned)content.size());
  expect_files.push_back(line);
}
static void expect_logged(const std::vector<uint8_t>& content, const std::string& ident, const std::string& what) {
  char line[200];
  snprintf(line, sizeof(line), "log %u %08lX %u %s %s", (unsigned)expect_log.size() + 1, (unsigned long)id_of(content),
           (unsigned)FLASH, ident.c_str(), what.c_str());
  expect_log.push_back(line);
}

static void write_expectations(const std::string& path) {
  FILE* f = fopen(path.c_str(), "w");
  if (!f) exit(2);
  for (auto& l : expect_files) fprintf(f, "%s\n", l.c_str());
  for (auto& l : expect_log) fprintf(f, "%s\n", l.c_str());
  fclose(f);
}

// Presses the button until the wanted image is selected.
static void select_image(const std::string& name) {
  for (int i = 0; i < 20; i++) {
    if (std::string(g_sdui.sel_row).find(" " + name + " ") != std::string::npos) return;
    press(100);
  }
  CHECK(!"image not found by pressing");
}

//------------------------------------------------------------------------------

int main(int argc, char** argv) {
  if (argc != 6) { printf("usage: %s CARD.img FILES_DIR OUT_A.img OUT_B.img EXPECT.txt\n", argv[0]); return 2; }
  const std::string files = argv[2];
  card.img = read_file(argv[1]);

  const auto blink = padded(read_file(files + "/blink.bin"));
  const auto forth = padded(read_file(files + "/forth.bin"));
  const auto longname = padded(read_file(files + "/a-long-image-file-name-for-testing-v3.bin"));
  const auto x1 = noise(1), x2 = noise(2), x3 = noise(3), x4 = noise(4);
  const std::vector<uint8_t> blank(FLASH, 0xFF);

  RVDebug rvd(nullptr, 16);
  WCHFlash flash(&rvd, FLASH);
  sdf = new SdFlasher(&rvd, &flash, service, usb_idle);
  sdf->init();

  //----------------------------------------
  // Nothing there: no card, no chip. Looking for a card must be cheap.
  {
    uint64_t t0 = now_us;
    run_ms(5000);
    uint64_t spent = now_us - t0 - 5000 * 1000;      // beyond the 5 s themselves
    CHECK(spent < 100 * 1000);
    CHECK_STR(g_sdui.sd, "no SD");
    CHECK_STR(g_sdui.id_row, "ID -------- no chip");
    CHECK_STR(g_sdui.sel_row, "> no SD card");
    CHECK_HAS(status(), "SD: not mounted (no card)");
    CHECK_HAS(status(), "chip: none");
    CHECK_HAS(status(), "flash: none");
    press(100);                                      // nothing to select
    press(1700);                                     // nothing to flash
    CHECK_STR(op(), "NO IMAGE");
  }

  //----------------------------------------
  // A card and no chip: it is mounted and read, and nothing is written to it.
  // The root's other.bin (it would fit a chip) is not an image.
  bool upload_mode = false;
  static char text[1984];
  {
    card.insert();
    run_ms(4000);
    upload_mode = (std::string(g_sdui.sd) == "SD 0");
    if (upload_mode) {
      CHECK_STR(g_sdui.sel_row, "> no /ch32/*.bin");
      CHECK_HAS(status(), ", 0 images\n");
      CHECK_HAS(status(), "selected: none\n");
      press(100);
      press(1700);
      CHECK_STR(op(), "NO IMAGE");
    } else {
      CHECK_STR(g_sdui.sd, "SD 6");
    }
    CHECK(status().find("other.bin") == std::string::npos);
    sdf->monitor_ls("", text, sizeof(text));
    CHECK_HAS(text, "other.bin 16201\n");
    CHECK_HAS(text, "Backup/\n");
    CHECK(upload_mode == (std::string(text).find("ch32/") == std::string::npos));
    CHECK_HAS(text, upload_mode ? "2 entries in /\n" : "3 entries in /\n");
    CHECK(card.writes == 0);
    card.pull();
    run_ms(2500);
    CHECK_STR(g_sdui.sd, "no SD");
  }

  //----------------------------------------
  // A chip, still no card: it is read and it runs again, but nothing can be
  // saved.
  attach(x1);
  run_ms(1500);
  CHECK(chip.halts == 1 && chip.resets == 1 && !chip.halted);
  CHECK_STR(g_sdui.id_row, "ID " + hex8(id_of(x1)) + " NOT SAVED");
  CHECK_STR(op(), "CHIP not saved");
  CHECK_HAS(status(), "chip: " + hex8(id_of(x1)) + " 16384 not saved (current)");
  run_ms(5000);
  CHECK(chip.halts == 1);                            // once, not again and again

  //----------------------------------------
  // The card goes in: mounted, listed, and the waiting content is stored.
  card.insert();
  run_ms(4000);
  if (upload_mode) {
    // No /ch32 on this card. Storing the chip's content made it, and the
    // backup folder in it; the images now come the way `remote put` brings
    // them (a folder that is missing is made on the way).
    CHECK_STR(g_sdui.sd, "SD 0");
    CHECK_STR(g_sdui.sel_row, "> no /ch32/*.bin");
    CHECK_STR(g_sdui.id_row, "ID " + hex8(id_of(x1)) + " saved");
    sdf->monitor_ls("", text, sizeof(text));
    CHECK_HAS(text, "ch32/\n");
    CHECK_HAS(text, "3 entries in /\n");
    sdf->monitor_ls("ch32", text, sizeof(text));
    CHECK_HAS(text, "backup/\n");
    CHECK_HAS(text, "1 entries in /ch32\n");
    for (const char* name : {"blink.bin", "forth.bin", "a-long-image-file-name-for-testing-v3.bin", "big.bin",
                             "empty.bin", "zz-this-file-name-is-far-too-long-for-the-list-of-images-0001.bin",
                             "notes.txt", "._blink.bin", "sub/inner.bin"}) {
      std::string base = name;
      if (base.find('/') != std::string::npos) base = base.substr(base.find('/') + 1);
      const auto data = read_file(files + "/" + base);
      int fd = sdf->hostio_open((std::string("ch32/") + name).c_str(), FILEIO_O_WRONLY | FILEIO_O_CREAT | FILEIO_O_TRUNC);
      CHECK(fd >= 0);
      for (size_t off = 0; off < data.size(); off += 3000) {
        uint32_t n = (uint32_t)(data.size() - off < 3000 ? data.size() - off : 3000);
        CHECK(sdf->hostio_pwrite(fd, (uint32_t)off, data.data() + off, n) == (int)n);
      }
      CHECK(sdf->hostio_close(fd) == 0);
    }
    run_ms(4000);
  }
  CHECK_STR(g_sdui.sd, "SD 6");
  {
    std::string s = status();
    CHECK_HAS(s, "SD: mounted FAT");
    CHECK_HAS(s, ", 6 images\n");
    CHECK_HAS(s, "*1 a-long-image-file-name-for-testing-v3.bin 300 " + hex8(id_of(longname)) + "\n");
    CHECK_HAS(s, " 2 big.bin 20000 -------- too big\n");
    CHECK_HAS(s, " 3 blink.bin 1000 " + hex8(id_of(blink)) + "\n");
    CHECK_HAS(s, " 4 empty.bin 0 -------- empty\n");
    CHECK_HAS(s, " 5 forth.bin 16384 " + hex8(id_of(forth)) + " PADDLE v2\n");
    CHECK_HAS(s, " 6 ZZ-THI~1.BIN 64 ");            // name too long for the list: 8.3 alias
    CHECK_HAS(s, "selected: 1 a-long-image-file-name-for-testing-v3.bin\n");
    CHECK_HAS(s, "chip: " + hex8(id_of(x1)) + " 16384 saved (current)");
    CHECK(s.find("notes") == std::string::npos && s.find("._") == std::string::npos && s.find("sub") == std::string::npos);
    CHECK(s.find("other.bin") == std::string::npos && s.find("inner") == std::string::npos);
  }
  CHECK_STR(g_sdui.id_row, "ID " + hex8(id_of(x1)) + " saved");
  CHECK_STR(g_sdui.sel_row, ">1/6 a-long-image-fil~-v3 300B");
  CHECK_STR(op(), "CHIP saved");
  CHECK(chip.halts == 1);                            // from the copy in RAM, no second read
  expect_backup(hex8(id_of(x1)) + ".bin", x1);
  expect_logged(x1, "-", "saved");

  //----------------------------------------
  // The same content again: known. An image of the card: named. Blank: blank.
  attach(x1);
  run_ms(3000);
  CHECK_STR(g_sdui.id_row, "ID " + hex8(id_of(x1)) + " known");
  CHECK_STR(op(), "CHIP known");
  expect_logged(x1, "-", "known");

  attach(forth);
  run_ms(3000);
  CHECK_STR(g_sdui.id_row, "PADDLE v2 " + hex8(id_of(forth)) + " forth.bin");
  CHECK_STR(op(), "CHIP = image");
  CHECK_HAS(status(), " 5 forth.bin 16384 " + hex8(id_of(forth)) + " PADDLE v2 = chip\n");
  CHECK_HAS(status(), "chip: " + hex8(id_of(forth)) + " 16384 PADDLE v2 image forth.bin (current)");
  expect_logged(forth, "PADDLE-v2", "image forth.bin");

  attach(blank);
  run_ms(3000);
  CHECK_STR(g_sdui.id_row, "ID 690B37D3 blank");
  CHECK_STR(op(), "CHIP blank");
  expect_logged(blank, "-", "blank");

  // A Forth image that is not on the card: stored under its name and version.
  auto tetris = forth;
  memcpy(&tetris[0x800], "TETRIS", 6);
  tetris[0xA00] = 0x00; tetris[0xA01] = 0x0B;       // one more saved block: 0xA00 -> 0xB00
  attach(tetris);
  run_ms(3000);
  CHECK_STR(g_sdui.id_row, "TETRIS v3 " + hex8(id_of(tetris)) + " saved");
  expect_backup("TETRIS-v3-" + hex8(id_of(tetris)) + ".bin", tetris);
  expect_logged(tetris, "TETRIS-v3", "saved");
  // ... and found again by its CRC although the file has a longer name.
  attach(tetris);
  run_ms(3000);
  CHECK_STR(g_sdui.id_row, "TETRIS v3 " + hex8(id_of(tetris)) + " known");
  expect_logged(tetris, "TETRIS-v3", "known");

  //----------------------------------------
  // The button. Short presses walk through the list and wrap around.
  {
    std::string first = g_sdui.sel_row;
    press(100);
    CHECK_STR(g_sdui.sel_row, ">2/6 big.bin 19.5K too big");
    press(100);
    CHECK_STR(g_sdui.sel_row, ">3/6 blink.bin 0.9K");
    press(100); press(100); press(100);
    CHECK_HAS(g_sdui.sel_row, ">6/6 ");
    press(100);
    CHECK_STR(g_sdui.sel_row, first);
    CHECK(chip_holds(tetris) && chip.writes == 0 && chip.erases == 0);
  }

  // What cannot be flashed says so, as soon as the hold begins.
  select_image("big.bin");
  press(1700);
  CHECK_STR(op(), "IMAGE TOO BIG");
  select_image("empty.bin");
  press(1700);
  CHECK_STR(op(), "IMAGE EMPTY");
  CHECK(g_status.op_error);
  CHECK(chip_holds(tetris) && chip.erases == 0);

  // Let go before the bar is full: nothing happens.
  select_image("blink.bin");
  button_down = true;
  run_ms(1000);
  CHECK_STR(op(), "HOLD TO FLASH");
  CHECK(g_status.flash_total > 0 && g_status.flash_written > 0 && g_status.flash_written < g_status.flash_total);
  button_down = false;
  run_ms(300);
  CHECK_STR(op(), "CANCELLED");
  CHECK(g_status.flash_total == 0);
  CHECK(chip_holds(tetris) && chip.erases == 0 && chip.writes == 0);

  // Held to the end: flashed, verified, running, and the result stays.
  {
    int resets = chip.resets;
    max_bar_pct = 0;
    press(1700);
    CHECK(chip_holds(blink));
    CHECK(!chip.halted && chip.resets > resets);
    CHECK(chip.erases == 16);
    CHECK(chip.writes == 16);                        // 1000 bytes: 16 pages, the rest stays erased
    CHECK(max_bar_pct >= 95);
    CHECK_STR(op(), "OK " + hex8(id_of(blink)));
    CHECK(!g_status.op_error);
    CHECK_STR(g_sdui.id_row, "ID " + hex8(id_of(blink)) + " blink.bin");
    CHECK_STR(g_sdui.sel_row, ">3/6 blink.bin 0.9K = chip");
    CHECK_HAS(status(), "flash: OK " + hex8(id_of(blink)) + " blink.bin\n");
    CHECK_HAS(status(), "chip: " + hex8(id_of(blink)) + " 16384 image blink.bin (current)");
    run_ms(5000);
    CHECK_STR(op(), "OK " + hex8(id_of(blink)));     // until a button press
    press(100);
    CHECK_STR(op(), "idle");
    CHECK_STR(g_sdui.sel_row, ">3/6 blink.bin 0.9K = chip");   // that press selected nothing
    press(100);
    CHECK_HAS(g_sdui.sel_row, ">4/6 ");
  }

  // The chip's program rewrote its own flash since it was identified: the
  // new content is stored before the chip is erased.
  {
    auto changed = blink;
    changed[5000] = 0x12; changed[5001] = 0x34;
    memcpy(chip.flash, changed.data(), FLASH);
    select_image("forth.bin");
    press(1700);
    CHECK(chip_holds(forth));
    CHECK_STR(op(), "OK " + hex8(id_of(forth)));
    CHECK_STR(g_sdui.id_row, "PADDLE v2 " + hex8(id_of(forth)) + " forth.bin");
    expect_backup(hex8(id_of(changed)) + ".bin", changed);
    expect_logged(changed, "-", "saved");
    // The result also goes away with the chip.
    chip.present = false;
    run_ms(2000);
    CHECK_STR(op(), "idle");
    CHECK_STR(g_sdui.id_row, "ID -------- no chip");
    press(1700);
    CHECK_STR(op(), "NO CHIP");
  }

  // A long file name works like any other.
  attach(blank);
  run_ms(3000);
  expect_logged(blank, "-", "blank");
  select_image("a-long-image-fil~-v3");
  press(1700);
  CHECK(chip_holds(longname));
  CHECK_STR(op(), "OK " + hex8(id_of(longname)));

  //----------------------------------------
  // Trouble with the chip.

  // It goes away in the middle of being read.
  chip.present = false;
  run_ms(2000);
  memcpy(chip.flash, x2.data(), FLASH);
  chip.halted = false;
  chip.present = true;
  chip.vanish_after_reads = 5;
  run_ms(1000);
  CHECK_STR(op(), "READ ERR lost");
  CHECK(g_status.op_error);
  CHECK_HAS(status(), "chip: error READ ERR lost");
  run_ms(2000);
  CHECK_STR(g_sdui.id_row, "ID -------- no chip");

  // A read with a wrong bit in it: the two passes differ, nothing is stored.
  memcpy(chip.flash, x2.data(), FLASH);
  chip.present = true;
  chip.flip_reads = 1;
  run_ms(1500);
  CHECK_STR(op(), "READ ERR differ");
  CHECK_STR(g_sdui.id_row, "ID ???????? read failed");
  CHECK(!chip.halted);
  {
    int halts = chip.halts;
    run_ms(5000);
    CHECK(chip.halts == halts);                      // not tried again by itself
    // A hold tries again, and this time it works: stored, then flashed.
    select_image("blink.bin");
    press(1700);
    CHECK(chip_holds(blink));
    CHECK_STR(op(), "OK " + hex8(id_of(blink)));
    expect_backup(hex8(id_of(x2)) + ".bin", x2);
    expect_logged(x2, "-", "saved");
  }

  // A chip that is not a 16 KB one is left alone.
  chip.present = false;
  run_ms(2000);
  chip.reported_kb = 32;
  chip.present = true;
  run_ms(1500);
  CHECK_STR(op(), "READ ERR size");
  CHECK_HAS(status(), "chip: error READ ERR size (flash 32K)");
  press(1700);
  CHECK_STR(op(), "READ ERR size");
  CHECK(chip_holds(blink));
  chip.reported_kb = 16;

  // It goes away in the middle of being flashed.
  attach(x1);
  run_ms(3000);
  expect_logged(x1, "-", "known");
  select_image("forth.bin");
  chip.vanish_after_writes = 40;
  press(1700);
  CHECK_STR(op(), "FLASH ERR write");
  CHECK(g_status.op_error);
  CHECK_HAS(status(), "flash: FLASH ERR write forth.bin\n");
  run_ms(2000);
  CHECK_STR(op(), "idle");
  // Back again, half flashed. Whatever it holds now is stored like any other
  // content, and the flash can be repeated.
  chip.halted = false;
  chip.present = true;
  run_ms(3000);
  {
    std::vector<uint8_t> half(chip.flash, chip.flash + FLASH);
    CHECK(half != forth && half != x1);
    expect_backup("PADDLE-v2-" + hex8(id_of(half)) + ".bin", half);   // the identity was already written
    expect_logged(half, "PADDLE-v2", "saved");
    press(1700);
    CHECK(chip_holds(forth));
    CHECK_STR(op(), "OK " + hex8(id_of(forth)));
  }
  // A page that does not take its data: the verify finds it.
  {
    chip.drop_write = 3;
    press(1700);
    CHECK_STR(op(), "VERIFY FAILED");
    CHECK(g_status.op_error);
    CHECK(!chip.halted);
    CHECK_STR(g_sdui.id_row, "ID ???????? flash failed");
    CHECK_HAS(status(), "flash: VERIFY FAILED forth.bin\n");
    std::vector<uint8_t> partial(chip.flash, chip.flash + FLASH);
    CHECK(partial != forth);
    run_ms(3000);
    CHECK_STR(op(), "VERIFY FAILED");                // stays until a button press
    // The next hold flashes again (what the chip holds now is stored first,
    // like any other content that is not on the card).
    press(1700);
    CHECK(chip_holds(forth));
    CHECK_STR(op(), "OK " + hex8(id_of(forth)));
    expect_backup("PADDLE-v2-" + hex8(id_of(partial)) + ".bin", partial);
    expect_logged(partial, "PADDLE-v2", "saved");
  }
  CHECK(!chip.wrote_while_running);

  //----------------------------------------
  // Trouble with the card. It stores something else than it was given: the
  // read-back finds that, the file is removed, and a chip whose content is
  // not safely on the card is not erased.
  {
    const auto x5 = noise(5);
    card.spoil = &x5;
    attach(x5);
    run_ms(4000);
    CHECK_STR(op(), "SD ERR verify");
    CHECK(g_status.op_error);
    CHECK_STR(g_sdui.id_row, "ID " + hex8(id_of(x5)) + " NOT SAVED");
    CHECK_HAS(status(), "chip: " + hex8(id_of(x5)) + " 16384 not saved (SD error) (current)");
    sdf->monitor_ls("ch32/backup", text, sizeof(text));
    CHECK(std::string(text).find(hex8(id_of(x5))) == std::string::npos);
    long erases = chip.erases;
    select_image("blink.bin");
    press(1700);
    CHECK_STR(op(), "NOT BACKED UP");
    CHECK(g_status.op_error);
    CHECK(chip_holds(x5) && chip.erases == erases && !chip.halted);
    sdf->monitor_ls("ch32/backup", text, sizeof(text));
    CHECK(std::string(text).find(hex8(id_of(x5))) == std::string::npos);
    // The card behaves again: the same hold now stores the content and flashes.
    card.spoil = nullptr;
    press(1700);
    CHECK(chip_holds(blink));
    CHECK_STR(op(), "OK " + hex8(id_of(blink)));
    expect_backup(hex8(id_of(x5)) + ".bin", x5);
    expect_logged(x5, "-", "saved");
  }

  // A read that arrives damaged, or a write the card refuses, is repeated.
  {
    long seen = card.reads;
    card.corrupt_reads = 2;
    card.reject_writes = 1;
    attach(x3);
    run_ms(3000);
    CHECK(card.reads > seen);
    CHECK_STR(g_sdui.id_row, "ID " + hex8(id_of(x3)) + " saved");
    CHECK(card.corrupt_reads == 0 && card.reject_writes == 0);
    CHECK_STR(g_sdui.sd, "SD 6");
    expect_backup(hex8(id_of(x3)) + ".bin", x3);
    expect_logged(x3, "-", "saved");
  }

  //----------------------------------------
  // gdb connects while a new chip is being read: the read stops there, the
  // chip runs again, and it is gdb's.
  {
    attach(x3);
    int halts = chip.halts;
    connect_at_call = service_calls + 6;
    run_ms(1500);
    CHECK(gdb);
    CHECK(chip.halts == halts + 1 && !chip.halted);
    CHECK_STR(op(), "idle");
    CHECK(g_status.flash_total == 0);
  }

  // File transfer and monitor commands, as the gdb server calls them.
  gdb = true;
  run_ms(1000);
  CHECK_STR(g_sdui.id_row, "ID ???????? not read (gdb)");
  {
    int halts = chip.halts;
    press(1700);                                     // the button is off
    press(100);
    CHECK(chip.halts == halts && chip_holds(x3));

    std::vector<uint8_t> upload(3000);
    for (size_t i = 0; i < upload.size(); i++) upload[i] = (uint8_t)(i * 13 + 5);
    const auto uploaded = padded(upload);

    const uint32_t CREATE = FILEIO_O_WRONLY | FILEIO_O_CREAT | FILEIO_O_TRUNC;
    CHECK(sdf->hostio_open("../x.bin", FILEIO_O_RDONLY) == -FILEIO_EINVAL);
    CHECK(sdf->hostio_open("ch32/nothere.bin", FILEIO_O_RDONLY) == -FILEIO_ENOENT);
    CHECK(sdf->hostio_open("nodir/new.bin", FILEIO_O_RDONLY) == -FILEIO_ENOENT);
    CHECK(sdf->hostio_open("nodir/new.bin", FILEIO_O_WRONLY) == -FILEIO_ENOENT);     // no O_CREAT: no folder

    // A new file in folders that are not there: they are made, two levels at
    // most. Files outside /ch32 are no images, whatever their names.
    int fd = sdf->hostio_open("tmpa/tmpb/deep.bin", CREATE);
    CHECK(fd >= 0);
    CHECK(sdf->hostio_pwrite(fd, 0, x1.data(), 100) == 100);
    CHECK(sdf->hostio_close(fd) == 0);
    fd = sdf->hostio_open("tmpc/one.bin", CREATE);
    CHECK(fd >= 0);
    CHECK(sdf->hostio_close(fd) == 0);
    CHECK(sdf->hostio_open("ta/tb/tc/three.bin", CREATE) == -FILEIO_ENOENT);
    fd = sdf->hostio_open("inroot.bin", CREATE);
    CHECK(fd >= 0);
    CHECK(sdf->hostio_pwrite(fd, 0, x1.data(), 100) == 100);
    CHECK(sdf->hostio_close(fd) == 0);
    run_ms(3000);
    CHECK_STR(g_sdui.sd, "SD 6");
    sdf->monitor_ls("", text, sizeof(text));
    CHECK_HAS(text, "tmpa/\n");
    CHECK_HAS(text, "tmpc/\n");
    CHECK_HAS(text, "inroot.bin 100\n");
    CHECK(std::string(text).find("ta/") == std::string::npos);
    sdf->monitor_ls("tmpa/tmpb", text, sizeof(text));
    CHECK_HAS(text, "deep.bin 100\n");
    for (const char* name : {"tmpa/tmpb/deep.bin", "tmpa/tmpb", "tmpa", "tmpc/one.bin", "tmpc", "inroot.bin"}) {
      CHECK(sdf->hostio_unlink(name) == 0);
    }
    sdf->monitor_ls("", text, sizeof(text));
    CHECK_HAS(text, "3 entries in /\n");

    fd = sdf->hostio_open("ch32/new.bin", CREATE);
    CHECK(fd >= 0);
    CHECK(sdf->hostio_open("ch32/blink.bin", FILEIO_O_RDONLY) == -FILEIO_EMFILE);
    CHECK(sdf->hostio_unlink("ch32/blink.bin") == -FILEIO_EACCES);
    CHECK(sdf->hostio_pwrite(fd, 0, upload.data(), 2000) == 2000);
    run_ms(50);                                      // the main loop goes on in between
    CHECK(sdf->hostio_pwrite(fd, 2000, upload.data() + 2000, 1000) == 1000);
    CHECK(sdf->hostio_pwrite(fd + 1, 0, upload.data(), 10) == -FILEIO_EBADF);
    CHECK(sdf->hostio_close(fd) == 0);
    CHECK(sdf->hostio_close(fd) == -FILEIO_EBADF);
    run_ms(3000);                                    // the list is read again
    CHECK_STR(g_sdui.sd, "SD 7");
    CHECK_HAS(status(), " new.bin 3000 " + hex8(id_of(uploaded)) + "\n");

    // Read it back, in pieces, also past the end.
    fd = sdf->hostio_open("/CH32/new.bin", FILEIO_O_RDONLY);
    CHECK(fd >= 0);
    std::vector<uint8_t> back(4000, 0);
    CHECK(sdf->hostio_pread(fd, 0, back.data(), 1000) == 1000);
    CHECK(sdf->hostio_pread(fd, 1000, back.data() + 1000, 3000) == 2000);
    CHECK(sdf->hostio_pread(fd, 3000, back.data(), 100) == 0);
    CHECK(sdf->hostio_pread(fd, 100, back.data() + 3000, 4) == 4);
    CHECK(memcmp(back.data(), upload.data(), 3000) == 0 && memcmp(back.data() + 3000, upload.data() + 100, 4) == 0);
    CHECK(sdf->hostio_pwrite(fd, 0, upload.data(), 10) == -FILEIO_EBADF);    // opened for reading
    CHECK(sdf->hostio_close(fd) == 0);

    // A backup can be fetched too, and the log.
    fd = sdf->hostio_open(("ch32/backup/" + hex8(id_of(x1)) + ".bin").c_str(), FILEIO_O_RDONLY);
    CHECK(fd >= 0);
    std::vector<uint8_t> bk(FLASH + 100, 0);
    int got = 0, n;
    while ((n = sdf->hostio_pread(fd, (uint32_t)got, bk.data() + got, 3840)) > 0) got += n;
    CHECK(got == (int)FLASH && memcmp(bk.data(), x1.data(), FLASH) == 0);
    CHECK(sdf->hostio_close(fd) == 0);

    sdf->monitor_ls("", text, sizeof(text));
    CHECK_HAS(text, "other.bin 16201\n");
    CHECK_HAS(text, "Backup/\n");
    CHECK_HAS(text, "ch32/\n");
    sdf->monitor_ls("ch32", text, sizeof(text));
    CHECK_HAS(text, "blink.bin 1000\n");
    CHECK_HAS(text, "new.bin 3000\n");
    CHECK_HAS(text, "backup/\n");
    CHECK_HAS(text, "sub/\n");
    CHECK_HAS(text, "notes.txt 12\n");
    sdf->monitor_ls("Backup", text, sizeof(text));           // the other folder: as it was
    CHECK_HAS(text, "keep.txt 21\n");
    CHECK_HAS(text, "1 entries in /Backup\n");
    sdf->monitor_ls("ch32/backup", text, sizeof(text));
    CHECK_HAS(text, hex8(id_of(x1)) + ".bin 16384\n");
    CHECK_HAS(text, "TETRIS-v3-" + hex8(id_of(tetris)) + ".bin 16384\n");
    CHECK_HAS(text, "log.txt ");
    CHECK_HAS(text, " entries in /ch32/backup\n");
    sdf->monitor_ls("nothere", text, sizeof(text));
    CHECK_HAS(text, "ERR /nothere: NO_PATH");
    sdf->monitor_ls("../..", text, sizeof(text));
    CHECK_HAS(text, "ERR bad path");

    // `monitor sd id` reads the chip now. gdb has it halted: it stays halted
    // and is not reset.
    chip.halted = true;
    int resets = chip.resets;
    sdf->monitor_id(text, sizeof(text));
    CHECK_STR(text, "ID " + hex8(id_of(x3)) + " size 16384\n");
    CHECK(chip.halted && chip.resets == resets);
    memcpy(chip.flash, tetris.data(), FLASH);
    sdf->monitor_id(text, sizeof(text));
    CHECK_STR(text, "ID " + hex8(id_of(tetris)) + " size 16384 name TETRIS version 3\n");
    memcpy(chip.flash, x3.data(), FLASH);
    // Running: halted for the read, then running on, not reset either.
    chip.halted = false;
    int halts_before = chip.halts;
    sdf->monitor_id(text, sizeof(text));
    CHECK_STR(text, "ID " + hex8(id_of(x3)) + " size 16384\n");
    CHECK(!chip.halted && chip.resets == resets && chip.halts == halts_before + 1);
    // No chip: says so.
    chip.present = false;
    sdf->monitor_id(text, sizeof(text));
    CHECK_STR(text, "ERR no chip\n");
    chip.present = true;

    // More images than the list takes: the first 64 by name are there, the
    // rest is counted.
    for (int i = 0; i < 70; i++) {
      char name[24];
      snprintf(name, sizeof(name), "ch32/f%02d.bin", i);
      fd = sdf->hostio_open(name, FILEIO_O_WRONLY | FILEIO_O_CREAT | FILEIO_O_TRUNC);
      CHECK(fd >= 0);
      CHECK(sdf->hostio_pwrite(fd, 0, upload.data() + i, 40) == 40);
      CHECK(sdf->hostio_close(fd) == 0);
    }
    run_ms(12000);
    CHECK_STR(g_sdui.sd, "SD 64+");
    {
      std::string s = status();
      CHECK_HAS(s, ", 64 images\n");
      CHECK_HAS(s, " f00.bin 40 ");
      CHECK_HAS(s, "+13 more .bin files not listed (limit 64)\n");
      CHECK(s.find("new.bin") == std::string::npos && s.find("ZZ-THI") == std::string::npos);
      CHECK(s.size() < sizeof(text));
      if (getenv("SIM_SHOW")) printf("%s", s.c_str());
    }
    for (int i = 0; i < 70; i++) {
      char name[24];
      snprintf(name, sizeof(name), "ch32/f%02d.bin", i);
      CHECK(sdf->hostio_unlink(name) == 0);
    }
    run_ms(3000);
    CHECK_STR(g_sdui.sd, "SD 7");

    // Delete, and overwrite an existing image: the list follows.
    CHECK(sdf->hostio_unlink("ch32/new.bin") == 0);
    CHECK(sdf->hostio_unlink("ch32/new.bin") == -FILEIO_ENOENT);
    fd = sdf->hostio_open("ch32/blink.bin", CREATE);
    CHECK(fd >= 0);
    CHECK(sdf->hostio_pwrite(fd, 0, upload.data(), 500) == 500);
    // The host goes away without closing the file: it is closed for it.
    gdb = false;
    run_ms(3000);
    CHECK_STR(g_sdui.sd, "SD 6");
    upload.resize(500);
    CHECK_HAS(status(), " blink.bin 500 " + hex8(id_of(padded(upload))) + "\n");
    CHECK(sdf->hostio_close(fd) == -FILEIO_EBADF);
  }

  // After gdb the chip is not read by itself (that would reset the program
  // gdb just started), but a hold reads it and then flashes.
  {
    int halts = chip.halts;
    run_ms(5000);
    CHECK(chip.halts == halts);
    CHECK_STR(g_sdui.id_row, "ID ???????? not read (gdb)");
    select_image("forth.bin");
    press(1700);
    CHECK(chip_holds(forth));
    expect_logged(x3, "-", "known");
  }

  // An image that is no longer what the list says (the card was changed in
  // another machine and put back within a second): not flashed, list re-read.
  {
    const auto raw = read_file(files + "/a-long-image-file-name-for-testing-v3.bin");
    size_t at = 0;
    for (; at + raw.size() <= card.img.size(); at += 512) {
      if (memcmp(&card.img[at], raw.data(), raw.size()) == 0) break;
    }
    CHECK(at + raw.size() <= card.img.size());
    select_image("a-long-image-fil~-v3");
    card.img[at + 10] ^= 0x40;
    auto altered = raw;
    altered[10] ^= 0x40;
    press(1700);
    CHECK_STR(op(), "IMAGE CHANGED");
    CHECK(g_status.op_error);
    CHECK(chip_holds(forth));
    run_ms(2000);
    CHECK_HAS(status(), "*1 a-long-image-file-name-for-testing-v3.bin 300 " + hex8(id_of(padded(altered))) + "\n");
    press(1700);
    CHECK(chip_holds(padded(altered)));
    press(100);                                      // takes the result away
    select_image("forth.bin");
    press(1700);
    CHECK(chip_holds(forth));
  }

  // Checkpoint: the card as it is now must be a clean file system.
  write_file(argv[3], card.img);
  write_expectations(argv[5]);

  //----------------------------------------
  // The card is pulled out while a backup is being written.
  {
    attach(x4);
    card.pull_after_writes = 6;
    run_ms(1500);
    CHECK(!card.inserted);
    CHECK(g_status.op_error);
    CHECK_HAS(op(), "SD ERR");
    CHECK(!chip.halted);
    run_ms(3000);
    CHECK_STR(g_sdui.sd, "no SD");
    CHECK_STR(g_sdui.id_row, "ID " + hex8(id_of(x4)) + " NOT SAVED");
    CHECK_STR(g_sdui.sel_row, "> no SD card");
    // Nothing to flash from, and what the chip holds is not saved.
    press(1700);
    CHECK_STR(op(), "NO IMAGE");
    CHECK(chip_holds(x4));

    // Back in: mounted again, the backup is made after all.
    card.insert();
    run_ms(6000);
    CHECK_STR(g_sdui.sd, "SD 6");
    CHECK_STR(g_sdui.id_row, "ID " + hex8(id_of(x4)) + " saved");

    // Pulled out with nothing going on: noticed within a second or two.
    card.pull();
    run_ms(2500);
    CHECK_STR(g_sdui.sd, "no SD");
    // A different card (an empty one would do): mounted, listed.
    card.insert();
    run_ms(4000);
    CHECK_STR(g_sdui.sd, "SD 6");
    select_image("forth.bin");
    press(1700);
    CHECK(chip_holds(forth));
  }
  write_file(argv[4], card.img);

  // A card without images.
  {
    gdb = true;
    run_ms(500);
    for (const char* name : {"a-long-image-file-name-for-testing-v3.bin", "big.bin", "blink.bin", "empty.bin",
                             "forth.bin", "ZZ-THI~1.BIN"}) {
      CHECK(sdf->hostio_unlink((std::string("ch32/") + name).c_str()) == 0);
    }
    gdb = false;
    run_ms(3000);
    CHECK_STR(g_sdui.sd, "SD 0");
    CHECK_STR(g_sdui.sel_row, "> no /ch32/*.bin");
    CHECK_HAS(status(), ", 0 images\n");
    CHECK_HAS(status(), "selected: none\n");
    press(100);
    press(1700);
    CHECK_STR(op(), "NO IMAGE");
    CHECK(chip_holds(forth));
  }

  CHECK(!chip.wrote_while_running);
  CHECK(service_calls > 1000);
  printf("test_sdflasher_sim: %d checks, %d failed (card: %ld block reads, %ld block writes)\n",
         checks, failures, card.reads, card.writes);
  return failures ? 1 : 0;
}
