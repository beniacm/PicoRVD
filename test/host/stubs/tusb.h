// Host-test stand-in for TinyUSB's tusb.h.
#pragma once
#include <stdint.h>
bool tud_cdc_n_connected(uint8_t itf);
