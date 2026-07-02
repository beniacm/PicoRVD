// UartMon.cpp — see UartMon.h. Passive UART1 sniffer for the target's serial out.
#include "UartMon.h"
#include "hardware/uart.h"
#include "hardware/gpio.h"
#include <string.h>

static uint8_t  ring[UARTMON_RING];
static uint32_t head = 0;          // next write index (monotonic)
static char     last_line[64];     // most recent completed line
static char     cur_line[64];      // line being assembled
static int      cur_len = 0;

void uart_mon_init(uint32_t baud) {
  uart_init(UARTMON_INST, baud);
  gpio_set_function(UARTMON_PIN_TX, GPIO_FUNC_UART);
  gpio_set_function(UARTMON_PIN_RX, GPIO_FUNC_UART);
  uart_set_hw_flow(UARTMON_INST, false, false);
  uart_set_format(UARTMON_INST, 8, 1, UART_PARITY_NONE);
  uart_set_fifo_enabled(UARTMON_INST, true);
  head = 0; cur_len = 0; last_line[0] = 0;
}

void uart_mon_poll() {
  while (uart_is_readable(UARTMON_INST)) {
    uint8_t c = uart_getc(UARTMON_INST);
    ring[head % UARTMON_RING] = c;
    head++;
    // Track the current line for the LCD (printable chars only).
    if (c == '\n' || c == '\r') {
      if (cur_len > 0) { cur_line[cur_len] = 0; memcpy(last_line, cur_line, cur_len + 1); cur_len = 0; }
    } else if (c >= 0x20 && c < 0x7F && cur_len < (int)sizeof(cur_line) - 1) {
      cur_line[cur_len++] = (char)c;
    }
  }
}

uint32_t uart_mon_total() { return head; }

int uart_mon_dump(uint8_t* dst, int max) {
  uint32_t avail = head < UARTMON_RING ? head : UARTMON_RING;
  if ((int)avail > max) avail = max;
  // Copy the last `avail` bytes in chronological order.
  uint32_t start = head - avail;
  for (uint32_t i = 0; i < avail; i++) dst[i] = ring[(start + i) % UARTMON_RING];
  return (int)avail;
}

void uart_mon_last_line(char* dst, int max) {
  if (max <= 0) return;
  strncpy(dst, last_line, max - 1);
  dst[max - 1] = 0;
}

void uart_mon_send(const char* s) {
  uart_puts(UARTMON_INST, s);
}
