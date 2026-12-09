#include "SpiLink.h"
#include "esp_rom_crc.h"
// Implementation of the original eight-byte SPI transport plus the RGB888
// IMAGE mailbox extension and quad writes (wb_esp_spi v2.0). All calls
// originate on the Arduino main thread.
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
// Quad read (wb_esp_spi v2.4): CMD.QUAD | CMD.READ, dummy clocks in bits 6:3.
constexpr uint8_t kCmdQuadRead = 0x82;
// Payload per quad read: 7 header bytes + 1025 = 1032, a multiple of 4, so DMA
// needs no bounce buffer; the FPGA's TX FIFO (1 KB + its output byte) never
// offers more.
constexpr size_t kQuadReadChunk = 1025;
constexpr uint16_t kStatusQuad = 0x0010, kStatusJpeg = 0x0020, kStatusVideo = 0x0040;
constexpr uint16_t kStatusPipeline = 0x0080;
// STATUS_IMAGE: the FPGA is in the middle of a frame. Calibration probes
// then would set its FRAG flag and fail that frame.
constexpr uint16_t kStatusImage = 0x0004;
constexpr uint16_t kStatusJpegVideo = 0x0002;
constexpr uint8_t kVideoDepth = 0x80, kJpegSelector = 0x4A;
constexpr bool kQuadPins = (FPGA_PIN_IO2 >= 0) && (FPGA_PIN_IO3 >= 0);

// Ethernet / zlib CRC-32, matching the reference receiver.
// zlib CRC-32 (chainable through previous), from the ROM's table-driven
// version: ~10x faster than the bitwise loop (3.3 ms for a 14 KB JPEG).
uint32_t crc32(const uint8_t* data, size_t size, uint32_t previous = 0) {
  return esp_rom_crc32_le(previous, data, size);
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
  // Camera frames: 1 KB READs back to back. Waiting on the interrupt leaves
  // this core to a JPEG encoder during each ~0.4 ms transfer.
  const esp_err_t result = waitForSpi_ ? spi_device_transmit(device_, &transaction)
                                       : spi_device_polling_transmit(device_, &transaction);
  csHigh();
  return result == ESP_OK && parseHeader(rx_, command, size);
}

// USER bit 0 is READY; bit 2 is active image reception. This is a snapshot,
// not a guarantee the peer will immediately consume a future mailbox.
bool SpiLink::ready() { return exchange(0) && (user_ & 1) && !(user_ & 4); }

int SpiLink::displayedVideoCount() const { return (user_ & kStatusPipeline) ? user_ >> 8 : -1; }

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
  // Eight reads bound the work per call, even if the FPGA continuously
  // generates output. Partial lines and frames continue next time.
  maybeCalibrateQuadRead();
  for (int batch = 0; available_ && batch < 8; ++batch) {
    const bool quad = quadReads();
    const size_t chunk = quad ? kQuadReadChunk : 1024;
    if (quad ? !quadRead(chunk) : !exchange(2, 0, nullptr, chunk)) return false;
    // This READ's header is a fresh snapshot: only min(TX_AVAIL, chunk) bytes
    // are real; the rest is filler (the FPGA does not remove those bytes).
    const size_t got = std::min<size_t>(available_, chunk);
    available_ -= static_cast<uint16_t>(got);
    consume(quad ? rx_ + kHeader - 1 : rx_ + kHeader, got);
  }
  return true;
}

void SpiLink::maybeCalibrateQuadRead() {
  if (!quad_ || !(user_ & kStatusQuad) || (user_ & kStatusImage)) return;
  if (qreadTried_ && (qreadDummy_ || static_cast<int32_t>(millis() - qreadRetryAt_) < 0)) return;
  calibrateQuadRead();
  if (!qreadDummy_) qreadRetryAt_ = millis() + 10000;
}

bool SpiLink::quadReads() const {
  return qreadDummy_ && quad_ && (user_ & kStatusQuad);
}

bool SpiLink::quadRead(size_t size) {
  if (!quad_ || !qreadDummy_ || kHeader - 1 + size > kHeader + kPayload) return false;
  spi_transaction_ext_t t = {};
  t.base.flags = SPI_TRANS_MODE_QIO | SPI_TRANS_VARIABLE_DUMMY;   // command on MOSI alone
  t.base.cmd = kCmdQuadRead | static_cast<uint8_t>(qreadDummy_ << 3);
  t.dummy_bits = qreadDummy_;      // clocks (the data phase carries 4 bits per clock)
  t.base.rxlength = (kHeader - 1 + size) * 8;
  t.base.rx_buffer = rx_;
  csLow();
  const esp_err_t result = waitForSpi_ ? spi_device_transmit(quad_, &t.base)
                                       : spi_device_polling_transmit(quad_, &t.base);
  csHigh();
  if (result != ESP_OK) return false;
  uint8_t header[kHeader];
  header[0] = 0xA5;                // the sync byte goes out during the command
  memcpy(header + 1, rx_, kHeader - 1);
  if (parseHeader(header, 2, 0)) return true;
  // A bad header (the FPGA was reloaded with an older build?): back to
  // single-line reads, and calibrate again later.
  qreadDummy_ = 0;
  qreadRetryAt_ = millis() + 10000;
  return false;
}

// The FPGA puts the first data nibble out on the falling edge before the
// first rising edge after D dummy clocks. Whether the S3 adds clocks of its
// own (input-delay compensation) is not documented per pin setup, so try the
// candidates and keep the first whose header matches a fresh status poll.
void SpiLink::calibrateQuadRead() {
  qreadTried_ = true;
  qreadDummy_ = 0;
  if (!quad_) return;
  for (uint8_t d = 2; d <= 6 && !qreadDummy_; ++d) {
    int good = 0;
    for (int i = 0; i < 3; ++i) {
      if (!exchange(0)) return;
      const uint16_t user = user_, avail = available_;
      if (avail) { readReplies(); continue; }     // keep the TX FIFO empty for the probe
      qreadDummy_ = d;
      // 7 header bytes + 1: a multiple of 4. TX_AVAIL was 0 a moment ago; if a
      // byte arrived since, it is real data and goes to consume().
      const bool ok = quadRead(1) && user_ == user;
      if (ok && available_) { consume(rx_ + kHeader - 1, 1); available_ = 0; }
      qreadDummy_ = 0;
      if (ok) ++good;
    }
    if (good == 3) qreadDummy_ = d;
  }
  Serial.printf("[spi] quad reads: %s (dummy %u)\n", qreadDummy_ ? "on" : "not answered (older FPGA build)",
                static_cast<unsigned>(qreadDummy_));
}

void SpiLink::consume(const uint8_t* data, size_t size) {
  // A frame the FPGA gave up on (it drops one when nothing is read for 2 s)
  // would otherwise swallow the text after it.
  if (binLeft_ && millis() - binLast_ > 3000) {
    if (binDst_) sinks_[sinkCount_++] = binDst_;   // the buffer goes back to the queue
    binLeft_ = 0, binDst_ = nullptr;
  }
  size_t i = 0;
  while (i < size) {
    if (binLeft_) {
      const size_t n = std::min(binLeft_, size - i);
      if (binDst_) memcpy(binDst_ + binGot_, data + i, n);
      binGot_ += n; binLeft_ -= n; i += n;
      binLast_ = millis();
      if (!binLeft_ && binDst_) {
        auto& done = done_[doneCount_++];       // a sink was free, so is a place here
        done.data = binDst_;
        done.seq = binSeq_;
        memcpy(done.label, binLabel_, sizeof(done.label));
        done.jpegSize = binJpeg_;
        done.quality = binQuality_;
        memcpy(done.info, binInfo_, sizeof(done.info));
        done.infoSize = binInfoSize_;
        binDst_ = nullptr;
      }
      continue;
    }
    const char c = static_cast<char>(data[i++]);
    if (c == '\n') {
      handleLine();
      line_ = "";
    } else if (c != '\r') {
      // Accept CRLF or LF line endings. Reset oversized lines instead of
      // allowing an unexpected peer response to grow a String indefinitely.
      if (line_.length() < 255) line_ += c;
      else line_ = "";
    }
  }
}

void SpiLink::handleLine() {
  // A camera frame header (searched, not matched at the start: after a
  // dropped frame the line can begin with leftover bytes).
  const char* frame = strstr(line_.c_str(), "CAMFRAME ");
  const char* jpeg = frame ? nullptr : strstr(line_.c_str(), "CAMJPEG ");
  if (frame || jpeg) {
    unsigned int seq = 0, bytes = 0, quality = 0;
    char label[8] = "";
    // CAMJPEG may go on with the LCD's bands (newer FPGA app): verdict, four
    // scores, zoom step and steps, CNN ms x10, results/s x10, flags.
    int verdict = 0, score[4] = {};
    unsigned int zoom = 0, zooms = 0, cnn10 = 0, rate10 = 0, flags = 0;
    const int fields = jpeg ? sscanf(jpeg, "CAMJPEG %u %u %7s %u %d %d %d %d %d %u %u %u %u %u", &seq, &bytes,
                                     label, &quality, &verdict, &score[0], &score[1], &score[2], &score[3],
                                     &zoom, &zooms, &cnn10, &rate10, &flags)
                            : 0;
    // A JPEG leaves room for the stream header the website gets in front.
    const bool ok = frame ? sscanf(frame, "CAMFRAME %u %u %7s", &seq, &bytes, label) == 3 && bytes == kCameraFrameBytes
                          : fields >= 4 && bytes > 0 && bytes <= kCameraFrameBytes - 64;
    binInfoSize_ = 0;
    if (ok && fields == 14) {
      auto s8 = [](int v) { return static_cast<uint8_t>(static_cast<int8_t>(std::max(-128, std::min(127, v)))); };
      auto u16 = [](unsigned v) { return static_cast<uint16_t>(std::min(v, 65535u)); };
      binInfo_[0] = s8(verdict);
      for (int i = 0; i < 4; ++i) binInfo_[1 + i] = s8(score[i]);
      binInfo_[5] = static_cast<uint8_t>(zoom);
      binInfo_[6] = static_cast<uint8_t>(zooms);
      binInfo_[7] = u16(cnn10) >> 8, binInfo_[8] = u16(cnn10) & 0xff;
      binInfo_[9] = u16(rate10) >> 8, binInfo_[10] = u16(rate10) & 0xff;
      binInfo_[11] = static_cast<uint8_t>(flags);
      binInfoSize_ = kFrameInfoBytes;
    }
    if (ok) {
      binJpeg_ = jpeg ? bytes : 0;
      binQuality_ = static_cast<uint8_t>(quality);
      binLeft_ = bytes;
      binGot_ = 0;
      binLast_ = millis();
      binSeq_ = seq;
      memcpy(binLabel_, label, sizeof(binLabel_));
      binDst_ = nullptr;
      // No buffer queued: ask for one (the owner may free its oldest waiting
      // frame), while the complete frames leave room for this one.
      if (!sinkCount_ && sinkProvider_ && doneCount_ < kFrameQueue) {
        if (uint8_t* buffer = sinkProvider_()) sinks_[sinkCount_++] = buffer;
      }
      if (sinkCount_) {
        binDst_ = sinks_[0];
        for (int i = 1; i < sinkCount_; ++i) sinks_[i - 1] = sinks_[i];
        --sinkCount_;
      }
    }
    return;
  }
  Serial.println(line_);
  unsigned int index = 0, count = 0, crc = 0;
  // Match both the delivery receipt and prediction to this frame's ID.
  if (sscanf(line_.c_str(), "IMAGE %u %u bytes crc32=%x", &index, &count, &crc) == 3 && index == activeIndex_) {
    receipt_ = true;
    receiptValid_ = count == expectedBytes_ && crc == expectedCrc_;
  }
  char label[16];
  unsigned int first = 0, second = 0;
  if (sscanf(line_.c_str(), "TIMING %u %u %u", &index, &first, &second) == 3 && index == activeIndex_) {
    processingMs10_ = first;
    classificationMs10_ = second;
  }
  if (sscanf(line_.c_str(), "LCD %u %u %u", &index, &first, &second) == 3 && index == activeIndex_) lcdMs10_ = first;
  if (sscanf(line_.c_str(), "CLASS %u %15s", &index, label) == 2 && index == activeIndex_) {
    for (const char* name : {"bird", "cat", "dog", "horse"}) {
      if (strcmp(label, name) == 0) {
        classification_ = name;
        classificationReceived_ = true;
        break;
      }
    }
    if (strcmp(label, "unavailable") == 0) classificationReceived_ = true;
  }
  if ((sscanf(line_.c_str(), "JPEG ERROR %u", &index) == 1 ||
       sscanf(line_.c_str(), "VIDEO ERROR %u", &index) == 1) && index == activeIndex_) {
    frameRejected_ = true;
  }
}

bool SpiLink::pumpFrames(uint32_t timeoutMs) {
  const uint32_t start = millis();
  bool ok = true;
  waitForSpi_ = true;
  while (!doneCount_ && millis() - start < timeoutMs) {
    if (!available_) {
      // Nothing known to be waiting: status polls, sleeping in between so
      // the encoder on this core can run.
      if (!(ok = exchange(0))) break;
      if (!available_) { vTaskDelay(1); continue; }
    }
    maybeCalibrateQuadRead();
    const bool quad = quadReads();
    const size_t chunk = quad ? kQuadReadChunk : 1024;
    if (!(ok = quad ? quadRead(chunk) : exchange(2, 0, nullptr, chunk))) break;
    const size_t got = std::min<size_t>(available_, chunk);
    available_ -= static_cast<uint16_t>(got);
    consume(quad ? rx_ + kHeader - 1 : rx_ + kHeader, got);
  }
  waitForSpi_ = false;
  return ok && doneCount_ > 0;
}

bool SpiLink::addFrameSink(uint8_t* buffer) {
  // sinks + complete frames + the frame being read never exceed the queue
  if (sinkCount_ + doneCount_ + (binDst_ ? 1 : 0) >= kFrameQueue) return false;
  sinks_[sinkCount_++] = buffer;
  return true;
}

uint8_t* SpiLink::takeFrame(uint32_t& seq, char* label, size_t labelSize, size_t& jpegSize, uint8_t& quality,
                            uint8_t* info, size_t& infoSize) {
  if (!doneCount_) return nullptr;
  const Done frame = done_[0];
  for (int i = 1; i < doneCount_; ++i) done_[i - 1] = done_[i];
  --doneCount_;
  seq = frame.seq;
  snprintf(label, labelSize, "%s", frame.label);
  jpegSize = frame.jpegSize;
  quality = frame.quality;
  memcpy(info, frame.info, sizeof(frame.info));
  infoSize = frame.infoSize;
  return frame.data;
}

bool SpiLink::readBench(uint8_t* dst, size_t bytes, uint32_t& us, uint32_t& reads, uint32_t& bad) {
  us = reads = bad = 0;
  if (bytes == 0 || bytes > 0xFFFFFF) return false;
  // Clear queued text first: the test bytes must be the first thing in the TX FIFO.
  for (int i = 0; i < 20 && exchange(0) && available_; ++i) readReplies();
  maybeCalibrateQuadRead();
  if (!exchange(4, 0x03000000u | static_cast<uint32_t>(bytes))) return false;
  size_t got = 0;
  uint32_t last = millis();
  const uint32_t start = micros();
  const bool quad = quadReads();
  while (got < bytes) {
    // Never clock past the test block: the TXTEST text line follows it.
    const size_t want = std::min<size_t>(quad ? kQuadReadChunk : 1024, bytes - got);
    if (quad ? !quadRead(want) : !exchange(2, 0, nullptr, want)) return false;
    ++reads;
    // Only the TX_AVAIL captured in this READ's own header is real data.
    const size_t n = std::min<size_t>(available_, want);
    if (n) {
      memcpy(dst + got, quad ? rx_ + kHeader - 1 : rx_ + kHeader, n);
      got += n;
      last = millis();
    } else if (millis() - last > 2000) {
      break;
    }
  }
  us = micros() - start;
  for (size_t i = 0; i < got; ++i)
    if (dst[i] != static_cast<uint8_t>((i * 7u) ^ (i >> 9))) ++bad;
  bad += static_cast<uint32_t>(bytes - got);
  available_ = 0;
  drain();     // the TXTEST line
  return got == bytes;
}

// Idle polling failures are harmless here: a later upload will return an
// explicit error if the peer is still unavailable when it actually matters.
void SpiLink::drain() { if (exchange(0)) readReplies(); }

// Stream `total` pixel bytes. Flow control comes from the FPGA's RX_FREE:
// single-line WRITEs return it in their own header (minus what they carried),
// quad writes have no header, so a status poll refreshes it when it runs low.
// The next chunk is copied from PSRAM into the other DMA buffer while the
// current one is on the wire, so the link only pauses for the (short) poll.
bool SpiLink::sendPayload(const uint8_t* data, size_t total, bool quad, String& error,
                          uint32_t& payloadUs) {
  const size_t off = quad ? 0 : kHeader;      // payload offset in the buffers
  uint8_t* cur = img_[0];
  uint8_t* nxt = img_[1];
  size_t sent = 0, ready = std::min(kChunk, total);
  uint32_t writes = 0, polls = 0;
  memcpy(cur + off, data, ready);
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
    if (next) memcpy(nxt + off, data + sent + chunk, next);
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
  const uint32_t us = payloadUs = micros() - t0;
  Serial.printf("[spi] %u bytes in %.1f ms (%.1f Mbit/s), %s, %u writes, %u polls\n",
                static_cast<unsigned>(total), us / 1000.0, us ? total * 8.0 / us : 0.0,
                quad ? "quad" : "single-line", static_cast<unsigned>(writes),
                static_cast<unsigned>(polls));
  return true;
}

bool SpiLink::sendImage(const uint8_t* pixels, uint8_t depth, uint8_t animal, String& error) {
  uint32_t payloadUs = 0;
  return sendImage(pixels, 320U * 320U * (depth / 8U), depth, animal, error, payloadUs);
}

bool SpiLink::sendImage(const uint8_t* data, size_t size, uint8_t depth, uint8_t animal,
                        String& error, uint32_t& payloadUs) {
  videoFailure_ = VideoFailure::None;
  if (depth != 16 && depth != 24) { error = "Unsupported image depth."; return false; }
  if (size != 320U * 320U * (depth / 8U)) { error = "Invalid raw image length."; return false; }
  return sendFrame(data, size, depth, animal, false, error, payloadUs);
}

bool SpiLink::sendJpeg(const uint8_t* data, size_t size, uint8_t animal, String& error,
                       uint32_t& payloadUs) {
  videoFailure_ = VideoFailure::None;
  if (size < 4 || size > kMaxJpegBytes) { error = "Invalid JPEG length."; return false; }
  return sendFrame(data, size, 0, animal, true, error, payloadUs);
}

bool SpiLink::sendFrame(const uint8_t* data, size_t size, uint8_t depth, uint8_t animal,
                        bool jpeg, String& error, uint32_t& payloadUs) {
  if (!waitUser(5, 1, 15000)) { error = "FPGA not ready. Check wiring and run the FPGA image application."; return false; }
  // Mask 5 = READY|IMAGE; value 1 means READY with IMAGE cleared. The extra
  // 0x0008 capability is deliberately outside that mask, so old peers qualify.
  if (depth == 24 && !(user_ & 8)) {
    // Check BEFORE sending a mailbox: the original FPGA app would otherwise
    // consume only 204800 of the 307200 bytes and misinterpret the leftovers.
    error = "This FPGA receiver supports only 16-bit images. Install the supplied RGB888 receiver patch to send 24-bit images.";
    return false;
  }
  const bool video = (jpeg || depth == 16) && animal == kVideoLabel;
  if (video && !(user_ & kStatusVideo)) {
    videoFailure_ = VideoFailure::Unsupported;
    error = "The FPGA is not accepting browser video. Run final_application with SW15 down (SW15 up is camera mode).";
    return false;
  }
  if (video && jpeg && (!(user_ & kStatusJpeg) || !(user_ & kStatusJpegVideo))) {
    videoFailure_ = VideoFailure::JpegUnsupported;
    error = "The FPGA supports RGB565 video only. Turn off JPEG compression.";
    return false;
  }
  if (jpeg && !(user_ & kStatusJpeg)) {
    error = "This FPGA receiver does not support JPEG uploads.";
    return false;
  }
  const bool pipeline = video && !jpeg && (user_ & kStatusPipeline);
  drain();
  // Clear old text/receipt state and calculate the expected checksum before
  // starting the peer's image timeout. Pixels remain owned by the HTTP caller.
  activeIndex_ = nextIndex_++;
  expectedBytes_ = size;
  expectedCrc_ = jpeg ? 0 : crc32(data, size);
  receipt_ = receiptValid_ = frameRejected_ = false;
  classificationReceived_ = false;
  classification_ = nullptr;
  processingMs10_ = classificationMs10_ = lcdMs10_ = UINT32_MAX;
  // Low byte 0 retains the original RGB565 protocol; 24 selects RGB888.
  // 0x02IILLDD = command, image index, expected class, depth selector. Decimal
  // 24 occupies DD as 0x18; the legacy selector is zero rather than decimal 16.
  const uint8_t selector = jpeg ? kJpegSelector : pipeline ? kVideoDepth : depth == 24 ? 24 : 0;
  const uint32_t mailbox = 0x02000000u | (uint32_t(activeIndex_) << 16) | (uint32_t(animal) << 8) | selector;
  if (!exchange(4, mailbox) || !waitUser(4, 4, 15000)) {
    // Allow the FPGA to finish a previous classification/result display, then
    // wait for IMAGE before clocking the first pixel payload.
    error = "FPGA did not accept the IMAGE mailbox request."; return false;
  }
  // The FPGA offers quad (user-status bit 0x0010) when its app allows it; use
  // it only if this board has the IO2/IO3 wires configured.
  const bool quad = quad_ && (user_ & kStatusQuad);
  const uint8_t padding[3] = {};
  const size_t padBytes = (4 - (size & 3)) & 3;
  if (jpeg) {
    const uint8_t header[] = {
      'J', 'P', 'E', 'G',
      static_cast<uint8_t>(size), static_cast<uint8_t>(size >> 8),
      static_cast<uint8_t>(size >> 16), static_cast<uint8_t>(size >> 24),
    };
    expectedBytes_ = sizeof(header) + size + padBytes;
    expectedCrc_ = crc32(padding, padBytes, crc32(data, size, crc32(header, sizeof(header))));
    uint32_t headerUs = 0;
    if (!sendPayload(header, sizeof(header), quad, error, headerUs)) return false;
  }
  if (!sendPayload(data, size, quad, error, payloadUs)) return false;
  if (jpeg && padBytes) {
    uint32_t paddingUs = 0;
    if (!sendPayload(padding, padBytes, quad, error, paddingUs)) return false;
  }
  if (pipeline) {
    const uint8_t trailer[] = {
      static_cast<uint8_t>(expectedCrc_), static_cast<uint8_t>(expectedCrc_ >> 8),
      static_cast<uint8_t>(expectedCrc_ >> 16), static_cast<uint8_t>(expectedCrc_ >> 24),
    };
    uint32_t trailerUs = 0;
    if (!sendPayload(trailer, sizeof(trailer), quad, error, trailerUs)) return false;
  }

  const uint32_t replyStart = millis();
  // Clock the reverse channel until IMAGE arrives. A completed local WRITE
  // only proves transmission; matching count/CRC proves the peer received it.
  while (!receipt_ && !frameRejected_ && millis() - replyStart < (jpeg ? 15000U : 5000U)) {
    if (!exchange(0) || !readReplies()) { error = "SPI reply read failed."; return false; }
    delay(1);
  }
  if (frameRejected_) {
    error = jpeg ? "FPGA rejected the JPEG frame." : "FPGA could not process the video frame.";
    return false;
  }
  if (!receipt_) { error = "No IMAGE receipt from FPGA. Delivery could not be verified."; return false; }
  if (!receiptValid_) { error = "FPGA receipt failed its byte count or CRC-32 check."; return false; }
  // Video includes CLASS before IMAGE. Photos can report CLASS after IMAGE
  // while the CNN and LCD are still working. Delivery still succeeds if an
  // older app omits the prediction or the CNN cannot classify this photo.
  const uint32_t classStart = millis();
  while (!video && !classificationReceived_ && millis() - classStart < 3500U) {
    if (!exchange(0) || !readReplies()) break;
    if (!classificationReceived_) delay(1);
  }
  return true;
}
