#pragma once
// Minimal host-only substitute for the subset of Arduino used by SpiLink.cpp.
// The native test compiler puts test/host before the real include directories;
// production PlatformIO builds never include this header.
#include <cstdint>
#include <cstdio>
#include <string>
#include <cstddef>

// Wrap std::string in the Arduino operations the driver needs. contains() is
// an extra test helper for checking error messages. This is not a full Arduino
// compatibility layer and should not be used to compile unrelated firmware.
class String {
 public:
  String() = default;
  String(const char* text) : text_(text) {}
  size_t length() const { return text_.length(); }
  const char* c_str() const { return text_.c_str(); }
  String& operator+=(char c) { text_ += c; return *this; }
  bool endsWith(const char* suffix) const {
    const std::string ending(suffix);
    return text_.size() >= ending.size() &&
           text_.compare(text_.size() - ending.size(), ending.size(), ending) == 0;
  }
  friend String operator+(String left, const String& right) {
    left.text_ += right.text_;
    return left;
  }
  bool contains(const char* text) const { return text_.find(text) != std::string::npos; }
 private:
  std::string text_;
};
// Suppress serial output in the fake peer tests; IMAGE parsing is still real.
struct FakeSerial {
  void println(const String&) {}
  void printf(const char*, ...) {}
};
extern FakeSerial Serial;
// Defined in spi_link_test.cpp as a deterministic clock. No test waits for
// real seconds to exercise timeout paths; delay/yield advance fakeTime instead.
uint32_t millis();
uint32_t micros();
void delay(uint32_t milliseconds);
void yield();
