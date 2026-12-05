#include "UdpUpload.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include "SpiLink.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "lwip/sockets.h"

namespace {
constexpr uint16_t kPort = 42032;
constexpr size_t kHeader = 9, kMaxPacket = 1472, kMinPacket = 1200;
constexpr size_t kMaxChunks = (kMaxJpegBytes + kMinPacket - kHeader - 3) /
                              (kMinPacket - kHeader - 2);
constexpr uint32_t kIdleMs = 5000, kResultMs = 120000;
enum Message : uint8_t { Start = 1, Data, Status, Commit, Started, Bitmap, Result, Rejected };
enum Handoff : uint8_t { Empty, Ready, Delivering, Delivered };

std::atomic<bool> reserved{false};
std::atomic<Handoff> handoff{Empty};
UdpFrame frame{};
char deliveryResult[384];

struct Session {
  sockaddr_in peer{};
  uint32_t id = 0, lastActivity = 0, firstUs = 0, lastUs = 0;
  size_t size = 0, received = 0;
  uint16_t chunk = 0, count = 0;
  uint8_t format = 0, animal = 0;
  bool seen[kMaxChunks]{};
};

struct Receipt {
  sockaddr_in peer{};
  uint32_t id = 0, stored = 0;
  bool valid = false;
  char json[384];
};

Session session;
Receipt receipts[4];
size_t nextReceipt = 0;
uint8_t packet[kMaxPacket + 1];
uint8_t reply[kHeader + sizeof(deliveryResult)];
uint8_t* pixels = nullptr;
int socketFd = -1;

uint32_t readNumber(const uint8_t* bytes, size_t length) {
  uint32_t number = 0;
  while (length--) number = (number << 8) | *bytes++;
  return number;
}

bool samePeer(const sockaddr_in& a, const sockaddr_in& b) {
  return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

void respond(const sockaddr_in& peer, uint32_t id, Message type, const void* payload = nullptr, size_t size = 0) {
  memcpy(reply, "AIU1", 4);
  for (size_t index = 0; index < 4; ++index) reply[4 + index] = id >> (24 - index * 8);
  reply[8] = type;
  if (size) memcpy(reply + kHeader, payload, size);
  sendto(socketFd, reply, kHeader + size, 0, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer));
}

void respondJson(const sockaddr_in& peer, uint32_t id, Message type, const char* json) {
  respond(peer, id, type, json, strlen(json));
}

void releaseSession() {
  session.id = 0;
  releaseImageUpload();
}

void completeSession(const char* json) {
  Receipt& receipt = receipts[nextReceipt];
  nextReceipt = (nextReceipt + 1) % (sizeof(receipts) / sizeof(receipts[0]));
  receipt.peer = session.peer;
  receipt.id = session.id;
  receipt.stored = millis();
  receipt.valid = true;
  snprintf(receipt.json, sizeof(receipt.json), "%s", json);
  respondJson(receipt.peer, receipt.id, Result, receipt.json);
  releaseSession();
}

void startSession(const sockaddr_in& peer, uint32_t id, const uint8_t* body, size_t length) {
  if (length != 8) return;
  const size_t size = readNumber(body, 4);
  const uint16_t chunk = readNumber(body + 4, 2);
  const uint8_t format = body[6], animal = body[7];
  const bool validFormat = (format == 16 && size == 204800) || (format == 24 && size == 307200) ||
                           (format == 1 && size >= 4 && size <= kMaxJpegBytes);
  if (!validFormat || animal > 3 || (chunk != kMinPacket - kHeader - 2 && chunk != kMaxPacket - kHeader - 2)) {
    respondJson(peer, id, Rejected, "{\"ok\":false,\"error\":\"Unsupported UDP upload metadata.\"}");
    return;
  }
  if (session.id || !reserveImageUpload()) {
    respondJson(peer, id, Rejected, "{\"ok\":false,\"error\":\"Another image upload is in progress.\"}");
    return;
  }
  session = Session{};
  session.peer = peer;
  session.id = id;
  session.lastActivity = millis();
  session.size = size;
  session.chunk = chunk;
  session.count = (size + chunk - 1) / chunk;
  session.format = format;
  session.animal = animal;
  respond(peer, id, Started);
}

void receiveChunk(const uint8_t* body, size_t length) {
  if (length < 2) return;
  const size_t index = readNumber(body, 2);
  if (index >= session.count || session.seen[index]) return;
  const size_t offset = index * session.chunk;
  const size_t size = std::min<size_t>(session.chunk, session.size - offset);
  if (length != size + 2) return;
  const uint32_t now = micros();
  if (!session.received) session.firstUs = now;
  session.lastUs = now;
  memcpy(pixels + offset, body + 2, size);
  session.seen[index] = true;
  session.received += size;
}

void sendBitmap(const uint8_t* body, size_t length) {
  if (length != 3) return;
  const size_t first = readNumber(body, 2), count = body[2];
  if (!count || count > 64 || first + count > session.count) return;
  uint8_t bitmap[11] = {body[0], body[1], body[2]};
  for (size_t index = 0; index < count; ++index) {
    if (session.seen[first + index]) bitmap[3 + index / 8] |= 1u << (index % 8);
  }
  respond(session.peer, session.id, Bitmap, bitmap, sizeof(bitmap));
}

void commit(const uint8_t* body, size_t length) {
  if (length != 4) return;
  if (session.received != session.size || esp_rom_crc32_le(0, pixels, session.size) != readNumber(body, 4)) {
    completeSession("{\"ok\":false,\"error\":\"UDP image is incomplete or its CRC-32 did not match.\"}");
    return;
  }
  frame = {pixels, session.size, session.format, session.animal, session.firstUs, session.lastUs};
  handoff.store(Ready);
}

void receivePacket(size_t length, const sockaddr_in& peer) {
  if (length < kHeader || length > kMaxPacket || memcmp(packet, "AIU1", 4)) return;
  const uint32_t id = readNumber(packet + 4, 4);
  if (!id) return;
  const uint8_t type = packet[8];
  const uint8_t* body = packet + kHeader;
  const size_t size = length - kHeader;
  if (type == Start || type == Commit) {
    for (const Receipt& receipt : receipts) {
      if (receipt.valid && millis() - receipt.stored < kResultMs && receipt.id == id && samePeer(peer, receipt.peer)) {
        respondJson(peer, id, Result, receipt.json);
        return;
      }
    }
  }
  if (id != session.id || !samePeer(peer, session.peer)) {
    if (type == Start) startSession(peer, id, body, size);
    return;
  }
  if (handoff.load() != Empty) return;
  session.lastActivity = millis();
  switch (type) {
    case Start: respond(peer, id, Started); break;
    case Data: receiveChunk(body, size); break;
    case Status: sendBitmap(body, size); break;
    case Commit: commit(body, size); break;
  }
}

void receiveTask(void*) {
  while (true) {
    const Handoff state = handoff.load();
    if (state == Delivered) {
      completeSession(deliveryResult);
      handoff.store(Empty);
    } else if (state == Empty && session.id && millis() - session.lastActivity >= kIdleMs) {
      releaseSession();
    }
    sockaddr_in peer{};
    socklen_t addrSize = sizeof(peer);
    const int length = recvfrom(socketFd, packet, sizeof(packet), 0, reinterpret_cast<sockaddr*>(&peer), &addrSize);
    if (length > 0) receivePacket(length, peer);
  }
}
}

bool reserveImageUpload() { return !reserved.exchange(true); }
void releaseImageUpload() { reserved.store(false); }

bool startUdpUpload() {
  // Reserve external RAM once and reuse it across transfers. The UDP task's
  // socket, packet storage, and bitmap do not allocate per datagram.
  pixels = static_cast<uint8_t*>(heap_caps_malloc(kMaxJpegBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!pixels) return false;
  socketFd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (socketFd >= 0) {
    const timeval timeout = {0, 10000};
    const bool timed = setsockopt(socketFd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (timed && bind(socketFd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0 &&
        xTaskCreate(receiveTask, "image-udp", 4096, nullptr, 3, nullptr) == pdPASS) return true;
    close(socketFd);
  }
  free(pixels);
  pixels = nullptr;
  return false;
}

bool takeUdpFrame(UdpFrame& readyFrame) {
  if (handoff.load() != Ready) return false;
  readyFrame = frame;
  handoff.store(Delivering);
  return true;
}

void finishUdpFrame(const String& json) {
  snprintf(deliveryResult, sizeof(deliveryResult), "%s", json.c_str());
  handoff.store(Delivered);
}
