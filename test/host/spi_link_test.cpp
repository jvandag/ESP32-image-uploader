// Compiles the production SpiLink.cpp against a FIFO-level fake SPI peer.
// No hardware or ESP32 SDK is needed; see scripts/test-spi.ps1.
#include "SpiLink.h"
#include <cassert>
#include <algorithm>
#include <vector>
#include <iostream>
#include <cstring>

FakeSerial Serial;
// A deterministic virtual clock lets the 30-second stall and 5-second receipt
// timeout cases run in milliseconds of real test time. yield advances it too,
// since successful SPI chunks can otherwise loop without calling delay().
static uint32_t fakeTime;
uint32_t millis() { return fakeTime; }
uint32_t micros() { return fakeTime * 1000; }
void delay(uint32_t ms) { fakeTime += ms; }
void yield() { ++fakeTime; }

static struct Peer {
  // Fault switches let a single simulated peer cover independent failure paths.
  // user=9 advertises READY|RGB888; user=1 is the original RGB565-only receiver.
  bool badSync = false, badCrc = false, noReply = false, stalled = false;
  uint16_t user = 9, free = 4096;
  // mailbox records the most recent announcement; expected is inferred from
  // its depth selector rather than from the sender's memory buffer.
  uint32_t mailbox = 0;
  bool showRequested = false, awaitingShow = false, showStarted = false, badShowCrc = false;
  size_t expected = 0, transactions = 0;
  std::vector<uint8_t> received, firstPass;
  // Accumulate pixel bytes for exact equality checks and queue return text.
  std::string reply;
} peer;

static uint32_t referenceCrc(const std::vector<uint8_t>& bytes) {
  // Independent table-based CRC implementation; the sender uses bitwise CRC.
  uint32_t table[256];
  // Build all byte remainders once per call, then consume one input byte per
  // lookup. This differs structurally from the sender's per-bit byte loop.
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t c = i;
    for (int j = 0; j < 8; ++j) c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
    table[i] = c;
  }
  uint32_t crc = ~0u;
  for (const auto b : bytes) crc = table[(crc ^ b) & 255] ^ (crc >> 8);
  return ~crc;
}

esp_err_t spi_bus_initialize(int host, const spi_bus_config_t* bus, int) {
  // Verify the production driver requests the intended SPI controller and
  // enough DMA space for the header plus the largest legal FIFO payload.
  assert(host == SPI2_HOST && bus->max_transfer_sz == 4104);
  return ESP_OK;
}
esp_err_t spi_bus_add_device(int, const spi_device_interface_config_t* config, spi_device_handle_t* device) {
  assert(config->mode == 0 && config->clock_speed_hz == 10000000);
  *device = &peer;
  // Use any non-null test handle: the fake transmit function uses global peer.
  return ESP_OK;
}
esp_err_t spi_device_polling_transmit(spi_device_handle_t device, spi_transaction_t* transaction) {
  // This function is the hardware boundary: production code supplies its real
  // serialized TX buffer; we populate the RX buffer as the FPGA would.
  assert(device == &peer);
  ++peer.transactions;
  auto tx = static_cast<const uint8_t*>(transaction->tx_buffer);
  auto rx = static_cast<uint8_t*>(transaction->rx_buffer);
  const size_t bytes = transaction->length / 8;
  // Bound transactions and require reserved MOSI bytes to remain zero.
  assert(bytes >= 8 && bytes <= 4104);
  assert(tx[1] == 0 && tx[2] == 0 && tx[3] == 0);
  memset(rx, 0, bytes);
  // Match hardware: snapshot all status fields BEFORE applying the command.
  rx[0] = peer.badSync ? 0 : 0xa5;
  rx[1] = 0x10;
  rx[2] = peer.free >> 8; rx[3] = peer.free & 255;
  rx[4] = static_cast<uint8_t>(peer.reply.size() >> 8); rx[5] = static_cast<uint8_t>(peer.reply.size() & 255);
  rx[6] = peer.user >> 8; rx[7] = peer.user & 255;
  if (tx[0] == 4) {
    // Decode the network-order mailbox and enter active-image mode. Legacy
    // selector zero and decimal selector 24 imply different complete lengths.
    peer.mailbox = (uint32_t(tx[4]) << 24) | (uint32_t(tx[5]) << 16) | (uint32_t(tx[6]) << 8) | tx[7];
    assert((peer.mailbox >> 24) == 2);
    assert(tx[7] == 0 || tx[7] == 24 || (tx[7] == 0x4A && (peer.user & 0x20)));
    if (tx[7] != 0x4A) peer.expected = 320 * 320 * (tx[7] == 24 ? 3 : 2);
    peer.user |= 4;
  } else if (tx[0] == 1) {
    // Accept payload only within the CURRENT hardware capacity. The assertion
    // detects senders that accidentally reuse a pre-payload free-space value.
    const size_t n = bytes - 8;
    assert(n <= peer.free); // Catch stale header / FIFO overflow errors.
    peer.free -= static_cast<uint16_t>(n);
    if ((peer.mailbox & 255) == 0x4A && peer.received.empty()) {
      assert(n >= SpiLink::kJpegHeader && memcmp(tx + 8, "JPEG", 4) == 0);
      const size_t jpegBytes = size_t(tx[12]) | (size_t(tx[13]) << 8) |
                               (size_t(tx[14]) << 16) | (size_t(tx[15]) << 24);
      peer.expected = SpiLink::kJpegHeader + ((jpegBytes + 3) & ~size_t(3));
    }
    peer.received.insert(peer.received.end(), tx + 8, tx + bytes);
    assert(peer.received.size() <= peer.expected);
    if (peer.received.size() == peer.expected) {
      peer.user &= ~4;
      if (!peer.noReply) {
        const bool requestShow = peer.showRequested && !peer.showStarted;
        const bool corrupt = peer.badCrc || (peer.showStarted && peer.badShowCrc);
        char reply[128];
        snprintf(reply, sizeof(reply), "%s %u %zu bytes crc32=%08x%s\r\n",
                 peer.showStarted ? "SHOW" : "IMAGE", (peer.mailbox >> 16) & 255,
                 peer.received.size(), referenceCrc(peer.received) ^ unsigned(corrupt),
                 requestShow ? " show" : "");
        peer.reply = reply;
        peer.awaitingShow = requestShow;
      }
    }
  } else if (tx[0] == 2) {
    // Clock only the requested reply bytes, removing them from the simulated
    // TX FIFO. The zeroed remainder is filler, just like the hardware protocol.
    const size_t n = std::min(bytes - 8, peer.reply.size());
    memcpy(rx + 8, peer.reply.data(), n);
    peer.reply.erase(0, n);
    if (peer.awaitingShow && peer.reply.empty()) {
      peer.firstPass = peer.received;
      peer.received.clear();
      peer.awaitingShow = false;
      peer.showStarted = true;
      peer.user |= 4;
    }
  } else {
    assert(tx[0] == 0);
    // Simulate the CPU draining slowly, only during status polls.
    if (!peer.stalled) peer.free = std::min<uint16_t>(4096, peer.free + 713);
  }
  return ESP_OK;
}
static spi_transaction_t* pendingTransfer;

esp_err_t spi_device_polling_start(spi_device_handle_t device, spi_transaction_t* transaction, uint32_t timeout) {
  assert(device == &peer && !pendingTransfer && timeout == portMAX_DELAY);
  pendingTransfer = transaction;
  return ESP_OK;
}

esp_err_t spi_device_polling_end(spi_device_handle_t device, uint32_t timeout) {
  assert(pendingTransfer && timeout == portMAX_DELAY);
  auto transaction = pendingTransfer;
  pendingTransfer = nullptr;
  return spi_device_polling_transmit(device, transaction);
}

static void reset(bool extended = true) {
  // Reset peer/clock between cases but retain the same production SpiLink
  // instance. Its image index keeps incrementing, exercising receipt indexing.
  peer = {};
  peer.user = extended ? (9 | 0x0010) : 1;
  fakeTime = 0;
}

int main() {
  SpiLink link;
  assert(link.begin());
  assert(!link.quadCapable());
  for (const bool extended : {false, true}) {
    // Matrix: old/new receiver x 16/24-bit payload. The one unsupported pair
    // must fail BEFORE sending a mailbox or any pixels to the old receiver.
    for (const uint8_t depth : {uint8_t(16), uint8_t(24)}) {
      reset(extended);
      std::vector<uint8_t> pixels(320 * 320 * depth / 8);
      for (size_t i = 0; i < pixels.size(); ++i) pixels[i] = uint8_t(i * 17 + 31);
      // Varied bytes catch reordering, dropped chunks, or accidental conversion
      // that a frame filled with one repeated byte could conceal.
      String error;
      const bool ok = link.sendImage(pixels.data(), depth, 1, error);
      if (!extended && depth == 24) {
        assert(!ok && peer.mailbox == 0 && peer.received.empty());
        assert(error.contains("supports only 16-bit"));
      } else {
        // Success requires exact byte preservation, correct mailbox metadata,
        // and many FIFO-limited transfers instead of a single unchecked write.
        assert(ok && error.length() == 0);
        assert(peer.received == pixels);
        assert((peer.mailbox & 255) == (depth == 24 ? 24u : 0u));
        assert(((peer.mailbox >> 8) & 255) == 1);
        assert(peer.transactions > 100); // Exercise backpressure, not one write.
      }
    }
  }
  std::vector<uint8_t> pixels(320 * 320 * 3, 127);
  // Fault injection below reuses a full 24-bit frame but changes one peer
  // property per case. Confirm each error is detected with a useful message.
  reset(); peer.badCrc = true;
  String error;
  assert(!link.sendImage(pixels.data(), 24, 0, error) && error.contains("CRC-32"));
  reset(); peer.noReply = true;
  assert(!link.sendImage(pixels.data(), 24, 2, error) && error.contains("No IMAGE receipt"));
  reset(); peer.badSync = true;
  // A disconnected/misaligned peer is rejected before its payload is touched.
  assert(!link.sendImage(pixels.data(), 24, 3, error) && peer.received.empty());
  reset(); peer.stalled = true;
  // After the first 4080-byte chunk, only 16 bytes remain free. This is
  // below the sender's minimum chunk size, so it must wait until timeout.
  assert(!link.sendImage(pixels.data(), 24, 3, error) && error.contains("timed out"));
  assert(peer.received.size() == 4080 && peer.free == 16);
  constexpr size_t jpegBytes = 18317;
  std::vector<uint8_t> jpeg(SpiLink::kJpegHeader + jpegBytes + 3, 0x81);
  reset();
  assert(!link.sendJpeg(jpeg.data(), jpegBytes, 2, error) && peer.mailbox == 0);
  assert(error.contains("no JPEG decoder"));
  reset(); peer.user |= 0x20;
  assert(link.sendJpeg(jpeg.data(), jpegBytes, 2, error));
  assert(peer.received == jpeg && (peer.mailbox & 255) == 0x4A && ((peer.mailbox >> 8) & 255) == 2);
  assert(peer.received[jpeg.size() - 4] == 0x81);
  assert(peer.received[jpeg.size() - 3] == 0 && peer.received[jpeg.size() - 2] == 0 && peer.received.back() == 0);
  reset(); peer.user |= 0x20; peer.showRequested = true;
  assert(link.sendJpeg(jpeg.data(), jpegBytes, 2, error));
  assert(peer.showStarted && peer.firstPass == jpeg && peer.received == jpeg);
  reset(); peer.user |= 0x20; peer.showRequested = peer.badShowCrc = true;
  assert(!link.sendJpeg(jpeg.data(), jpegBytes, 2, error) && error.contains("SHOW receipt"));
  std::cout << "SPI tests passed: JPEG capability, framing, IMAGE and SHOW receipts; RGB565/RGB888, legacy compatibility, FIFO flow control, CRC mismatch, missing receipt, bad sync, stalled receiver.\n";
}
