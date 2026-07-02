// Display.h — live status screen for PicoRVD on the RP2350-GEEK's 1.14" LCD.
//
// The GEEK carries a 240x135 ST7789 panel on SPI1 (see the board schematic:
// SCLK=GP10, MOSI=GP11, DC=GP8, CS=GP9, RST=GP12, backlight=GP25). PicoRVD
// already knows everything happening on the CH32V003's single-wire debug bus,
// so instead of sniffing raw traffic we surface PicoRVD's own view of it:
// connection state, whether the target is responding, halted/running, the PC,
// live SWIO read/write counters, and flash erase/program/verify progress.
//
// The debug code (PicoSWIO / RVDebug / SoftBreak / GDBServer / WCHFlash) only
// pokes fields in the global `g_status` below — cheap, non-blocking. The actual
// SPI drawing happens in Display::poll(), called from the main loop and
// self-throttled, so it never interferes with debug-bus timing (the SWIO PIO
// runs autonomously; a pause between transactions just idles the line high).
#pragma once
#include <stdint.h>

// ---------------------------------------------------------------------------
// Shared status, written by the debug modules, read by the display.
// Fields are plain scalars updated with single writes — a torn read only ever
// causes a one-frame cosmetic glitch, so no locking is needed.
struct ChipStatus {
  volatile bool     gdb_connected;         // a GDB host has the CDC port open
  volatile bool     target_present;        // CH32 responded to a debug op recently
  volatile bool     halted;                // core halted (vs running)
  volatile uint32_t pc;                    // last observed program counter
  volatile uint32_t flash_kb;              // target flash size (KB), 0 = unknown

  volatile uint32_t swio_reads;            // SWIO read transactions this power-up
  volatile uint32_t swio_writes;           // SWIO write transactions this power-up

  volatile uint32_t flash_written;         // bytes programmed in the current op
  volatile uint32_t flash_total;           // bytes expected (0 = not programming)

  char              op[18];                // last operation label ("ERASE", ...)
  volatile uint32_t op_seq;                // bump to signal op[] changed
  volatile bool     op_error;              // last op failed / target-wait timed out
};

extern volatile ChipStatus g_status;

// Convenience helpers the debug code uses to report activity.
void status_set_op(const char* label, bool error=false);
void status_target_seen(bool present);

// ---------------------------------------------------------------------------
class Display {
public:
  void init();          // bring up SPI1 + the ST7789, paint the static frame
  void poll();          // called every main-loop iteration; redraws on a timer
private:
  void draw_status();
  uint32_t last_ms      = 0;
  // Shadow of what each text row currently shows, so we only repaint on change.
  char     shadow[8][24] = {};
  uint32_t shadow_fg[8]  = {};
  uint32_t last_op_seq   = 0xFFFFFFFF;
  uint32_t last_prog     = 0xFFFFFFFF;
};
