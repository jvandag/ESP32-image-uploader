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

// Bound the compressed allocation on both sides of the link.
constexpr size_t kMaxJpegBytes = 320 * 320 * 3;

class SpiLink {
 public:
  static constexpr uint8_t kVideoLabel = 0xff;
  // Also used in failed hosted receipts in place of the classification byte.
  enum class VideoFailure : uint8_t { None = 0xff, Unsupported = 1, JpegUnsupported = 2 };
  // Call once at boot. Allocates reusable DMA buffers and configures SPI2.
  // A true result means the local driver is initialized, not that an FPGA replied.
  bool begin();
  // Poll the peer and report READY with no active IMAGE receive in progress.
  bool ready();
  // LCD completion counter from the last status header, or -1 on older FPGA apps.
  int displayedVideoCount() const;
  const char* classification() const { return classification_; }
  uint32_t processingMs10() const { return processingMs10_; }
  uint32_t classificationMs10() const { return classificationMs10_; }
  uint32_t lcdMs10() const { return lcdMs10_; }
  uint8_t imageIndex() const { return activeIndex_; }
  VideoFailure videoFailure() const { return videoFailure_; }
  // pixels must point to a full 320x320 raw frame for the supplied depth (16/24).
  // The caller owns it and must keep it alive until this blocking call returns.
  // animal is the expected class ID, not a classification inferred here.
  // true means a matching IMAGE index/count/CRC was received; otherwise error
  // describes the failure, and some bytes may already have reached the FPGA.
  bool sendImage(const uint8_t* pixels, uint8_t depth, uint8_t animal, String& error);
  bool sendImage(const uint8_t* data, size_t size, uint8_t depth, uint8_t animal,
                 String& error, uint32_t& payloadUs);
  bool sendJpeg(const uint8_t* data, size_t size, uint8_t animal, String& error,
                uint32_t& payloadUs);
  // Supply clocks to pending replies and log text, including late CNN results.
  void drain();
  // FPGA -> ESP32 throughput test: asks the FPGA app (mailbox 0x03) for `bytes`
  // test-pattern bytes and reads them into dst (single-line READs, 1 KB each).
  // us: read time, reads: READ transactions, bad: bytes not matching the pattern.
  bool readBench(uint8_t* dst, size_t bytes, uint32_t& us, uint32_t& reads, uint32_t& bad);
  // Quad data lines configured (the FPGA decides per image whether to use them).
  bool quadCapable() const { return quad_ != nullptr; }
  // Quad reads (wb_esp_spi v2.4): dummy clocks found by calibrateQuadRead(),
  // 0 if the FPGA does not answer them (older bitstream) or not tried yet.
  uint8_t quadReadDummy() const { return qreadDummy_; }
  // Quad reads in use now: calibrated, and the FPGA app offers quad (SW1 down).
  bool quadReads() const;

  // Camera stream (website viewers). The FPGA sends "CAMFRAME <seq> <bytes>
  // <class>" lines, each followed by a 320x320 RGB565 frame (high byte first),
  // or, from its hardware JPEG encoder, "CAMJPEG <seq> <bytes> <class>
  // <quality>" lines, each followed by a whole JPEG file (at most
  // kCameraFrameBytes), while it gets requestCameraFrames() at least every 2 s
  // in camera mode.
  static constexpr size_t kCameraFrameBytes = 320 * 320 * 2;
  // Camera mode with streaming allowed (SW13 down), from the last status word.
  bool cameraStreamAllowed() const { return (user_ & 0x0001) && !(user_ & 0x0080) && (user_ & 0x0100); }
  // Keep-alive with the number of website viewers (0x048QNNNN; the FPGA
  // shows it on its 7-segment display). 0 stops the frames at once. Bits
  // 16-22 carry the JPEG quality (1-100) for the FPGA's hardware encoder;
  // 0 leaves the FPGA's own setting. Older FPGA apps ignore those bits.
  bool requestCameraFrames(uint16_t viewers, uint8_t quality = 0) {
    return exchange(4, 0x04800000u | (static_cast<uint32_t>(quality & 0x7f) << 16) | viewers);
  }
  // Buffers (kCameraFrameBytes each) for the next frames, used in order; a
  // frame that arrives with none queued is read and dropped. Queue them
  // ahead: the next frame's header often comes in the same read as the end
  // of the previous frame.
  static constexpr int kFrameQueue = 4;
  bool addFrameSink(uint8_t* buffer);
  // Called when a camera frame header arrives and no buffer is queued for it.
  // Return a buffer (kCameraFrameBytes) for the frame, or nullptr to read and
  // drop the frame. Runs on the task that calls pumpFrames().
  void setSinkProvider(uint8_t* (*provider)()) { sinkProvider_ = provider; }
  // Read until a frame has arrived or timeoutMs passes.
  bool pumpFrames(uint32_t timeoutMs);
  // The oldest complete frame: its buffer, sequence number and class
  // ("bird".."horse", "none"); nullptr if none. jpegSize: 0 for a raw frame,
  // else the bytes of the JPEG file in the buffer (quality: its JPEG quality).
  // What the FPGA's LCD shows around the picture, from a CAMJPEG header
  // (website stream header bytes, see CloudCamera.cpp); infoSize 0 if absent.
  static constexpr size_t kFrameInfoBytes = 12;
  uint8_t* takeFrame(uint32_t& seq, char* label, size_t labelSize, size_t& jpegSize, uint8_t& quality,
                     uint8_t* info, size_t& infoSize);
 private:
  // One complete CS-low header+payload transaction. command bits are WRITE=1,
  // READ=2, MAILBOX=4; zero is a header-only status poll. Updates cached status.
  bool exchange(uint8_t command, uint32_t mailbox = 0, const uint8_t* data = nullptr, size_t size = 0);
  // Check a received 8-byte header and update free_/available_/user_.
  bool parseHeader(const uint8_t* rx, uint8_t command, size_t size);
  bool sendFrame(const uint8_t* data, size_t size, uint8_t depth, uint8_t animal,
                 bool jpeg, String& error, uint32_t& payloadUs);
  // Stream the frame payload with overlapped copying and SPI transfer.
  bool sendPayload(const uint8_t* data, size_t total, bool quad, String& error,
                   uint32_t& payloadUs);
  // Poll until only the selected mask bits match value or the deadline expires.
  bool waitUser(uint16_t mask, uint16_t value, uint32_t timeout);
  // Read bounded portions of the peer TX FIFO; assemble lines across reads.
  bool readReplies();
  // One quad read: CMD 0x82 | D << 3, D dummy clocks, then header bytes 1-7
  // and `size` payload bytes into rx_ (payload at rx_ + 7). Updates the
  // cached status from that header. Reads exactly 7 + size bytes: the FPGA
  // removes each byte from its TX FIFO as it is clocked out.
  bool quadRead(size_t size);
  // Try dummy counts until a quad read's header matches a status poll.
  void calibrateQuadRead();
  uint8_t qreadDummy_ = 0;         // 0: no quad reads
  bool qreadTried_ = false;
  uint32_t qreadRetryAt_ = 0;      // millis(): calibrate again after a failed quad read
  void maybeCalibrateQuadRead();
  // Everything read from the TX FIFO goes through here: text lines, and the
  // binary camera frame after each CAMFRAME line.
  void consume(const uint8_t* data, size_t size);
  void handleLine();
  bool waitForSpi_ = false;        // block (interrupt) instead of busy-waiting on transfers
  uint8_t* sinks_[kFrameQueue] = {};   // buffers for the next frames, in order
  int sinkCount_ = 0;
  uint8_t* (*sinkProvider_)() = nullptr;   // asked for a buffer when no sink is queued
  struct Done { uint8_t* data; uint32_t seq; char label[8]; size_t jpegSize; uint8_t quality;
                uint8_t info[kFrameInfoBytes]; uint8_t infoSize; };
  Done done_[kFrameQueue] = {};        // complete frames, oldest first
  int doneCount_ = 0;
  uint8_t* binDst_ = nullptr;      // frame being read (nullptr: dropping it)
  size_t binLeft_ = 0, binGot_ = 0;
  uint32_t binLast_ = 0;           // millis() of the last frame byte
  uint32_t binSeq_ = 0;
  size_t binJpeg_ = 0;             // JPEG bytes of the frame being read (0: raw)
  uint8_t binQuality_ = 0;
  uint8_t binInfo_[kFrameInfoBytes] = {};
  uint8_t binInfoSize_ = 0;
  char binLabel_[8] = "";
  // Chip select: by the SPI peripheral (single-line build), or by software
  // when a second (quad) device shares the bus and the CS pin.
  void csLow();
  void csHigh();
  // Driver-owned device handles and our reusable 8+4096-byte transfer buffers.
  // They live for the firmware's lifetime; this class is intended as a singleton.
  spi_device_handle_t device_ = nullptr;   // full duplex: polls, reads, mailbox, WRITEs
  spi_device_handle_t quad_ = nullptr;     // half duplex: quad writes (0x81) and reads (0x82)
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
  bool receipt_ = false, receiptValid_ = false, frameRejected_ = false;
  bool classificationReceived_ = false;
  VideoFailure videoFailure_ = VideoFailure::None;
  const char* classification_ = nullptr;
  uint32_t processingMs10_ = UINT32_MAX, classificationMs10_ = UINT32_MAX, lcdMs10_ = UINT32_MAX;
  String line_;
  // line_ persists between polls and is capped while parsing to bound RAM use.
};
