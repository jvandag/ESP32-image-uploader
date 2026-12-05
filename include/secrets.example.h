#pragma once
// Firmware uses this file when include/secrets.h does not exist. A secrets.h
// copy can hold local settings without tracking them in Git. Keep configuration
// values here unchanged when only documenting or reviewing this header.

// Uncomment in secrets.h after configuring Wi-Fi and the Cloudflare settings.
// #define ESP32_CLOUD_CAMERA_ENABLED 1

namespace secrets {
// Station credentials: try joining this router for up to 15 seconds. An empty
// SSID skips that attempt; a failed attempt falls back to the AP configured below.
constexpr char WIFI_SSID[] = "FBI Surveillance Van";
constexpr char WIFI_PASSWORD[] = "704freecandy!";
constexpr char HOSTNAME[] = "animal-uploader";
// HOSTNAME above identifies the device on the LAN and in its .local mDNS name.
// AP settings below create the fallback network. Its password must contain at
// least eight characters; clients can use the website without internet access.
constexpr char AP_SSID[] = "ESP32-Animal-Uploader";
constexpr char AP_PASSWORD[] = "animal320";


#define ESP32_CLOUD_CAMERA_ENABLED 1

// Cloudflare Worker connection. Use the DEVICE_TOKEN secret and the PEM root
// CA that validates the certificate served at CLOUD_URL.
constexpr char CLOUD_URL[] = "wss://camera.example.com/api/device";
constexpr char CLOUD_DEVICE_TOKEN[] = "";
constexpr char CLOUD_ROOT_CA[] = "";
}
