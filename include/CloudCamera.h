#pragma once

// Cloud camera: the ESP32's WebSocket connection to the Cloudflare relay
// (cloud/worker.js).  Browser frames received from the relay are handed to
// the FPGA over the SPI link, receipts go back, and (protocol 5) the FPGA
// camera's JPEG stream is forwarded to viewers.  Compiled to empty stubs
// unless ESP32_CLOUD_CAMERA_ENABLED is set in secrets.h.

class SpiLink;

// Once at boot: check the configuration (wss URL, device token, root CA),
// start NTP for TLS, and allocate the PSRAM frame buffers.
void startCloudCamera();
// From the Arduino loop: (re)connect to the relay, and when spiReady send
// any received frame to the FPGA and queue its receipt.
void serviceCloudCamera(SpiLink& link, bool spiReady);
// True while a browser holds the camera lease or a frame waits for the FPGA
// (local web uploads are then refused).
bool cloudCameraBusy();
