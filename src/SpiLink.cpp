#include "SpiLink.h"
// Implementation of the original eight-byte SPI transport plus the RGB888
// IMAGE mailbox extension. All calls originate on the Arduino main thread.
#include <algorithm>
#include <cstring>
#include "esp_heap_caps.h"

namespace {
// Keep implementation-only constants/helpers local to this translation unit.
// The hardware's RX FIFO is 4096 bytes; its separate TX reply FIFO is 1024.
constexpr size_t kHeader = 8, kPayload = 4096;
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

bool SpiLink::begin() {
  // DMA needs suitable internal memory, not the external PSRAM containing the
  // whole uploaded frame. Each chunk is copied into tx_ before transmission.
  tx_ = static_cast<uint8_t*>(heap_caps_malloc(kHeader + kPayload, MALLOC_CAP_DMA));
  rx_ = static_cast<uint8_t*>(heap_caps_malloc(kHeader + kPayload, MALLOC_CAP_DMA));
  if (!tx_ || !rx_) return false;
  spi_bus_config_t bus = {};
  bus.mosi_io_num = FPGA_PIN_MOSI;
  bus.miso_io_num = FPGA_PIN_MISO;
  bus.sclk_io_num = FPGA_PIN_SCLK;
  bus.quadwp_io_num = bus.quadhd_io_num = -1;
  // Disable quad-SPI-only pins: this is ordinary full-duplex SPI, not QSPI.
  bus.max_transfer_sz = kHeader + kPayload;
  if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return false;
  spi_device_interface_config_t config = {};
  config.mode = 0;
  // Mode 0: clock idles low and the receiver samples on rising edges. Leaving
  // the bit-order flags zero selects the default MSB-first transfer order.
  config.clock_speed_hz = FPGA_SPI_HZ;
  config.spics_io_num = FPGA_PIN_CS;
  config.cs_ena_posttrans = 2;
  // Hardware keeps CS asserted for two extra clock periods after the payload.
  // The reference FPGA requires a gap between complete transactions as well.
  config.queue_size = 1;
  return spi_bus_add_device(SPI2_HOST, &config, &device_) == ESP_OK;
}

bool SpiLink::exchange(uint8_t command, uint32_t mailbox, const uint8_t* data, size_t size) {
  if (!device_ || size > kPayload) return false;
  memset(tx_, 0, kHeader + size);
  // MOSI header: command, three reserved zero bytes, then a big-endian mailbox.
  // READs clock zero filler on MOSI; WRITEs append the supplied raw pixel bytes.
  tx_[0] = command;
  for (int i = 0; i < 4; ++i) tx_[4 + i] = static_cast<uint8_t>(mailbox >> (24 - 8 * i));
  if (data && size) memcpy(tx_ + kHeader, data, size);
  spi_transaction_t transaction = {};
  transaction.length = (kHeader + size) * 8;
  // ESP-IDF measures transaction length in BITS, although all our sizes are bytes.
  transaction.tx_buffer = tx_;
  transaction.rx_buffer = rx_;
  const esp_err_t result = (size == 0) ? spi_device_polling_transmit(device_, &transaction)
                                             : spi_device_transmit(device_, &transaction);
  // Header-only polling avoids interrupt overhead; larger transfers use the
  // normal blocking driver path. Both exchange MOSI and MISO simultaneously.
  // Reject bad sync, incompatible protocol version, and sticky RX overrun.
  if (result != ESP_OK || rx_[0] != 0xA5 || (rx_[1] >> 4) != 1 || (rx_[1] & 4)) return false;
  const uint16_t reportedFree = (rx_[2] << 8) | rx_[3];
  if (reportedFree > kPayload || ((rx_[4] << 8) | rx_[5]) > 1024) return false;
  // Impossible FIFO sizes usually indicate a corrupt/misaligned header. For a
  // WRITE, the header must also confirm space for the payload already clocked.
  if ((command & 1) && reportedFree < size) return false;
  // Free space was captured BEFORE the payload; subtract bytes just sent.
  // The CPU may have freed more space during the transfer, so this is a safe
  // lower bound. Reusing reportedFree directly could overrun the next WRITE.
  free_ = static_cast<uint16_t>(reportedFree - ((command & 1) ? size : 0));
  available_ = (rx_[4] << 8) | rx_[5];
  user_ = (rx_[6] << 8) | rx_[7];
  return true;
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
        // IMAGE is the delivery receipt. CLASS and startup text are logged but
        // do not determine HTTP success. Ignore receipts for other image IDs.
        if (sscanf(line_.c_str(), "IMAGE %u %u bytes crc32=%x", &index, &count, &crc) == 3 && index == activeIndex_) {
          receipt_ = true;
          receiptValid_ = count == expectedBytes_ && crc == expectedCrc_;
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

bool SpiLink::sendImage(const uint8_t* pixels, uint8_t depth, uint8_t animal, String& error) {
  if (depth != 16 && depth != 24) { error = "Unsupported image depth."; return false; }
  if (!waitUser(5, 1, 15000)) { error = "FPGA not ready. Check wiring and run the FPGA image application."; return false; }
  // Mask 5 = READY|IMAGE; value 1 means READY with IMAGE cleared. The extra
  // 0x0008 capability is deliberately outside that mask, so old peers qualify.
  if (depth == 24 && !(user_ & 8)) {
    // Check BEFORE sending a mailbox: the original FPGA app would otherwise
    // consume only 204800 of the 307200 bytes and misinterpret the leftovers.
    error = "This FPGA receiver supports only 16-bit images. Install the supplied RGB888 receiver patch to send 24-bit images.";
    return false;
  }
  drain();
  // Clear old text/receipt state and calculate the expected checksum before
  // starting the peer's image timeout. Pixels remain owned by the HTTP caller.
  activeIndex_ = nextIndex_++;
  expectedBytes_ = 320 * 320 * (depth / 8);
  expectedCrc_ = crc32(pixels, expectedBytes_);
  receipt_ = receiptValid_ = false;
  // Low byte 0 retains the original RGB565 protocol; 24 selects RGB888.
  // 0x02IILLDD = command, image index, expected class, depth selector. Decimal
  // 24 occupies DD as 0x18; the legacy selector is zero rather than decimal 16.
  const uint32_t mailbox = 0x02000000u | (uint32_t(activeIndex_) << 16) | (uint32_t(animal) << 8) | (depth == 24 ? 24u : 0u);
  if (!exchange(4, mailbox) || !waitUser(4, 4, 15000)) {
    // Allow the FPGA to finish a previous classification/result display, then
    // wait for IMAGE before clocking the first pixel payload.
    error = "FPGA did not accept the IMAGE mailbox request."; return false;
  }
  const uint32_t start = millis();
  size_t sent = 0;
  while (sent < expectedBytes_) {
    // Bound total payload time, not merely time since the most recent progress.
    if (millis() - start > 30000) { error = "SPI transfer timed out; the FPGA may need to be reset."; return false; }
    const size_t chunk = std::min(std::min<size_t>(free_, kPayload), expectedBytes_ - sent);
    // All three bounds matter: peer FIFO space, our DMA buffer, bytes remaining.
    if (chunk) {
      if (!exchange(1, 0, pixels + sent, chunk)) { error = "SPI write failed. Check wiring or reset the FPGA."; return false; }
      sent += chunk;
    } else {
      // An empty-space poll refreshes free_. Do not send a WRITE with zero
      // capacity or blindly keep transmitting while the FPGA is blocked.
      if (!exchange(0)) { error = "SPI link lost during transfer."; return false; }
      delay(1);
    }
    yield();
    // Cooperate with the scheduler/watchdog while many SPI chunks are sent.
  }
  const uint32_t replyStart = millis();
  // Clock the reverse channel until IMAGE arrives. A completed local WRITE
  // only proves transmission; matching count/CRC proves the peer received it.
  while (!receipt_ && millis() - replyStart < 5000) {
    if (!exchange(0) || !readReplies()) { error = "SPI reply read failed."; return false; }
    delay(1);
  }
  if (!receipt_) { error = "No IMAGE receipt from FPGA. Delivery could not be verified."; return false; }
  if (!receiptValid_) { error = "FPGA receipt failed its byte count or CRC-32 check."; return false; }
  return true;
}
