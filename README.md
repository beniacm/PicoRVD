# PicoRVD 

This repo contains a GDB-compatible remote debug interface for the RISC-V based CH32V003 series of chips by WinChipHead.

It allows you to program and debug a CH32V003 chip without needing the proprietary WCH-Link dongle or a modified copy of OpenOCD.

The app runs on a Raspberry Pi Pico and can communicate with the CH32V003 via WCH's semi-proprietary single-wire (SWIO) interface.

**This tool is very, very alpha - beware of bugs**

---

## 🔱 This is a fork — what's different from upstream

This fork (`beniacm/PicoRVD`, based on `Community-PIO-CH32V/PicoRVD`) adds
**RP2350 / Raspberry Pi Pico 2 support** and several fixes, developed and verified
on a **Waveshare RP2350-GEEK** driving a bare CH32V003 over plain Dupont wires.
Full rationale for each item is in **[`LOCAL_PATCHES.md`](LOCAL_PATCHES.md)**.

**Bug fixes (apply to plain RP2040 too):**
- **`compare-sections` / flash verify no longer falsely reports `MIS-MATCHED`.**
  gdb's `qCRC` packet was being swallowed by the `qC` thread-id handler.
- **No more hang when no chip is attached.** The `while(!ALLHALTED){}` debug-module
  spin-waits are now bounded with a 200 ms timeout.

**RP2350 support:**
- SWIO PIO clock divider is derived from `clk_sys` instead of hardcoded `/12`
  (the RP2350 runs at 150 MHz, not the RP2040's 125 MHz — the old value broke the
  single-wire timing).
- `PIN_SWIO` is now a CMake option: `-DPIN_SWIO=n` (default GP28).

**New capabilities:**
- **Resistor-free SWIO** — the `singlewire.pio` waveform actively pre-charges the
  line and uses a stretched, late-sampled read, so the external ~1 kΩ pull-up is
  **no longer required** over jumper wires.
- **Button-free reflash** — a 1200-baud USB-CDC "touch" reboots the board into
  BOOTSEL (no BOOT button).
- **UART sniffer/bridge** on UART1 (GP4/GP5): `monitor uart` and `monitor uarttx`.
- **Status LCD** for the RP2350-GEEK's 240×135 ST7789 (SPI1): live target-present,
  HALT/RUN, PC, SWIO traffic counters, flash-progress bar, last op, and the
  target's UART output.

- **SD card flasher** — with a micro SD card in the GEEK's slot the stick
  reflashes chips by itself: BOOT button selects a `.bin` from the card's
  folder `/ch32`, holding it flashes.
  Every chip's flash is identified (CRC-32) and backed up to the card first.
  The card is also reachable from gdb (`monitor sd`, `remote put/get/delete`).
  See [SD card flasher](#sd-card-flasher-rp2350-geek) below.

Build for the RP2350-GEEK: `cmake -B bin -DPICO_BOARD=waveshare_rp2350_geek -DPIN_SWIO=28 && make -j -C bin`.
The LCD/UART/SD additions are GEEK-specific; the two bug fixes and the RP2350 clock
fix are generally useful. Everything below the next section is the original
upstream README.

---

## SD card flasher (RP2350-GEEK)

With a FAT16 or FAT32 micro SD card in the slot, the stick can flash a CH32V003
without a PC. All of this runs only while **no gdb host has the USB port open**;
with gdb connected the button does nothing and the chip is left to gdb.

### Flashing a chip

1. Put the images in the folder **`/ch32`** of the card as `*.bin` files (raw
   flash content from address 0, at most 16384 bytes; shorter files are padded
   with `0xFF`). Up to 64 images are listed, sorted by name. Subfolders of
   `/ch32` are not searched.
2. Connect a chip. It is halted, its whole flash is read (twice, and compared),
   and it runs again from reset. The LCD shows its **flash ID**, and the content
   is stored on the card if it is not there yet (see *Backups*).
3. **Short press** of the BOOT button (released within 0.5 s): select the next
   image. The list wraps around.
4. **Hold** BOOT for 1.5 s (a bar fills; letting go before it is full cancels):
   the selected image is flashed. The chip is read once more first (it may be
   another chip, or its program may have changed its own flash); then the whole
   flash is erased, the image programmed, the flash read back and its CRC
   compared, and the chip runs from reset. The result (`OK` and the new ID, or
   an error) stays on the LCD until the next button press or until the chip is
   removed.

A chip is never erased unless what it holds is blank, equal to an image on the
card, or stored in `/ch32/backup` and read back correctly. Only the main flash
is written; option bytes are not touched. Chips can be swapped with the stick
plugged in.

The card can be one that is used for other things too. Everything of the stick
is in `/ch32`; the root directory and all other folders are neither read for
images nor written to. `/ch32` and `/ch32/backup` are made when something is
first stored there (a backup, or a file sent from gdb), not when a card is
merely put in.

### Flash ID and Forth identity

The **flash ID** is the CRC-32 (the zlib one) of the 16384 bytes of the chip's
flash, as 8 upper-case hex digits. An image file has the ID its content will
have in the chip (file padded with `0xFF` to 16384 bytes), so
`python3 -c "import sys,zlib; d=open(sys.argv[1],'rb').read(); print('%08X' % zlib.crc32(d + b'\\xff'*(16384-len(d))))" image.bin`
prints the ID of `image.bin`. A fully erased flash has the ID `690B37D3` and is
shown as `blank`.

An image of the rvpc-forth system also
carries a **name and a version**. They are read from the flash content like
this:

- At an address *A* that is a multiple of 64 (0 < *A* < flash size), the four
  bytes before *A* are ASCII `RVF1`. The lowest such *A* counts where the
  16-bit cell at *A*+16 is `0xFFFF`, `0` or a valid link (see below).
- *A* .. *A*+15 is the name: 1 to 16 printable ASCII characters (`0x21`..`0x7E`),
  padded with `0xFF`. All `0xFF`: no name given, shown as `forth`.
- The version is the number of saved blocks. Starting at *x* = *A*+16 with
  version 0, read the 16-bit little-endian cell *n* at *x*: if *n* is 0, *x*
  moves to the next multiple of 64 above *x*; if *n* > *x*, *n* <= flash size
  and *n* is a multiple of 4, the version goes up by one and *x* = *n*;
  anything else (`0xFFFF` included) ends the walk, as does *x* >= flash size − 2.

So every `SAVE` raises the version, and two different chips with the same name
and version are still told apart by their flash ID.

### The LCD

```
PicoRVD     SD 3        card: no SD | SD err | SD ... | SD <images>[+]
CH32V003 idle           (as before)
RUN  pc0000123          (as before)
rd1234   wr567          (as before)
OK 1A2B3C4D             last operation, progress bar below it
PADDLE v6 1A2B3C4D paddle.bin    what the chip holds
>2/5 paddle.bin 16K = chip       the selected image
hello from the target            last UART line of the target
```

The three lower rows use a half-width font (30 characters). `SD 64+` means that
there are more than 64 images and only the first 64 are listed.

What the chip holds: `ID 1A2B3C4D <note>`, or `<NAME> v<version> 1A2B3C4D <note>`
for a Forth image. The note is the name of the image file with the same ID,
`blank`, `saved` (stored in `/ch32/backup` just now), `known` (was already in
`/ch32/backup`) or `NOT SAVED` (no card, or the card failed). Without an ID:
`ID -------- no chip`, `ID -------- reading`, `ID ???????? read failed`,
`ID ???????? flash failed`, and `ID ???????? not read (gdb)` after gdb had the
chip (it is read again when a flash is started).

The selected image: `>2/5 <name> <size>` followed by ` = chip` (same ID as the
chip), ` too big`, ` empty`, ` error` (could not be read) or ` ...` (ID not
computed yet); long names are shortened with `~`. Without images:
`> no SD card`, `> reading card`, `> no /ch32/*.bin` (no folder `/ch32`, or no
`.bin` file in it).

Messages in the operation row:

| Message | Meaning |
|---|---|
| `READ CHIP`, `BACKUP`, `LOAD IMAGE`, `ERASE`, `PROGRAM`, `VERIFY` | in progress |
| `CHIP blank`, `CHIP = image`, `CHIP known`, `CHIP saved` | chip identified; see the ID row |
| `CHIP not saved` | chip identified, no card to store its content on |
| `READ ERR halt` / `lost` / `differ` / `size` | chip did not halt / stopped answering / two reads differ / is not a 16 KB chip. Reconnect the chip to try again |
| `SD ERR mkdir` / `open` / `write` / `verify` / `read` / `log`, `SD FULL` | the card failed while storing a backup or reading an image |
| `HOLD TO FLASH`, `CANCELLED` | button held / released too early |
| `NO IMAGE`, `IMAGE EMPTY`, `IMAGE TOO BIG`, `NO CHIP` | cannot flash: nothing selected, zero-length file, file larger than the flash, no chip |
| `IMAGE CHANGED` | the file is not what it was when the card was read; the list is read again |
| `NOT BACKED UP` | the chip's content could not be stored on the card, so it is not erased |
| `FLASH ERR halt` / `erase` / `write` / `read`, `VERIFY FAILED` | flashing failed; hold again to repeat |
| `OK 1A2B3C4D` | flashed and verified; the chip runs |

### Backups

Chip content that is neither blank nor equal to an image in `/ch32` is stored
in the folder `/ch32/backup` of the card, once:

- `/ch32/backup/1A2B3C4D.bin` — named by the flash ID, or
- `/ch32/backup/PADDLE-v6-1A2B3C4D.bin` — name, version and flash ID for a Forth
  image (characters of the name other than letters, digits, `-`, `_`, `+`
  become `_`).

Content counts as already stored when `/ch32/backup` holds a file of the right size
whose name ends in `<ID>.bin`, whatever comes before, so backups may be renamed
as long as the ID stays at the end. A new backup is read back and its CRC
compared; a file that does not match is deleted again.

Every identified chip adds a line to `/ch32/backup/log.txt`:

```
<number> <ID> <size> <name>-v<version>|- <saved | known | image <file> | blank>
```

for example `12 1A2B3C4D 16384 PADDLE-v6 saved` or `13 690B37D3 16384 - blank`.
The number counts on from the last line of the file. To put a backup back into a
chip, copy it to `/ch32`. Files written by the stick are dated
2026-01-01 (it has no clock).

### From gdb

Read-only monitor commands (output goes to the gdb console):

- `monitor sd` — the card, the images in `/ch32` (`*` marks the selected one;
  `0 images` when there is no `/ch32`) with size,
  flash ID and Forth name/version, what the chip held when it was last read,
  and the result of the last flash:
  ```
  SD: mounted FAT32, 3 images
   1 blink.bin 1000 29690D30
  *2 paddle.bin 16384 1A2B3C4D PADDLE v6 = chip
   3 toobig.bin 20000 -------- too big
  selected: 2 paddle.bin
  chip: 1A2B3C4D 16384 PADDLE v6 image paddle.bin (stale)
  flash: OK 1A2B3C4D paddle.bin
  ```
- `monitor sd id` — reads the chip's flash now and prints
  `ID 1A2B3C4D size 16384`, with ` name PADDLE version 6` for a Forth image and
  ` blank` for an erased chip. The chip is left as it was (halted stays halted,
  running runs on). Nothing is written to chip or card.
- `monitor sd ls [dir]` — the files of a directory of the card (default: the
  root; `monitor sd ls ch32` for the images), one `<name> <size>` per line,
  `<name>/` for directories.

File transfer uses gdb's own commands; paths are relative to the root of the
card (`..` is refused), one file at a time:

```
(gdb) remote put build/paddle.bin ch32/paddle.bin
(gdb) remote get ch32/backup/PADDLE-v6-1A2B3C4D.bin saved.bin
(gdb) remote delete ch32/old.bin
```

A file that is put into a folder that does not exist yet gets the folder made
(up to two levels, so `ch32/paddle.bin` works on a card without `/ch32`). After
a file was written to or deleted from `/ch32` the image list is read again.

### How it is built

- Card: SPI mode on SPI0, SCK GP18, MOSI (CMD) GP19, MISO (D0) GP20, CS (D3)
  GP23, as in the RP2350-GEEK schematic; 4 MHz, CRC checked in both directions.
  The slot has no card-detect switch; an empty slot is polled every 2 s (3 ms).
- File system: [FatFs](http://elm-chan.org/fsw/ff/) R0.15 w/patch1 by ChaN
  (`lib/fatfs`, unmodified except `ffconf.h`; BSD-style 1-clause licence, see
  `lib/fatfs/LICENSE.txt`). Long file names are on; exFAT is off (cards of
  64 GB and more must be formatted as FAT32).
- Button: the BOOT button is the QSPI chip-select line of the RP2350's own
  flash. It is sampled 40 times a second by a short routine that runs from RAM
  with interrupts off.
- Tests that run on the PC: `test/host/run.sh` (logic, gdb packet handling, and
  the whole flasher against a simulated card and chip).

---

## Repo Structure

**src** is the main codebase. It compiles using the Pico SDK + CMake.

**src/singlewire.pio** is the Pico PIO code that generates SWIO waveforms on GP28

**example** contains a trivial blink example that builds using cnlohr's "ch32v003fun" library. You will need gcc-riscv64-unknown-elf installed to build. See build.sh/flash.sh/debug.sh for basic usage.

**test** contains just a simple tests to exercise aligned and unaligned reads/writes via the debug interface.

## Usage

Connect pin PD1 on your CH32V device to the Pico's SWIO pin (defaults to pin GP28), connect CH32V ground to Pico ground, and add a 1Kohm pull-up resistor from SWIO to +3.3v.

After that run "gdb-multiarch {your_binary.elf}" and type "target extended-remote /dev/ttyACM0" to connect to the debugger (replace ttyACM0 with whatever port your Pico shows up as).

Most operations should be faster than the WCH-Link by virtue of doing some basic Pico-side caching and avoiding redundant debug register read/writes.

Not all GDB remote functionality is implemented, but read/write of RAM, erasing/writing flash, setting breakpoints, and stepping should all work. The target chip can be reset via "monitor reset".

Monitor commands of this fork: `monitor reset`, `monitor uart`, `monitor uarttx`, and for the SD card `monitor sd`, `monitor sd id`, `monitor sd ls [dir]` (see [SD card flasher](#sd-card-flasher-rp2350-geek)).

## Building:

Install the prerequisites:
```
sudo apt install cmake gcc-arm-none-eabi gcc-riscv64-unknown-elf xxd
```

Then run build.sh in the repo root. CMake should auto-fetch the Pico SDK as part of the build process.

Run "upload.sh" to upload PicoRVD to your Pico if it's connected to a Pico Debug Probe, or just use the standard hold-reset-and-reboot to mount your Pico as a flash drive and then copy bin/picorvd.uf2 to it.

## Modules

PicoRVD is broken up into a couple modules that can (in principle) be reused independently:

### PicoSWIO
Implements the WCH SWIO protocol using the Pico's PIO block. Exposes a trivial get(addr)/put(addr,data) interface. Does not currently support "fast mode", but the standard mode runs at ~800kbps and should suffice.

Spec here - https://github.com/openwch/ch32v003/blob/main/RISC-V%20QingKeV2%20Microprocessor%20Debug%20Manual.pdf

### RVDebug
Exposes the various registers in the official RISC-V debug spec along with methods to read/write memory over the main bus and halt/resume/reset the CPU.

Spec here - https://github.com/riscv/riscv-debug-spec/blob/master/riscv-debug-stable.pdf 

### WCHFlash
Methods to read/write the CH32V003's flash. Most stuff hardcoded at the moment. WCHFlash does _not_ clobber device RAM, instead it streams data directly to the flash page buffer. This means that in theory you should be able to use it to replace flash contents without needing to reset the CPU, though I haven't tested that yet.

CH32V003 reference manual here - http://www.wch-ic.com/downloads/CH32V003RM_PDF.html

### SoftBreak
The CH32V003 chip does _not_ support any hardware breakpoints. The official WCH-Link dongle simulates breakpoints by patching and unpatching flash every time it halts/resumes the processor. SoftBreak does something similar, but with optimizations to minimize the number of page updates needed. It also avoids page updates during the common 'single-step by setting breakpoints on every instruction' thing that GDB does, which makes stepping way faster.

### GDBServer
Communicates with the GDB host via the Pico's USB-to-serial port. Translates the GDB remote protocol into commands for RVDebug/WCHFlash/SoftBreak.

See "Appendix E" here for spec - https://sourceware.org/gdb/current/onlinedocs/gdb.pdf

### Console
A trivial serial console on UART0 (pins GP0/GP1) that implements methods for debugging the debugger itself and basic device inspection.
Connect via "minicom -b 1000000 -D /dev/ttyACM0" (replace ttyACM0 with your debug probe port) and type "help" to get a list of commands.
