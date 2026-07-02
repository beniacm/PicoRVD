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

// Draw one 8x8 glyph scaled 2x into a 16x16 cell (glyph on background).
static void draw_char(int col, int row, char ch, uint16_t fg, uint16_t bg) {
  const uint8_t* g;
  static const uint8_t blank[8] = {0};
  if ((uint8_t)ch >= FONT_FIRST_CHAR && (uint8_t)ch <= FONT_LAST_CHAR)
    g = font8x8[(uint8_t)ch - FONT_FIRST_CHAR];
  else
    g = blank;

  uint16_t px[CELL * CELL];
  for (int gy = 0; gy < 8; gy++) {
    uint8_t bits = g[gy];
    for (int gx = 0; gx < 8; gx++) {
      uint16_t c = (bits & (1 << gx)) ? fg : bg;   // bit0 = leftmost (see font8x8.h)
      int bx = gx * 2, by = gy * 2;
      px[(by+0)*CELL + bx+0] = c; px[(by+0)*CELL + bx+1] = c;
      px[(by+1)*CELL + bx+0] = c; px[(by+1)*CELL + bx+1] = c;
    }
  }
  set_window(col * CELL, row * CELL, CELL, CELL);
  // ST7789 wants big-endian pixels; swap bytes as we send.
  static uint8_t out[CELL * CELL * 2];
  for (int i = 0; i < CELL * CELL; i++) { out[2*i] = px[i] >> 8; out[2*i+1] = px[i] & 0xFF; }
  wr_data(out, sizeof(out));
}

static void draw_text(int row, const char* s, uint16_t fg, uint16_t bg) {
  for (int col = 0; col < COLS; col++)
    draw_char(col, row, col < (int)strlen(s) ? s[col] : ' ', fg, bg);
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

// Redraw a text row only when its content or colour changed.
static void row_update(Display* self, char shadow[8][24], uint32_t shadow_fg[8],
                       int row, const char* text, uint16_t fg) {
  (void)self;
  if (strncmp(shadow[row], text, 23) == 0 && shadow_fg[row] == fg) return;
  strncpy(shadow[row], text, 23); shadow[row][23] = 0; shadow_fg[row] = fg;
  draw_text(row, text, fg, C_BG);
}

void Display::draw_status() {
  char line[24];

  // Row 1: connection + target state.
  const char* conn = g_status.gdb_connected ? "GDB" : "idle";
  const char* tgt  = g_status.target_present ? "CH32V003" : "no chip";
  snprintf(line, sizeof(line), "%-8s %s", tgt, conn);
  row_update(this, shadow, shadow_fg, 1, line,
             g_status.target_present ? C_GOOD : C_BAD);

  // Row 2: core state + PC.
  if (g_status.target_present) {
    snprintf(line, sizeof(line), "%s pc%07lx",
             g_status.halted ? "HALT" : "RUN ", (unsigned long)(g_status.pc & 0xFFFFFFF));
  } else {
    snprintf(line, sizeof(line), "----");
  }
  row_update(this, shadow, shadow_fg, 2, line,
             !g_status.target_present ? C_DIM : (g_status.halted ? C_WARN : C_GOOD));

  // Row 3: SWIO traffic counters.
  snprintf(line, sizeof(line), "rd%-6lu wr%lu",
           (unsigned long)g_status.swio_reads, (unsigned long)g_status.swio_writes);
  row_update(this, shadow, shadow_fg, 3, line, C_INFO);

  // Row 4: last debug operation.
  snprintf(line, sizeof(line), "%s", (const char*)g_status.op);
  row_update(this, shadow, shadow_fg, 4, line, g_status.op_error ? C_BAD : C_INFO);

  // Row 5: flash progress bar (drawn directly, not as text).
  uint32_t tot = g_status.flash_total, wr = g_status.flash_written;
  uint32_t pct = tot ? (wr * 100 / tot) : 0;
  if (pct != last_prog) {
    last_prog = pct;
    int y = 5 * CELL + 3, h = CELL - 6;
    fill_rect(0, y, LCD_W, h, 0x2104);                 // track
    if (tot) fill_rect(0, y, LCD_W * pct / 100, h, C_BAR); // fill
  }

  // Row 6-7: latest UART line from the target (GP5), wrapped to two rows.
  char uart[64]; uart_mon_last_line(uart, sizeof(uart));
  char u0[24] = {0}, u1[24] = {0};
  strncpy(u0, uart, 15);
  if (strlen(uart) > 15) strncpy(u1, uart + 15, 15);
  row_update(this, shadow, shadow_fg, 6, u0, C_DIM);
  row_update(this, shadow, shadow_fg, 7, u1, C_DIM);
}

void Display::poll() {
  uint32_t now = to_ms_since_boot(get_absolute_time());
  if (now - last_ms < 120) return;   // throttle to ~8 Hz
  last_ms = now;
  draw_status();
}
