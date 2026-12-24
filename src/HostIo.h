// HostIo.h — gdb "Host I/O" (vFile) packets, so that files can be put on and
// fetched from the SD card through the gdb port:
//
//   (gdb) remote put  LOCALFILE REMOTEFILE
//   (gdb) remote get  REMOTEFILE LOCALFILE
//   (gdb) remote delete REMOTEFILE
//
// This file holds the parsing (no hardware, tested on the PC, see test/host/)
// and the interface through which the gdb server reaches the card. The card
// side is implemented by SdFlasher.
#pragma once
#include <stddef.h>
#include <stdint.h>

// Open flags and error numbers as gdb defines them for the remote protocol
// (gdb manual, "Host I/O Packets" / "Open Flags" / "Errno Values").
enum {
  FILEIO_O_RDONLY = 0x0,
  FILEIO_O_WRONLY = 0x1,
  FILEIO_O_RDWR   = 0x2,
  FILEIO_O_APPEND = 0x8,
  FILEIO_O_CREAT  = 0x200,
  FILEIO_O_TRUNC  = 0x400,
  FILEIO_O_EXCL   = 0x800,
};
enum {
  FILEIO_ENOENT       = 2,
  FILEIO_EBADF        = 9,
  FILEIO_EACCES       = 13,
  FILEIO_EEXIST       = 17,
  FILEIO_ENODEV       = 19,
  FILEIO_EISDIR       = 21,
  FILEIO_EINVAL       = 22,
  FILEIO_EMFILE       = 24,
  FILEIO_ENOSPC       = 28,
  FILEIO_EROFS        = 30,
  FILEIO_ENAMETOOLONG = 91,
  FILEIO_EUNKNOWN     = 9999,
};

#define HOSTIO_PATH_MAX 96

struct VFileRequest {
  enum Op { UNSUPPORTED, BAD, SETFS, OPEN, CLOSE, PREAD, PWRITE, UNLINK };
  Op             op;
  char           path[HOSTIO_PATH_MAX];   // open, unlink: the name as sent
  uint32_t       flags;                   // open
  uint32_t       mode;                    // open (not used: FAT has no modes)
  int            fd;                      // close, pread, pwrite
  uint32_t       count;                   // pread
  uint32_t       offset;                  // pread, pwrite
  const uint8_t* data;                    // pwrite: points into the packet
  size_t         data_len;
};

// Parses what follows "vFile:" in a packet (escapes already removed by the
// packet reader). Unknown operations give UNSUPPORTED (answer with an empty
// packet), malformed ones BAD.
VFileRequest::Op vfile_parse(const char* body, size_t len, VFileRequest& rq);

// Turns a name from the host into a path on the card: relative to the root,
// "/" separators, no "..", no characters FAT cannot store. `out` becomes
// "/name" or "/dir/name" ("/" for the root itself, which sets *is_root).
// *in_root_dir is set when the file lies directly in the root directory.
bool hostio_clean_path(const char* in, char* out, size_t n, bool* is_root, bool* in_root_dir);

// Does the cleaned path name something directly in the folder `dir`?
// ("/ch32/x.bin" in "/ch32": yes; "/ch32/backup/x.bin": no.) FAT names ignore
// case, so the comparison does too.
bool hostio_path_in_dir(const char* clean, const char* dir);

// The folders above a cleaned path, outermost first: "/a/b/x.bin" has two,
// "/a" and "/a/b". hostio_parent_dir() copies number `i` (from 0) to `out`.
// A file that is created by the host gets its missing folders made, up to
// this many levels.
#define HOSTIO_MKDIR_LEVELS 2
int  hostio_parent_count(const char* clean);
bool hostio_parent_dir(const char* clean, int i, char* out, size_t n);

// Bytes that `n` bytes of binary data take on the wire ('#', '$', '}' and '*'
// are sent as two), and the longest prefix that fits in `wire_budget` bytes.
size_t gdb_escaped_len(const uint8_t* data, size_t n);
size_t gdb_fit_escaped(const uint8_t* data, size_t n, size_t wire_budget);

// Decodes hex-encoded text (as in qRcmd). Returns the length, -1 if not hex.
int hex_decode(const char* hex, size_t hex_len, char* out, size_t max);

//------------------------------------------------------------------------------
// What the gdb server needs from the SD card side.

struct SdService {
  virtual ~SdService() {}

  // `monitor sd`, `monitor sd id`, `monitor sd ls [dir]`: text for the gdb
  // console, at most `max` bytes. Return the length.
  virtual int monitor_status(char* out, int max) = 0;
  virtual int monitor_id(char* out, int max) = 0;
  virtual int monitor_ls(const char* dir, char* out, int max) = 0;

  // Host I/O. One file can be open at a time. Each returns a value >= 0, or
  // minus a FILEIO_E... number.
  virtual int hostio_open(const char* path, uint32_t flags) = 0;
  virtual int hostio_close(int fd) = 0;
  virtual int hostio_pread(int fd, uint32_t offset, uint8_t* buf, uint32_t count) = 0;
  virtual int hostio_pwrite(int fd, uint32_t offset, const uint8_t* data, uint32_t count) = 0;
  virtual int hostio_unlink(const char* path) = 0;
};

extern SdService* g_sd_service;   // null: no SD card support
