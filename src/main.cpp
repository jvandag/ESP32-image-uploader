/**
 * ESP32 application entry point and Wi-Fi-to-SPI bridge.
 *
 * The browser does the expensive work: decode, crop, resize, and color packing.
 * This firmware receives an already packed 320x320 pixel array, checks its
 * metadata/length, and passes those bytes unchanged to SpiLink. LittleFS holds
 * only the static website; a submitted photograph exists only in RAM.
 *
 * The Arduino loop owns HTTP and SPI. A separate task reassembles UDP frames
 * and hands them to the loop for delivery. The two receive paths share a
 * single image reservation.
 */
#include <Arduino.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <WebServer.h>
#include <WiFi.h>
#include "esp_heap_caps.h"
#include "SpiLink.h"
#include "UdpUpload.h"
#if UPLOADER_WEBRTC
#include "WebRtcPrototype.h"
#endif

// A private, Git-ignored header can override Wi-Fi defaults. The example header
// provides a working access-point configuration for a clean checkout.
#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "secrets.example.h"
#endif

// HTTP uses port 80 on either the joined network or the ESP32's own access point.
WebServer server(80);
SpiLink fpgaLink;
// Keep failures visible through HTTP rather than formatting flash or hanging at
// startup if the filesystem or SPI initialization fails.
bool filesystemReady = false, spiReady = false;
bool udpReady = false, httpReserved = false;
bool webRtcReady = false;
IPAddress companionAddress;
uint16_t companionPort = 0;
uint32_t companionLastSeen = 0;
constexpr uint32_t kCompanionLeaseMs = 15000;
// One bounded pixel allocation belongs to the current multipart request.
// expectedBytes excludes HTTP boundaries and file headers: it is raw pixels.
uint8_t* uploadPixels = nullptr;
size_t uploadBytes = 0, expectedBytes = 0;
// Animal IDs follow the receiver: bird=0, cat=1, dog=2, horse=3.
int uploadDepth = 0, uploadAnimal = 0;
bool uploadJpeg = false;
uint32_t receiveStartedUs = 0, receivedUs = 0;
// started distinguishes the first file from an invalid second file in a POST;
// complete becomes true only after the final file chunk has the exact length.
bool uploadComplete = false, uploadStarted = false;
String uploadError;
int uploadErrorStatus = 400;

// Release ownership and reset request bookkeeping. free(nullptr) is allowed,
// making this safe on success, allocation failure, and aborted uploads alike.
// Metadata/error text is left available for the caller's response when needed.
void releaseUpload() {
  free(uploadPixels);
  uploadPixels = nullptr;
  uploadBytes = expectedBytes = 0;
  uploadStarted = uploadComplete = false;
  if (httpReserved) {
    httpReserved = false;
    releaseImageUpload();
  }
}

// Record the first-stage failure and stop storing incoming bytes. WebServer may
// still deliver callbacks for the rest of the multipart body; they are ignored
// once this buffer is null. No pixels are sent to SPI in this callback.
void failUpload(const char* error) {
  uploadError = error;
  free(uploadPixels);
  uploadPixels = nullptr;
}

// Buffer in PSRAM where available; never write uploaded photos to flash.
// WebServer calls this repeatedly with START, WRITE, END, or ABORTED events.
// Query parameters are parsed before START, so the exact buffer size is known
// before any file bytes arrive. The only accepted form file field is "image".
void receiveUpload() {
  HTTPUpload& upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    // A second file would otherwise overwrite metadata for the first one.
    if (uploadStarted) { failUpload("Send exactly one image file."); return; }
    releaseUpload();
    uploadStarted = true;
    receiveStartedUs = micros();
    uploadError = "";
    uploadErrorStatus = 400;
    httpReserved = reserveImageUpload();
    if (!httpReserved) {
      uploadErrorStatus = 409;
      failUpload("Another image upload is in progress.");
      return;
    }
    const String depth = server.arg("depth"), animal = server.arg("animal");
    const String format = server.arg("format");
    uploadJpeg = format == "jpeg";
    // Compare full strings before toInt(): permissive numeric parsing alone
    // could turn an invalid value such as "16junk" into a seemingly valid 16.
    if ((!uploadJpeg && (format.length() || (depth != "16" && depth != "24"))) ||
        (animal != "0" && animal != "1" && animal != "2" && animal != "3") || upload.name != "image") {
      failUpload("Expected a JPEG or raw image with animal=0..3 and an image file field."); return;
    }
    uploadDepth = depth.toInt(); uploadAnimal = animal.toInt();
    if (uploadJpeg) {
      const String length = server.arg("bytes");
      const long bytes = length.toInt();
      if (bytes < 4 || bytes > kMaxJpegBytes || length != String(bytes)) {
        failUpload("Invalid JPEG byte count.");
        return;
      }
      expectedBytes = bytes;
    } else {
      expectedBytes = 320 * 320 * (uploadDepth / 8);
    }
    // Each pixel occupies 2 bytes (RGB565) or 3 bytes (RGB888). Prefer external
    // PSRAM to keep internal memory available for Wi-Fi and DMA. A sufficiently
    // large internal-heap allocation remains usable if PSRAM is unavailable.
    uploadPixels = static_cast<uint8_t*>(heap_caps_malloc(expectedBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (!uploadPixels) uploadPixels = static_cast<uint8_t*>(heap_caps_malloc(expectedBytes, MALLOC_CAP_8BIT));
    if (!uploadPixels) failUpload("Insufficient memory. Enable PSRAM or select 16-bit color.");
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    // currentSize is this chunk's size, not the total received so far. Check
    // remaining capacity before memcpy to prevent writing beyond the buffer.
    if (!uploadPixels || uploadError.length()) return;
    if (upload.currentSize > expectedBytes - uploadBytes) { failUpload("Image exceeds the declared byte count."); return; }
    memcpy(uploadPixels + uploadBytes, upload.buf, upload.currentSize);
    uploadBytes += upload.currentSize;
  } else if (upload.status == UPLOAD_FILE_END) {
    receivedUs = micros();
    uploadComplete = uploadPixels && uploadBytes == expectedBytes && !uploadError.length();
    if (!uploadComplete && !uploadError.length()) failUpload("Incomplete image payload.");
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    // A disconnected phone must not leave a large allocation behind.
    failUpload("Upload aborted.");
    releaseUpload();
  }
}

// Centralize the JSON error shape used by the browser's onload handler.
String errorJson(const String& error) {
  // Fixed application messages only, containing no user-supplied text.
  return "{\"ok\":false,\"error\":\"" + error + "\"}";
}

void addCompanionCors() {
  const String origin = server.header("Origin");
  if (origin.startsWith("http://127.0.0.1:") || origin.startsWith("http://localhost:")) {
    server.sendHeader("Access-Control-Allow-Origin", origin);
    server.sendHeader("Vary", "Origin");
  }
}

String deliverImage(const uint8_t* pixels, size_t spiBytes, bool jpeg, int depth, int animal,
                    uint32_t receiveStart, uint32_t receiveEnd, const char* transport, int& status) {
  if (jpeg && (spiBytes < 4 || pixels[0] != 0xff || pixels[1] != 0xd8 ||
               pixels[spiBytes - 2] != 0xff || pixels[spiBytes - 1] != 0xd9)) {
    status = 400;
    return errorJson("Invalid JPEG markers.");
  }
  if (!spiReady) {
    status = 503;
    return errorJson("SPI initialization failed.");
  }
  // Image bytes pass through unchanged; image work stays in the browser.
  String error;
  // sendImage verifies capability, performs FIFO-controlled transmission, and
  // compares the FPGA's receipt CRC/count. A successful Wi-Fi upload alone is
  // insufficient for ok=true. The browser waits through this second stage.
  const uint32_t spiStartUs = micros();
  uint32_t payloadUs = 0;
  const bool ok = jpeg
      ? fpgaLink.sendJpeg(pixels, spiBytes, animal, error, payloadUs)
      : fpgaLink.sendImage(pixels, spiBytes, depth, animal, error, payloadUs);
  const uint32_t finishedUs = micros();
  const double rxMs = (receiveEnd - receiveStart) / 1000.0;
  const double spiMs = (finishedUs - spiStartUs) / 1000.0;
  const double payloadMs = payloadUs / 1000.0;
  const double totalMs = (finishedUs - receiveStart) / 1000.0;
  Serial.printf("[upload] %s %u B %s, %s receive %.3f ms, SPI payload %.3f ms, "
                "SPI delivery (through FPGA reply) %.3f ms, total %.3f ms\n",
                jpeg ? "JPEG" : depth == 16 ? "RGB565" : "RGB888",
                static_cast<unsigned>(spiBytes), ok ? "verified" : "failed",
                transport, rxMs, payloadMs, spiMs, totalMs);
  // 400 = malformed upload, 503 = unavailable local SPI initialization, and
  // 502 = the downstream FPGA operation failed. Only verified delivery is 200.
  if (ok) {
    status = 200;
    String response = String("{\"ok\":true,\"spiBytes\":") + spiBytes + ",\"crcVerified\":true";
    if (!jpeg) response += String(",\"spiDepth\":") + depth;
    response += String(transport[0] == 'U' ? ",\"udpReceiveMs\":" : ",\"httpReceiveMs\":") + String(rxMs, 3)
                + ",\"spiPayloadMs\":" + String(payloadMs, 3)
                + ",\"spiDeliveryMs\":" + String(spiMs, 3) + ",\"espTotalMs\":" + String(totalMs, 3) + "}";
    return response;
  }
  status = 502;
  return errorJson(error);
}

// This runs on the same thread as UDP delivery and idle SPI polling.
void finishUpload() {
  addCompanionCors();
  int status = uploadStarted ? uploadErrorStatus : 400;
  String response;
  if (uploadComplete && !uploadError.length()) {
    response = deliverImage(uploadPixels, expectedBytes, uploadJpeg, uploadDepth, uploadAnimal,
                            receiveStartedUs, receivedUs, "HTTP", status);
  } else {
    response = errorJson(uploadError.length() ? uploadError : String("Send one complete image file."));
  }
  releaseUpload();
  uploadError = "";
  server.send(status, "application/json", response);
}

// Prefer a configured infrastructure network. An empty SSID or a connection
// failure starts a self-contained AP, so no router/internet is needed to use it.
void connectNetwork() {
  WiFi.setHostname(secrets::HOSTNAME);
  if (strlen(secrets::WIFI_SSID)) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(secrets::WIFI_SSID, secrets::WIFI_PASSWORD);
    const uint32_t start = millis();
    // Unsigned subtraction remains valid across millis() wraparound for this
    // short interval. Bound connection time rather than waiting indefinitely.
    while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) delay(250);
    if (WiFi.status() == WL_CONNECTED) {
      MDNS.begin(secrets::HOSTNAME);
      // mDNS is a convenience; the serial log always includes the actual IP.
      Serial.printf("Open http://%s or http://%s.local\n", WiFi.localIP().toString().c_str(), secrets::HOSTNAME);
      return;
    }
  }
  WiFi.mode(WIFI_AP);
  WiFi.softAP(secrets::AP_SSID, secrets::AP_PASSWORD);
  // Advertise the hostname on the AP too. Not every client resolves .local
  // names on an AP without internet, so the IP stays the reliable address.
  MDNS.begin(secrets::HOSTNAME);
  Serial.printf("Join %s, then open http://%s or http://%s.local\n", secrets::AP_SSID,
                WiFi.softAPIP().toString().c_str(), secrets::HOSTNAME);
}

// Arduino runs setup once after reset, then repeatedly calls loop below.
void setup() {
  Serial.begin(115200);
  filesystemReady = LittleFS.begin(false);
  // false above forbids automatic formatting if mounting fails. The remedy is
  // to upload the website filesystem image, not erase it silently at runtime.
  spiReady = fpgaLink.begin();
  Serial.printf("PSRAM: %u bytes; SPI initialized: %s\n", ESP.getPsramSize(), spiReady ? "yes" : "no");
  connectNetwork();
  udpReady = startUdpUpload();
  Serial.printf("UDP image receiver: %s\n", udpReady ? "port 42032" : "unavailable");
  const char* headers[] = {"Origin", "X-Uploader-Companion"};
  server.collectHeaders(headers, sizeof(headers) / sizeof(headers[0]));
#if UPLOADER_WEBRTC
  webRtcReady = startWebRtcPrototype(server);
  if (webRtcReady) {
    server.on("/api/webrtc/http", HTTP_POST, [] {
      int status = uploadStarted ? uploadErrorStatus : 400;
      String result;
      if (uploadComplete && uploadJpeg) {
        result = jpegBenchmarkReceipt(uploadPixels, uploadBytes, receivedUs - receiveStartedUs);
        status = result.startsWith("{\"ok\":true") ? 200 : 400;
      } else {
        result = errorJson(uploadError.length() ? uploadError : "Send one complete JPEG for the comparison.");
      }
      releaseUpload();
      uploadError = "";
      server.send(status, "application/json", result);
    }, receiveUpload);
  } else {
    Serial.println("WebRTC prototype could not start.");
  }
#endif
  // The small status endpoint lets the web UI show reachability without an
  // upload. fpgaReady requires a valid SPI reply and an idle READY status.
  server.on("/api/status", HTTP_GET, [] {
    const bool ready = spiReady && fpgaLink.ready();
    server.send(200, "application/json", String("{\"fpgaReady\":") + (ready ? "true" : "false") +
      ",\"width\":320,\"height\":320,\"uploadDepths\":[16,24],\"jpegUpload\":true,\"udpUpload\":" +
      (udpReady ? "true" : "false") + ",\"webRtcPrototype\":" + (webRtcReady ? "true}" : "false}"));
  });
  server.on("/api/companion", HTTP_GET, [] {
    server.sendHeader("Cache-Control", "no-store");
    if (!companionPort || millis() - companionLastSeen >= kCompanionLeaseMs) {
      server.send(200, "application/json", "{}");
      return;
    }
    server.send(200, "application/json", String("{\"companionOrigin\":\"http://") +
      companionAddress.toString() + ":" + companionPort + "\",\"udpUpload\":" + (udpReady ? "true}" : "false}"));
  });
  server.on("/api/companion", HTTP_POST, [] {
    const String portText = server.header("X-Uploader-Companion");
    const long port = portText.toInt();
    if (port < 1 || port > 65535 || portText != String(port) || server.header("Origin").length()) {
      server.send(400, "application/json", errorJson("Invalid companion registration."));
      return;
    }
    // Advertise the actual connection address, without accepting a URL from
    // the request. The companion renews the registration while it is running.
    companionAddress = server.client().remoteIP();
    companionPort = port;
    companionLastSeen = millis();
    server.send(204);
  });
  server.on("/api/image", HTTP_POST, finishUpload, receiveUpload);
  server.on("/api/image", HTTP_OPTIONS, [] {
    addCompanionCors();
    server.sendHeader("Access-Control-Allow-Methods", "POST, OPTIONS");
    server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
    server.send(204);
  });
  // WebServer's final-handler/upload-callback overload connects the two stages:
  // receiveUpload stores each file chunk; finishUpload forwards a complete file.
  server.on("/", HTTP_GET, [] {
    if (!filesystemReady) { server.send(503, "text/plain", "LittleFS unavailable. Build the web app, then upload the filesystem."); return; }
    File index = LittleFS.open("/index.html", "r");
    if (!index) { server.send(503, "text/plain", "Web app missing. Run npm run build in web, then pio run -t uploadfs."); return; }
    server.streamFile(index, "text/html");
    // Stream from flash without reading the entire page into a RAM String.
    index.close();
  });
  // Vite hashes asset filenames when content changes, making long-lived caching
  // safe for /assets/. The root HTML must still be refreshed after deployment.
  if (filesystemReady) server.serveStatic("/assets/", LittleFS, "/assets/", "max-age=31536000, immutable");
  server.onNotFound([] { server.send(404, "text/plain", "Not found"); });
  server.begin();
}

void loop() {
  // Services HTTP clients and runs all upload/route callbacks on this thread.
  server.handleClient();
  // WebServer parses the whole request synchronously. Any buffer left here
  // belongs to a malformed/abandoned request whose final handler did not run.
  if (uploadStarted) { releaseUpload(); uploadError = ""; }
  UdpFrame datagram;
  if (takeUdpFrame(datagram)) {
    int status;
    finishUdpFrame(deliverImage(datagram.bytes, datagram.size, datagram.format == 1,
                                datagram.format, datagram.animal, datagram.firstPacketUs,
                                datagram.lastPacketUs, "UDP", status));
  }
  static uint32_t lastPoll = 0;
  // The ESP32 is the SPI master: even FPGA replies require us to supply clocks.
  // Drain late CLASS messages here after the IMAGE receipt/HTTP response has
  // finished. ATTN wiring is unnecessary because this polls every 50 ms.
  if (spiReady && millis() - lastPoll > 50) { fpgaLink.drain(); lastPoll = millis(); }
  delay(1);
  // Yield time to Wi-Fi/FreeRTOS between otherwise fast idle loop iterations.
}
