// Host-test stand-in for the Pico SDK's hardware/gpio.h.
#pragma once
#include <stdint.h>

typedef unsigned int uint;
enum { GPIO_IN = 0, GPIO_OUT = 1 };
enum { GPIO_FUNC_SPI = 1 };

void gpio_init(uint pin);
void gpio_put(uint pin, bool value);
void gpio_set_dir(uint pin, bool out);
void gpio_pull_up(uint pin);
void gpio_set_function(uint pin, int fn);
