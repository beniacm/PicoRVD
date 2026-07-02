// UartMon.h — passive UART sniffer on the RP2350-GEEK's UART1 (GP4=TX, GP5=RX).
//
// Lets PicoRVD watch a serial line coming out of the target (e.g. the CH32V003's
// USART1 TX on PD5) alongside single-wire debugging. Received bytes are kept in
// a ring buffer that can be dumped over the GDB link (`monitor uart`) and shown
// on the LCD. TX (GP4) is also brought up so we can optionally send test bytes.
//
// Wiring reminder (UART is crossed): GEEK GP4/TX -> target RX, GEEK GP5/RX ->
// target TX. If `monitor uart` shows nothing while the target is transmitting,
// the two wires are swapped.
#pragma once
#include <stdint.h>

#define UARTMON_INST     uart1
#define UARTMON_PIN_TX   4
#define UARTMON_PIN_RX   5
#define UARTMON_BAUD     115200
#define UARTMON_RING     1024

void     uart_mon_init(uint32_t baud);
void     uart_mon_poll();                    // drain the UART RX FIFO (call often)
uint32_t uart_mon_total();                   // total bytes ever received
int      uart_mon_dump(uint8_t* dst, int max); // copy up to `max` most-recent bytes
void     uart_mon_last_line(char* dst, int max); // most recent complete line (ASCII)
void     uart_mon_send(const char* s);       // transmit a string on GP4 (for testing)
