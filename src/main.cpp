#include <stdio.h>

#include "pico/stdlib.h"
#include "pico/bootrom.h"   // reset_usb_boot() for remote reflash
#include "tusb.h"

#include "PicoSWIO.h"
#include "RVDebug.h"
#include "WCHFlash.h"
#include "SoftBreak.h"
#include "Console.h"
#include "GDBServer.h"
#include "UartMon.h"
#include "Display.h"
#include "SdFlasher.h"
#include "debug_defines.h"
#include "utils.h"

static Display g_display;

// Override at build time with -DPIN_SWIO=n (e.g. cmake -DPIN_SWIO=4).
// Default 28 is the original Pico pin; on the RP2350-GEEK pick a pin that is
// actually broken out on the external connector.
#ifndef PIN_SWIO
#define PIN_SWIO 28
#endif
// Optional helper: a second GPIO wired in parallel with SWIO acting as a purely
// passive extra pull-up (input + pull-up => ~50k in parallel with SWIO's own
// ~50k => ~25k net). On the RP2350-GEEK, GP29 sits next to GP28 on the same
// header — one extra jumper, no resistor needed.
#define PIN_SWIO_PULLUP 29
const int PIN_UART_TX = 0;
const int PIN_UART_RX = 1;
const int ch32v003_flash_size = 16*1024;

void delay_us(int us) {
  auto now = time_us_32();
  while(time_us_32() < (now + us));
}

//------------------------------------------------------------------------------
// Remote reflash: a 1200-baud "touch" from the host reboots us into the ROM
// USB bootloader (BOOTSEL), so PicoRVD can be updated without the physical
// BOOT button. Polled rather than done via tud_cdc_line_coding_cb, whose
// weak-symbol override is unreliable in C++ (the attribute propagates and
// the linker may keep TinyUSB's empty stub). Default rate is 115200, so
// only a deliberate 1200-baud open triggers this.

static void check_reboot_touch() {
  cdc_line_coding_t lc;
  tud_cdc_n_get_line_coding(0, &lc);
  if (lc.bit_rate == 1200) reset_usb_boot(0, 0);
}

// Called often from inside the SD flasher's long operations (reading a chip,
// writing a backup, flashing), which do not return to the main loop until
// they are done: keeps USB and with it the reboot touch alive, and the LCD up
// to date. It does not run the gdb server, so the SWIO bus has one user.
static void service_long_op() {
  tud_task();
  check_reboot_touch();
  uart_mon_poll();
  g_display.poll();
}

// Called while the SD driver waits for the card in the middle of a block.
static void service_usb_only() {
  tud_task();
}

//------------------------------------------------------------------------------

int main() {
  // Enable non-USB serial port on gpio 0/1 for meta-debug output :D
  stdio_uart_init_full(uart0, 1000000, PIN_UART_TX, PIN_UART_RX);

  printf_g("\n\n\n");
  printf_g("//==============================================================================\n");
  printf_g("// PicoRVD 0.0.2\n\n");

  // Passive pull-up helper on PIN_SWIO_PULLUP (wire it to SWIO in parallel).
  gpio_init(PIN_SWIO_PULLUP);
  gpio_set_dir(PIN_SWIO_PULLUP, GPIO_IN);
  gpio_pull_up(PIN_SWIO_PULLUP);

  // Passive UART sniffer on GP4/GP5 — watch the target's serial output.
  uart_mon_init(UARTMON_BAUD);

  // Status LCD (ST7789 on SPI1). Brings up the panel + splash before we start
  // poking the target, so the screen is alive even if no chip is attached.
  g_display.init();

  printf_g("// Starting PicoSWIO\n");
  PicoSWIO* swio = new PicoSWIO();
  swio->reset(PIN_SWIO);

  printf_g("// Starting RVDebug\n");
  RVDebug* rvd = new RVDebug(swio, 16);
  rvd->init();
  //rvd->dump();

  printf_g("// Starting WCHFlash\n");
  WCHFlash* flash = new WCHFlash(rvd, ch32v003_flash_size);
  flash->reset();
  //flash->dump();

  printf_g("// Starting SoftBreak\n");
  SoftBreak* soft = new SoftBreak(rvd, flash);
  soft->init();
  //soft->dump();

  printf_g("// Starting GDBServer\n");
  GDBServer* gdb = new GDBServer(rvd, flash, soft);
  gdb->reset();
  //gdb->dump();

  printf_g("// Starting Console\n");
  Console* console = new Console(rvd, flash, soft);
  console->reset();
  //console->dump();

  printf_g("// Starting SdFlasher\n");
  SdFlasher* sdf = new SdFlasher(rvd, flash, service_long_op, service_usb_only);
  sdf->init();
  g_sd_service = sdf;   // `monitor sd ...` and file transfer in the gdb server

  printf_g("// Everything up and running!\n");

  console->start();
  while (1) {

    //----------------------------------------
    // Update TinyUSB

    static bool tud_init_done = false;
    if (!tud_init_done) {
      tud_init(BOARD_TUD_RHPORT);
      tud_init_done = true;
    }
    tud_task();

    // Remote reflash by a 1200-baud "touch" (see check_reboot_touch above).
    check_reboot_touch();

    // Drain any serial bytes the target sent on UART1 (GP5).
    uart_mon_poll();

    // Periodically confirm the target is alive with a NON-intrusive debug-module
    // status read (DMSTATUS lives in the debugger, not the core — this does not
    // halt a free-running chip). Lets the LCD show "CH32V003" even when idle.
    // A missing chip reads back as all-0 (line low) or all-1 (pull-up).
    {
      static uint32_t last_probe_ms = 0;
      uint32_t now_ms = to_ms_since_boot(get_absolute_time());
      if (now_ms - last_probe_ms > 400) {
        last_probe_ms = now_ms;
        bool gdb = tud_cdc_n_connected(0) || g_status.gdb_connected;
        uint32_t ds = swio->get(DM_DMSTATUS);
        bool present = (ds != 0x00000000 && ds != 0xFFFFFFFF);
        // A chip that was plugged in after we started has not been told to
        // answer on SWIO yet. Only when nothing answers (and gdb is not using
        // the bus) repeat the start-up sequence and look again, so that chips
        // can be swapped with the stick plugged in. Never do it to a chip that
        // answers: on the real board a second start-up sequence made the
        // flash read that follows fail ("READ ERR lost") and the chip stop
        // answering. The sequence resets the chip's debug module, so what
        // RVDebug remembers about it is dropped too.
        if (!present && !gdb) {
          swio->reset(PIN_SWIO);
          rvd->init();
          ds = swio->get(DM_DMSTATUS);
          present = (ds != 0x00000000 && ds != 0xFFFFFFFF);
        }
        status_target_seen(present);
        sdf->on_probe(present, gdb);
      }
    }

    // Refresh the status LCD (self-throttled to ~8 Hz).
    g_display.poll();

    //----------------------------------------
    // Update GDB stub

    bool connected = tud_cdc_n_connected(0);
    bool usb_ie = tud_cdc_n_available(0); // this "available" check is required for some reason
    char usb_in = 0;
    char usb_out = 0;
    bool usb_oe = 0;

    if (usb_ie) {
      tud_cdc_n_read(0, &usb_in, 1);
    }
    gdb->update(connected, usb_ie, usb_in, usb_oe, usb_out);

    if (usb_oe) {
      tud_cdc_n_write(0, &usb_out, 1);
      tud_cdc_n_write_flush(0);
    }

    //----------------------------------------
    // SD card flasher: card, button, chip identification. Only acts on the
    // chip while no gdb host has the port open; after the gdb update so that
    // a disconnect has been handled (chip resumed) before it does anything.

    sdf->poll(connected || g_status.gdb_connected);

    //----------------------------------------
    // Update uart console

    bool ser_ie = uart_is_readable(uart0);
    char ser_in = 0;

    if (ser_ie) {
      uart_read_blocking(uart0, (uint8_t*)&ser_in, 1);
    }
    console->update(ser_ie, ser_in);
  }

  return 0;
}

//------------------------------------------------------------------------------
