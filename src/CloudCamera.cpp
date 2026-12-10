#include "CloudCamera.h"

#if __has_include("secrets.h")
#include "secrets.h"
#endif

#if defined(ESP32_CLOUD_CAMERA_ENABLED) && ESP32_CLOUD_CAMERA_ENABLED
#include "SpiLink.h"
#include <Arduino.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_websocket_client.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <img_converters.h>
#include <time.h>
#include <sys/time.h>
#include <atomic>

namespace {
constexpr size_t IdBytes = 4;
constexpr size_t Pixels = 320 * 320;
constexpr size_t HeaderBytes = IdBytes + 2;
constexpr size_t MaxFrameBytes = HeaderBytes + Pixels * 3;
constexpr uint8_t Acquire = 1, Release = 2, Granted = 3, Denied = 4;
// Relay protocol 4: several frame buffers. The socket task fills one while the
// Arduino loop sends another to the FPGA, so the network and the FPGA work at
// the same time. The internet round trip (~300 ms) divided by the frames in
// flight sets the frame rate, so the firmware takes as many buffers as PSRAM
// allows (up to MaxSlots, leaving PsramReserve free) and tells the relay, which
// never has more than that many frames outstanding.
constexpr size_t MaxSlots = 9;
constexpr size_t PsramReserve = 1024 * 1024;
struct Slot {
  uint8_t* data;
  size_t received;
  bool ready;          // complete; owned by the loop until it has replied
  uint64_t receivedAt;
};
// Session state, shared between the WebSocket task (onSocketEvent) and the
// Arduino loop; guarded by `mutex`.
esp_websocket_client_handle_t client;
SemaphoreHandle_t mutex;
Slot slots[MaxSlots];
size_t slotCount;
size_t fillSlot, sendSlot;   // next slot to fill / to send, in arrival order
uint32_t activeLease;                         // lease id of the browser allowed to send (0: none)
uint8_t leasePacket[5], leaseReply[5];        // lease request being received / reply to send
size_t leaseBytes;
bool processing, disconnected;                // loop is sending a frame to the FPGA; socket down
uint32_t displayLease;                        // frame whose LCD time is still awaited
uint8_t displayReceipt[8];
uint32_t displayDeadline;
String authorization;                         // extra HTTP headers for the WebSocket handshake

// Messages to the relay (lease replies, frame receipts, LCD timings), in order.
// The WebSocket library holds its client lock while it reads a whole incoming
// message, and with several frames in flight it is nearly always reading, so
// the Arduino loop must not wait for that lock. It queues each message here
// and sends only if the lock is free; otherwise the socket task sends it from
// its data callback, where it already holds the (recursive) lock.
struct Message { uint8_t size; uint8_t data[35]; };
// Up to MaxSlots receipts plus LCD timings and status packets can wait here
// while the socket task reads frames; a full outbox forces a reconnect.
constexpr size_t OutboxSize = 64;
Message outbox[OutboxSize];
size_t outHead, outCount;
bool outBusy;              // one task is sending outbox[outHead]
bool incoming;             // a message is part-way in: the socket task holds the client lock
uint32_t outGeneration;    // bumped when a session ends, so a late send is not popped twice

// Camera stream to website viewers (relay protocol 5). The relay sends the
// viewer count (3 bytes: 7, count high, count low) and a viewer's JPEG quality
// choice (3 bytes: 8, quality 1-100, 0); the device reports whether the FPGA
// offers the camera and the quality in use (4 bytes: 'S', 0/1, quality, 0;
// firmware without the setting sends quality 0) and, while anyone
// watches, sends frames: "CAM1", sequence (4), class (0-3, 0xFE none),
// JPEG quality, N, 1 reserved, N bytes of LCD info (FPGA JPEGs only: verdict
// -2..3 and four scores as int8, zoom step, zoom steps, CNN ms x10 and
// results/s x10 as uint16 BE, flags), then the JPEG. The stages run at once: the
// Arduino loop reads a frame from the FPGA, two encodeTasks (one per core: a
// 320x320 software encode takes ~200 ms) compress earlier ones, sendTask
// uploads them. A frame the FPGA's hardware encoder already compressed
// (CAMJPEG) skips the encoders: it goes to sendTask in its own buffer. The loop runs above the core-1 encoder, and its SPI reads
// wait on interrupts, so the encoder gets the time in between.
constexpr uint8_t ViewersPacket = 7, QualityPacket = 8, CameraStatusPacket = 'S';
constexpr size_t StreamHeader = 12, JpegCapacity = 96 * 1024;
// JPEG quality of the stream until a viewer picks another (website slider).
// It goes to the FPGA's hardware encoder with every keep-alive and is used by
// the ESP32's own encoders (raw-stream mode). Lower quality: smaller frames,
// so a slow upload carries more of them each second.
#ifndef STREAM_DEFAULT_QUALITY
#define STREAM_DEFAULT_QUALITY 70
#endif
constexpr uint8_t MinStreamQuality = 1, MaxStreamQuality = 100;
static_assert(STREAM_DEFAULT_QUALITY >= MinStreamQuality && STREAM_DEFAULT_QUALITY <= MaxStreamQuality,
              "STREAM_DEFAULT_QUALITY out of range");
std::atomic<uint8_t> streamQuality{STREAM_DEFAULT_QUALITY};   // set by the socket task, read everywhere
constexpr size_t StreamPsramNeeded = 3 * 1024 * 1024;
// Frames that may wait to be sent to the relay. When this many are waiting and
// another arrives from the FPGA, the oldest waiting frame is dropped. Override
// per board in platformio.ini: -DSTREAM_QUEUE_DEPTH=4
#ifndef STREAM_QUEUE_DEPTH
#define STREAM_QUEUE_DEPTH 9
#endif
// 1: drop the oldest waiting frame (new); 0: drop the new frame (old behaviour)
#ifndef STREAM_DROP_OLDEST
#define STREAM_DROP_OLDEST 1
#endif
constexpr int StreamQueueDepth = STREAM_QUEUE_DEPTH;
static_assert(StreamQueueDepth >= 1 && StreamQueueDepth <= 16, "STREAM_QUEUE_DEPTH out of range");
// waiting + one being sent + one being read over SPI
constexpr int StreamBuffers = StreamQueueDepth + 2;
// Fewest raw buffers worth streaming with (the old fixed count).
constexpr int MinStreamBuffers = 3;
// Software JPEG buffers (raw-stream mode, SW5 up): the ESP32's encoders are the
// limit there (~200 ms a frame), so more would not help.
constexpr int JpegBuffers = 3;
int streamRawBuffers;            // raw (200 KB) buffers actually allocated
// Diagnostics on the USB console every 10 s while streaming.
struct {
  uint32_t read, dropped, evicted, encoded, encodeMs, sent, sendMs, bytes, hardware;
} streamStats;
portMUX_TYPE statsLock = portMUX_INITIALIZER_UNLOCKED;
struct RawFrame { uint8_t* data; uint32_t seq; uint8_t label; };
struct JpegFrame { uint8_t* data; size_t size; bool rawBuffer; };   // rawBuffer: goes back to rawFree
QueueHandle_t rawFree, rawFull, jpegFree, jpegFull;
SemaphoreHandle_t clientMutex;   // client may be used by sendTask: destroy only under it
bool streamReady;
uint16_t viewers;                // under mutex
int reportedCamera = -1;         // under mutex; camera offered | quality << 1; -1: not reported on this connection

// Wall-clock time (NTP-set) in ms, for the receipt timestamps the browser
// uses to estimate one-way delays.
uint64_t wallTimeMs() {
  timeval now{};
  gettimeofday(&now, nullptr);
  return uint64_t(now.tv_sec) * 1000 + now.tv_usec / 1000;
}

// Store the low `size` bytes of value, most significant first.
void writeBigEndian(uint8_t* output, uint64_t value, size_t size) {
  while (size) { output[--size] = value & 255; value >>= 8; }
}

// A received browser frame still waits for (or is being sent to) the FPGA.
bool anyReady() {
  for (size_t i = 0; i < slotCount; ++i) if (slots[i].ready) return true;
  return false;
}

// Forget the browser session and everything queued for it (on connect,
// disconnect or client teardown).  Call with the mutex held or when no other
// task can run.
void clearSession() {
  for (auto& slot : slots) slot.received = 0, slot.ready = false;
  fillSlot = sendSlot = 0;
  activeLease = 0;
  leaseBytes = 0;
  leaseReply[0] = 0;
  displayLease = 0;
  outHead = outCount = 0;
  outBusy = false;
  incoming = false;
  ++outGeneration;
  viewers = 0;
  reportedCamera = -1;
}

// Call with the mutex held. False if the outbox is full.
bool queueMessage(const uint8_t* data, size_t size) {
  if (outCount == OutboxSize || size > sizeof(Message::data)) return false;
  auto& message = outbox[(outHead + outCount++) % OutboxSize];
  message.size = size;
  memcpy(message.data, data, size);
  return true;
}

// Send queued messages in order until one cannot be sent now. Call without
// the mutex. wait bounds both the client lock and the socket write. The loop
// leaves the work to the socket task while a message is arriving (the lock is
// taken then).
void flushOutbox(TickType_t wait, bool fromLoop) {
  for (;;) {
    xSemaphoreTake(mutex, portMAX_DELAY);
    if (!outCount || outBusy || disconnected || !client || (fromLoop && incoming)) { xSemaphoreGive(mutex); return; }
    const Message message = outbox[outHead];
    const uint32_t generation = outGeneration;
    outBusy = true;
    xSemaphoreGive(mutex);
    // A busy lock is expected here (the socket task then sends the message);
    // keep the library from logging an error for each such attempt.
    if (fromLoop) esp_log_level_set("WEBSOCKET_CLIENT", ESP_LOG_NONE);
    const bool sent = esp_websocket_client_is_connected(client) &&
      esp_websocket_client_send_bin(client, reinterpret_cast<const char*>(message.data), message.size, wait) == message.size;
    if (fromLoop) esp_log_level_set("WEBSOCKET_CLIENT", static_cast<esp_log_level_t>(CONFIG_LOG_DEFAULT_LEVEL));
    xSemaphoreTake(mutex, portMAX_DELAY);
    if (generation == outGeneration) {
      outBusy = false;
      if (sent) { outHead = (outHead + 1) % OutboxSize; --outCount; }
    }
    xSemaphoreGive(mutex);
    if (!sent) return;   // lock busy (the socket task will send it) or link lost
  }
}

// Tear down the WebSocket client (serviceCloudCamera reconnects later).
void disconnectClient() {
  if (clientMutex) xSemaphoreTake(clientMutex, portMAX_DELAY);
  esp_websocket_client_destroy(client);
  client = nullptr;
  if (clientMutex) xSemaphoreGive(clientMutex);
  // The socket task has finished, so only the Arduino loop can see this state.
  clearSession();
}

// Assemble a 5-byte lease packet from the relay.  ACQUIRE is granted only if
// no other browser holds the lease and no frame is still pending; the reply
// is left in leaseReply for the loop to send.  RELEASE frees the lease.
void receiveLease(const esp_websocket_event_data_t& part) {
  const auto offset = static_cast<size_t>(part.payload_offset);
  if (offset == 0) leaseBytes = 0;
  if (offset != leaseBytes) return;
  memcpy(leasePacket + offset, part.data_ptr, part.data_len);
  leaseBytes += part.data_len;
  if (leaseBytes != sizeof(leasePacket)) return;

  uint32_t id;
  memcpy(&id, leasePacket + 1, IdBytes); // The ID is opaque on the device.
  if (!id) return;
  if (leasePacket[0] == Acquire) {
    const bool available = !activeLease && !anyReady() && !processing;
    if (available) activeLease = id;
    leaseReply[0] = available ? Granted : Denied;
    memcpy(leaseReply + 1, &id, IdBytes);
  } else if (leasePacket[0] == Release && activeLease == id) {
    activeLease = 0;
  }
}

// WebSocket task callback.  Messages can arrive in several parts
// (payload_offset); each kind is recognised by its total length: 3-byte
// viewer/quality packets, 5-byte lease packets, and image frames, which are
// copied into the next free slot while a lease is active.
void onSocketEvent(void*, esp_event_base_t, int32_t event, void* payload) {
  if (event == WEBSOCKET_EVENT_CONNECTED || event == WEBSOCKET_EVENT_DISCONNECTED ||
      event == WEBSOCKET_EVENT_CLOSED) {
    xSemaphoreTake(mutex, portMAX_DELAY);
    disconnected = event != WEBSOCKET_EVENT_CONNECTED;
    clearSession();
    xSemaphoreGive(mutex);
    Serial.println(event == WEBSOCKET_EVENT_CONNECTED ? "[cloud] connected" : "[cloud] disconnected");
    return;
  }
  if (event != WEBSOCKET_EVENT_DATA) return;
  const auto& part = *static_cast<const esp_websocket_event_data_t*>(payload);
  if (part.op_code != 2 || part.payload_offset < 0 ||
      part.data_len <= 0 || part.data_len > part.payload_len - part.payload_offset) return;

  xSemaphoreTake(mutex, portMAX_DELAY);
  incoming = part.payload_offset + part.data_len < part.payload_len;
  const auto* packet = reinterpret_cast<const uint8_t*>(part.data_ptr);
  const bool shortPacket = part.payload_len == 3 && part.payload_offset == 0 && part.data_len == 3;
  if (shortPacket && packet[0] == ViewersPacket) {
    viewers = static_cast<uint16_t>((packet[1] << 8) | packet[2]);
  } else if (shortPacket && packet[0] == QualityPacket) {
    // serviceStream() reports it to the relay and passes it to the FPGA.
    streamQuality = std::min(MaxStreamQuality, std::max(MinStreamQuality, packet[1]));
  } else if (part.payload_len == static_cast<int>(sizeof(leasePacket))) {
    receiveLease(part);
  } else if (part.payload_len >= static_cast<int>(HeaderBytes) && part.payload_len <= static_cast<int>(MaxFrameBytes) &&
             activeLease && !slots[fillSlot].ready) {
    auto& slot = slots[fillSlot];
    const auto offset = static_cast<size_t>(part.payload_offset);
    if (offset == 0) slot.received = 0;
    if (offset == slot.received) {
      memcpy(slot.data + offset, part.data_ptr, part.data_len);
      slot.received += part.data_len;
      if (slot.received == static_cast<size_t>(part.payload_len)) {
        slot.ready = true;
        slot.receivedAt = wallTimeMs();
        fillSlot = (fillSlot + 1) % slotCount;
      }
    }
  }
  xSemaphoreGive(mutex);
  // This task holds the client lock here: send what the loop has queued.
  flushOutbox(pdMS_TO_TICKS(1000), false);
}

// Queue a message for the relay and try to send it now. False if the outbox
// overflowed (the relay then cannot be kept in step, so reconnect).
bool sendReceipt(const uint8_t* receipt, size_t size) {
  xSemaphoreTake(mutex, portMAX_DELAY);
  const bool queued = queueMessage(receipt, size);
  xSemaphoreGive(mutex);
  flushOutbox(pdMS_TO_TICKS(5), true);
  if (!queued) Serial.println("[cloud] outbox full: reconnecting");
  return queued;
}

#if CLOUD_VIDEO_STATS
// Diagnostic build only: per-frame time split, printed on the USB console.
struct { uint32_t frames, fpgaUs, receiptUs, fpgaMax, receiptMax; } stats;
void addStats(uint32_t fpgaUs, uint32_t receiptUs) {
  stats.frames++; stats.fpgaUs += fpgaUs; stats.receiptUs += receiptUs;
  stats.fpgaMax = max(stats.fpgaMax, fpgaUs); stats.receiptMax = max(stats.receiptMax, receiptUs);
  if (stats.frames < 30) return;
  ESP_LOGE("cloud", "stats: FPGA send %u us avg (max %u), receipt send %u us avg (max %u)",
           unsigned(stats.fpgaUs / 30), unsigned(stats.fpgaMax), unsigned(stats.receiptUs / 30), unsigned(stats.receiptMax));
  stats = {};
}
#endif

// Output callback for the ESP32's software JPEG encoder: append to the buffer
// after the 12-byte CAM1 header, flagging overflow instead of writing past it.
struct JpegSink { uint8_t* data; size_t size; bool overflow; };
size_t jpegWrite(void* arg, size_t index, const void* data, size_t len) {
  auto* sink = static_cast<JpegSink*>(arg);
  if (StreamHeader + index + len > JpegCapacity) { sink->overflow = true; return 0; }
  memcpy(sink->data + StreamHeader + index, data, len);
  sink->size = max(sink->size, index + len);
  return len;
}

// Software encoder task (two run, one per core): raw RGB565 frame from
// rawFull -> JPEG with a CAM1 header into jpegFull.
void encodeTask(void*) {
  for (;;) {
    RawFrame raw;
    uint8_t* out;
    xQueueReceive(rawFull, &raw, portMAX_DELAY);
    xQueueReceive(jpegFree, &out, portMAX_DELAY);
    JpegSink sink{out, 0, false};
    const uint8_t quality = streamQuality;
    const uint32_t started = millis();
    const bool ok = fmt2jpg_cb(raw.data, SpiLink::kCameraFrameBytes, 320, 320, PIXFORMAT_RGB565, quality,
                               jpegWrite, &sink) && !sink.overflow && sink.size > 4;
    xQueueSend(rawFree, &raw.data, portMAX_DELAY);
    portENTER_CRITICAL(&statsLock);
    streamStats.encoded++;
    streamStats.encodeMs += millis() - started;
    portEXIT_CRITICAL(&statsLock);
    if (!ok) { xQueueSend(jpegFree, &out, portMAX_DELAY); continue; }
    memcpy(out, "CAM1", 4);
    writeBigEndian(out + 4, raw.seq, 4);
    out[8] = raw.label;
    out[9] = quality;
    out[10] = out[11] = 0;
    const JpegFrame frame{out, StreamHeader + sink.size, false};
    xQueueSend(jpegFull, &frame, portMAX_DELAY);
  }
}

// Upload task: send each finished JPEG frame to the relay (only while
// someone is watching), then recycle its buffer.
void sendTask(void*) {
  for (;;) {
    JpegFrame frame;
    xQueueReceive(jpegFull, &frame, portMAX_DELAY);
    xSemaphoreTake(clientMutex, portMAX_DELAY);
    xSemaphoreTake(mutex, portMAX_DELAY);
    const bool wanted = client && !disconnected && viewers;
    xSemaphoreGive(mutex);
    if (wanted && esp_websocket_client_is_connected(client)) {
      const uint32_t started = millis();
      if (esp_websocket_client_send_bin(client, reinterpret_cast<const char*>(frame.data), frame.size,
                                        pdMS_TO_TICKS(2000)) == static_cast<int>(frame.size)) {
        portENTER_CRITICAL(&statsLock);
        streamStats.sent++;
        streamStats.sendMs += millis() - started;
        streamStats.bytes += frame.size;
        portEXIT_CRITICAL(&statsLock);
      }
    }
    xSemaphoreGive(clientMutex);
    xQueueSend(frame.rawBuffer ? rawFree : jpegFree, &frame.data, portMAX_DELAY);
  }
}

// PSRAM the stream leaves for the browser-video slots, which startCloudCamera()
// allocates after it.
constexpr size_t StreamPsramReserve = MaxSlots * MaxFrameBytes + PsramReserve;

// Allocate the camera-stream buffers and queues in PSRAM and start the
// encode and send tasks; the stream stays off if memory is short.
void startStream() {
  if (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) < StreamPsramNeeded) return;
  auto allocate = [](size_t bytes) {
    return static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  };
  uint8_t* jpeg[JpegBuffers] = {};
  uint8_t* raw[StreamBuffers] = {};
  bool ok = true;
  for (auto& buffer : jpeg) ok = ok && (buffer = allocate(JpegCapacity)) != nullptr;
  // The first MinStreamBuffers in any case (as before); more only while the
  // browser-video slots keep their room.
  int raws = 0;
  while (ok && raws < StreamBuffers &&
         (raws < MinStreamBuffers ||
          heap_caps_get_free_size(MALLOC_CAP_SPIRAM) >= SpiLink::kCameraFrameBytes + StreamPsramReserve)) {
    uint8_t* buffer = allocate(SpiLink::kCameraFrameBytes);
    if (!buffer) break;
    raw[raws++] = buffer;
  }
  ok = ok && raws >= MinStreamBuffers;
  if (ok) {
    clientMutex = xSemaphoreCreateMutex();
    rawFree = xQueueCreate(raws, sizeof(uint8_t*));
    rawFull = xQueueCreate(raws, sizeof(RawFrame));
    jpegFree = xQueueCreate(JpegBuffers, sizeof(uint8_t*));
    jpegFull = xQueueCreate(raws + JpegBuffers, sizeof(JpegFrame));   // every buffer can hold a JPEG
    ok = clientMutex && rawFree && rawFull && jpegFree && jpegFull;
  }
  if (!ok) {
    for (auto* buffer : jpeg) heap_caps_free(buffer);
    for (int i = 0; i < raws; ++i) heap_caps_free(raw[i]);
    Serial.println("[stream] Could not allocate the camera stream buffers.");
    return;
  }
  for (int i = 0; i < raws; ++i) xQueueSend(rawFree, &raw[i], 0);
  for (auto* buffer : jpeg) xQueueSend(jpegFree, &buffer, 0);
  streamRawBuffers = raws;
  Serial.printf("[stream] %d frame buffers, queue depth %d (%s)\n", raws, raws - 2,
                STREAM_DROP_OLDEST ? "drop oldest" : "drop newest");
  // The Arduino loop (core 1) goes above the core-1 encoder: when an SPI
  // transfer finishes, the loop continues at once.
  vTaskPrioritySet(nullptr, 3);
  if (xTaskCreatePinnedToCore(encodeTask, "camEncode0", 8192, nullptr, 2, nullptr, 0) != pdPASS ||
      xTaskCreatePinnedToCore(encodeTask, "camEncode1", 8192, nullptr, 2, nullptr, 1) != pdPASS ||
      xTaskCreatePinnedToCore(sendTask, "camSend", 6144, nullptr, 3, nullptr, 0) != pdPASS) return;
  streamReady = true;
}

// A frame is starting over SPI and SpiLink has no buffer for it: a free buffer
// if there is one, else the oldest frame waiting to be sent. sendTask only
// holds the frame it already received, so this never touches that one. Runs
// on the Arduino loop inside pumpFrames(), as serviceStream() does.
uint8_t* streamSink() {
  uint8_t* buffer;
  if (xQueueReceive(rawFree, &buffer, 0) == pdTRUE) return buffer;
#if STREAM_DROP_OLDEST
  // Only a hardware JPEG holds a 200 KB buffer. A software JPEG (raw-stream
  // mode, SW5 up) frees none, so evicting it would lose a frame for nothing:
  // it stays, and the new frame is dropped as before.
  JpegFrame old;
  if (xQueuePeek(jpegFull, &old, 0) == pdTRUE && old.rawBuffer && xQueueReceive(jpegFull, &old, 0) == pdTRUE) {
    if (old.rawBuffer) {
      portENTER_CRITICAL(&statsLock);
      streamStats.evicted++;
      portEXIT_CRITICAL(&statsLock);
      return old.data;
    }
    // sendTask took the frame looked at in between: this next one goes back
    // in front (there is a queue place for every buffer, so it fits).
    xQueueSendToFront(jpegFull, &old, 0);
  }
#endif
  return nullptr;                            // nothing to evict: drop the new frame
}

// Class name -> stream class byte (0-3, 0xFE = no animal / unknown).
uint8_t streamLabel(const char* label) {
  constexpr const char* names[] = {"bird", "cat", "dog", "horse"};
  for (uint8_t index = 0; index < 4; ++index) if (strcmp(label, names[index]) == 0) return index;
  return 0xfe;
}

// Arduino loop: tell the relay whether the camera is on offer, and while
// anyone watches, keep the FPGA sending frames and hand them to encodeTask.
void serviceStream(SpiLink& link, bool spiReady) {
  if (!streamReady || !spiReady) return;
  static bool providing;
  if (!providing) {
    link.setSinkProvider(streamSink);
    providing = true;
  }
  const bool allowed = link.cameraStreamAllowed();      // from the latest status poll
  const uint8_t wantedQuality = streamQuality;
  const int status = allowed | wantedQuality << 1;
  xSemaphoreTake(mutex, portMAX_DELAY);
  const bool report = !disconnected && reportedCamera != status;
  if (report) {
    const uint8_t packet[4] = {CameraStatusPacket, static_cast<uint8_t>(allowed), wantedQuality, 0};
    if (queueMessage(packet, sizeof(packet))) reportedCamera = status;
  }
  const uint16_t watchers = disconnected ? 0 : viewers;
  xSemaphoreGive(mutex);
  if (report) flushOutbox(pdMS_TO_TICKS(5), true);

  // Keep-alive with the viewer count and JPEG quality every 500 ms while
  // anyone watches, and at once whenever either changes (0 viewers included:
  // the FPGA stops sending and shows 0 without waiting for the 2 s keep-alive
  // timeout).
  static int sentWatchers = -1, sentQuality = -1;
  static uint32_t lastRequest;
  const bool due = watchers && allowed && (!lastRequest || millis() - lastRequest > 500);
  const bool qualityChanged = watchers && sentQuality != wantedQuality;
  if ((due || qualityChanged || watchers != sentWatchers) && link.requestCameraFrames(watchers, wantedQuality)) {
    if (sentQuality != wantedQuality) Serial.printf("[stream] JPEG quality %u\n", static_cast<unsigned>(wantedQuality));
    sentWatchers = watchers;
    sentQuality = wantedQuality;
    lastRequest = millis() | 1;
  }
  if (!watchers || !allowed) return;
  // Every free buffer goes to the link ahead of time.
  uint8_t* buffer;
  while (xQueueReceive(rawFree, &buffer, 0) == pdTRUE) {
    if (!link.addFrameSink(buffer)) { xQueueSendToFront(rawFree, &buffer, 0); break; }
  }
  link.pumpFrames(120);
  uint32_t seq;
  char label[8];
  size_t jpegSize;
  uint8_t quality;
  uint8_t info[SpiLink::kFrameInfoBytes];
  size_t infoSize;
  static uint32_t lastSeq;
  while (uint8_t* frame = link.takeFrame(seq, label, sizeof(label), jpegSize, quality, info, infoSize)) {
    if (jpegSize) {
      // Encoded by the FPGA: add the CAM1 header in front and send it as it is.
      memmove(frame + StreamHeader + infoSize, frame, jpegSize);
      memcpy(frame, "CAM1", 4);
      writeBigEndian(frame + 4, seq, 4);
      frame[8] = streamLabel(label);
      frame[9] = quality;
      frame[10] = static_cast<uint8_t>(infoSize);
      frame[11] = 0;
      memcpy(frame + StreamHeader, info, infoSize);
      const JpegFrame jpeg{frame, StreamHeader + infoSize + jpegSize, true};
      xQueueSend(jpegFull, &jpeg, 0);   // as many places as all buffers: never full
    } else {
      const RawFrame raw{frame, seq, streamLabel(label)};
      xQueueSend(rawFull, &raw, 0);     // as many queue places as buffers: never full
    }
    portENTER_CRITICAL(&statsLock);
    streamStats.read++;
    if (jpegSize) streamStats.hardware++;
    // frames the FPGA sent while no buffer was free (read and dropped)
    if (lastSeq && seq > lastSeq + 1) streamStats.dropped += seq - lastSeq - 1;
    portEXIT_CRITICAL(&statsLock);
    lastSeq = seq;
  }
  static uint32_t lastReport;
  if (millis() - lastReport >= 10000) {
    lastReport = millis();
    portENTER_CRITICAL(&statsLock);
    const auto stats = streamStats;
    streamStats = {};
    portEXIT_CRITICAL(&statsLock);
    if (stats.read) {
      ESP_LOGE("stream", "10 s: %u frames read from the FPGA (%u hardware JPEG), %u dropped (no buffer), %u evicted (oldest), "
               "%u encoded (avg %u ms), %u sent (avg %u ms, %u bytes), quality %u",
               unsigned(stats.read), unsigned(stats.hardware), unsigned(stats.dropped), unsigned(stats.evicted), unsigned(stats.encoded),
               unsigned(stats.encoded ? stats.encodeMs / stats.encoded : 0), unsigned(stats.sent),
               unsigned(stats.sent ? stats.sendMs / stats.sent : 0), unsigned(stats.sent ? stats.bytes / stats.sent : 0),
               unsigned(wantedQuality));
    }
  }
}

// Class name -> receipt class byte (0-3, 0xFF = none).
uint8_t classId(const char* classification) {
  constexpr const char* names[] = {"bird", "cat", "dog", "horse"};
  if (classification) {
    for (uint8_t index = 0; index < 4; ++index) {
      if (strcmp(classification, names[index]) == 0) return index;
    }
  }
  return 0xff;
}
}

// ESP-IDF build: the TLS transport (components/tcp_transport) calls this from
// the WebSocket task while it waits for the rest of a TLS record, holding the
// client lock. Send the queued receipts then: the relay may be waiting for
// them before it sends more (otherwise both sides wait).
extern "C" void transport_ssl_wait_hook() {
  if (mutex && client) flushOutbox(pdMS_TO_TICKS(1000), false);
}

// See CloudCamera.h.
void startCloudCamera() {
  if (strncmp(secrets::CLOUD_URL, "wss://", 6) != 0 || strlen(secrets::CLOUD_DEVICE_TOKEN) != 64 ||
      !strlen(secrets::CLOUD_ROOT_CA)) {
    Serial.println("[cloud] Configure a wss URL, device token and root CA.");
    return;
  }
  // Require an accurate clock before attempting TLS certificate validation.
  configTime(0, 0, "time.cloudflare.com", "pool.ntp.org");
  mutex = xSemaphoreCreateMutex();
  if (mutex) startStream();
  slotCount = 0;
  while (mutex && slotCount < MaxSlots &&
         (slotCount == 0 || heap_caps_get_free_size(MALLOC_CAP_SPIRAM) >= MaxFrameBytes + PsramReserve)) {
    auto* data = static_cast<uint8_t*>(heap_caps_malloc(MaxFrameBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!data) break;
    slots[slotCount++].data = data;
  }
  if (!slotCount) {
    if (mutex) vSemaphoreDelete(mutex);
    mutex = nullptr;
    Serial.println("[cloud] Could not allocate the video buffers in PSRAM.");
    return;
  }
  Serial.printf("[cloud] %u video frame buffers\n", static_cast<unsigned>(slotCount));
}

// See CloudCamera.h.
bool cloudCameraBusy() {
  if (!mutex) return false;
  xSemaphoreTake(mutex, portMAX_DELAY);
  const bool busy = activeLease || anyReady();
  xSemaphoreGive(mutex);
  return busy;
}

// See CloudCamera.h.  Per call: connect if needed (Wi-Fi up, clock set,
// at most every 10 s), send the lease reply, forward the oldest received
// frame to the FPGA and queue its receipt, and service the camera stream.
void serviceCloudCamera(SpiLink& link, bool spiReady) {
  if (!mutex) return;
  static uint32_t nextAttempt;
  if (!client) {
    if (WiFi.status() != WL_CONNECTED || time(nullptr) < 1735689600) return;
    if (nextAttempt && static_cast<int32_t>(millis() - nextAttempt) < 0) return;
    nextAttempt = millis() + 10000;
    authorization = String("Authorization: Bearer ") + secrets::CLOUD_DEVICE_TOKEN + "\r\nX-Camera-Protocol: " +
                    (streamReady ? "5" : "4") + "\r\nX-Camera-Window: " + String(slotCount) + "\r\n";
    esp_websocket_client_config_t config{};
    config.uri = secrets::CLOUD_URL;
    config.headers = authorization.c_str();
    config.cert_pem = secrets::CLOUD_ROOT_CA;
    config.buffer_size = 16384;   // fewer, larger TLS records each way
    config.task_stack = 6144;
    config.disable_auto_reconnect = true;
    disconnected = false;
    auto* created = esp_websocket_client_init(&config);
    if (!created) return;
    if (esp_websocket_register_events(created, WEBSOCKET_EVENT_ANY, onSocketEvent, nullptr) != ESP_OK ||
        esp_websocket_client_start(created) != ESP_OK) {
      esp_websocket_client_destroy(created);
      Serial.println("[cloud] Could not start the WebSocket client.");
      return;
    }
    if (clientMutex) xSemaphoreTake(clientMutex, portMAX_DELAY);
    client = created;
    if (clientMutex) xSemaphoreGive(clientMutex);
    return;
  }

  uint8_t receipt[35]{};
  xSemaphoreTake(mutex, portMAX_DELAY);
  if (disconnected) {
    xSemaphoreGive(mutex);
    disconnectClient();
    nextAttempt = millis() + 2000;
    return;
  }
  xSemaphoreGive(mutex);
  flushOutbox(pdMS_TO_TICKS(5), true);   // anything the socket task has not sent yet
  serviceStream(link, spiReady);
  xSemaphoreTake(mutex, portMAX_DELAY);
  if (leaseReply[0]) {
    memcpy(receipt, leaseReply, sizeof(leaseReply));
    leaseReply[0] = 0;
    xSemaphoreGive(mutex);
    if (!sendReceipt(receipt, sizeof(leaseReply))) {
      disconnectClient();
      nextAttempt = millis() + 2000;
    }
    return;
  }
  if (!slots[sendSlot].ready) {
    const bool watchDisplay = displayLease && displayLease == activeLease && static_cast<int32_t>(millis() - displayDeadline) < 0;
    if (!watchDisplay) displayLease = 0;
    xSemaphoreGive(mutex);
    if (watchDisplay && link.lcdMs10() != UINT32_MAX) {
      writeBigEndian(displayReceipt + 4, link.lcdMs10(), 4);
      xSemaphoreTake(mutex, portMAX_DELAY);
      const bool current = displayLease && displayLease == activeLease && !disconnected;
      displayLease = 0;
      xSemaphoreGive(mutex);
      if (current && !sendReceipt(displayReceipt, sizeof(displayReceipt))) disconnectClient();
    }
    return;
  }
  // The slot stays ready (so the socket task leaves it alone) until the reply.
  const Slot slot = slots[sendSlot];
  processing = true;
  const uint8_t* frame = slot.data;
  memcpy(receipt, frame, IdBytes);
  const size_t size = slot.received - HeaderBytes;
  const uint64_t arrivalMs = slot.receivedAt;
  const uint32_t lease = activeLease;
  displayLease = 0;
  const uint8_t format = frame[4], animal = frame[5];
  const uint8_t* pixels = frame + HeaderBytes;
  xSemaphoreGive(mutex);

  // SPI stays on the Arduino loop, alongside the existing HTTP upload handler.
  String error;
  uint32_t payloadUs = 0;
  const bool validAnimal = animal < 4 || (animal == SpiLink::kVideoLabel && (format == 0 || format == 16));
  const bool validJpeg = format == 0 && size >= 4 && size <= kMaxJpegBytes &&
    pixels[0] == 255 && pixels[1] == 216 && pixels[size - 2] == 255 && pixels[size - 1] == 217;
  const bool validRaw = (format == 16 || format == 24) && size == Pixels * format / 8;
  const bool canSend = spiReady && validAnimal && (validJpeg || validRaw);
  [[maybe_unused]] const uint32_t fpgaStart = micros();
  const bool ok = canSend && (validJpeg
    ? link.sendJpeg(pixels, size, animal, error, payloadUs)
    : link.sendImage(pixels, size, format, animal, error, payloadUs));
  if (!ok) Serial.printf("[cloud] FPGA delivery failed: %s\n", spiReady ? error.c_str() : "SPI unavailable");
  const int displayed = ok ? link.displayedVideoCount() : -1;
  receipt[4] = ok ? (displayed >= 0 ? 3 : 1) : 0;
  const auto videoFailure = canSend ? link.videoFailure() : SpiLink::VideoFailure::None;
  receipt[5] = ok ? classId(link.classification()) : static_cast<uint8_t>(videoFailure);
  receipt[6] = displayed >= 0 ? displayed : 0;
  writeBigEndian(receipt + 7, payloadUs, 4);
  writeBigEndian(receipt + 11, ok ? link.processingMs10() : UINT32_MAX, 4);
  writeBigEndian(receipt + 15, ok ? link.classificationMs10() : UINT32_MAX, 4);
  writeBigEndian(receipt + 19, arrivalMs, 8);

  xSemaphoreTake(mutex, portMAX_DELAY);
  const bool current = !disconnected;
  if (current && activeLease == lease && ok && animal < 4 && link.classification()) {
    displayLease = lease;
    displayDeadline = millis() + 5000;
    memcpy(displayReceipt, receipt, IdBytes);
  }
  processing = false;
  // Free the slot, unless a disconnect already cleared every slot meanwhile.
  if (current && slots[sendSlot].ready) {
    slots[sendSlot].ready = false;
    slots[sendSlot].received = 0;
    sendSlot = (sendSlot + 1) % slotCount;
  }
  xSemaphoreGive(mutex);
  writeBigEndian(receipt + 27, wallTimeMs(), 8);
  [[maybe_unused]] const uint32_t receiptStart = micros();
  const bool sent = !current || sendReceipt(receipt, sizeof(receipt));
#if CLOUD_VIDEO_STATS
  addStats(receiptStart - fpgaStart, micros() - receiptStart);
#endif
  if (!sent) {
    // Close the failed session so the relay can release the in-flight frame.
    disconnectClient();
    nextAttempt = millis() + 2000;
  }
}
#else
void startCloudCamera() {}
void serviceCloudCamera(SpiLink&, bool) {}
bool cloudCameraBusy() { return false; }
#endif
