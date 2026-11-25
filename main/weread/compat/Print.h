#pragma once

// Minimal Arduino-compatible Print interface.
// Only the surface actually used by the ported CrossMux code is provided:
// HalFile streams BMP bytes and WeRead uses write(uint8_t) / write(buf, len).

#include <cstddef>
#include <cstdint>
#include <cstring>

class Print {
 public:
  virtual ~Print() = default;
  virtual size_t write(uint8_t b) = 0;
  virtual size_t write(const uint8_t* buffer, size_t size) {
    size_t n = 0;
    while (size--) {
      if (write(*buffer++) == 0) break;
      ++n;
    }
    return n;
  }
  size_t write(const char* text) {
    return text ? write(reinterpret_cast<const uint8_t*>(text), strlen(text)) : 0;
  }
  // Arduino-style typed helpers (little-endian, used by BMP writers upstream).
  size_t print(const char* text) { return write(text); }
  size_t println(const char* text) {
    const size_t n = write(text);
    return n + write(reinterpret_cast<const uint8_t*>("\r\n"), 2);
  }
};
