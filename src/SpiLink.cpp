#include "SpiLink.h"
// Implementation of the original eight-byte SPI transport plus the RGB888
// IMAGE mailbox extension, quad writes (wb_esp_spi v2.0) and JPEG images
// (wb_esp_spi v2.2 hardware decoder). All calls originate on the Arduino main
// thread.
//
// IMAGE protocol (must match sw/apps/test_mbwb_esp_image_freertos.c):
//   1. Mailbox 0x02IILLDD: II image index, LL expected class, DD format:
//      0 = RGB565 (204,800 bytes), 24 = RGB888 (307,200 bytes),
//      0x4A ('J') = JPEG (only if the FPGA sets kStatusJpeg).
//   2. The FPGA sets user-status IMAGE (0x0004) when it is ready.
//   3. The ESP32 WRITEs the stream: raw pixels, or for JPEG
//        "JPEG" + u32 file length (little endian) + the .jpg file + 0..3
//        zero bytes to a multiple of 4.
//   4. The FPGA clears IMAGE and replies "IMAGE <II> <bytes> bytes crc32=<hex>"
//      (count and CRC-32 of the whole stream, header and padding included).
//      A JPEG receipt may end in " show": the FPGA classified the image from
//      the hardware decoder and wants the same stream again to put it on its
//      display. It sets IMAGE again when ready; the ESP32 resends the stream
//      and the FPGA replies "SHOW <II> <bytes> bytes crc32=<hex>".
//   5. "CLASS ..." lines with the result follow; they are only logged here.
#include <algorithm>
#include <cstring>
#include "driver/gpio.h"
#include "esp_heap_caps.h"

namespace {
// Keep implementation-only constants/helpers local to this translation unit.
// The hardware's RX FIFO is 4096 bytes; its separate TX reply FIFO is 1024.
constexpr size_t kHeader = 8, kPayload = 4096;
// Largest image payload per transaction. One DMA descriptor holds at most 4095
// bytes and a single-line WRITE also carries the 8-byte header, so 4080 keeps
// every transfer in one descriptor (and a multiple of 4).
constexpr size_t kChunk = 4080;
// Do not start a write smaller than this (unless it is the last one): poll
// again instead, so per-transaction overhead stays small.
constexpr size_t kMinChunk = 512;
// Quad write command (CMD.QUAD | CMD.WRITE) and the FPGA's "quad welcome"
// user-status bit (set by the FPGA app while SW6 is down).
constexpr uint8_t kCmdQuadWrite = 0x81;
constexpr uint16_t kStatusQuad = 0x0010;
constexpr bool kQuadPins = (FPGA_PIN_IO2 >= 0) && (FPGA_PIN_IO3 >= 0);

// Ethernet / zlib CRC-32, matching the reference receiver.
// Start with all ones, process least-significant bits using reflected polynomial
// 0xEDB88320, then invert. This checksum is over PIXEL BYTES only, not headers.
// A bitwise implementation avoids allocating a lookup table on the ESP32.
uint32_t crc32(const uint8_t* data, size_t size) {
  uint32_t crc = 0xFFFFFFFF;
  while (size--) {
    crc ^= *data++;
    // 0 - (crc & 1) is either 0x00000000 or 0xFFFFFFFF in unsigned arithmetic;
    // it conditionally selects the polynomial without an explicit branch.
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
  }
  return ~crc;
}
}

void SpiLink::csLow() {
  if (manualCs_) gpio_set_level(static_cast<gpio_num_t>(FPGA_PIN_CS), 0);
}

void SpiLink::csHigh() {
  if (manualCs_) gpio_set_level(static_cast<gpio_num_t>(FPGA_PIN_CS), 1);
}

bool SpiLink::begin() {
  // DMA needs suitable internal memory, not the external PSRAM containing the
  // whole uploaded frame. Each chunk is copied into a DMA buffer before
  // transmission; two image buffers let the next copy overlap the transfer.
  // They are separate from tx_, which status polls rewrite between chunks.
  tx_ = static_cast<uint8_t*>(heap_caps_malloc(kHeader + kPayload, MALLOC_CAP_DMA));
  rx_ = static_cast<uint8_t*>(heap_caps_malloc(kHeader + kPayload, MALLOC_CAP_DMA));
  for (auto& b : img_) b = static_cast<uint8_t*>(heap_caps_malloc(kHeader + kPayload, MALLOC_CAP_DMA));
  if (!tx_ || !rx_ || !img_[0] || !img_[1]) return false;
  spi_bus_config_t bus = {};
  bus.mosi_io_num = FPGA_PIN_MOSI;
  bus.miso_io_num = FPGA_PIN_MISO;
  bus.sclk_io_num = FPGA_PIN_SCLK;
  // WP/HD are quad data lines IO2/IO3 when configured; otherwise unused.
  bus.quadwp_io_num = FPGA_PIN_IO2;
  bus.quadhd_io_num = FPGA_PIN_IO3;
  bus.flags = kQuadPins ? SPICOMMON_BUSFLAG_QUAD : 0;
  bus.max_transfer_sz = kHeader + kPayload;
  if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return false;

  // Two devices (full duplex + half-duplex quad) share CS, which the SPI
  // peripheral cannot route to two device slots, so CS is driven by software
  // then. The FPGA needs CS# high for >= 30 ns between transactions; a GPIO
  // write pair takes far longer.
  manualCs_ = kQuadPins;
  if (manualCs_) {
    gpio_reset_pin(static_cast<gpio_num_t>(FPGA_PIN_CS));
    gpio_set_direction(static_cast<gpio_num_t>(FPGA_PIN_CS), GPIO_MODE_OUTPUT);
    gpio_set_level(static_cast<gpio_num_t>(FPGA_PIN_CS), 1);
  }

  spi_device_interface_config_t config = {};
  config.mode = 0;
  // Mode 0: clock idles low and the receiver samples on rising edges. Leaving
  // the bit-order flags zero selects the default MSB-first transfer order.
  config.clock_speed_hz = FPGA_SPI_HZ;
  config.spics_io_num = manualCs_ ? -1 : FPGA_PIN_CS;
  config.cs_ena_posttrans = manualCs_ ? 0 : 2;
  // Hardware CS stays asserted for two extra clock periods after the payload.
  // The reference FPGA requires a gap between complete transactions as well.
  config.queue_size = 1;
  if (spi_bus_add_device(SPI2_HOST, &config, &device_) != ESP_OK) return false;

  if (kQuadPins) {
    // Quad write: 8-bit command 0x81 on MOSI, then the payload on all four
    // lines (half duplex QIO, high nibble first, IO3 = bit 7).
    spi_device_interface_config_t qconfig = config;
    qconfig.flags = SPI_DEVICE_HALFDUPLEX;
    qconfig.command_bits = 8;
    if (spi_bus_add_device(SPI2_HOST, &qconfig, &quad_) != ESP_OK) quad_ = nullptr;
  }
  Serial.printf("[spi] %d Hz, %s, CS GPIO%d MOSI %d SCLK %d MISO %d IO2 %d IO3 %d\n", FPGA_SPI_HZ,
                quad_ ? "quad writes available" : "single-line", FPGA_PIN_CS, FPGA_PIN_MOSI,
                FPGA_PIN_SCLK, FPGA_PIN_MISO, FPGA_PIN_IO2, FPGA_PIN_IO3);
  return true;
}

bool SpiLink::parseHeader(const uint8_t* rx, uint8_t command, size_t size) {
  // Reject bad sync, incompatible protocol version, and sticky RX overrun.
  if (rx[0] != 0xA5 || (rx[1] >> 4) != 1 || (rx[1] & 4)) return false;
  const uint16_t reportedFree = (rx[2] << 8) | rx[3];
  if (reportedFree > kPayload || ((rx[4] << 8) | rx[5]) > 1024) return false;
  // Impossible FIFO sizes usually indicate a corrupt/misaligned header. For a
  // WRITE, the header must also confirm space for the payload already clocked.
  if ((command & 1) && reportedFree < size) return false;
  // Free space was captured BEFORE the payload; subtract bytes just sent.
  // The CPU may have freed more space during the transfer, so this is a safe
  // lower bound. Reusing reportedFree directly could overrun the next WRITE.
  free_ = static_cast<uint16_t>(reportedFree - ((command & 1) ? size : 0));
  available_ = (rx[4] << 8) | rx[5];
  user_ = (rx[6] << 8) | rx[7];
  return true;
}

bool SpiLink::exchange(uint8_t command, uint32_t mailbox, const uint8_t* data, size_t size) {
  if (!device_ || size > kPayload) return false;
  memset(tx_, 0, kHeader + size);
  // MOSI header: command, three reserved zero bytes, then a big-endian mailbox.
  // READs clock zero filler on MOSI; WRITEs append the supplied raw bytes.
  tx_[0] = command;
  for (int i = 0; i < 4; ++i) tx_[4 + i] = static_cast<uint8_t>(mailbox >> (24 - 8 * i));
  if (data && size) memcpy(tx_ + kHeader, data, size);
  spi_transaction_t transaction = {};
  transaction.length = (kHeader + size) * 8;
  // ESP-IDF measures transaction length in BITS, although all our sizes are bytes.
  transaction.tx_buffer = tx_;
  transaction.rx_buffer = rx_;
  // Polling (busy-wait) transfers: these are short, and an interrupt round
  // trip costs more than the transfer itself.
  csLow();
  const esp_err_t result = spi_device_polling_transmit(device_, &transaction);
  csHigh();
  return result == ESP_OK && parseHeader(rx_, command, size);
}

// USER bit 0 is READY; bit 2 is active image reception. This is a snapshot,
// not a guarantee the peer will immediately consume a future mailbox.
bool SpiLink::ready() { return exchange(0) && (user_ & 1) && !(user_ & 4); }

bool SpiLink::waitUser(uint16_t mask, uint16_t value, uint32_t timeout) {
  const uint32_t start = millis();
  do {
    if (!exchange(0) || !readReplies()) return false;
    // Drain unrelated text while waiting so a full FPGA TX FIFO cannot block
    // its application before it has a chance to publish the requested status.
    if ((user_ & mask) == value) return true;
    delay(1);
  } while (millis() - start < timeout);
  return false;
}

bool SpiLink::readReplies() {
  // Eight reads of at most 256 bytes bound the work per call, even if the FPGA
  // continuously generates text. Partial lines remain in line_ for next time.
  for (int batch = 0; available_ && batch < 8; ++batch) {
    const size_t want = std::min<size_t>(available_, 256);
    if (!exchange(2, 0, nullptr, want)) return false;
    // This READ's header is a fresh snapshot. Only min(TX_AVAIL, want) bytes
    // are real; extra clocked bytes would be filler and must not be parsed.
    const size_t got = std::min<size_t>(available_, want);
    available_ -= static_cast<uint16_t>(got);
    for (size_t i = 0; i < got; ++i) {
      const char c = rx_[kHeader + i];
      if (c == '\n') {
        Serial.println(line_);
        unsigned int index = 0, count = 0, crc = 0;
        char tag[8] = {};
        // IMAGE/SHOW is the delivery receipt. CLASS and startup text are logged
        // but do not determine HTTP success. Ignore receipts for other image
        // IDs, and the other tag (a late IMAGE while waiting for SHOW).
        if (sscanf(line_.c_str(), "%7s %u %u bytes crc32=%x", tag, &index, &count, &crc) == 4 &&
            strcmp(tag, receiptTag_) == 0 && index == activeIndex_) {
          receipt_ = true;
          receiptValid_ = count == expectedBytes_ && crc == expectedCrc_;
          receiptShow_ = line_.endsWith(" show");
        }
        line_ = "";
      } else if (c != '\r') {
        // Accept CRLF or LF line endings. Reset oversized lines instead of
        // allowing an unexpected peer response to grow a String indefinitely.
        if (line_.length() < 255) line_ += c;
        else line_ = "";
      }
    }
  }
  return true;
}

// Idle polling failures are harmless here: a later upload will return an
// explicit error if the peer is still unavailable when it actually matters.
void SpiLink::drain() { if (exchange(0)) readReplies(); }

// Stream `total` pixel bytes. Flow control comes from the FPGA's RX_FREE:
// single-line WRITEs return it in their own header (minus what they carried),
// quad writes have no header, so a status poll refreshes it when it runs low.
// The next chunk is copied from PSRAM into the other DMA buffer while the
// current one is on the wire, so the link only pauses for the (short) poll.
bool SpiLink::sendPixels(const uint8_t* pixels, size_t total, bool quad, String& error, uint32_t* elapsedUs) {
  const size_t off = quad ? 0 : kHeader;      // payload offset in the buffers
  uint8_t* cur = img_[0];
  uint8_t* nxt = img_[1];
  size_t sent = 0, ready = std::min(kChunk, total);
  uint32_t writes = 0, polls = 0;
  memcpy(cur + off, pixels, ready);
  const uint32_t start = millis();
  const uint32_t t0 = micros();

  while (sent < total) {
    // Bound total payload time, not merely time since the most recent progress.
    if (millis() - start > 30000) { error = "SPI transfer timed out; the FPGA may need to be reset."; return false; }
    const size_t left = total - sent;
    if (free_ < std::min(kMinChunk, left)) {
      // Not enough room known: ask. A tight poll (a few microseconds each);
      // the FPGA empties its FIFO much faster than a millisecond sleep.
      if (!exchange(0)) { error = "SPI link lost during transfer."; return false; }
      ++polls;
      if (free_ < std::min(kMinChunk, left)) {
        if ((polls & 0xFF) == 0) yield();
        continue;
      }
    }
    const size_t chunk = std::min<size_t>({static_cast<size_t>(free_), ready, left});

    spi_transaction_t t = {};
    spi_device_handle_t dev;
    if (quad) {
      dev = quad_;
      t.flags = SPI_TRANS_MODE_QIO;     // command on MOSI, payload on 4 lines
      t.cmd = kCmdQuadWrite;
      t.length = chunk * 8;
      t.tx_buffer = cur;
    } else {
      dev = device_;
      memset(cur, 0, kHeader);
      cur[0] = 1;                       // WRITE
      t.length = (kHeader + chunk) * 8;
      t.tx_buffer = cur;
      t.rx_buffer = rx_;
    }
    csLow();
    if (spi_device_polling_start(dev, &t, portMAX_DELAY) != ESP_OK) {
      csHigh();
      error = "SPI write failed to start.";
      return false;
    }
    // While it transmits: copy the next chunk into the other buffer.
    const size_t next = std::min(kChunk, left - chunk);
    if (next) memcpy(nxt + off, pixels + sent + chunk, next);
    const esp_err_t result = spi_device_polling_end(dev, portMAX_DELAY);
    csHigh();
    ++writes;
    if (result != ESP_OK) { error = "SPI write failed. Check wiring or reset the FPGA."; return false; }
    if (quad) {
      free_ = static_cast<uint16_t>(free_ - chunk);
    } else if (!parseHeader(rx_, 1, chunk)) {
      error = "SPI write failed. Check wiring or reset the FPGA.";
      return false;
    }
    sent += chunk;
    // Bytes of `cur` past `chunk` were not sent; `nxt` starts right after the
    // sent ones, so it becomes the current buffer.
    std::swap(cur, nxt);
    ready = next;
    if ((writes & 0x0F) == 0) yield();
  }
  const uint32_t us = micros() - t0;
  if (elapsedUs) *elapsedUs = us;
  Serial.printf("[spi] %u bytes in %.1f ms (%.1f Mbit/s), %s, %u writes, %u polls\n",
                static_cast<unsigned>(total), us / 1000.0, us ? total * 8.0 / us : 0.0,
                quad ? "quad" : "single-line", static_cast<unsigned>(writes),
                static_cast<unsigned>(polls));
  return true;
}

bool SpiLink::waitReceipt(const char* tag, String& error) {
  const uint32_t replyStart = millis();
  // Clock the reverse channel until the receipt arrives. A completed local
  // WRITE only proves transmission; matching count/CRC proves the peer
  // received it.
  while (!receipt_ && millis() - replyStart < 5000) {
    if (!exchange(0) || !readReplies()) { error = "SPI reply read failed."; return false; }
    delay(1);
  }
  if (!receipt_) { error = String("No ") + tag + " receipt from FPGA. Delivery could not be verified."; return false; }
  if (!receiptValid_) { error = String("FPGA ") + tag + " receipt failed its byte count or CRC-32 check."; return false; }
  return true;
}

bool SpiLink::sendStream(const uint8_t* data, size_t size, uint8_t dd, uint8_t animal, String& error, SendTiming& timing) {
  drain();
  // Clear old text/receipt state and calculate the expected checksum before
  // starting the peer's image timeout. Data remains owned by the HTTP caller.
  activeIndex_ = nextIndex_++;
  expectedBytes_ = size;
  expectedCrc_ = crc32(data, size);
  receipt_ = receiptValid_ = receiptShow_ = false;
  receiptTag_ = "IMAGE";
  // 0x02IILLDD = command, image index, expected class, format selector. The
  // legacy RGB565 selector is zero rather than decimal 16.
  const uint32_t mailbox = 0x02000000u | (uint32_t(activeIndex_) << 16) | (uint32_t(animal) << 8) | dd;
  if (!exchange(4, mailbox) || !waitUser(4, 4, 15000)) {
    // Allow the FPGA to finish a previous classification/result display, then
    // wait for IMAGE before clocking the first payload byte.
    error = "FPGA did not accept the IMAGE mailbox request."; return false;
  }
  // The FPGA offers quad (user-status bit 0x0010) when its app allows it; use
  // it only if this board has the IO2/IO3 wires configured.
  timing.quad = quad_ && (user_ & kStatusQuad);
  if (!sendPixels(data, size, timing.quad, error, &timing.spiUs)) return false;
  return waitReceipt("IMAGE", error);
}

bool SpiLink::sendImage(const uint8_t* pixels, uint8_t depth, uint8_t animal, String& error, SendTiming* timing) {
  SendTiming local;
  SendTiming& t = timing ? *timing : local;
  t = SendTiming();
  const uint32_t start = micros();
  if (depth != 16 && depth != 24) { error = "Unsupported image depth."; return false; }
  if (!waitUser(5, 1, 15000)) { error = "FPGA not ready. Check wiring and run the FPGA image application."; return false; }
  // Mask 5 = READY|IMAGE; value 1 means READY with IMAGE cleared. The extra
  // capability bits are deliberately outside that mask, so old peers qualify.
  if (depth == 24 && !(user_ & kStatusRgb888)) {
    // Check BEFORE sending a mailbox: the original FPGA app would otherwise
    // consume only 204800 of the 307200 bytes and misinterpret the leftovers.
    error = "This FPGA receiver supports only 16-bit images. Install the supplied RGB888 receiver patch to send 24-bit images.";
    return false;
  }
  const bool ok = sendStream(pixels, 320 * 320 * (depth / 8), depth == 24 ? 24 : 0, animal, error, t);
  t.totalUs = micros() - start;
  return ok;
}

bool SpiLink::sendJpeg(uint8_t* buffer, size_t jpegBytes, uint8_t animal, String& error, SendTiming* timing) {
  SendTiming local;
  SendTiming& t = timing ? *timing : local;
  t = SendTiming();
  const uint32_t start = micros();
  if (!waitUser(5, 1, 15000)) { error = "FPGA not ready. Check wiring and run the FPGA image application."; return false; }
  if (!(user_ & kStatusJpeg)) {
    // An app without the JPEG path would read the file as raw pixels.
    error = "The FPGA reports no JPEG decoder. Load the JPEG-capable bitstream and app, or send raw pixels.";
    return false;
  }
  // Stream = "JPEG" + u32 length (little endian) + file + zero padding to 4.
  memcpy(buffer, "JPEG", 4);
  for (int i = 0; i < 4; ++i) buffer[4 + i] = static_cast<uint8_t>(jpegBytes >> (8 * i));
  const size_t pad = (4 - (jpegBytes & 3)) & 3;
  memset(buffer + kJpegHeader + jpegBytes, 0, pad);
  const size_t size = kJpegHeader + jpegBytes + pad;
  bool ok = sendStream(buffer, size, 0x4A, animal, error, t);
  if (ok && receiptShow_) {
    // Display pass: the FPGA sets IMAGE again once it is ready for it.
    receipt_ = receiptValid_ = receiptShow_ = false;
    receiptTag_ = "SHOW";
    if (!waitUser(4, 4, 5000)) {
      error = "Classified, but the FPGA did not ask for the display pass.";
      ok = false;
    } else {
      const bool quad = quad_ && (user_ & kStatusQuad);
      ok = sendPixels(buffer, size, quad, error, &t.displaySpiUs) && waitReceipt("SHOW", error);
      if (!ok) error = "Classified, but the display pass failed: " + error;
    }
  }
  t.totalUs = micros() - start;
  return ok;
}
