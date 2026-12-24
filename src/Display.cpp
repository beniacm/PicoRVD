// Display.cpp — 240x135 ST7789 status screen for PicoRVD on the RP2350-GEEK.
// See Display.h for the design (debug modules poke g_status; we render it here).
//
// Panel wiring (from the RP2350-GEEK schematic), all on SPI1:
//   SCLK=GP10  MOSI=GP11  DC=GP8  CS=GP9  RST=GP12  Backlight=GP25
// SPI1 is otherwise unused (SWIO owns pio0, USB is internal), so there is no
// contention. Rendering is throttled and only repaints text rows that changed.

#include "Display.h"
#include "UartMon.h"
#include "font8x8.h"
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/spi.h"
#include "hardware/gpio.h"

// ---- global status ---------------------------------------------------------
volatile ChipStatus g_status = {};
SdUiStatus g_sdui = {};

void status_set_op(const char* label, bool error) {
  strncpy((char*)g_status.op, label, sizeof(g_status.op) - 1);
  ((char*)g_status.op)[sizeof(g_status.op) - 1] = 0;
  g_status.op_error = error;
  g_status.op_seq++;
}
void status_target_seen(bool present) { g_status.target_present = present; }

// ---- ST7789 panel ----------------------------------------------------------
#define LCD_SPI     spi1
#define LCD_SCLK    10
#define LCD_MOSI    11
#define LCD_DC       8
#define LCD_CS       9
#define LCD_RST     12
#define LCD_BL      25
#define LCD_W      240   // visible, landscape
#define LCD_H      135
#define LCD_XOFF    40   // 1.14" panel window offsets within the ST7789 RAM
#define LCD_YOFF    53

// RGB565 colours
#define C_BG    0x0000
#define C_TITLE 0xFFFF
#define C_DIM   0x8410
#define C_GOOD  0x07E0   // green
#define C_WARN  0xFFE0   // yellow
#define C_BAD   0xF800   // red
#define C_INFO  0x07FF   // cyan
#define C_BAR   0x05FF   // light blue

// Text grid: 8x8 font at 2x = 16x16 cells -> 15 cols x 8 rows.
#define CELL   16
#define COLS   (LCD_W / CELL)   // 15
#define ROWS   (LCD_H / CELL)   // 8

// Screen layout (135 pixel rows):
//   y   0.. 79  five wide rows: title + SD state, chip, core, counters, operation
//   y  80.. 86  progress bar (flash, backup, button hold)
//   y  87..134  three narrow rows (8x16 cells, 30 columns): chip ID, selected
//               image, target UART
#define BAR_Y        (5 * CELL)
#define BAR_H        7
#define NARROW_Y0    (BAR_Y + BAR_H)
#define NARROW_COLS  (LCD_W / 8)   // 30

static inline void cs(bool lo)  { gpio_put(LCD_CS, !lo); }
static inline void dc(bool data){ gpio_put(LCD_DC, data); }

static void wr_cmd(uint8_t c) {
  cs(true); dc(false); spi_write_blocking(LCD_SPI, &c, 1); cs(false);
}
static void wr_data(const uint8_t* d, size_t n) {
  cs(true); dc(true); spi_write_blocking(LCD_SPI, d, n); cs(false);
}
static void wr_data8(uint8_t d) { wr_data(&d, 1); }

// Set the RAM address window (accounting for the panel's offsets).
static void set_window(int x, int y, int w, int h) {
  int x0 = x + LCD_XOFF, x1 = x + w - 1 + LCD_XOFF;
  int y0 = y + LCD_YOFF, y1 = y + h - 1 + LCD_YOFF;
  uint8_t buf[4];
  wr_cmd(0x2A); buf[0]=x0>>8; buf[1]=x0&0xFF; buf[2]=x1>>8; buf[3]=x1&0xFF; wr_data(buf,4);
  wr_cmd(0x2B); buf[0]=y0>>8; buf[1]=y0&0xFF; buf[2]=y1>>8; buf[3]=y1&0xFF; wr_data(buf,4);
  wr_cmd(0x2C); // RAMWR
}

static void fill_rect(int x, int y, int w, int h, uint16_t color) {
  if (w <= 0 || h <= 0) return;
  set_window(x, y, w, h);
  uint8_t hi = color >> 8, lo = color & 0xFF;
  static uint8_t row[LCD_W * 2];
  for (int i = 0; i < w; i++) { row[2*i] = hi; row[2*i+1] = lo; }
  cs(true); dc(true);
  for (int r = 0; r < h; r++) spi_write_blocking(LCD_SPI, row, w * 2);
  cs(false);
}

// Draw one 8x8 glyph, always 16 pixels tall, 16 (wide) or 8 (narrow) pixels
// across, with its top left corner at (x, y).
static void draw_glyph(int x, int y, char ch, bool wide, uint16_t fg, uint16_t bg) {
  const uint8_t* g;
  static const uint8_t blank[8] = {0};
  if ((uint8_t)ch >= FONT_FIRST_CHAR && (uint8_t)ch <= FONT_LAST_CHAR)
    g = font8x8[(uint8_t)ch - FONT_FIRST_CHAR];
  else
    g = blank;

  const int w = wide ? CELL : CELL / 2;
  // ST7789 wants big-endian pixels.
  static uint8_t out[CELL * CELL * 2];
  uint8_t* p = out;
  for (int py = 0; py < CELL; py++) {
    uint8_t bits = g[py / 2];
    for (int px = 0; px < w; px++) {
      int gx = wide ? px / 2 : px;
      uint16_t c = (bits & (1 << gx)) ? fg : bg;   // bit0 = leftmost (see font8x8.h)
      *p++ = c >> 8;
      *p++ = c & 0xFF;
    }
  }
  set_window(x, y, w, CELL);
  wr_data(out, (size_t)(w * CELL * 2));
}

// Draw `cells` characters of `s` (padded with spaces) starting at (x, y).
static void draw_field(int x, int y, int cells, bool wide, const char* s, uint16_t fg, uint16_t bg) {
  int len = (int)strlen(s);
  int step = wide ? CELL : CELL / 2;
  for (int i = 0; i < cells; i++)
    draw_glyph(x + i * step, y, i < len ? s[i] : ' ', wide, fg, bg);
}

static void draw_text(int row, const char* s, uint16_t fg, uint16_t bg) {
  draw_field(0, row * CELL, COLS, true, s, fg, bg);
}

static const uint8_t st7789_init[] = {
  // cmd, num-args (bit7=delay-after), args...
  0x01, 0x80,                   // SWRESET + delay
  0x11, 0x80,                   // SLPOUT + delay
  0x3A, 0x01, 0x55,             // COLMOD = 16bpp
  0x36, 0x01, 0xB0,             // MADCTL = landscape, rotated 180 (MY|MV|ML) so
                                //          the text is upright for this board's mounting
  0xB2, 0x05, 0x0C,0x0C,0x00,0x33,0x33, // PORCTRL
  0xB7, 0x01, 0x35,             // GCTRL
  0xBB, 0x01, 0x19,             // VCOMS
  0xC0, 0x01, 0x2C,             // LCMCTRL
  0xC2, 0x01, 0x01,             // VDVVRHEN
  0xC3, 0x01, 0x12,             // VRHS
  0xC4, 0x01, 0x20,             // VDVS
  0xC6, 0x01, 0x0F,             // FRCTRL2 (~60 Hz)
  0xD0, 0x02, 0xA4,0xA1,        // PWCTRL1
  0x21, 0x00,                   // INVON (IPS panels are normally-black)
  0xE0, 0x0E, 0xD0,0x04,0x0D,0x11,0x13,0x2B,0x3F,0x54,0x4C,0x18,0x0D,0x0B,0x1F,0x23, // PVGAMCTRL
  0xE1, 0x0E, 0xD0,0x04,0x0C,0x11,0x13,0x2C,0x3F,0x44,0x51,0x2F,0x1F,0x1F,0x20,0x23, // NVGAMCTRL
  0x29, 0x80,                   // DISPON + delay
  0xFF                          // end
};

void Display::init() {
  spi_init(LCD_SPI, 24 * 1000 * 1000);
  gpio_set_function(LCD_SCLK, GPIO_FUNC_SPI);
  gpio_set_function(LCD_MOSI, GPIO_FUNC_SPI);
  const int outs[] = {LCD_DC, LCD_CS, LCD_RST, LCD_BL};
  for (unsigned i = 0; i < sizeof(outs)/sizeof(outs[0]); i++) { gpio_init(outs[i]); gpio_set_dir(outs[i], GPIO_OUT); }
  gpio_put(LCD_CS, 1);
  gpio_put(LCD_BL, 0);

  // Hardware reset pulse.
  gpio_put(LCD_RST, 1); sleep_ms(10);
  gpio_put(LCD_RST, 0); sleep_ms(20);
  gpio_put(LCD_RST, 1); sleep_ms(120);

  const uint8_t* p = st7789_init;
  while (*p != 0xFF) {
    uint8_t cmd = *p++;
    uint8_t n = *p++;
    bool delay = n & 0x80; n &= 0x7F;
    wr_cmd(cmd);
    if (n) { wr_data(p, n); p += n; }
    if (delay) sleep_ms(120);
  }

  fill_rect(0, 0, LCD_W, LCD_H, C_BG);
  gpio_put(LCD_BL, 1);   // backlight on

  draw_text(0, "PicoRVD", C_TITLE, C_BG);
  fill_rect(0, CELL - 3, LCD_W, 2, C_DIM);   // underline under the title
}

// The text fields of the screen; each is repainted only when its content or
// colour changed.
enum { F_SD, F_CHIP, F_CORE, F_COUNT, F_OP, F_ID, F_SEL, F_UART, F_FIELDS };
struct Field { int x, y, cells; bool wide; };
static const Field fields[F_FIELDS] = {
  { 7 * CELL, 0,              8,           true  },   // F_SD: right of "PicoRVD"
  { 0,        1 * CELL,       COLS,        true  },   // F_CHIP
  { 0,        2 * CELL,       COLS,        true  },   // F_CORE
  { 0,        3 * CELL,       COLS,        true  },   // F_COUNT
  { 0,        4 * CELL,       COLS,        true  },   // F_OP
  { 0,        NARROW_Y0,      NARROW_COLS, false },   // F_ID
  { 0,        NARROW_Y0 + 16, NARROW_COLS, false },   // F_SEL
  { 0,        NARROW_Y0 + 32, NARROW_COLS, false },   // F_UART
};

static bool field_update(char shadow[8][32], uint32_t shadow_fg[8],
                         int f, const char* text, uint16_t fg) {
  if (strncmp(shadow[f], text, 31) == 0 && shadow_fg[f] == fg) return false;
  strncpy(shadow[f], text, 31); shadow[f][31] = 0; shadow_fg[f] = fg;
  draw_field(fields[f].x, fields[f].y, fields[f].cells, fields[f].wide, text, fg, C_BG);
  return true;
}

static uint16_t ui_color(uint8_t c) {
  switch (c) {
    case UI_TEXT: return C_TITLE;
    case UI_GOOD: return C_GOOD;
    case UI_WARN: return C_WARN;
    case UI_BAD:  return C_BAD;
    case UI_INFO: return C_INFO;
    default:      return C_DIM;
  }
}

void Display::draw_status() {
  char line[32];

  // Row 0, right half: SD card state, right-aligned next to the title.
  snprintf(line, sizeof(line), "%8s", g_sdui.sd);
  if (field_update(shadow, shadow_fg, F_SD, line, ui_color(g_sdui.sd_color)))
    fill_rect(0, CELL - 3, LCD_W, 2, C_DIM);   // the repaint cut the underline

  // Row 1: connection + target state.
  const char* conn = g_status.gdb_connected ? "GDB" : "idle";
  const char* tgt  = g_status.target_present ? "CH32V003" : "no chip";
  snprintf(line, sizeof(line), "%-8s %s", tgt, conn);
  field_update(shadow, shadow_fg, F_CHIP, line,
               g_status.target_present ? C_GOOD : C_BAD);

  // Row 2: core state + PC.
  if (g_status.target_present) {
    snprintf(line, sizeof(line), "%s pc%07lx",
             g_status.halted ? "HALT" : "RUN ", (unsigned long)(g_status.pc & 0xFFFFFFF));
  } else {
    snprintf(line, sizeof(line), "----");
  }
  field_update(shadow, shadow_fg, F_CORE, line,
               !g_status.target_present ? C_DIM : (g_status.halted ? C_WARN : C_GOOD));

  // Row 3: SWIO traffic counters.
  snprintf(line, sizeof(line), "rd%-6lu wr%lu",
           (unsigned long)g_status.swio_reads, (unsigned long)g_status.swio_writes);
  field_update(shadow, shadow_fg, F_COUNT, line, C_INFO);

  // Row 4: last debug operation.
  snprintf(line, sizeof(line), "%s", (const char*)g_status.op);
  field_update(shadow, shadow_fg, F_OP, line, g_status.op_error ? C_BAD : C_INFO);

  // Progress bar under the operation (drawn directly, not as text).
  uint32_t tot = g_status.flash_total, wr = g_status.flash_written;
  uint32_t pct = tot ? (wr >= tot ? 100 : wr * 100 / tot) : 0;
  if (pct != last_prog) {
    last_prog = pct;
    int y = BAR_Y + 1, h = BAR_H - 2;
    fill_rect(0, y, LCD_W, h, 0x2104);                 // track
    if (tot) fill_rect(0, y, LCD_W * pct / 100, h, C_BAR); // fill
  }

  // Narrow rows: what the chip holds, the selected SD image, and the latest
  // UART line from the target (GP5).
  field_update(shadow, shadow_fg, F_ID,  g_sdui.id_row,  ui_color(g_sdui.id_color));
  field_update(shadow, shadow_fg, F_SEL, g_sdui.sel_row, ui_color(g_sdui.sel_color));
  char uart[64]; uart_mon_last_line(uart, sizeof(uart));
  uart[NARROW_COLS] = 0;
  field_update(shadow, shadow_fg, F_UART, uart, C_DIM);
}

void Display::poll() {
  uint32_t now = to_ms_since_boot(get_absolute_time());
  if (now - last_ms < 120) return;   // throttle to ~8 Hz
  last_ms = now;
  draw_status();
}
