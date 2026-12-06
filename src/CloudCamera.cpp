#include "CloudCamera.h"

#if __has_include("secrets.h")
#include "secrets.h"
#endif

#if defined(ESP32_CLOUD_CAMERA_ENABLED) && ESP32_CLOUD_CAMERA_ENABLED
#include "SpiLink.h"
#include <Arduino.h>
#include <WiFi.h>
#include <esp_heap_caps.h>
#include <esp_websocket_client.h>
#include <freertos/semphr.h>
#include <time.h>
#include <sys/time.h>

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
constexpr size_t MaxSlots = 6;
constexpr size_t PsramReserve = 1024 * 1024;
struct Slot {
  uint8_t* data;
  size_t received;
  bool ready;          // complete; owned by the loop until it has replied
  uint64_t receivedAt;
};
esp_websocket_client_handle_t client;
SemaphoreHandle_t mutex;
Slot slots[MaxSlots];
size_t slotCount;
size_t fillSlot, sendSlot;   // next slot to fill / to send, in arrival order
uint32_t activeLease;
uint8_t leasePacket[5], leaseReply[5];
size_t leaseBytes;
bool processing, disconnected;
uint32_t displayLease;
uint8_t displayReceipt[8];
uint32_t displayDeadline;
String authorization;

uint64_t wallTimeMs() {
  timeval now{};
  gettimeofday(&now, nullptr);
  return uint64_t(now.tv_sec) * 1000 + now.tv_usec / 1000;
}

void writeBigEndian(uint8_t* output, uint64_t value, size_t size) {
  while (size) { output[--size] = value & 255; value >>= 8; }
}

bool anyReady() {
  for (size_t i = 0; i < slotCount; ++i) if (slots[i].ready) return true;
  return false;
}

void clearSession() {
  for (auto& slot : slots) slot.received = 0, slot.ready = false;
  fillSlot = sendSlot = 0;
  activeLease = 0;
  leaseBytes = 0;
  leaseReply[0] = 0;
  displayLease = 0;
}

void disconnectClient() {
  esp_websocket_client_destroy(client);
  client = nullptr;
  // The socket task has finished, so only the Arduino loop can see this state.
  clearSession();
}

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
  if (part.payload_len == static_cast<int>(sizeof(leasePacket))) {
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
}

bool sendReceipt(const uint8_t* receipt, size_t size) {
  return esp_websocket_client_is_connected(client) &&
    esp_websocket_client_send_bin(client, reinterpret_cast<const char*>(receipt), size, pdMS_TO_TICKS(1000)) == static_cast<int>(size);
}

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

void startCloudCamera() {
  if (strncmp(secrets::CLOUD_URL, "wss://", 6) != 0 || strlen(secrets::CLOUD_DEVICE_TOKEN) != 64 ||
      !strlen(secrets::CLOUD_ROOT_CA)) {
    Serial.println("[cloud] Configure a wss URL, device token and root CA.");
    return;
  }
  // Require an accurate clock before attempting TLS certificate validation.
  configTime(0, 0, "time.cloudflare.com", "pool.ntp.org");
  mutex = xSemaphoreCreateMutex();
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

bool cloudCameraBusy() {
  if (!mutex) return false;
  xSemaphoreTake(mutex, portMAX_DELAY);
  const bool busy = activeLease || anyReady();
  xSemaphoreGive(mutex);
  return busy;
}

void serviceCloudCamera(SpiLink& link, bool spiReady) {
  if (!mutex) return;
  static uint32_t nextAttempt;
  if (!client) {
    if (WiFi.status() != WL_CONNECTED || time(nullptr) < 1735689600) return;
    if (nextAttempt && static_cast<int32_t>(millis() - nextAttempt) < 0) return;
    nextAttempt = millis() + 10000;
    authorization = String("Authorization: Bearer ") + secrets::CLOUD_DEVICE_TOKEN + "\r\nX-Camera-Protocol: 4\r\nX-Camera-Window: " + String(slotCount) + "\r\n";
    esp_websocket_client_config_t config{};
    config.uri = secrets::CLOUD_URL;
    config.headers = authorization.c_str();
    config.cert_pem = secrets::CLOUD_ROOT_CA;
    config.buffer_size = 4096;
    config.task_stack = 6144;
    config.disable_auto_reconnect = true;
    disconnected = false;
    client = esp_websocket_client_init(&config);
    if (!client) return;
    if (esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, onSocketEvent, nullptr) != ESP_OK ||
        esp_websocket_client_start(client) != ESP_OK) {
      esp_websocket_client_destroy(client);
      client = nullptr;
      Serial.println("[cloud] Could not start the WebSocket client.");
    }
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
  if (current && !sendReceipt(receipt, sizeof(receipt))) {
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
