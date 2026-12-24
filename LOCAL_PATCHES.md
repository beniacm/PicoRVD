# PicoRVD — local patches for the RP2350-GEEK

This is `Community-PIO-CH32V/PicoRVD` (a GDB-compatible CH32V003 single-wire
debugger that runs on a Raspberry Pi Pico) with a set of local patches to make it
run on a **Waveshare RP2350-GEEK** as a self-contained CH32V003 programmer/debugger
— **no external pull-up resistor, no BOOT button, and a live status LCD**.

Build: `../scripts/build-picorvd.sh` (uses the local pico-sdk 2.2.0 + arm-none-eabi
toolchain under `~/projects/rpi`, `PIN_SWIO=28`).
Flash: `../scripts/reboot-geek-bootsel.sh && picotool load -v -x bin/picorvd.uf2`.

Everything below is believed upstreamable; each item lists the file(s) and the
rationale so it can be turned into PRs.

---

## 1. RP2350 support — adaptive SWIO PIO clock divider
**File:** `src/PicoSWIO.cpp`

Upstream hardcodes `sm_config_set_clkdiv(&c, 12)`, assuming a 125 MHz system clock
(RP2040). The RP2350 boots at **150 MHz**, which shortened every SWIO tick from
96 ns to 80 ns and pushed the stop bit below the ~2250 ns the protocol needs, so
nothing worked. We now derive the divider from the real clock:

```c
float swio_clkdiv = (float)clock_get_hz(clk_sys) / (125000000.0f / 24.0f);
```

so the tick is identical on RP2040 and RP2350. (We also run 2× slower than the
original — 192 ns tick — which is comfortably within the normal-mode SWIO windows
and more tolerant of jumper-wire capacitance.)

## 2. Build-configurable SWIO pin
**Files:** `CMakeLists.txt`, `src/main.cpp`

`PIN_SWIO` is now a CMake define (`-DPIN_SWIO=n`). We build with `PIN_SWIO=28`
(GP28, broken out on the GEEK's GND/3V3/GP28/GP29 header). `GP29` is enabled as a
passive parallel pull-up helper (`PIN_SWIO_PULLUP`).

## 3. Resistor-free SWIO (the big one)
**Files:** `src/singlewire.pio`, `src/PicoSWIO.cpp`

Upstream requires a **1 kΩ pull-up from SWIO to 3V3** — the read loop samples only
~300 ns after releasing the line, and the RP2350's internal ~50 kΩ pull-up is far
too slow to raise the line through jumper-wire capacitance in that window. Without
the resistor, reads returned all-0/all-1 garbage and flash never verified.

The rewritten `singlewire.pio` keeps the original open-drain framework but:
- adds a **96 ns actively-driven "pre-charge" high** at each bit boundary
  (via `set pins`), so the line snaps to 3V3 without waiting on the pull-up; and
- **stretches the read bits to ~2 µs with a late sample (~t8 ≈ 768 ns)** that
  cleanly separates a passive 1-ramp from a target-held 0.

Hard-won rule: **the host must never drive the line high while the target may be
transmitting** — the CH32 goes silent on contention (any "drive high mid-read"
variant read back all-1s). Reads therefore stay passive; only the inter-bit
boundary is driven. The working sample window (t7–t9) was found empirically with
`../scripts/sweep-read-sample.sh`. Result: byte-perfect flash + verify over plain
Dupont wires, no resistor.

## 4. No hang without a target — bounded debug-module waits
**Files:** `src/RVDebug.cpp`, `src/WCHFlash.cpp`

Upstream spins forever in `while(!get_dmstatus().ALLHALTED){}` (and similar). With
no chip attached those never terminate, so opening the USB port (which triggers a
halt) froze the whole firmware — killing USB and the remote-reflash path. All such
waits now time out after 200 ms (`RVD_SPIN_UNTIL`), orders of magnitude longer than
any real debug op, so a connected target is unaffected but a missing/unresponsive
one can never wedge PicoRVD.

## 5. compare-sections verify fix (`qCRC`)
**File:** `src/GDBServer.cpp`

gdb's `compare-sections`/`load`-verify sends a `qCRC:addr,len` packet. Upstream's
`qC` (current-thread) handler prefix-matched it first and replied `QC1`; gdb then
parsed "QC1" as a checksum and reported **every section as MIS-MATCHED** even on a
perfect flash. Fixed by matching `qCRC` before `qC` and returning an empty reply
(gdb then falls back to reading memory and comparing host-side → "matched").

## 6. Button-free remote reflash — 1200-baud reset
**Files:** `src/main.cpp`, `src/usb_config.cpp`

PicoRVD's main loop polls the USB-CDC line rate; a host "touch" at **1200 baud**
calls `reset_usb_boot()` → the RP2350 reboots into BOOTSEL with no BOOT button.
Implemented by polling `tud_cdc_get_line_coding()` in the loop rather than via
`tud_cdc_line_coding_cb` — the weak-callback override is unreliable in C++ (the
`TU_ATTR_WEAK` attribute propagates to the definition and the linker keeps
TinyUSB's empty stub). See `../scripts/reboot-geek-bootsel.sh`.

## 7. UART sniffer / bridge
**Files:** `src/UartMon.{h,cpp}`, `src/GDBServer.cpp`, `src/main.cpp`

Passive monitor on the GEEK's **UART1 (GP4=TX, GP5=RX)** so PicoRVD can watch the
target's serial output alongside single-wire debugging. New GDB monitor commands:
- `monitor uart` — dump bytes sniffed on GP5 (target TX) to the gdb console.
- `monitor uarttx` — transmit a test string on GP4 (target RX).

The latest line is also shown on the LCD. (Wiring is crossed: GEEK GP4/TX → target
RX, GEEK GP5/RX → target TX.)

## 8. Status LCD
**Files:** `src/Display.{h,cpp}`, `src/font8x8.h`, plus `g_status` hooks in
`PicoSWIO.cpp`, `SoftBreak.cpp`, `GDBServer.cpp`, `main.cpp`.

Drives the GEEK's 240×135 ST7789 (SPI1: SCLK=10, MOSI=11, DC=8, CS=9, RST=12,
BL=25) to show live debug state derived from PicoRVD's own view of the SWIO bus:
target present, GDB-attached, HALT/RUN + PC, live SWIO read/write counters, last
operation, a flash-progress bar, and the target's latest UART line. Debug modules
only poke a lock-free `g_status` struct; all SPI drawing happens in `Display::poll()`
from the main loop, self-throttled to ~8 Hz so it never disturbs SWIO timing (the
PIO runs autonomously; a pause between transactions just idles the line high). The
target-present flag comes from a periodic **non-intrusive DMSTATUS read** (reads
the debug module, does not halt a free-running core). `MADCTL=0xB0` orients the
panel for the GEEK's mounting.

## 9. SD card flasher, flash ID, backups
**Files:** `src/SdFlasher.{h,cpp}`, `src/SdLogic.{h,cpp}`, `src/SdCard.{h,cpp}`,
`src/Button.{h,cpp}`, `lib/fatfs/`, plus `src/main.cpp`, `src/Display.{h,cpp}`,
`CMakeLists.txt`. User guide: README, "SD card flasher".

Makes the GEEK a stand-alone programmer: images are `*.bin` files in the folder
`/ch32` of the micro SD card, a short press of BOOT selects one, holding BOOT for 1.5 s
flashes it. Active only while no gdb host has the port open.

- **Card** — own SPI-mode block driver (`SdCard.cpp`) on **SPI0: SCK GP18,
  MOSI/CMD GP19, MISO/D0 GP20, CS/D3 GP23** (from the RP2350-GEEK schematic; D1
  GP21 and D2 GP22 only get pull-ups). Note that the SDK board header
  `waveshare_rp2350_geek.h` names GP17 as the default SPI chip select and calls
  GP23 the SMPS mode pin; the schematic wires GP23 to the card's D3/CS, and
  that is what is used. 400 kHz to initialise, then 4 MHz; CRC7/CRC16 on
  (CMD59), a block with a CRC error is repeated up to 3 times. Every wait has a
  time limit and calls `tud_task()`; an empty slot costs ~3 ms every 2 s. The
  slot has no card-detect switch, so a mounted card is checked with CMD13 once
  a second.
- **File system** — ChaN's **FatFs R0.15 w/patch1** (BSD-style 1-clause
  licence), copied unmodified from the Pico SDK's TinyUSB tree into `lib/fatfs`;
  only `ffconf.h` is ours (LFN on with a static buffer, one volume, no exFAT, no
  RTC: files are dated 2026-01-01).
- **Button** — BOOT is the QSPI chip select of the RP2350's own flash. Read as
  in pico-examples `picoboard/button`: a RAM function that, with interrupts
  off, floats the pin for a moment and samples it. Polled at 40 Hz, debounced.
- **Chip handling** — a chip that appears (2 probes in a row; gone after 3
  missed ones) is halted, checked to be a 16 KB part (`ESIG_FLACAP`), read
  whole twice and compared, then reset and resumed. Because a chip plugged in
  after start-up has never seen the SWIO enable sequence, `swio->reset()` is
  repeated when a probe gets no answer and gdb is not connected,
  and the probe is tried again. It is never repeated
  for a chip that answers: on the real board a second enable sequence made
  the flash read that follows fail and the chip stop answering. (Found with
  the chip connected at start-up; plugging a chip in later is untested.)
  The flasher talks to the chip through `RVDebug` and `WCHFlash` (sector erase
  ×16, then the same per-64-byte-page `write_flash` gdb uses), never through
  `SoftBreak`, and blocks the main loop while it does (a callback keeps
  `tud_task()`, the 1200-baud touch, the UART monitor and the LCD going), so
  the SWIO bus has one user at a time. If a gdb host connects while a new chip
  is being read, the read is given up.
- **gdb after an automatic read** — `SoftBreak::halt()` trusts its `halted` flag only if the chip's debug module
  agrees. The flasher halts, resets and resumes the chip through `RVDebug`
  directly, which left the flag stale: the first gdb session after an
  automatic read attached to a running chip and read garbage.
- **Flash ID** — zlib CRC-32 over the 16384 bytes of flash; images get the ID
  of their content padded with `0xFF`. **Forth identity** — rvpc-forth images
  carry `RVF1` + a 16-byte name before the chain of saved blocks; the number of
  blocks is the version (`forth_ident()` in `SdLogic.cpp`; format in the README).
- **Nothing in the root** — the card may be a general one with unrelated
  `.bin` files and folders (a `Backup` folder, say; FAT names ignore case).
  Images are read from `/ch32` only, backups and the log go to `/ch32/backup`,
  and both folders are made when something is first stored, never at mount.
- **Backups** — content that is not blank, not equal to an image and not yet
  in `/ch32/backup` (a file of the right size whose name ends in `<ID>.bin`) is
  written to `/ch32/backup/<ID>.bin` or
  `/ch32/backup/<name>-v<version>-<ID>.bin`, read back and compared. One line
  per identified chip in `/ch32/backup/log.txt`.
  **Nothing is erased that is not on the card**: before flashing, the chip is
  read again and the same rule applied; if the backup cannot be written the
  flash is refused (`NOT BACKED UP`).
- **LCD** — the SD state shares the title row; the progress bar became a thin
  strip under the operation row; below it three rows in a half-width (8×16)
  rendering of the same font: what the chip holds, the selected image, and the
  UART line (now 30 characters in one row instead of 15+15 in two).

The logic without hardware is in `SdLogic.cpp` / `HostIo.cpp` and tested on the
PC, together with a simulation of the whole flasher (real `SdFlasher.cpp`,
`SdCard.cpp` and FatFs against a simulated SD card and chip): `test/host/run.sh`.

## 10. The card from gdb — monitor commands and file transfer
**Files:** `src/HostIo.{h,cpp}`, `src/GDBServer.{h,cpp}`, `src/SdFlasher.cpp`

- `monitor sd`, `monitor sd id`, `monitor sd ls [dir]` (read-only; formats in
  the README).
- gdb's Host I/O packets, so that `remote put`, `remote get` and
  `remote delete` work on the card: `vFile:setfs`, `open`, `pread`, `pwrite`,
  `close`, `unlink`; anything else gets the empty "not supported" reply. One
  open file at a time (a second open fails with EMFILE), paths relative to the
  card's root (`ch32/paddle.bin`), `..` refused; an `open` that creates a file
  makes its missing folders, two levels at most. A reply to `pread` carries as
  many bytes as fit in the advertised PacketSize after escaping.

Two old bugs in the packet sender had to go for binary replies to work, both
independent of the SD card:
- **Escaped bytes hung the sender.** `SEND_PACKET_ESCAPE` never advanced its
  cursor, so the first `#`, `$`, `}` or `*` in any reply was sent forever.
- **A NAK re-sent nothing.** On `-` the state went back to `SEND_PACKET` with
  the cursor still at the end of the packet; now the reply is sent again from
  its `$`.

---

## Files added
```
src/UartMon.h  src/UartMon.cpp      # UART1 sniffer/bridge
src/Display.h  src/Display.cpp      # ST7789 status screen
src/font8x8.h                       # self-contained 8x8 font (host-validated)
src/SdFlasher.h src/SdFlasher.cpp   # SD card flasher: chip ID, backups, button, flashing
src/SdLogic.h  src/SdLogic.cpp      # its hardware-free logic (CRC, Forth identity, lists, texts)
src/SdCard.h   src/SdCard.cpp       # SD card SPI-mode block driver + FatFs diskio
src/Button.h   src/Button.cpp       # BOOT button read
src/HostIo.h   src/HostIo.cpp       # gdb Host I/O (vFile) parsing, paths, escaping
lib/fatfs/                          # FatFs R0.15 w/patch1 (ChaN), own ffconf.h
test/host/                          # PC tests: run.sh, unit tests, gdb server test, simulation
src/stubs-noudev.c  (minichlink)    # unrelated: minichlink no-udev build
LOCAL_PATCHES.md                    # this file
```
