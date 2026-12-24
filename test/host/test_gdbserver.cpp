// Host test for the gdb server's packet handling: the real GDBServer.cpp and
// Packet.cpp, fed one byte at a time as the main loop does, with stand-ins for
// the target chip and a fake SD card. Covers what file transfer over the gdb
// port needs: binary payloads with every byte value in both directions, the
// 0x7d escape, checksums, NAK and resend, the PacketSize limit, and the
// vFile / `monitor sd` packets themselves. (Run with test/host/run.sh.)
#include <stdio.h>
#include <string.h>

#include <map>
#include <string>
#include <vector>

#include "Display.h"
#include "GDBServer.h"
#include "HostIo.h"
#include "RVDebug.h"
#include "SoftBreak.h"
#include "UartMon.h"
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

//------------------------------------------------------------------------------
// Stand-ins for the hardware side. Only what GDBServer.cpp links against.

uint32_t time_us_32() { static uint32_t t = 0; return t += 50; }

volatile ChipStatus g_status = {};
void status_set_op(const char*, bool) {}
void status_target_seen(bool) {}

void     uart_mon_send(const char*) {}
int      uart_mon_dump(uint8_t*, int) { return 0; }
uint32_t uart_mon_total() { return 0; }

RVDebug::RVDebug(Bus* dmi, int reg_count) : dmi(dmi), reg_count(reg_count) {}
RVDebug::~RVDebug() {}
uint32_t RVDebug::get_gpr(int) { return 0; }
void     RVDebug::set_gpr(int, uint32_t) {}
uint32_t RVDebug::get_dpc() { return 0; }
void     RVDebug::set_dpc(uint32_t) {}
uint32_t RVDebug::get_mem_u32(uint32_t) { return 0; }
uint16_t RVDebug::get_mem_u16(uint32_t) { return 0; }
uint8_t  RVDebug::get_mem_u8(uint32_t) { return 0; }
void     RVDebug::set_mem_u8(uint32_t, uint8_t) {}
void     RVDebug::get_block_aligned(uint32_t, void* data, int size) { memset(data, 0, (size_t)size); }
void     RVDebug::set_block_aligned(uint32_t, void*, int) {}
Reg_DMSTATUS RVDebug::get_dmstatus() { return Reg_DMSTATUS(0); }

WCHFlash::WCHFlash(RVDebug* rvd, int flash_size) : rvd(rvd), flash_size(flash_size) {}
void WCHFlash::wipe_page(uint32_t) {}
void WCHFlash::wipe_sector(uint32_t) {}
void WCHFlash::wipe_chip() {}
void WCHFlash::write_flash(uint32_t, void*, int) {}

SoftBreak::SoftBreak(RVDebug* rvd, WCHFlash* flash) : rvd(rvd), flash(flash) {}
void SoftBreak::halt() {}
bool SoftBreak::resume() { return true; }
void SoftBreak::reset() {}
void SoftBreak::step() {}
void SoftBreak::set_dpc(uint32_t) {}
int  SoftBreak::set_breakpoint(uint32_t, int) { return 0; }
int  SoftBreak::clear_breakpoint(uint32_t, int) { return 0; }
void SoftBreak::clear_all_breakpoints() {}

//------------------------------------------------------------------------------
// A card that lives in a std::map.

struct FakeCard : SdService {
  std::map<std::string, std::string> files;
  bool        open = false;
  bool        writing = false;
  std::string open_name;
  std::string last_ls = "<none>";
  int         rescans = 0;

  int monitor_status(char* out, int max) override { return snprintf(out, (size_t)max, "SD: mounted FAT32, 0 images\n"); }
  int monitor_id(char* out, int max) override { return snprintf(out, (size_t)max, "ID 1A2B3C4D size 16384\n"); }
  int monitor_ls(const char* dir, char* out, int max) override {
    last_ls = dir;
    return snprintf(out, (size_t)max, "listing of [%s]\n", dir);
  }

  int hostio_open(const char* path, uint32_t flags) override {
    char clean[HOSTIO_PATH_MAX + 2];
    bool is_root;
    if (open) return -FILEIO_EMFILE;
    if (!hostio_clean_path(path, clean, sizeof(clean), &is_root, nullptr) || is_root) return -FILEIO_EINVAL;
    bool wr = (flags & 3) != FILEIO_O_RDONLY;
    if (!files.count(clean)) {
      if (!wr || !(flags & FILEIO_O_CREAT)) return -FILEIO_ENOENT;
      files[clean] = "";
    } else if (wr && (flags & FILEIO_O_TRUNC)) {
      files[clean] = "";
    }
    open = true;
    writing = wr;
    open_name = clean;
    return 3;
  }
  int hostio_close(int fd) override {
    if (!open || fd != 3) return -FILEIO_EBADF;
    open = false;
    if (writing) rescans++;
    return 0;
  }
  int hostio_pread(int fd, uint32_t offset, uint8_t* buf, uint32_t count) override {
    if (!open || fd != 3) return -FILEIO_EBADF;
    const std::string& f = files[open_name];
    if (offset >= f.size()) return 0;
    size_t n = f.size() - offset < count ? f.size() - offset : count;
    memcpy(buf, f.data() + offset, n);
    return (int)n;
  }
  int hostio_pwrite(int fd, uint32_t offset, const uint8_t* data, uint32_t count) override {
    if (!open || fd != 3 || !writing) return -FILEIO_EBADF;
    std::string& f = files[open_name];
    if (f.size() < offset + count) f.resize(offset + count);
    memcpy(&f[offset], data, count);
    return (int)count;
  }
  int hostio_unlink(const char* path) override {
    char clean[HOSTIO_PATH_MAX + 2];
    bool is_root;
    if (!hostio_clean_path(path, clean, sizeof(clean), &is_root, nullptr) || is_root) return -FILEIO_EINVAL;
    if (!files.erase(clean)) return -FILEIO_ENOENT;
    rescans++;
    return 0;
  }
};

//------------------------------------------------------------------------------
// The host side of the protocol, as gdb does it.

static std::string escape(const std::string& raw) {
  std::string out;
  for (char c : raw) {
    if (c == '#' || c == '$' || c == '}' || c == '*') { out += '}'; out += (char)(c ^ 0x20); }
    else out += c;
  }
  return out;
}

static std::string frame(const std::string& body) {
  std::string wire = escape(body);
  unsigned sum = 0;
  for (unsigned char c : wire) sum += c;
  char tail[8];
  snprintf(tail, sizeof(tail), "#%02x", sum & 0xFF);
  return "$" + wire + tail;
}

static std::string hex(const std::string& s) {
  static const char digits[] = "0123456789abcdef";
  std::string out;
  for (unsigned char c : s) { out += digits[c >> 4]; out += digits[c & 15]; }
  return out;
}

static std::string unhex(const std::string& s) {
  std::string out;
  for (size_t i = 0; i + 1 < s.size(); i += 2) out += (char)strtol(s.substr(i, 2).c_str(), nullptr, 16);
  return out;
}

struct Link {
  GDBServer* gdb;
  std::string wire_out;      // everything the server sent, as sent
  size_t last_wire_len = 0;  // length of the last reply on the wire, '$'..checksum

  void step(bool have, char c) {
    bool oe = false;
    char out = 0;
    gdb->update(true, have, c, oe, out);
    if (oe) wire_out += out;
  }

  void send_raw(const std::string& bytes) {
    for (char c : bytes) step(true, c);
  }

  // Lets the server run until it has sent a whole "$...#xx". Returns the
  // reply body with the escapes removed; checks the checksum on the way.
  bool read_reply(std::string& body) {
    wire_out.clear();
    for (int i = 0; i < 100000; i++) {
      size_t hash = wire_out.find('#');
      if (hash != std::string::npos && wire_out.size() >= hash + 3) break;
      step(false, 0);
    }
    size_t start = wire_out.find('$');
    size_t hash = wire_out.find('#');
    if (start == std::string::npos || hash == std::string::npos || wire_out.size() < hash + 3) return false;
    last_wire_len = hash + 3 - start;

    unsigned sum = 0;
    body.clear();
    for (size_t i = start + 1; i < hash; i++) {
      unsigned char c = (unsigned char)wire_out[i];
      sum += c;
      // A reply must never carry these bare ('$' and '#' frame the packet,
      // '*' would start a run-length sequence).
      CHECK(c != '$' && c != '*');
      if (c == '}') {
        i++;
        if (i >= hash) return false;
        sum += (unsigned char)wire_out[i];
        body += (char)(wire_out[i] ^ 0x20);
      } else {
        body += (char)c;
      }
    }
    unsigned want = (unsigned)strtol(wire_out.substr(hash + 1, 2).c_str(), nullptr, 16);
    CHECK((sum & 0xFF) == want);
    return (sum & 0xFF) == want;
  }

  // One request, one reply, the way gdb does it.
  std::string ask(const std::string& body) {
    wire_out.clear();
    send_raw(frame(body));
    CHECK(wire_out.size() >= 1 && wire_out[0] == '+');     // our packet was taken
    std::string reply = "<no reply>";
    read_reply(reply);
    step(true, '+');                                       // ack
    return reply;
  }
};

//------------------------------------------------------------------------------

static const int PACKET_SIZE = 0x1000;     // what qSupported advertises

int main() {
  RVDebug rvd(nullptr, 16);
  WCHFlash flash(&rvd, 16 * 1024);
  SoftBreak soft(&rvd, &flash);
  static GDBServer gdb(&rvd, &flash, &soft);
  gdb.reset();

  FakeCard card;
  g_sd_service = &card;

  Link link{&gdb};
  link.step(false, 0);        // connect
  link.step(true, '+');       // gdb opens with an ack

  // The server still speaks as before, and advertises the packet size the
  // rest of this test relies on.
  std::string supported = link.ask("qSupported:multiprocess+;swbreak+");
  CHECK(supported.find("PacketSize=1000") != std::string::npos);
  CHECK_STR(link.ask("vMustReplyEmpty"), "");
  CHECK_STR(link.ask("qC"), "QC1");

  //----------------------------------------
  // `remote put`: every byte value, the four special ones many times, in
  // packets as large as PacketSize allows.

  std::string content;
  for (int i = 0; i < 16384; i++) content += (char)((i * 7 + (i >> 8)) & 0xFF);
  for (int i = 0; i < 300; i++) content += "#$}*";
  content += std::string("\x03\x00+-$#", 6);

  CHECK_STR(link.ask("vFile:setfs:0"), "F0");
  CHECK_STR(link.ask("vFile:open:" + hex("paddle.bin") + ",601,1c0"), "F3");
  CHECK(card.open && card.open_name == "/paddle.bin");

  size_t offset = 0;
  int packets = 0;
  while (offset < content.size()) {
    char head[48];
    snprintf(head, sizeof(head), "vFile:pwrite:3,%zx,", offset);
    // As much data as fits in a packet of PacketSize bytes after escaping.
    std::string chunk;
    size_t wire = strlen(head);
    while (offset + chunk.size() < content.size()) {
      char c = content[offset + chunk.size()];
      size_t need = (c == '#' || c == '$' || c == '}' || c == '*') ? 2 : 1;
      if (wire + need > (size_t)PACKET_SIZE) break;
      wire += need;
      chunk += c;
    }
    std::string reply = link.ask(head + chunk);
    char want[16];
    snprintf(want, sizeof(want), "F%zx", chunk.size());
    CHECK_STR(reply, want);
    if (reply != want) break;
    offset += chunk.size();
    packets++;
  }
  CHECK(packets >= 5);
  CHECK_STR(link.ask("vFile:close:3"), "F0");
  CHECK(!card.open);
  CHECK(card.rescans == 1);
  CHECK(card.files["/paddle.bin"] == content);

  //----------------------------------------
  // `remote get`: the same content back, and no reply longer on the wire
  // than PacketSize.

  CHECK_STR(link.ask("vFile:open:" + hex("paddle.bin") + ",0,0"), "F3");
  CHECK_STR(link.ask("vFile:open:" + hex("other.bin") + ",0,0"), "F-1,18");     // one at a time (EMFILE)
  std::string got;
  size_t longest_wire = 0;
  for (int i = 0; i < 1000; i++) {
    char req[48];
    snprintf(req, sizeof(req), "vFile:pread:3,%x,%zx", PACKET_SIZE, got.size());
    std::string reply = link.ask(req);
    if (link.last_wire_len > longest_wire) longest_wire = link.last_wire_len;
    size_t semi = reply.find(';');
    CHECK(reply.size() >= 2 && reply[0] == 'F');
    if (reply == "F0;" || reply == "F0") break;
    CHECK(semi != std::string::npos);
    if (semi == std::string::npos) break;
    size_t n = (size_t)strtol(reply.substr(1, semi - 1).c_str(), nullptr, 16);
    CHECK(n == reply.size() - semi - 1);                   // count matches the data
    CHECK(n > 0);
    got += reply.substr(semi + 1);
  }
  CHECK(got == content);
  CHECK(longest_wire <= (size_t)PACKET_SIZE);
  CHECK(longest_wire > 3000);                              // and the size is used
  CHECK_STR(link.ask("vFile:pwrite:3,0,xyz"), "F-1,9");    // opened for reading (EBADF)
  CHECK_STR(link.ask("vFile:close:3"), "F0");
  CHECK(card.rescans == 1);                                // reading changes nothing
  CHECK_STR(link.ask("vFile:close:3"), "F-1,9");
  CHECK_STR(link.ask("vFile:pread:3,10,0"), "F-1,9");

  // A file of nothing but '}' needs two wire bytes per byte: the reply is
  // cut to fit and the rest comes with the next request.
  card.files["/braces.bin"] = std::string(5000, '}');
  CHECK_STR(link.ask("vFile:open:" + hex("/braces.bin") + ",0,0"), "F3");
  std::string first = link.ask("vFile:pread:3,1000,0");
  CHECK(link.last_wire_len <= (size_t)PACKET_SIZE);
  size_t semi = first.find(';');
  CHECK(semi != std::string::npos);
  size_t n_first = semi == std::string::npos ? 0 : first.size() - semi - 1;
  CHECK(n_first >= 1900 && n_first <= 2048);
  CHECK(first.substr(semi + 1) == std::string(n_first, '}'));
  CHECK_STR(link.ask("vFile:close:3"), "F0");

  //----------------------------------------
  // Errors and odd requests.

  CHECK_STR(link.ask("vFile:open:" + hex("missing.bin") + ",0,0"), "F-1,2");            // ENOENT
  CHECK_STR(link.ask("vFile:open:" + hex("../secret") + ",0,0"), "F-1,16");             // EINVAL
  CHECK_STR(link.ask("vFile:open:" + hex("backup/../../x") + ",601,1c0"), "F-1,16");
  CHECK_STR(link.ask("vFile:open:zz,0,0"), "F-1,16");                                   // malformed
  CHECK_STR(link.ask("vFile:pread:3"), "F-1,16");
  CHECK_STR(link.ask("vFile:fstat:3"), "");                                             // not supported
  CHECK_STR(link.ask("vFile:readlink:" + hex("x")), "");
  CHECK_STR(link.ask("vFile:unlink:" + hex("paddle.bin")), "F0");
  CHECK(card.rescans == 2);
  CHECK(!card.files.count("/paddle.bin"));
  CHECK_STR(link.ask("vFile:unlink:" + hex("paddle.bin")), "F-1,2");
  CHECK_STR(link.ask("vFile:unlink:" + hex("..")), "F-1,16");

  // Without a card behind it every file request fails cleanly.
  g_sd_service = nullptr;
  CHECK_STR(link.ask("vFile:setfs:0"), "F0");
  CHECK_STR(link.ask("vFile:open:" + hex("paddle.bin") + ",0,0"), "F-1,13");            // ENODEV
  CHECK(unhex(link.ask("qRcmd," + hex("sd"))).find("no SD card support") != std::string::npos);
  g_sd_service = &card;

  //----------------------------------------
  // monitor commands.

  CHECK_STR(unhex(link.ask("qRcmd," + hex("sd"))), "SD: mounted FAT32, 0 images\n");
  CHECK_STR(unhex(link.ask("qRcmd," + hex("sd id"))), "ID 1A2B3C4D size 16384\n");
  CHECK_STR(unhex(link.ask("qRcmd," + hex("sd ls"))), "listing of []\n");
  CHECK_STR(unhex(link.ask("qRcmd," + hex("sd ls backup"))), "listing of [backup]\n");
  CHECK_STR(unhex(link.ask("qRcmd," + hex("sd ls  /backup/old"))), "listing of [/backup/old]\n");
  CHECK(unhex(link.ask("qRcmd," + hex("sd frobnicate"))).find("usage") != std::string::npos);
  CHECK_STR(link.ask("qRcmd," + hex("sdx")), "");                  // not ours: as before
  CHECK_STR(link.ask("qRcmd," + hex("reset")), "OK");              // the old ones still work
  CHECK(unhex(link.ask("qRcmd," + hex("uart"))).find("no UART bytes") != std::string::npos);

  //----------------------------------------
  // Transmission errors.

  // A packet with a wrong checksum is refused and not acted on.
  {
    std::string bad = frame("vFile:unlink:" + hex("braces.bin"));
    bad[bad.size() - 1] = (bad[bad.size() - 1] == '0') ? '1' : '0';
    link.wire_out.clear();
    link.send_raw(bad);
    CHECK_STR(link.wire_out, "-");
    CHECK(card.files.count("/braces.bin"));
  }
  // A reply that the host refuses is sent again, whole.
  {
    card.files["/s.bin"] = std::string("a#b$c}d*e");
    CHECK_STR(link.ask("vFile:open:" + hex("s.bin") + ",0,0"), "F3");
    link.wire_out.clear();
    link.send_raw(frame("vFile:pread:3,100,0"));
    std::string first_try, second_try;
    CHECK(link.read_reply(first_try));
    std::string wire_first = link.wire_out.substr(link.wire_out.find('$'));
    link.step(true, '-');                                   // NAK
    CHECK(link.read_reply(second_try));
    std::string wire_second = link.wire_out.substr(link.wire_out.find('$'));
    link.step(true, '+');
    CHECK_STR(first_try, "F9;a#b$c}d*e");
    CHECK_STR(second_try, first_try);
    CHECK_STR(wire_second, wire_first);
    CHECK_STR(link.ask("vFile:close:3"), "F0");
  }
  // A packet longer than the buffer is answered with an error, and the
  // server goes on working.
  {
    std::string huge = "vFile:pwrite:3,0," + std::string(20000, 'x');
    CHECK_STR(link.ask(huge), "E01");
    CHECK_STR(link.ask("qC"), "QC1");
  }
  // A reply that ends in an escaped byte ends there.
  {
    card.files["/e.bin"] = std::string("abc#");
    CHECK_STR(link.ask("vFile:open:" + hex("e.bin") + ",0,0"), "F3");
    CHECK_STR(link.ask("vFile:pread:3,100,0"), "F4;abc#");
    CHECK_STR(link.ask("vFile:pread:3,100,4"), "F0;");
    CHECK_STR(link.ask("vFile:close:3"), "F0");
  }

  printf("test_gdbserver: %d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
