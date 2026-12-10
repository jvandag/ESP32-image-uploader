/**
 * ESP32 application entry point and HTTP-to-SPI bridge.
 *
 * The browser does the expensive work: decode, crop, resize, and color packing.
 * This firmware receives an already packed 320x320 pixel array, checks its
 * metadata/length, and passes those bytes unchanged to SpiLink. LittleFS holds
 * only the static website; a submitted photograph exists only in RAM.
 *
 * WebServer handles one request synchronously. Upload callbacks, the final
 * route handler, and idle SPI polling therefore share state without threads or
 * locks. Introducing an asynchronous web server would require revisiting that
 * assumption and giving each request its own upload buffer/state.
 */
#include <Arduino.h>
#include <ESPmDNS.h>
#include <LittleFS.h>
#include <WebServer.h>
#include <WiFi.h>
#include "esp_heap_caps.h"
#include "CloudCamera.h"
#include "SpiLink.h"

// A private, Git-ignored header can override Wi-Fi defaults. The example header
// provides a working access-point configuration for a clean checkout.
#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "secrets.example.h"
#endif

// HTTP uses port 80 on either the joined network or the ESP32's own access point.
class UploadWebServer : public WebServer {
 public:
  using WebServer::WebServer;

  void handleClient() {
    // WebServer 2.0.17 retains collected header values across requests.
    for (int i = 0; i < _headerKeysCount; ++i) _currentHeaders[i].value = "";
    WebServer::handleClient();
  }
};

UploadWebServer server(80);
SpiLink fpgaLink;
// Keep failures visible through HTTP rather than formatting flash or hanging at
// startup if the filesystem or SPI initialization fails.
bool filesystemReady = false, spiReady = false;
// One bounded pixel allocation belongs to the current multipart request.
// expectedBytes excludes HTTP boundaries and file headers: it is raw pixels.
uint8_t* uploadPixels = nullptr;
size_t uploadBytes = 0, expectedBytes = 0;
// Animal IDs follow the receiver: bird=0, cat=1, dog=2, horse=3.
int uploadDepth = 0, uploadAnimal = 0;
bool uploadJpeg = false;
// HTTP receive timing (micros) reported back to the page.
uint32_t receiveStartedUs = 0, receivedUs = 0;
// started distinguishes the first file from an invalid second file in a POST;
// complete becomes true only after the final file chunk has the exact length.
bool uploadComplete = false, uploadStarted = false;
String uploadError;
// LCD drawing time of the last local photo upload: the page polls
// /api/lcd-timing?id=localDisplayId until the FPGA reports it for image
// localDisplayIndex.
uint32_t localDisplayId;
uint8_t localDisplayIndex;
bool localDisplayPending;

// Release ownership and reset request bookkeeping. free(nullptr) is allowed,
// making this safe on success, allocation failure, and aborted uploads alike.
// Metadata/error text is left available for the caller's response when needed.
void releaseUpload() {
  free(uploadPixels);
  uploadPixels = nullptr;
  uploadBytes = expectedBytes = 0;
  uploadStarted = uploadComplete = false;
}

// Record the first-stage failure and stop storing incoming bytes. WebServer may
// still deliver callbacks for the rest of the multipart body; they are ignored
// once this buffer is null. No pixels are sent to SPI in this callback.
void failUpload(const char* error) {
  uploadError = error;
  free(uploadPixels);
  uploadPixels = nullptr;
}

// Allocate the receive buffer for the announced payload size.
void allocatePayload() {
  // Each pixel occupies 2 bytes (RGB565) or 3 bytes (RGB888). Prefer external
  // PSRAM to keep internal memory available for Wi-Fi and DMA. A sufficiently
  // large internal-heap allocation remains usable if PSRAM is unavailable.
  uploadPixels = static_cast<uint8_t*>(heap_caps_malloc(expectedBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!uploadPixels) uploadPixels = static_cast<uint8_t*>(heap_caps_malloc(expectedBytes, MALLOC_CAP_8BIT));
  if (!uploadPixels) failUpload("Insufficient memory. Enable PSRAM or select 16-bit color.");
}

// The last file chunk arrived: check the exact length and, for JPEG, the
// SOI (FF D8) and EOI (FF D9) markers.
void completeUpload() {
  receivedUs = micros();
  uploadComplete = uploadPixels && uploadBytes == expectedBytes && !uploadError.length();
  if (!uploadComplete && !uploadError.length()) failUpload("Incomplete image payload.");
  if (uploadComplete && uploadJpeg &&
      (uploadPixels[0] != 0xff || uploadPixels[1] != 0xd8 ||
       uploadPixels[uploadBytes - 2] != 0xff || uploadPixels[uploadBytes - 1] != 0xd9)) {
    uploadComplete = false;
    failUpload("Invalid JPEG markers.");
  }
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
    const String depth = server.arg("depth"), animal = server.arg("animal");
    const String format = server.arg("format");
    const String mode = server.arg("mode");
    const bool video = mode == "video";
    uploadJpeg = format == "jpeg";
    // Compare full strings before toInt(): permissive numeric parsing alone
    // could turn an invalid value such as "16junk" into a seemingly valid 16.
    const bool photo = mode.isEmpty() && (animal == "0" || animal == "1" || animal == "2" || animal == "3") &&
                       (uploadJpeg || (format.isEmpty() && (depth == "16" || depth == "24")));
    const bool videoFormat = (uploadJpeg && depth.isEmpty()) || (depth == "16" && format.isEmpty());
    if (!(photo || (video && videoFormat && animal.isEmpty())) || upload.name != "image") {
      failUpload("Send a photo with animal=0..3 or a JPEG or RGB565 frame with mode=video."); return;
    }
    uploadDepth = depth.toInt(); uploadAnimal = video ? SpiLink::kVideoLabel : animal.toInt();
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
    allocatePayload();
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    // currentSize is this chunk's size, not the total received so far. Check
    // remaining capacity before memcpy to prevent writing beyond the buffer.
    if (!uploadPixels || uploadError.length()) return;
    if (upload.currentSize > expectedBytes - uploadBytes) { failUpload("Image exceeds the declared byte count."); return; }
    memcpy(uploadPixels + uploadBytes, upload.buf, upload.currentSize);
    uploadBytes += upload.currentSize;
  } else if (upload.status == UPLOAD_FILE_END) {
    completeUpload();
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    // A disconnected phone must not leave a large allocation behind.
    failUpload("Upload aborted.");
    releaseUpload();
  }
}

// Centralize the JSON error shape used by the browser's onload handler.
void respondError(int code, const String& error) {
  // Fixed application messages only, containing no user-supplied text.
  server.send(code, "application/json", "{\"ok\":false,\"error\":\"" + error + "\"}");
}

// Invoked after WebServer finishes parsing the POST body. Keeping SPI here,
// after validation, prevents an interrupted HTTP request from starting a
// partially filled FPGA image. This route blocks until receipt or timeout.
void finishUpload() {
  if (cloudCameraBusy()) {
    respondError(409, "The ESP32 is in use by a hosted video session.");
    releaseUpload(); uploadError = ""; return;
  }
  if (!uploadComplete || uploadError.length()) {
    respondError(400, uploadError.length() ? uploadError : String("Send one complete image file."));
    releaseUpload(); uploadError = ""; return;
  }
  localDisplayPending = false;
  // Both upload formats pass through unchanged; image work stays in the browser.
  const size_t spiBytes = expectedBytes;
  const bool video = uploadAnimal == SpiLink::kVideoLabel;
  String error;
  // sendImage verifies capability, performs FIFO-controlled transmission, and
  // compares the FPGA's receipt CRC/count. A successful HTTP upload alone is
  // insufficient for ok=true. The browser waits through this second stage.
  const uint32_t spiStartUs = micros();
  uint32_t payloadUs = 0;
  const bool ok = spiReady && (uploadJpeg
      ? fpgaLink.sendJpeg(uploadPixels, spiBytes, uploadAnimal, error, payloadUs)
      : fpgaLink.sendImage(uploadPixels, spiBytes, uploadDepth, uploadAnimal, error, payloadUs));
  const uint32_t finishedUs = micros();
  const double rxMs = (receivedUs - receiveStartedUs) / 1000.0;
  const double spiMs = (finishedUs - spiStartUs) / 1000.0;
  const double payloadMs = payloadUs / 1000.0;
  const double totalMs = (finishedUs - receiveStartedUs) / 1000.0;
  Serial.printf("[upload] %s %u B %s, HTTP receive %.3f ms, SPI payload %.3f ms, "
                "SPI delivery (through FPGA reply) %.3f ms, total %.3f ms\n",
                uploadJpeg ? "JPEG" : uploadDepth == 16 ? "RGB565" : "RGB888",
                static_cast<unsigned>(spiBytes), ok ? "verified" : "failed",
                rxMs, payloadMs, spiMs, totalMs);
  releaseUpload();
  String timing = String(",\"httpReceiveMs\":") + String(rxMs, 3) + ",\"deviceResponseMs\":" +
    String((finishedUs - receivedUs) / 1000.0, 3) + ",\"spiDeliveryMs\":" + String(spiMs, 3) + ",\"espTotalMs\":" + String(totalMs, 3);
  if (ok || payloadUs) timing += String(",\"spiPayloadMs\":") + String(payloadMs, 3);
  // 400 = malformed upload, 503 = unavailable local SPI initialization, and
  // 502 = the downstream FPGA operation failed. Only verified delivery is 200.
  if (ok) {
    String response = String("{\"ok\":true,\"spiBytes\":") + spiBytes + ",\"crcVerified\":true";
    const char* classification = fpgaLink.classification();
    if (classification) response += String(",\"classification\":\"") + classification + "\"";
    else response += ",\"classification\":null";
    if (video) response += String(",\"videoDisplayed\":") + fpgaLink.displayedVideoCount();
    if (!uploadJpeg) response += String(",\"spiDepth\":") + uploadDepth;
    if (fpgaLink.processingMs10() != UINT32_MAX) response += String(",\"fpgaProcessingMs\":") + String(fpgaLink.processingMs10() / 10.0, 1);
    if (fpgaLink.classificationMs10() != UINT32_MAX) {
      response += String(",\"fpgaClassificationMs\":") + String(fpgaLink.classificationMs10() / 10.0, 1);
      if (!video && classification) {
        localDisplayIndex = fpgaLink.imageIndex();
        localDisplayPending = true;
        response += String(",\"displayId\":") + ++localDisplayId;
      }
    }
    server.send(200, "application/json", response + timing + "}");
  } else {
    if (!spiReady) error = "SPI initialization failed.";
    else if (fpgaLink.videoFailure() == SpiLink::VideoFailure::JpegUnsupported) timing += ",\"code\":\"jpeg-video-unsupported\"";
    error.replace("\\", "\\\\"); error.replace("\"", "\\\"");
    server.send(spiReady ? 502 : 503, "application/json", "{\"ok\":false,\"error\":\"" + error + "\"" + timing + "}");
  }
}

// WebServer 2.0.17's raw callbacks run before URL arguments are parsed.
// Direct POST metadata therefore lives in headers. Read exactly Content-Length
// into PSRAM, since the library's raw loop otherwise asks for a full chunk
// even at the end of the body and can wait for a socket timeout.
class DirectUploadHandler : public RequestHandler {
 public:
  bool canHandle(HTTPMethod method, String uri) override {
    return method == HTTP_POST && uri == "/api/image/direct";
  }

  bool canRaw(String uri) override { return uri == "/api/image/direct"; }

  void raw(WebServer& web, String, HTTPRaw& body) override {
    if (body.status != RAW_START) return;
    releaseUpload();
    uploadStarted = true;
    uploadError = "";
    receiveStartedUs = micros();

    const int length = web.clientContentLength();
    // Mark the body handled so WebServer leaves its raw read loop. On invalid
    // requests the ordinary error response closes the connection.
    body.totalSize = static_cast<size_t>(length);
    const String format = web.header("X-Image-Format");
    const String type = web.header("Content-Type");
    if (length <= 0 || web.header("Content-Length") != String(length) ||
        web.header("Transfer-Encoding").length() ||
        (format == "jpeg" ? type != "image/jpeg" : type != "application/octet-stream")) {
      failUpload("Invalid direct upload length or content type.");
      return;
    }

    const String animal = web.header("X-Image-Animal");
    if ((format != "jpeg" && format != "raw16" && format != "raw24") ||
        (animal != "0" && animal != "1" && animal != "2" && animal != "3")) {
      failUpload("Expected X-Image-Format jpeg, raw16 or raw24 and X-Image-Animal 0..3.");
      return;
    }
    uploadAnimal = animal.toInt();
    uploadJpeg = format == "jpeg";
    uploadDepth = uploadJpeg ? 0 : format == "raw16" ? 16 : 24;
    expectedBytes = uploadJpeg ? length : 320U * 320U * (uploadDepth / 8U);
    if (expectedBytes != static_cast<size_t>(length) ||
        (uploadJpeg && (length < 4 || static_cast<size_t>(length) > kMaxJpegBytes))) {
      failUpload("Direct upload length does not match the image format.");
      return;
    }
    allocatePayload();
    if (!uploadPixels) return;

    WiFiClient client = web.client();
    uint32_t lastByteMs = millis();
    while (uploadBytes < expectedBytes) {
      const int count = client.read(uploadPixels + uploadBytes, expectedBytes - uploadBytes);
      if (count > 0) {
        uploadBytes += static_cast<size_t>(count);
        lastByteMs = millis();
      } else if (!client.connected() || millis() - lastByteMs >= HTTP_MAX_POST_WAIT) {
        failUpload("Direct upload ended before the complete image arrived.");
        return;
      } else {
        delay(1);
      }
    }
    completeUpload();
  }

  bool handle(WebServer&, HTTPMethod, String) override {
    finishUpload();
    return true;
  }
};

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
#if ARDUINO_USB_CDC_ON_BOOT
  // USB console: never wait for a host that is not reading. 1 ms, not 0: in
  // Arduino 2.0.17 HWCDC::write() a timeout of 0 wraps its retry counter, so
  // with no reader each print blocked until one appeared (this stalled the
  // cloud video). With 1 ms the port is marked disconnected after one try.
  Serial.setTxTimeoutMs(1);
#endif
  filesystemReady = LittleFS.begin(false);
  // false above forbids automatic formatting if mounting fails. The remedy is
  // to upload the website filesystem image, not erase it silently at runtime.
  spiReady = fpgaLink.begin();
  Serial.printf("PSRAM: %u bytes; SPI initialized: %s\n", ESP.getPsramSize(), spiReady ? "yes" : "no");
  connectNetwork();
  startCloudCamera();
  // The small status endpoint lets the web UI show reachability without an
  // upload. fpgaReady requires a valid SPI reply and an idle READY status.
  server.on("/api/status", HTTP_GET, [] {
    const bool ready = spiReady && fpgaLink.ready();
    const int displayed = ready ? fpgaLink.displayedVideoCount() : -1;
    server.send(200, "application/json", String("{\"fpgaReady\":") + (ready ? "true" : "false") + ",\"width\":320,\"height\":320,\"uploadDepths\":[16,24],\"jpegUpload\":true,\"directUpload\":true,\"videoDisplayed\":" + displayed + "}");
  });
  const char* directHeaders[] = {"Content-Type", "Content-Length", "Transfer-Encoding",
                                 "X-Image-Format", "X-Image-Animal"};
  server.collectHeaders(directHeaders, sizeof(directHeaders) / sizeof(*directHeaders));
  server.addHandler(new DirectUploadHandler());
  server.on("/api/image", HTTP_POST, finishUpload, receiveUpload);
  server.on("/api/lcd-timing", HTTP_GET, [] {
    if (!localDisplayPending || server.arg("id") != String(localDisplayId) || localDisplayIndex != fpgaLink.imageIndex()) {
      server.send(404, "application/json", "{}");
      return;
    }
    if (fpgaLink.lcdMs10() == UINT32_MAX) server.send(202, "application/json", "{}");
    else server.send(200, "application/json", String("{\"lcdMs\":") + String(fpgaLink.lcdMs10() / 10.0, 1) + "}");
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

#ifdef FPGA_READ_BENCH
#include "esp_log.h"
// Test build only (env esp32s3_readbench): every 4 s, read five 320x320 RGB565
// frames' worth of test bytes from the FPGA and log the throughput (ESP_LOGE
// reaches the USB console; Serial goes to UART0).
static void readBench() {
  static uint8_t* buffer = static_cast<uint8_t*>(ps_malloc(320 * 320 * 2));
  static uint32_t lastRun = 0;
  if (!buffer || !spiReady || millis() - lastRun < 4000) return;
  lastRun = millis();
  for (int pass = 0; pass < 5; ++pass) {
    uint32_t us = 0, reads = 0, bad = 0;
    const size_t bytes = 320 * 320 * 2;
    const bool ok = fpgaLink.readBench(buffer, bytes, us, reads, bad);
    ESP_LOGE("readbench", "%s: %u bytes in %.1f ms = %.0f KB/s (%.1f frames/s), %u READs (avg %.0f B), %u bad bytes",
             ok ? "ok" : "FAILED", static_cast<unsigned>(bytes), us / 1000.0, us ? bytes * 1000.0 / us : 0.0,
             us ? 1e6 / us : 0.0, static_cast<unsigned>(reads), reads ? static_cast<double>(bytes) / reads : 0.0,
             static_cast<unsigned>(bad));
  }
}
#endif

// Arduino main loop: HTTP requests, the cloud relay, and FPGA status polls.
void loop() {
#ifdef FPGA_READ_BENCH
  readBench();
#endif
  // Services HTTP clients and runs all upload/route callbacks on this thread.
  server.handleClient();
  // WebServer parses the whole request synchronously. Any buffer left here
  // belongs to a malformed/abandoned request whose final handler did not run.
  if (uploadStarted) { releaseUpload(); uploadError = ""; }
  serviceCloudCamera(fpgaLink, spiReady);
  static uint32_t lastPoll = 0;
  // The ESP32 is the SPI master: even FPGA replies require us to supply clocks.
  // Drain late replies here after the IMAGE receipt/HTTP response has
  // finished. ATTN wiring is unnecessary because this polls every 50 ms.
  if (spiReady && millis() - lastPoll > 50) { fpgaLink.drain(); lastPoll = millis(); }
  delay(1);
  // Yield time to Wi-Fi/FreeRTOS between otherwise fast idle loop iterations.
}
