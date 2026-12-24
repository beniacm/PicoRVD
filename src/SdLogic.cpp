// SdLogic.cpp — see SdLogic.h. No hardware in here; tested on the PC.
#include "SdLogic.h"

#include <stdio.h>
#include <string.h>

//------------------------------------------------------------------------------
// Checksums

namespace {

struct Crc32Table {
  uint32_t t[256];
  constexpr Crc32Table() : t() {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
      t[i] = c;
    }
  }
};
constexpr Crc32Table crc32_table;

char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }

// Appends to a bounded string, always 0-terminated. Returns the new length.
size_t append(char* out, size_t n, size_t pos, const char* s) {
  if (n == 0) return 0;
  while (*s && pos + 1 < n) out[pos++] = *s++;
  out[pos] = 0;
  return pos;
}

}  // namespace

uint32_t crc32_update(uint32_t crc, const void* data, size_t len) {
  const uint8_t* p = (const uint8_t*)data;
  crc = ~crc;
  while (len--) crc = crc32_table.t[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

uint32_t crc32_fill(uint32_t crc, uint8_t value, size_t count) {
  crc = ~crc;
  while (count--) crc = crc32_table.t[(crc ^ value) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

uint32_t flash_image_id(const void* data, size_t len, size_t flash_size) {
  uint32_t crc = crc32_update(0, data, len);
  if (len < flash_size) crc = crc32_fill(crc, 0xFF, flash_size - len);
  return crc;
}

bool all_ff(const void* data, size_t len) {
  const uint8_t* p = (const uint8_t*)data;
  for (size_t i = 0; i < len; i++) if (p[i] != 0xFF) return false;
  return true;
}

uint8_t sd_crc7(const uint8_t* data, size_t len) {
  uint8_t crc = 0;
  for (size_t i = 0; i < len; i++) {
    uint8_t b = data[i];
    for (int k = 0; k < 8; k++) {
      crc = (uint8_t)(crc << 1);
      if ((b ^ crc) & 0x80) crc ^= 0x09;
      b = (uint8_t)(b << 1);
    }
  }
  return crc & 0x7F;
}

uint16_t sd_crc16(const uint8_t* data, size_t len) {
  uint16_t crc = 0;
  for (size_t i = 0; i < len; i++) {
    crc ^= (uint16_t)(data[i] << 8);
    for (int k = 0; k < 8; k++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
  }
  return crc;
}

//------------------------------------------------------------------------------
// Forth identity

namespace {

uint32_t cell16(const uint8_t* flash, uint32_t x) {
  return (uint32_t)flash[x] | ((uint32_t)flash[x + 1] << 8);
}

// A cell that links to the next saved block.
bool valid_link(uint32_t n, uint32_t x, size_t flash_size) {
  return n > x && n <= flash_size && (n % 4) == 0;
}

}  // namespace

bool forth_ident(const uint8_t* flash, size_t flash_size, ForthIdent& out) {
  out.found = false;
  out.addr = 0;
  out.name[0] = 0;
  out.version = 0;

  // The lowest A (multiple of 64) with the magic in front of it and a first
  // chain cell that makes sense.
  uint32_t a = 0;
  for (uint32_t cand = 64; cand + FORTH_NAME_MAX + 2 <= flash_size; cand += 64) {
    if (memcmp(flash + cand - 4, "RVF1", 4) != 0) continue;
    uint32_t x = cand + FORTH_NAME_MAX;
    uint32_t n = cell16(flash, x);
    if (n == 0xFFFF || n == 0 || valid_link(n, x, flash_size)) { a = cand; break; }
  }
  if (!a) return false;

  out.found = true;
  out.addr = a;

  // Name: the printable characters in front of the 0xFF padding.
  int len = 0;
  while (len < FORTH_NAME_MAX && flash[a + len] >= 0x21 && flash[a + len] <= 0x7E) {
    out.name[len] = (char)flash[a + len];
    len++;
  }
  out.name[len] = 0;
  if (len == 0) strcpy(out.name, "forth");

  // Chain of saved blocks. x only ever grows, so this ends.
  uint32_t x = a + FORTH_NAME_MAX;
  while (x < flash_size - 2) {
    uint32_t n = cell16(flash, x);
    if (n == 0) {
      x = (x / 64 + 1) * 64;          // a seal: go on at the next page
    } else if (valid_link(n, x, flash_size)) {
      out.version++;
      x = n;
    } else {
      break;
    }
  }
  return true;
}

//------------------------------------------------------------------------------
// Image list

void sd_list_clear(SdImageList& list) {
  list.count = 0;
  list.dropped = 0;
}

bool sd_is_bin_name(const char* name) {
  size_t n = strlen(name);
  if (n < 5 || name[0] == '.') return false;
  const char* e = name + n - 4;
  return e[0] == '.' && lower(e[1]) == 'b' && lower(e[2]) == 'i' && lower(e[3]) == 'n';
}

int sd_name_cmp(const char* a, const char* b) {
  const char* pa = a;
  const char* pb = b;
  while (*pa && *pb) {
    unsigned char ca = (unsigned char)lower(*pa), cb = (unsigned char)lower(*pb);
    if (ca != cb) return ca < cb ? -1 : 1;
    pa++; pb++;
  }
  if (*pa) return 1;
  if (*pb) return -1;
  return strcmp(a, b);    // equal but for the case: keep the order stable
}

int sd_list_insert(SdImageList& list, const char* name, uint32_t size) {
  int pos = 0;
  while (pos < list.count && sd_name_cmp(list.item[pos].name, name) <= 0) pos++;

  if (list.count == SD_MAX_IMAGES) {
    list.dropped++;
    if (pos == SD_MAX_IMAGES) return -1;    // sorts after all we keep
    list.count--;                           // the last one falls out
  }
  for (int i = list.count; i > pos; i--) list.item[i] = list.item[i - 1];

  SdImage& im = list.item[pos];
  memset(&im, 0, sizeof(im));
  strncpy(im.name, name, SD_NAME_MAX - 1);
  im.size = size;
  list.count++;
  return pos;
}

int sd_list_find_name(const SdImageList& list, const char* name) {
  for (int i = 0; i < list.count; i++) {
    if (strcmp(list.item[i].name, name) == 0) return i;
  }
  return -1;
}

bool sd_image_flashable(const SdImage& im, uint32_t flash_size) {
  return im.size > 0 && im.size <= flash_size && (im.flags & IMG_ID_VALID) && !(im.flags & IMG_ERROR);
}

int sd_list_find_id(const SdImageList& list, uint32_t id, uint32_t flash_size) {
  for (int i = 0; i < list.count; i++) {
    if (sd_image_flashable(list.item[i], flash_size) && list.item[i].id == id) return i;
  }
  return -1;
}

//------------------------------------------------------------------------------
// Text for the LCD

void sd_shorten_name(const char* name, char* out, size_t width) {
  size_t n = strlen(name);
  if (n <= width) { memcpy(out, name, n + 1); return; }
  if (width == 0) { out[0] = 0; return; }

  // Drop the extension first: every image is a .bin.
  if (sd_is_bin_name(name)) n -= 4;
  if (n <= width) { memcpy(out, name, n); out[n] = 0; return; }

  // Head, '~', and the last three characters (often a version).
  size_t tail = (width >= 8) ? 3 : 0;
  size_t head = width - 1 - tail;
  memcpy(out, name, head);
  out[head] = '~';
  memcpy(out + head + 1, name + n - tail, tail);
  out[width] = 0;
}

void sd_fmt_size(uint32_t bytes, char* out, size_t n) {
  if (bytes < 1000) {
    snprintf(out, n, "%luB", (unsigned long)bytes);
  } else if (bytes < 1000u * 1024u) {
    unsigned long tenths = (unsigned long)(((uint64_t)bytes * 10) / 1024);
    if ((bytes % 1024) == 0 || tenths >= 1000) snprintf(out, n, "%luK", (unsigned long)(bytes / 1024));
    else snprintf(out, n, "%lu.%luK", tenths / 10, tenths % 10);
  } else {
    snprintf(out, n, "%luM", (unsigned long)(bytes / (1024u * 1024u)));
  }
}

void sd_fmt_sel_row(char* out, size_t width, int index, int count,
                    const char* name, uint32_t size, SdSelNote note) {
  char head[16], sz[8], shortname[SD_NAME_MAX];
  snprintf(head, sizeof(head), ">%d/%d ", index + 1, count);
  sd_fmt_size(size, sz, sizeof(sz));
  const char* tail = "";
  switch (note) {
    case SEL_EQ_CHIP: tail = " = chip";  break;
    case SEL_TOO_BIG: tail = " too big"; break;
    case SEL_EMPTY:   tail = " empty";   break;
    case SEL_PENDING: tail = " ...";     break;
    case SEL_ERROR:   tail = " error";   break;
    default: break;
  }
  size_t fixed = strlen(head) + 1 + strlen(sz) + strlen(tail);
  size_t room = (width > fixed) ? width - fixed : 1;
  if (room > SD_NAME_MAX - 1) room = SD_NAME_MAX - 1;
  sd_shorten_name(name, shortname, room);

  size_t pos = 0;
  out[0] = 0;
  pos = append(out, width + 1, pos, head);
  pos = append(out, width + 1, pos, shortname);
  pos = append(out, width + 1, pos, " ");
  pos = append(out, width + 1, pos, sz);
  append(out, width + 1, pos, tail);
}

void sd_fmt_id_row(char* out, size_t width, bool have_id, bool unknown, uint32_t id,
                   const ForthIdent* ident, const char* note, bool note_is_file) {
  char head[48];
  if (!have_id) {
    snprintf(head, sizeof(head), "ID %s", unknown ? "????????" : "--------");
  } else if (ident && ident->found) {
    snprintf(head, sizeof(head), "%s v%lu %08lX", ident->name,
             (unsigned long)ident->version, (unsigned long)id);
  } else {
    snprintf(head, sizeof(head), "ID %08lX", (unsigned long)id);
  }
  size_t pos = append(out, width + 1, 0, head);
  if (!note || !note[0] || pos + 2 > width) return;

  size_t room = width - pos - 1;
  char cut[64];
  if (room > sizeof(cut) - 1) room = sizeof(cut) - 1;
  if (note_is_file) {
    if (room < 4 && strlen(note) > room) return;   // no room worth using
    sd_shorten_name(note, cut, room);
  } else {
    strncpy(cut, note, room);
    cut[room] = 0;
  }
  pos = append(out, width + 1, pos, " ");
  append(out, width + 1, pos, cut);
}

//------------------------------------------------------------------------------
// Backups

SdBackupAction sd_backup_decide(bool blank, int image_index, bool backup_found) {
  if (blank) return BK_SKIP_BLANK;
  if (image_index >= 0) return BK_SKIP_IMAGE;
  if (backup_found) return BK_SKIP_KNOWN;
  return BK_WRITE;
}

void sd_backup_path(uint32_t id, const ForthIdent* ident, char* out, size_t n) {
  if (ident && ident->found) {
    char safe[FORTH_NAME_MAX + 1];
    size_t i = 0;
    for (; ident->name[i] && i < FORTH_NAME_MAX; i++) {
      char c = ident->name[i];
      bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '-' || c == '_' || c == '+';
      safe[i] = keep ? c : '_';
    }
    safe[i] = 0;
    snprintf(out, n, SD_BACKUP_DIR "/%s-v%lu-%08lX.bin", safe, (unsigned long)ident->version, (unsigned long)id);
  } else {
    snprintf(out, n, SD_BACKUP_DIR "/%08lX.bin", (unsigned long)id);
  }
}

bool sd_backup_name_matches(const char* fname, uint32_t id) {
  char want[16];
  snprintf(want, sizeof(want), "%08lX.bin", (unsigned long)id);
  size_t n = strlen(fname), w = strlen(want);
  if (n < w) return false;
  const char* e = fname + n - w;
  for (size_t i = 0; i < w; i++) {
    if (lower(e[i]) != lower(want[i])) return false;
  }
  return true;
}

void sd_outcome_text(SdOutcome o, const char* image_name, char* out, size_t n) {
  switch (o) {
    case OUT_BLANK:   snprintf(out, n, "blank"); break;
    case OUT_IMAGE:   snprintf(out, n, "image %s", image_name ? image_name : "?"); break;
    case OUT_KNOWN:   snprintf(out, n, "known"); break;
    case OUT_SAVED:   snprintf(out, n, "saved"); break;
    case OUT_UNSAVED: snprintf(out, n, "not saved"); break;
    default:          snprintf(out, n, "read"); break;
  }
}

void sd_ident_token(const ForthIdent* ident, char* out, size_t n) {
  if (ident && ident->found) snprintf(out, n, "%s-v%lu", ident->name, (unsigned long)ident->version);
  else snprintf(out, n, "-");
}

namespace {

bool is_hex_upper(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'); }

// "<number> <8 hex digits> ..." -> the number.
bool parse_log_line(const char* s, size_t len, uint32_t* number) {
  size_t i = 0;
  uint32_t v = 0;
  while (i < len && s[i] >= '0' && s[i] <= '9' && i < 10) v = v * 10 + (uint32_t)(s[i++] - '0');
  if (i == 0 || i + 10 > len || s[i] != ' ') return false;
  for (size_t k = 1; k <= 8; k++) if (!is_hex_upper(s[i + k])) return false;
  if (s[i + 9] != ' ') return false;
  *number = v;
  return true;
}

}  // namespace

uint32_t sd_log_next_number(const char* tail, size_t len, bool whole_file, bool* needs_newline) {
  if (needs_newline) *needs_newline = (len > 0 && tail[len - 1] != '\n');

  // Walk the lines from the last one backwards and take the first that parses.
  size_t end = len;
  while (end > 0) {
    size_t line_end = end;
    while (line_end > 0 && (tail[line_end - 1] == '\n' || tail[line_end - 1] == '\r')) line_end--;
    size_t start = line_end;
    while (start > 0 && tail[start - 1] != '\n') start--;
    // A line that begins at the start of the window is whole only when the
    // window is the whole file.
    bool complete = (start > 0) || whole_file;
    uint32_t number;
    if (complete && line_end > start && parse_log_line(tail + start, line_end - start, &number)) {
      return number + 1;
    }
    if (start == 0) break;
    end = start;
  }
  return 1;
}

int sd_log_format(char* out, size_t n, uint32_t number, uint32_t id, uint32_t size,
                  const char* ident_token, const char* status) {
  return snprintf(out, n, "%lu %08lX %lu %s %s\n", (unsigned long)number, (unsigned long)id,
                  (unsigned long)size, ident_token, status);
}

//------------------------------------------------------------------------------
// Button

BtnEvent ButtonFsm::update(bool raw, uint32_t now_ms) {
  bool edge = false;
  if (raw != pressed) {
    if (++run >= debounce) { pressed = raw; run = 0; edge = true; }
  } else {
    run = 0;
  }

  if (!armed) {
    // Armed by a sample that is up while the debounced level is up too.
    if (!pressed && !raw) armed = true;
    return BTN_NONE;
  }

  if (edge && pressed) {
    t_down = now_ms;
    hold_sent = long_sent = false;
    return BTN_DOWN;
  }

  if (edge && !pressed) {
    if (long_sent) return BTN_NONE;
    if (hold_sent || now_ms - t_down >= short_max_ms) return BTN_CANCEL;
    return BTN_SHORT;
  }

  if (pressed) {
    uint32_t held = now_ms - t_down;
    // BTN_HOLD always comes before BTN_LONG, even after a stalled main loop.
    if (!hold_sent && held >= short_max_ms) { hold_sent = true; return BTN_HOLD; }
    if (hold_sent && !long_sent && held >= long_ms) { long_sent = true; return BTN_LONG; }
  }
  return BTN_NONE;
}

uint32_t ButtonFsm::held_ms(uint32_t now_ms) const {
  return (pressed && armed) ? now_ms - t_down : 0;
}

void ButtonFsm::lockout() {
  armed = false;
  hold_sent = long_sent = false;
}
