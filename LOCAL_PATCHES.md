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

---

## Files added
```
src/UartMon.h  src/UartMon.cpp      # UART1 sniffer/bridge
src/Display.h  src/Display.cpp      # ST7789 status screen
src/font8x8.h                       # self-contained 8x8 font (host-validated)
src/stubs-noudev.c  (minichlink)    # unrelated: minichlink no-udev build
LOCAL_PATCHES.md                    # this file
```
