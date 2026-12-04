#pragma once
// One SPI master talks to the upstream wb_esp_spi peripheral. The public API
// hides headers/FIFO bookkeeping from the HTTP layer; it never decodes images.
#include <Arduino.h>
#include "driver/spi_master.h"

// Feather ESP32 V2 pins; GPIO6-11 are flash pins on classic ESP32.
// #ifndef makes each default overridable through PlatformIO -D build flags.
// These GPIO numbers deliberately differ from the reference ESP32-S3 pinout.
#ifndef FPGA_PIN_CS
#define FPGA_PIN_CS 33
#endif
#ifndef FPGA_PIN_MOSI
#define FPGA_PIN_MOSI 19
#endif
#ifndef FPGA_PIN_SCLK
#define FPGA_PIN_SCLK 5
#endif
#ifndef FPGA_PIN_MISO
#define FPGA_PIN_MISO 21
#endif
// Quad SPI data lines IO2 (WP) and IO3 (HD) to the FPGA's ESP_IO2/ESP_IO3
// (wb_esp_spi v2.0). -1 (default) = single-line only, as before.
#ifndef FPGA_PIN_IO2
#define FPGA_PIN_IO2 -1
#endif
#ifndef FPGA_PIN_IO3
#define FPGA_PIN_IO3 -1
#endif
#ifndef FPGA_SPI_HZ
#define FPGA_SPI_HZ 10000000
#endif

// Where the time of one sendImage()/sendJpeg() call went (microseconds).
struct SendTiming {
  uint32_t totalUs = 0;         // whole call: FPGA ready, mailbox, data, receipt(s)
  uint32_t spiUs = 0;           // image data on the wire (first pass)
  uint32_t displaySpiUs = 0;    // JPEG only: second pass for the FPGA's display
  bool quad = false;
};

class SpiLink {
 public:
  // A JPEG stream starts with this header: "JPEG" + file length (u32, little
  // endian), and is zero-padded to a multiple of 4 bytes after the file.
  static constexpr size_t kJpegHeader = 8;
  static constexpr size_t kJpegPad = 3;
  // FPGA user-status capability bits (set by the MicroBlaze app).
  static constexpr uint16_t kStatusRgb888 = 0x0008;
  static constexpr uint16_t kStatusJpeg = 0x0020;
  // Call once at boot. Allocates reusable DMA buffers and configures SPI2.
  // A true result means the local driver is initialized, not that an FPGA replied.
  bool begin();
  // Poll the peer and report READY with no active IMAGE receive in progress.
  bool ready();
  // pixels must point to a full 320x320 raw frame for the supplied depth (16/24).
  // The caller owns it and must keep it alive until this blocking call returns.
  // animal is the expected class ID, not a classification inferred here.
  // true means a matching IMAGE index/count/CRC was received; otherwise error
  // describes the failure, and some bytes may already have reached the FPGA.
  bool sendImage(const uint8_t* pixels, uint8_t depth, uint8_t animal, String& error, SendTiming* timing = nullptr);
  // Send a JPEG file for the FPGA's hardware decoder. buffer holds kJpegHeader
  // free bytes, then the jpegBytes-long file, then kJpegPad free bytes: the
  // header and padding are written in place (no copy). If the FPGA's receipt
  // asks for it (" show"), the same stream is sent a second time for its
  // display. Same return/error contract as sendImage.
  bool sendJpeg(uint8_t* buffer, size_t jpegBytes, uint8_t animal, String& error, SendTiming* timing = nullptr);
  // User-status word from the most recent exchange (e.g. after ready()).
  uint16_t userStatus() const { return user_; }
  // Supply clocks to pending replies and log text, including late CNN results.
  void drain();
  // Quad data lines configured (the FPGA decides per image whether to use them).
  bool quadCapable() const { return quad_ != nullptr; }
 private:
  // One complete CS-low header+payload transaction. command bits are WRITE=1,
  // READ=2, MAILBOX=4; zero is a header-only status poll. Updates cached status.
  bool exchange(uint8_t command, uint32_t mailbox = 0, const uint8_t* data = nullptr, size_t size = 0);
  // Check a received 8-byte header and update free_/available_/user_.
  bool parseHeader(const uint8_t* rx, uint8_t command, size_t size);
  // Stream the pixel payload: overlapped copy + transfer, single-line or quad.
  bool sendPixels(const uint8_t* pixels, size_t total, bool quad, String& error, uint32_t* us = nullptr);
  // Wait for the "<tag> <index> <bytes> bytes crc32=<hex>" receipt of the
  // stream just sent and check it against expectedBytes_/expectedCrc_.
  bool waitReceipt(const char* tag, String& error);
  // Mailbox + stream + receipt, shared by raw and JPEG images. dd is the
  // mailbox's low byte (0 = RGB565, 24 = RGB888, 0x4A = JPEG).
  bool sendStream(const uint8_t* data, size_t size, uint8_t dd, uint8_t animal, String& error, SendTiming& timing);
  // Poll until only the selected mask bits match value or the deadline expires.
  bool waitUser(uint16_t mask, uint16_t value, uint32_t timeout);
  // Read bounded portions of the peer TX FIFO; assemble lines across reads.
  bool readReplies();
  // Chip select: by the SPI peripheral (single-line build), or by software
  // when a second (quad) device shares the bus and the CS pin.
  void csLow();
  void csHigh();
  // Driver-owned device handles and our reusable 8+4096-byte transfer buffers.
  // They live for the firmware's lifetime; this class is intended as a singleton.
  spi_device_handle_t device_ = nullptr;   // full duplex: polls, reads, mailbox, WRITEs
  spi_device_handle_t quad_ = nullptr;     // half duplex: quad writes (0x81 + payload)
  bool manualCs_ = false;
  uint8_t* tx_ = nullptr;                  // exchange(): polls, reads, mailbox
  // Image payload double buffer. Separate from tx_, which every status poll
  // overwrites: a poll between two chunks must not touch the prepared one.
  uint8_t* img_[2] = {nullptr, nullptr};
  uint8_t* rx_ = nullptr;
  // free_ is a conservative RX capacity after our most recent WRITE; available_
  // is peer reply data not yet read; user_ contains application status/capability.
  uint16_t free_ = 0, available_ = 0, user_ = 0;
  // Eight-bit IDs wrap naturally and distinguish a receipt from stale output.
  uint8_t nextIndex_ = 0, activeIndex_ = 0;
  uint32_t expectedCrc_ = 0;
  size_t expectedBytes_ = 0;
  // Receiving a receipt and verifying it are separate: a bad CRC still counts
  // as a received reply, but sendImage must return false for that transfer.
  bool receipt_ = false, receiptValid_ = false;
  // The receipt ended in " show": the FPGA wants the JPEG again for display.
  bool receiptShow_ = false;
  // Receipt line expected next: "IMAGE" (first pass) or "SHOW" (display pass).
  const char* receiptTag_ = "IMAGE";
  String line_;
  // line_ persists between polls and is capped while parsing to bound RAM use.
};
