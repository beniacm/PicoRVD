// HostIo.cpp — see HostIo.h. No hardware in here; tested on the PC.
#include "HostIo.h"

#include <string.h>

SdService* g_sd_service = nullptr;

namespace {

int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + c - 'a';
  if (c >= 'A' && c <= 'F') return 10 + c - 'A';
  return -1;
}

struct Cursor {
  const char* p;
  const char* end;

  bool at_end() const { return p >= end; }

  bool take(char c) {
    if (p < end && *p == c) { p++; return true; }
    return false;
  }

  bool take_word(const char* w) {
    size_t n = strlen(w);
    if ((size_t)(end - p) < n || memcmp(p, w, n) != 0) return false;
    p += n;
    return true;
  }

  // Variable-length hex number, 1 to 8 digits.
  bool take_hex(uint32_t& out) {
    uint32_t v = 0;
    int digits = 0;
    while (p < end && digits < 8) {
      int d = hex_digit(*p);
      if (d < 0) break;
      v = (v << 4) | (uint32_t)d;
      p++;
      digits++;
    }
    if (digits == 0) return false;
    if (p < end && hex_digit(*p) >= 0) return false;   // more than 32 bits
    out = v;
    return true;
  }

  // Hex-encoded file name, up to the next ',' or the end of the packet.
  bool take_hex_path(char* out, size_t n) {
    size_t len = 0;
    while (p < end && *p != ',') {
      if (end - p < 2) return false;
      int hi = hex_digit(p[0]), lo = hex_digit(p[1]);
      if (hi < 0 || lo < 0) return false;
      char c = (char)((hi << 4) | lo);
      if (c == 0 || len + 1 >= n) return false;
      out[len++] = c;
      p += 2;
    }
    out[len] = 0;
    return len > 0;
  }
};

bool is_escaped_on_wire(uint8_t b) { return b == '#' || b == '$' || b == '}' || b == '*'; }

}  // namespace

//------------------------------------------------------------------------------

VFileRequest::Op vfile_parse(const char* body, size_t len, VFileRequest& rq) {
  memset(&rq, 0, sizeof(rq));
  rq.fd = -1;
  Cursor c{body, body + len};
  uint32_t v = 0;

  if (c.take_word("setfs:")) {
    rq.op = (c.take_hex(v) && c.at_end()) ? VFileRequest::SETFS : VFileRequest::BAD;
  }
  else if (c.take_word("open:")) {
    bool ok = c.take_hex_path(rq.path, sizeof(rq.path)) && c.take(',') && c.take_hex(rq.flags) &&
              c.take(',') && c.take_hex(rq.mode) && c.at_end();
    rq.op = ok ? VFileRequest::OPEN : VFileRequest::BAD;
  }
  else if (c.take_word("close:")) {
    bool ok = c.take_hex(v) && c.at_end();
    rq.fd = (int)v;
    rq.op = ok ? VFileRequest::CLOSE : VFileRequest::BAD;
  }
  else if (c.take_word("pread:")) {
    bool ok = c.take_hex(v) && c.take(',') && c.take_hex(rq.count) && c.take(',') &&
              c.take_hex(rq.offset) && c.at_end();
    rq.fd = (int)v;
    rq.op = ok ? VFileRequest::PREAD : VFileRequest::BAD;
  }
  else if (c.take_word("pwrite:")) {
    bool ok = c.take_hex(v) && c.take(',') && c.take_hex(rq.offset) && c.take(',');
    rq.fd = (int)v;
    rq.data = (const uint8_t*)c.p;          // the rest is the data, any bytes
    rq.data_len = ok ? (size_t)(c.end - c.p) : 0;
    rq.op = ok ? VFileRequest::PWRITE : VFileRequest::BAD;
  }
  else if (c.take_word("unlink:")) {
    bool ok = c.take_hex_path(rq.path, sizeof(rq.path)) && c.at_end();
    rq.op = ok ? VFileRequest::UNLINK : VFileRequest::BAD;
  }
  else {
    rq.op = VFileRequest::UNSUPPORTED;
  }
  return rq.op;
}

//------------------------------------------------------------------------------

bool hostio_clean_path(const char* in, char* out, size_t n, bool* is_root, bool* in_root_dir) {
  size_t pos = 0;
  int parts = 0;
  if (n < 2) return false;

  const char* p = in;
  while (*p) {
    while (*p == '/') p++;
    const char* start = p;
    while (*p && *p != '/') {
      unsigned char ch = (unsigned char)*p;
      if (ch < 0x20 || ch == 0x7F || strchr("\\:*?\"<>|", ch)) return false;
      p++;
    }
    size_t len = (size_t)(p - start);
    if (len == 0) break;                                    // trailing '/'
    if (len == 1 && start[0] == '.') continue;              // "."
    if (len == 2 && start[0] == '.' && start[1] == '.') return false;
    if (pos + 1 + len + 1 > n) return false;                // too long
    out[pos++] = '/';
    memcpy(out + pos, start, len);
    pos += len;
    parts++;
  }

  if (parts == 0) out[pos++] = '/';
  out[pos] = 0;
  if (is_root) *is_root = (parts == 0);
  if (in_root_dir) *in_root_dir = (parts == 1);
  return true;
}

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

bool hostio_path_in_dir(const char* clean, const char* dir) {
  size_t n = strlen(dir);
  for (size_t i = 0; i < n; i++) {
    if (lower(clean[i]) != lower(dir[i])) return false;     // also ends at clean's NUL
  }
  if (clean[n] != '/' || clean[n + 1] == 0) return false;
  return strchr(clean + n + 1, '/') == nullptr;
}

int hostio_parent_count(const char* clean) {
  int slashes = 0;
  for (const char* p = clean; *p; p++) if (*p == '/') slashes++;
  return slashes > 0 ? slashes - 1 : 0;
}

bool hostio_parent_dir(const char* clean, int i, char* out, size_t n) {
  if (i < 0 || i >= hostio_parent_count(clean)) return false;
  // Parent i ends before slash number i + 1 (the leading one is number 0).
  int slash = 0;
  for (size_t pos = 1; clean[pos]; pos++) {
    if (clean[pos] != '/') continue;
    if (++slash == i + 1) {
      if (pos + 1 > n) return false;
      memcpy(out, clean, pos);
      out[pos] = 0;
      return true;
    }
  }
  return false;
}

//------------------------------------------------------------------------------

size_t gdb_escaped_len(const uint8_t* data, size_t n) {
  size_t len = n;
  for (size_t i = 0; i < n; i++) if (is_escaped_on_wire(data[i])) len++;
  return len;
}

size_t gdb_fit_escaped(const uint8_t* data, size_t n, size_t wire_budget) {
  size_t used = 0;
  for (size_t i = 0; i < n; i++) {
    size_t need = is_escaped_on_wire(data[i]) ? 2 : 1;
    if (used + need > wire_budget) return i;
    used += need;
  }
  return n;
}

int hex_decode(const char* hex, size_t hex_len, char* out, size_t max) {
  if (hex_len & 1) return -1;
  size_t n = hex_len / 2;
  if (n + 1 > max) return -1;
  for (size_t i = 0; i < n; i++) {
    int hi = hex_digit(hex[2 * i]), lo = hex_digit(hex[2 * i + 1]);
    if (hi < 0 || lo < 0) return -1;
    out[i] = (char)((hi << 4) | lo);
  }
  out[n] = 0;
  return (int)n;
}
