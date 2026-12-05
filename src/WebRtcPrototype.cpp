#if UPLOADER_WEBRTC
#include "WebRtcPrototype.h"

#include <SinricProWebRTC.h>
#include <atomic>
#include "SpiLink.h"
#include "UdpUpload.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_rom_crc.h"

namespace {
constexpr size_t kMaxSignalBytes = 8192;
constexpr uint32_t kIdleMs = 15000;
constexpr char kLabel[] = "image-upload";
SinricProWebRTC peer;
QueueHandle_t offers, signals;
std::atomic<uint32_t> active{0};
std::atomic<bool> stopRequested{false};
IPAddress clientAddress;
uint32_t lastActivity = 0;
bool channelOpen = false;
uint16_t streamId = 0;
uint8_t* pixels = nullptr;
size_t expectedBytes = 0, receivedBytes = 0;
uint32_t firstUs = 0;

void releaseFrame() {
  if (!pixels) return;
  free(pixels);
  pixels = nullptr;
  receivedBytes = 0;
  releaseImageUpload();
}

int onSignal(esp_peer_msg_t* message, void*) {
  if (message->size <= 0 || static_cast<size_t>(message->size) > kMaxSignalBytes ||
      (message->type != ESP_PEER_MSG_TYPE_SDP && message->type != ESP_PEER_MSG_TYPE_CANDIDATE)) return -1;
  char* signal = static_cast<char*>(malloc(message->size + 2));
  if (!signal) return -1;
  signal[0] = message->type == ESP_PEER_MSG_TYPE_SDP ? 'S' : 'C';
  memcpy(signal + 1, message->data, message->size);
  signal[message->size + 1] = 0;
  if (xQueueSend(signals, &signal, 0) == pdTRUE) return 0;
  free(signal);
  return -1;
}

int onState(esp_peer_state_t state, void*) {
  if (state == ESP_PEER_STATE_DISCONNECTED || state == ESP_PEER_STATE_CONNECT_FAILED) stopRequested = true;
  return 0;
}

int onChannelOpen(esp_peer_data_channel_info_t* channel, void*) {
  channelOpen = channel->label && strcmp(channel->label, kLabel) == 0;
  if (channelOpen) streamId = channel->stream_id;
  return 0;
}

int onChannelClose(esp_peer_data_channel_info_t*, void*) {
  stopRequested = true;
  return 0;
}

int onData(esp_peer_data_frame_t* frame, void*) {
  if (!channelOpen || frame->stream_id != streamId || frame->type != ESP_PEER_DATA_CHANNEL_DATA ||
      frame->size <= 0) return 0;
  lastActivity = millis();
  const size_t size = frame->size;
  if (!pixels) {
    if (size != 4) return -1;
    expectedBytes = (uint32_t(frame->data[0]) << 24) | (uint32_t(frame->data[1]) << 16) |
                    (uint32_t(frame->data[2]) << 8) | frame->data[3];
    if (expectedBytes < 4 || expectedBytes > kMaxJpegBytes) {
      return peer.sendText(frame->stream_id, "{\"ok\":false,\"error\":\"Invalid JPEG size.\"}");
    }
    if (!reserveImageUpload()) {
      return peer.sendText(frame->stream_id, "{\"ok\":false,\"error\":\"Another image upload is in progress.\"}");
    }
    pixels = static_cast<uint8_t*>(heap_caps_malloc(expectedBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!pixels) {
      releaseImageUpload();
      return peer.sendText(frame->stream_id, "{\"ok\":false,\"error\":\"Could not allocate the JPEG buffer.\"}");
    }
    firstUs = micros();
    return 0;
  }
  if (size > expectedBytes - receivedBytes) {
    releaseFrame();
    return peer.sendText(frame->stream_id, "{\"ok\":false,\"error\":\"JPEG exceeds the declared size.\"}");
  }
  memcpy(pixels + receivedBytes, frame->data, size);
  receivedBytes += size;
  if (receivedBytes != expectedBytes) return 0;
  const String result = jpegBenchmarkReceipt(pixels, receivedBytes, micros() - firstUs);
  releaseFrame();
  return peer.sendText(frame->stream_id, result.c_str());
}

void peerTask(void*) {
  while (true) {
    char* offer;
    if (xQueueReceive(offers, &offer, pdMS_TO_TICKS(1)) == pdTRUE) {
      esp_peer_cfg_t config = {};
      config.role = ESP_PEER_ROLE_CONTROLLED;
      config.enable_data_channel = true;
      config.manual_ch_create = true;
      config.no_auto_reconnect = true;
      config.on_msg = onSignal;
      config.on_state = onState;
      config.on_channel_open = onChannelOpen;
      config.on_channel_close = onChannelClose;
      config.on_data = onData;
      lastActivity = millis();
      int result = peer.begin(config);
      if (!result) result = peer.startConnection();
      if (!result) result = peer.signal(ESP_PEER_MSG_TYPE_SDP, reinterpret_cast<uint8_t*>(offer), strlen(offer));
      free(offer);
      if (result) {
        Serial.printf("[webrtc] ICE setup failed: %d\n", result);
        stopRequested = true;
      }
    }
    if (peer.handle()) peer.loop();
    if (stopRequested || (peer.handle() && millis() - lastActivity > kIdleMs)) {
      peer.end();
      channelOpen = false;
      releaseFrame();
      char* signal;
      while (xQueueReceive(signals, &signal, 0) == pdTRUE) free(signal);
      stopRequested = false;
      active = 0;
    }
  }
}
}

String jpegBenchmarkReceipt(const uint8_t* bytes, size_t size, uint32_t receiveUs) {
  if (size < 4 || bytes[0] != 0xff || bytes[1] != 0xd8 || bytes[size - 2] != 0xff || bytes[size - 1] != 0xd9) {
    return "{\"ok\":false,\"error\":\"Invalid JPEG markers.\"}";
  }
  char crc[9];
  snprintf(crc, sizeof(crc), "%08lx", static_cast<unsigned long>(esp_rom_crc32_le(0, bytes, size)));
  return String("{\"ok\":true,\"bytes\":") + size + ",\"crc32\":\"" + crc +
         "\",\"espReceiveMs\":" + String(receiveUs / 1000.0, 3) + "}";
}

bool startWebRtcPrototype(WebServer& server) {
  offers = xQueueCreate(1, sizeof(char*));
  signals = xQueueCreate(16, sizeof(char*));
  if (!offers || !signals || xTaskCreate(peerTask, "image-webrtc", 24 * 1024, nullptr, 4, nullptr) != pdPASS) {
    if (offers) vQueueDelete(offers);
    if (signals) vQueueDelete(signals);
    return false;
  }
  server.on("/api/webrtc/address", HTTP_GET, [&server] {
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "text/plain", server.client().remoteIP().toString());
  });
  server.on("/api/webrtc/offer", HTTP_POST, [&server] {
    if (active.load()) {
      server.send(409, "text/plain", "A WebRTC comparison is already running.");
      return;
    }
    const String offer = server.arg("plain");
    if (!offer.startsWith("v=0") || offer.length() > kMaxSignalBytes) {
      server.send(400, "text/plain", "Invalid WebRTC offer.");
      return;
    }
    char* copy = strdup(offer.c_str());
    if (!copy) {
      server.send(503, "text/plain", "Could not allocate the offer.");
      return;
    }
    const uint32_t id = esp_random() | 1;
    clientAddress = server.client().remoteIP();
    active = id;
    if (xQueueSend(offers, &copy, 0) != pdTRUE) {
      free(copy);
      active = 0;
      server.send(503, "text/plain", "Could not queue the offer.");
      return;
    }
    server.send(202, "text/plain", String(id));
  });
  server.on("/api/webrtc/signal", HTTP_GET, [&server] {
    server.sendHeader("Cache-Control", "no-store");
    const uint32_t id = active.load();
    if (!id || server.client().remoteIP() != clientAddress || server.arg("id") != String(id)) {
      server.send(404, "text/plain", "WebRTC comparison expired.");
      return;
    }
    char* signal;
    if (xQueueReceive(signals, &signal, 0) != pdTRUE) {
      server.send(204);
      return;
    }
    server.send(200, "text/plain", signal);
    free(signal);
  });
  server.on("/api/webrtc/close", HTTP_POST, [&server] {
    const uint32_t id = active.load();
    if (id && server.client().remoteIP() == clientAddress && server.arg("id") == String(id)) stopRequested = true;
    server.send(204);
  });
  return true;
}
#endif
