#pragma once

#include <WebServer.h>

bool startWebRtcPrototype(WebServer& server);
String jpegBenchmarkReceipt(const uint8_t* pixels, size_t size, uint32_t receiveUs);
