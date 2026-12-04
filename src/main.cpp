/**
 * ESP32 application entry point and HTTP-to-SPI bridge.
 *
 * The browser does the expensive work: decode, crop, resize, color packing,
 * and JPEG compression. This firmware receives an already packed 320x320 pixel
 * array (RGB565/RGB888) or a 320x320 baseline 4:2:0 JPEG, checks its
 * metadata/length, and passes the bytes unchanged to SpiLink. LittleFS holds
 * only the static website; a submitted photograph exists only in RAM.
 *
 * Timing: the serial log shows how long the upload took to arrive from the
 * browser and how long the FPGA transfer took; the HTTP reply carries the same
 * numbers (receiveMs, fpgaMs, spiMs, displaySpiMs) for the web page.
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
#include "esp_wifi.h"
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
// Upload formats (query parameter format=...).
enum class Format { Raw16, Raw24, Jpeg };
// Largest JPEG accepted: a 320x320 4:2:0 file at quality 100 of random noise
// is ~200 KB; photographs are 20-90 KB.
constexpr size_t kMaxJpegBytes = 320 * 320 * 3;
// One bounded allocation belongs to the current multipart request. For JPEG,
// the file starts kJpegHeader bytes in, so SpiLink can add its stream header
// and padding in place. expectedBytes excludes HTTP boundaries and file
// headers: it is the raw pixel count or the JPEG file size.
uint8_t* uploadPixels = nullptr;
size_t uploadBytes = 0, expectedBytes = 0, uploadOffset = 0;
// Animal IDs follow the receiver: bird=0, cat=1, dog=2, horse=3.
int uploadDepth = 0, uploadAnimal = 0, uploadQuality = 0;
Format uploadFormat = Format::Raw16;
// micros() at the first and last file callback: time to receive from the browser.
uint32_t uploadStartUs = 0, uploadEndUs = 0;
// started distinguishes the first file from an invalid second file in a POST;
// complete becomes true only after the final file chunk has the exact length.
bool uploadComplete = false, uploadStarted = false;
String uploadError;

// Release ownership and reset request bookkeeping. free(nullptr) is allowed,
// making this safe on success, allocation failure, and aborted uploads alike.
// Metadata/error text is left available for the caller's response when needed.
void releaseUpload() {
  free(uploadPixels);
  uploadPixels = nullptr;
  uploadBytes = expectedBytes = uploadOffset = 0;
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

// The FPGA's hardware decoder takes baseline (SOF0) 8-bit JPEGs without
// restart markers; this firmware sends it 320x320 YCbCr 4:2:0 files (what the
// web page's encoder writes). Returns nullptr if the file qualifies, otherwise
// the reason. Only the headers up to SOS are read.
const char* checkJpeg(const uint8_t* d, size_t n) {
  if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return "Not a JPEG file.";
  bool frame = false;
  size_t i = 2;
  while (i + 4 <= n) {
    if (d[i] != 0xFF) return "Corrupt JPEG marker structure.";
    const uint8_t marker = d[i + 1];
    if (marker == 0xFF) { ++i; continue; }                       // fill byte
    const size_t length = (d[i + 2] << 8) | d[i + 3];
    if (length < 2 || i + 2 + length > n) return "Truncated JPEG header.";
    const uint8_t* seg = d + i + 4;
    if (marker == 0xDD && length >= 4 && ((seg[0] << 8) | seg[1]) != 0) return "JPEG restart markers are not supported by the FPGA decoder.";
    if (marker >= 0xC1 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC)
      return "Only baseline JPEG is supported (no progressive or arithmetic coding).";
    if (marker == 0xC0) {
      if (length < 17) return "JPEG frame header is too short.";
      const unsigned height = (seg[1] << 8) | seg[2], width = (seg[3] << 8) | seg[4];
      if (seg[0] != 8 || width != 320 || height != 320) return "The JPEG must be 320x320 with 8-bit samples.";
      if (seg[5] != 3 || seg[7] != 0x22 || seg[10] != 0x11 || seg[13] != 0x11) return "The JPEG must be YCbCr with 4:2:0 chroma subsampling.";
      frame = true;
    }
    if (marker == 0xDA) return frame ? nullptr : "JPEG has no baseline frame header.";
    i += 2 + length;
  }
  return "JPEG has no image data.";
}

// Both HTTP transports use the same bounded upload buffer and image validation.
void allocateUpload(String format, const String& depth, const String& animal,
                    const String& size, const String& quality) {
  if (!format.length()) format = depth == "24" ? "raw24" : depth == "16" ? "raw16" : "";
  // Compare full strings before toInt(): permissive numeric parsing alone
  // could turn an invalid value such as "16junk" into a seemingly valid 16.
  if ((format != "raw16" && format != "raw24" && format != "jpeg") ||
      (animal != "0" && animal != "1" && animal != "2" && animal != "3")) {
    failUpload("Expected format=raw16, raw24 or jpeg, and animal=0..3."); return;
  }
  uploadAnimal = animal.toInt();
  uploadQuality = quality.toInt();   // only logged
  size_t allocation;
  if (format == "jpeg") {
    // The JPEG's length is not fixed, so the page sends it (size=...) to let
    // the buffer be allocated here, before the first byte arrives.
    const long declared = size.toInt();
    if (String(declared) != size || declared < 4 || static_cast<size_t>(declared) > kMaxJpegBytes) {
      failUpload("Expected size=<JPEG bytes> up to 307200 for format=jpeg."); return;
    }
    uploadFormat = Format::Jpeg; uploadDepth = 0;
    expectedBytes = declared;
    uploadOffset = SpiLink::kJpegHeader;
    allocation = SpiLink::kJpegHeader + expectedBytes + SpiLink::kJpegPad;
  } else {
    uploadFormat = format == "raw24" ? Format::Raw24 : Format::Raw16;
    uploadDepth = uploadFormat == Format::Raw24 ? 24 : 16;
    expectedBytes = allocation = 320 * 320 * (uploadDepth / 8);
  }
  // Each pixel occupies 2 bytes (RGB565) or 3 bytes (RGB888). Prefer external
  // PSRAM to keep internal memory available for Wi-Fi and DMA. A sufficiently
  // large internal-heap allocation remains usable if PSRAM is unavailable.
  uploadPixels = static_cast<uint8_t*>(heap_caps_malloc(allocation, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!uploadPixels) uploadPixels = static_cast<uint8_t*>(heap_caps_malloc(allocation, MALLOC_CAP_8BIT));
  if (!uploadPixels) failUpload("Insufficient memory. Enable PSRAM or select JPEG or 16-bit color.");
}

void completeUpload() {
  // A normal end-of-file event is not proof of completeness: the payload
  // must match the raw format size or the declared JPEG size.
  uploadEndUs = micros();
  uploadComplete = uploadPixels && uploadBytes == expectedBytes && !uploadError.length();
  if (!uploadComplete && !uploadError.length()) failUpload("Incomplete image. Expected exactly 320x320 raw pixels, or the declared JPEG size.");
  if (uploadComplete && uploadFormat == Format::Jpeg) {
    const char* problem = checkJpeg(uploadPixels + uploadOffset, uploadBytes);
    if (problem) { uploadComplete = false; failUpload(problem); }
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
    uploadError = "";
    uploadStartUs = micros();
    // format=raw16|raw24|jpeg; pages older than JPEG support send only depth=16|24.
    if (upload.name != "image") { failUpload("Expected an image file field."); return; }
    allocateUpload(server.arg("format"), server.arg("depth"), server.arg("animal"),
                   server.arg("size"), server.arg("quality"));
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    // currentSize is this chunk's size, not the total received so far. Check
    // remaining capacity before memcpy to prevent writing beyond the buffer.
    if (!uploadPixels || uploadError.length()) return;
    if (upload.currentSize > expectedBytes - uploadBytes) { failUpload("Image is larger than declared (320x320 raw pixels, or size=... for JPEG)."); return; }
    memcpy(uploadPixels + uploadOffset + uploadBytes, upload.buf, upload.currentSize);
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
  if (!uploadComplete || uploadError.length()) {
    respondError(400, uploadError.length() ? uploadError : String("Send one complete image file."));
    releaseUpload(); uploadError = ""; return;
  }
  if (!spiReady) { respondError(503, "SPI initialization failed."); releaseUpload(); return; }
  const bool jpeg = uploadFormat == Format::Jpeg;
  const char* name = jpeg ? "JPEG" : uploadDepth == 24 ? "RGB888" : "RGB565";
  // Browser -> ESP32: first to last file callback (after the HTTP headers).
  const uint32_t receiveUs = uploadEndUs - uploadStartUs;
  if (jpeg) Serial.printf("[http] received %u-byte JPEG (q%d) from the browser in %.1f ms (%.2f Mbit/s)\n",
                          static_cast<unsigned>(expectedBytes), uploadQuality, receiveUs / 1000.0,
                          receiveUs ? expectedBytes * 8.0 / receiveUs : 0.0);
  else Serial.printf("[http] received %u bytes %s from the browser in %.1f ms (%.2f Mbit/s)\n",
                     static_cast<unsigned>(expectedBytes), name, receiveUs / 1000.0,
                     receiveUs ? expectedBytes * 8.0 / receiveUs : 0.0);
  // Every format passes through unchanged; image work stays in the browser.
  // A JPEG stream also carries its 8-byte header and padding.
  const size_t spiBytes = jpeg ? SpiLink::kJpegHeader + ((expectedBytes + 3) & ~size_t(3)) : expectedBytes;
  String error;
  SendTiming timing;
  // sendImage/sendJpeg verify capability, perform FIFO-controlled transmission,
  // and compare the FPGA's receipt CRC/count. A successful HTTP upload alone is
  // insufficient for ok=true. The browser waits through this second stage.
  const bool ok = jpeg ? fpgaLink.sendJpeg(uploadPixels, expectedBytes, uploadAnimal, error, &timing)
                       : fpgaLink.sendImage(uploadPixels, uploadDepth, uploadAnimal, error, &timing);
  const uint32_t totalUs = micros() - uploadStartUs;
  releaseUpload();
  Serial.printf("[fpga] %s %s: %.1f ms to the FPGA receipt (SPI %.1f ms%s", name, ok ? "sent" : "FAILED",
                timing.totalUs / 1000.0, timing.spiUs / 1000.0, timing.quad ? ", quad" : "");
  if (timing.displaySpiUs) Serial.printf(", display pass %.1f ms", timing.displaySpiUs / 1000.0);
  Serial.printf("), ESP32 total %.1f ms\n", totalUs / 1000.0);
  // 400 = malformed upload, 503 = unavailable local SPI initialization, and
  // 502 = the downstream FPGA operation failed. Only verified delivery is 200.
  if (ok) {
    char json[320];
    snprintf(json, sizeof json,
             "{\"ok\":true,\"format\":\"%s\",\"spiBytes\":%u,\"spiDepth\":%d,\"crcVerified\":true,"
             "\"receiveMs\":%.1f,\"fpgaMs\":%.1f,\"spiMs\":%.1f,\"displaySpiMs\":%.1f,\"espTotalMs\":%.1f,\"quad\":%s}",
             jpeg ? "jpeg" : uploadDepth == 24 ? "raw24" : "raw16", static_cast<unsigned>(spiBytes), uploadDepth,
             receiveUs / 1000.0, timing.totalUs / 1000.0, timing.spiUs / 1000.0, timing.displaySpiUs / 1000.0,
             totalUs / 1000.0, timing.quad ? "true" : "false");
    server.send(200, "application/json", json);
  } else respondError(502, error);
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
    uploadStartUs = micros();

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

    allocateUpload(format, "", web.header("X-Image-Animal"), String(length),
                   web.header("X-Jpeg-Quality"));
    if (!uploadPixels) return;
    if (expectedBytes != static_cast<size_t>(length)) {
      failUpload("Direct upload length does not match the image format.");
      return;
    }

    WiFiClient client = web.client();
    uint32_t lastByteMs = millis();
    while (uploadBytes < expectedBytes) {
      const int count = client.read(uploadPixels + uploadOffset + uploadBytes, expectedBytes - uploadBytes);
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

void requestWideWifiChannel(wifi_interface_t interface) {
  const esp_err_t result = esp_wifi_set_bandwidth(interface, WIFI_BW_HT40);
  const char* mode = interface == WIFI_IF_STA ? "router" : "hotspot";
  if (result == ESP_OK) {
    Serial.printf("[wifi] HT40 requested in %s mode; channel width depends on the peer.\n", mode);
  } else {
    Serial.printf("[wifi] Could not set HT40 in %s mode: %s\n", mode, esp_err_to_name(result));
  }
}

// Prefer a configured infrastructure network. An empty SSID or a connection
// failure starts a self-contained AP, so no router/internet is needed to use it.
void connectNetwork() {
  WiFi.setHostname(secrets::HOSTNAME);
  if (strlen(secrets::WIFI_SSID)) {
    WiFi.mode(WIFI_STA);
    requestWideWifiChannel(WIFI_IF_STA);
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
  requestWideWifiChannel(WIFI_IF_AP);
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
  // The small status endpoint lets the web UI show reachability without an
  // upload. fpgaReady requires a valid SPI reply and an idle READY status.
  const char* directHeaders[] = {"Content-Type", "Content-Length", "Transfer-Encoding",
                                 "X-Image-Format", "X-Image-Animal", "X-Jpeg-Quality"};
  server.collectHeaders(directHeaders, sizeof(directHeaders) / sizeof(*directHeaders));
  server.addHandler(new DirectUploadHandler());
  server.on("/api/status", HTTP_GET, [] {
    const bool ready = spiReady && fpgaLink.ready();
    // fpgaJpeg: the FPGA app advertises its hardware JPEG decoder (only
    // meaningful when ready). The page then defaults to JPEG uploads.
    const bool jpeg = ready && (fpgaLink.userStatus() & SpiLink::kStatusJpeg);
    server.send(200, "application/json", String("{\"fpgaReady\":") + (ready ? "true" : "false") +
                ",\"fpgaJpeg\":" + (jpeg ? "true" : "false") +
                ",\"width\":320,\"height\":320,\"directUpload\":true,\"uploadDepths\":[16,24],\"uploadFormats\":[\"jpeg\",\"raw16\",\"raw24\"]}");
  });
  server.on("/api/image", HTTP_POST, finishUpload, receiveUpload);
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
  static uint32_t lastPoll = 0;
  // The ESP32 is the SPI master: even FPGA replies require us to supply clocks.
  // Drain late CLASS messages here after the IMAGE receipt/HTTP response has
  // finished. ATTN wiring is unnecessary because this polls every 50 ms.
  if (spiReady && millis() - lastPoll > 50) { fpgaLink.drain(); lastPoll = millis(); }
  delay(1);
  // Yield time to Wi-Fi/FreeRTOS between otherwise fast idle loop iterations.
}
