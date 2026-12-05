#pragma once

#include <Arduino.h>

struct UdpFrame {
  const uint8_t* bytes;
  size_t size;
  uint8_t format;
  uint8_t animal;
  uint32_t firstPacketUs;
  uint32_t lastPacketUs;
};

bool startUdpUpload();
bool reserveImageUpload();
void releaseImageUpload();
// Only the Arduino loop may take a frame and publish its SPI result.
bool takeUdpFrame(UdpFrame& frame);
void finishUdpFrame(const String& json);
