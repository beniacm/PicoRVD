// Host-test stand-in for the Pico SDK's pico/stdlib.h: a clock the test owns.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "hardware/gpio.h"
#include "hardware/timer.h"

typedef uint64_t absolute_time_t;
absolute_time_t get_absolute_time();
uint32_t to_ms_since_boot(absolute_time_t t);
