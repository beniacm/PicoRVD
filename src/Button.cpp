// Button.cpp — see Button.h.
#include "Button.h"

#include "pico/stdlib.h"
#include "hardware/sync.h"
#include "hardware/structs/ioqspi.h"
#include "hardware/structs/sio.h"

bool __no_inline_not_in_flash_func(bootsel_button_pressed)() {
  const uint CS_PIN_INDEX = 1;

  // Interrupt handlers may be in flash, and flash is about to be unusable.
  uint32_t flags = save_and_disable_interrupts();

  // Chip select to Hi-Z.
  hw_write_masked(&ioqspi_hw->io[CS_PIN_INDEX].ctrl,
                  GPIO_OVERRIDE_LOW << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                  IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);

  // Let the line settle (some tens of microseconds). No sleep functions here:
  // they are in flash.
  for (int i = 0; i < 1000; i++) __asm volatile ("nop");

  // The button pulls the pin low when pressed.
#if PICO_RP2040
  const uint32_t cs_bit = 1u << 1;
#else
  const uint32_t cs_bit = SIO_GPIO_HI_IN_QSPI_CSN_BITS;
#endif
  bool pressed = !(sio_hw->gpio_hi_in & cs_bit);

  // Give chip select back, or nothing in flash runs again.
  hw_write_masked(&ioqspi_hw->io[CS_PIN_INDEX].ctrl,
                  GPIO_OVERRIDE_NORMAL << IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_LSB,
                  IO_QSPI_GPIO_QSPI_SS_CTRL_OEOVER_BITS);

  restore_interrupts(flags);
  return pressed;
}
