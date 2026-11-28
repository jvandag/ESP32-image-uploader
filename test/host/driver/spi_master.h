#pragma once
// Host-only shape of the ESP-IDF SPI APIs used by the production driver.
// These structs contain only fields referenced by SpiLink.cpp; their layout
// need not match ESP-IDF binaries because the test implements every call below.
#include <cstddef>
#include <cstdint>
using esp_err_t = int;
using spi_device_handle_t = void*;
// Numeric constants only need consistent identities in this fake environment.
constexpr int ESP_OK = 0, SPI2_HOST = 2, SPI_DMA_CH_AUTO = 3;
struct spi_bus_config_t {
  // Controller wiring and maximum combined header+payload transaction size.
  int mosi_io_num, miso_io_num, sclk_io_num, quadwp_io_num, quadhd_io_num, max_transfer_sz;
};
struct spi_device_interface_config_t {
  // Per-device mode/clock/CS timing and the number of queued transactions.
  int mode, clock_speed_hz, spics_io_num, cs_ena_posttrans, queue_size;
};
// length is in bits, just like ESP-IDF. Buffers point to full-duplex byte arrays.
struct spi_transaction_t { size_t length; const void* tx_buffer; void* rx_buffer; };
// Implementations validate configuration and exchange bytes with the fake
// FPGA peer. They let tests run the actual SpiLink.cpp, not a rewritten sender.
esp_err_t spi_bus_initialize(int, const spi_bus_config_t*, int);
esp_err_t spi_bus_add_device(int, const spi_device_interface_config_t*, spi_device_handle_t*);
esp_err_t spi_device_polling_transmit(spi_device_handle_t, spi_transaction_t*);
esp_err_t spi_device_transmit(spi_device_handle_t, spi_transaction_t*);
