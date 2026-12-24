// Host-test stand-in for the Pico SDK's hardware/spi.h: the bus leads to the
// simulated SD card of test_sdflasher_sim.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct spi_inst spi_inst_t;
#define spi0 ((spi_inst_t*)0)

unsigned spi_init(spi_inst_t* spi, unsigned baudrate);
unsigned spi_set_baudrate(spi_inst_t* spi, unsigned baudrate);
int spi_write_read_blocking(spi_inst_t* spi, const uint8_t* src, uint8_t* dst, size_t len);
int spi_write_blocking(spi_inst_t* spi, const uint8_t* src, size_t len);
int spi_read_blocking(spi_inst_t* spi, uint8_t repeated_tx_data, uint8_t* dst, size_t len);
