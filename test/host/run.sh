#!/usr/bin/env bash
# Host tests for the parts of PicoRVD that need no hardware:
#
#   test_sdlogic        the SD flasher's logic (CRC-32 / flash ID, Forth
#                       identity, image list, button, backup and log decisions,
#                       LCD text) and the Host I/O packet parsing
#   test_gdbserver      the gdb server's packet handling with the Host I/O
#                       (vFile) packets against a fake card
#   test_sdflasher_sim  the SD flasher itself with the SD driver and FatFs,
#                       against a simulated SD card and a simulated chip
#
# The first two need only g++. python3 adds a cross-check of the CRC against
# zlib. The simulation also needs gcc, python3, mkfs.vfat and fsck.vfat
# (dosfstools) and mcopy/mmd (mtools) to make and check the card images; it
# is skipped with a message when one of them is missing.
#
#   test/host/run.sh            build into bin/host and run everything
#   KEEP_SIM=1 test/host/run.sh keeps the card images in bin/host/sim
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT="${OUT:-bin/host}"
CXX="${CXX:-g++}"
mkdir -p "$OUT"

# Our own code: warnings are errors.
$CXX -std=c++20 -O1 -g -Wall -Wextra -Werror -Isrc \
  test/host/test_sdlogic.cpp src/SdLogic.cpp src/HostIo.cpp \
  -o "$OUT/test_sdlogic"

# The gdb server itself (older code, built without -Werror) with stand-ins for
# the target chip and the card. -funsigned-char: plain char is unsigned on the
# ARM target and the server's checksum compare relies on it.
$CXX -std=c++20 -O1 -g -w -funsigned-char -Itest/host/stubs -Isrc \
  test/host/test_gdbserver.cpp src/GDBServer.cpp src/Packet.cpp src/utils.cpp src/HostIo.cpp \
  -o "$OUT/test_gdbserver"

"$OUT/test_sdlogic"
"$OUT/test_gdbserver"

if command -v python3 >/dev/null 2>&1; then
  python3 - "$OUT" <<'PY'
import os, subprocess, sys, zlib
out = sys.argv[1]
exe = os.path.join(out, "test_sdlogic")
ok = True
for n, size in enumerate((0, 1, 1000, 4096, 16383, 16384)):
    data = os.urandom(size)
    path = os.path.join(out, "crc_%d.bin" % n)
    with open(path, "wb") as f:
        f.write(data)
    want = "%08X" % (zlib.crc32(data + b"\xff" * (16384 - size)) & 0xFFFFFFFF)
    got = subprocess.check_output([exe, "--id", path, "16384"]).decode().strip()
    if got != want:
        ok = False
        print("FAIL flash ID of %d random bytes: got %s, zlib says %s" % (size, got, want))
    os.remove(path)
want = "%08X" % (zlib.crc32(b"\xff" * 16384) & 0xFFFFFFFF)
print("zlib cross-check: %s (16384 x 0xFF = %s)" % ("ok" if ok else "FAILED", want))
sys.exit(0 if ok else 1)
PY
else
  echo "python3 not found: zlib cross-check skipped"
fi
#-------------------------------------------------------------------------------
# The simulation.

PATH="$PATH:/usr/sbin:/sbin"
missing=""
for tool in "${CC:-gcc}" python3 mkfs.vfat fsck.vfat mcopy mmd; do
  command -v "$tool" >/dev/null 2>&1 || missing="$missing $tool"
done
if [ -n "$missing" ]; then
  echo "SIMULATION SKIPPED (not found:$missing)"
  echo "HOST TESTS PASSED (without the simulation)"
  exit 0
fi

${CC:-gcc} -std=c11 -O1 -g -w -Ilib/fatfs -c lib/fatfs/ff.c -o "$OUT/ff.o"
${CC:-gcc} -std=c11 -O1 -g -w -Ilib/fatfs -c lib/fatfs/ffunicode.c -o "$OUT/ffunicode.o"
$CXX -std=c++20 -O1 -g -Wall -Wextra -Werror -Itest/host/stubs -Isrc -Ilib/fatfs \
  test/host/test_sdflasher_sim.cpp src/SdFlasher.cpp src/SdCard.cpp src/SdLogic.cpp src/HostIo.cpp \
  "$OUT/ff.o" "$OUT/ffunicode.o" -o "$OUT/test_sdflasher_sim"

SIM="$OUT/sim"
rm -rf "$SIM"
mkdir -p "$SIM/files"

# What is on the card: images of several kinds, and things that are none.
python3 - "$SIM/files" <<'PY'
import os, struct, sys
d = sys.argv[1]
def put(name, data):
    with open(os.path.join(d, name), "wb") as f:
        f.write(data)
def pattern(n, seed):
    out = bytearray()
    for i in range(n):
        seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF
        out.append(((seed >> 16) & 0xFE) | 1 if (seed >> 16) & 0xFF == 0xFF else (seed >> 16) & 0xFF)
    return bytes(out)

put("blink.bin", pattern(1000, 1))
put("a-long-image-file-name-for-testing-v3.bin", pattern(300, 2))
put("big.bin", pattern(20000, 3))
put("empty.bin", b"")
put("zz-this-file-name-is-far-too-long-for-the-list-of-images-0001.bin", pattern(64, 4))
put("notes.txt", b"not an image")
put("._blink.bin", pattern(100, 5))
put("inner.bin", pattern(100, 6))
put("other.bin", pattern(16201, 11))        # in the root: none of ours
put("keep.txt", b"somebody else's data\n")   # in the root's Backup folder: the same

# A Forth image: identity block at 0x800, named PADDLE, two saved blocks.
img = bytearray(b"\xff" * 16384)
img[0:0x7FC] = pattern(0x7FC, 7)
img[0x7FC:0x800] = b"RVF1"
img[0x800:0x806] = b"PADDLE"
img[0x810:0x900] = struct.pack("<H", 0x900) + pattern(0xEE, 8)
img[0x900:0xA00] = struct.pack("<H", 0xA00) + pattern(0xFE, 9)
img[0x2000:0x2400] = pattern(0x400, 10)
put("forth.bin", bytes(img))
PY

# A general card (mtools drive spec $1): an unrelated .bin file in the root
# and a folder Backup with somebody else's file in it.
fill_root() {
  MTOOLS_SKIP_CHECK=1 mcopy -i "$1" "$SIM/files/other.bin" ::other.bin
  MTOOLS_SKIP_CHECK=1 mmd -i "$1" ::Backup
  MTOOLS_SKIP_CHECK=1 mcopy -i "$1" "$SIM/files/keep.txt" ::Backup/keep.txt
}

# The images, in /ch32 (mtools drive spec $1).
fill_images() {
  local f
  MTOOLS_SKIP_CHECK=1 mmd -i "$1" ::ch32
  for f in blink.bin forth.bin a-long-image-file-name-for-testing-v3.bin big.bin empty.bin \
           zz-this-file-name-is-far-too-long-for-the-list-of-images-0001.bin notes.txt ._blink.bin; do
    MTOOLS_SKIP_CHECK=1 mcopy -i "$1" "$SIM/files/$f" "::ch32/$f"
  done
  MTOOLS_SKIP_CHECK=1 mmd -i "$1" ::ch32/sub
  MTOOLS_SKIP_CHECK=1 mcopy -i "$1" "$SIM/files/inner.bin" ::ch32/sub/inner.bin
}

# Checks the card image $1 (volume at byte offset $2) after the session:
# a clean file system, the backups and the log in /ch32/backup as the test
# says, and the root as it was but for the folder ch32.
check_card() {
  local img="$1" offset="$2" vol="$1"
  if [ "$offset" != 0 ]; then
    vol="$img.vol"
    dd if="$img" of="$vol" bs=512 skip=$((offset / 512)) status=none
  fi
  fsck.vfat -n "$vol" >"$img.fsck" 2>&1 || { cat "$img.fsck"; echo "FAIL: fsck.vfat finds errors in $img"; exit 1; }
  rm -rf "$img.out"
  mkdir -p "$img.out"
  MTOOLS_SKIP_CHECK=1 mcopy -s -n -i "$vol" ::ch32/backup "$img.out/"
  mkdir -p "$img.out/root"
  MTOOLS_SKIP_CHECK=1 mcopy -s -n -i "$vol" ::other.bin ::Backup "$img.out/root/"
  MTOOLS_SKIP_CHECK=1 mdir -b -i "$vol" :: >"$img.out/root.list"
  python3 - "$img.out" "$3" "$SIM/files" <<'PY'
import os, sys, zlib
out, expect, originals = sys.argv[1], sys.argv[2], sys.argv[3]
files, log = {}, []
for line in open(expect):
    kind, rest = line.rstrip("\n").split(" ", 1)
    if kind == "file":
        path, crc, size = rest.split(" ")
        files[path] = (crc, int(size))
    else:
        log.append(rest)
ok = True
have = sorted(n for n in os.listdir(os.path.join(out, "backup")))
want = sorted([os.path.basename(p) for p in files] + ["log.txt"])
if have != want:
    ok = False
    print("FAIL /backup holds %s, expected %s" % (have, want))
for path, (crc, size) in files.items():
    try:
        data = open(os.path.join(out, path), "rb").read()
    except OSError:
        continue
    got = "%08X" % (zlib.crc32(data) & 0xFFFFFFFF)
    if got != crc or len(data) != size:
        ok = False
        print("FAIL %s: CRC %s size %d, expected %s %d" % (path, got, len(data), crc, size))
got_log = open(os.path.join(out, "backup", "log.txt"), newline="").read()
if got_log != "".join(l + "\n" for l in log):
    ok = False
    print("FAIL log.txt is:\n%s\nexpected:\n%s" % (got_log, "\n".join(log)))
# The root: what was there, untouched, and one new folder.
root = sorted(l.strip().replace("::", "").strip("/") for l in open(os.path.join(out, "root.list")) if l.strip())
if root != ["Backup", "ch32", "other.bin"]:
    ok = False
    print("FAIL the root holds %s" % root)
if os.listdir(os.path.join(out, "root", "Backup")) != ["keep.txt"]:
    ok = False
    print("FAIL /Backup holds %s" % os.listdir(os.path.join(out, "root", "Backup")))
for name, there in (("other.bin", "other.bin"), ("keep.txt", "Backup/keep.txt")):
    if open(os.path.join(originals, name), "rb").read() != open(os.path.join(out, "root", there), "rb").read():
        ok = False
        print("FAIL /%s was changed" % there)
print("card check: %s (%d backups, %d log lines, root untouched, fsck clean)" % ("ok" if ok else "FAILED", len(files), len(log)))
sys.exit(0 if ok else 1)
PY
}

# 1. FAT16, no partition table, the images already in /ch32.
truncate -s 16M "$SIM/fat16.img"
mkfs.vfat -F 16 -n TEST16 "$SIM/fat16.img" >/dev/null
fill_root "$SIM/fat16.img"
fill_images "$SIM/fat16.img"
"$OUT/test_sdflasher_sim" "$SIM/fat16.img" "$SIM/files" "$SIM/fat16-a.img" "$SIM/fat16-b.img" "$SIM/fat16.expect"
check_card "$SIM/fat16-a.img" 0 "$SIM/fat16.expect"

# 2. FAT32 in a partition, as cards come from the shop, and no /ch32 on it:
#    the stick makes the folders when it first stores something.
python3 - "$SIM/fat32.img" <<'PY'
import struct, sys
size, start = 48 * 1024 * 1024 // 512, 2048
mbr = bytearray(512)
mbr[446:462] = struct.pack("<BBBBBBBBII", 0, 0xFE, 0xFF, 0xFF, 0x0C, 0xFE, 0xFF, 0xFF, start, size - start)
mbr[510:512] = b"\x55\xaa"
with open(sys.argv[1], "wb") as f:
    f.write(mbr)
    f.truncate(size * 512)
PY
mkfs.vfat -F 32 -s 1 -n TEST32 --offset 2048 "$SIM/fat32.img" >/dev/null
fill_root "$SIM/fat32.img@@1048576"
"$OUT/test_sdflasher_sim" "$SIM/fat32.img" "$SIM/files" "$SIM/fat32-a.img" "$SIM/fat32-b.img" "$SIM/fat32.expect"
check_card "$SIM/fat32-a.img" 1048576 "$SIM/fat32.expect"

[ -n "${KEEP_SIM:-}" ] || rm -rf "$SIM"
echo "HOST TESTS PASSED"
