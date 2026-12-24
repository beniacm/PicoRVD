// Button.h — the RP2350-GEEK's only button, BOOT, read at run time.
//
// BOOT is not on a GPIO: it pulls the QSPI flash chip-select line (QSPI_SS) to
// ground through 1 kOhm, which is how the boot ROM sees it at power-up. To
// read it later the chip-select output is switched off for a moment and the
// pad is read as an input (the method of pico-examples picoboard/button).
// While that happens the flash cannot be used, so the function lives in RAM
// and runs with interrupts off (about 50 microseconds).
//
// Call it at 20..50 Hz, not faster, and feed the result to ButtonFsm
// (SdLogic.h), which debounces it.
#pragma once

bool bootsel_button_pressed();
