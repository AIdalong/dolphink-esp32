#pragma once

// Arduino MD5Builder shim backed by mbedTLS. toString() emits lowercase hex,
// matching the Arduino-ESP32 implementation the CrossMux core was built on.

#include <mbedtls/md5.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "WString.h"

class MD5Builder {
 public:
  MD5Builder() { mbedtls_md5_init(&ctx_); }
  ~MD5Builder() { mbedtls_md5_free(&ctx_); }
  MD5Builder(const MD5Builder&) = delete;
  MD5Builder& operator=(const MD5Builder&) = delete;

  void begin();
  void add(const uint8_t* data, size_t length);
  void add(const char* data) { add(reinterpret_cast<const uint8_t*>(data), data ? strlen(data) : 0); }
  void calculate();
  void getBytes(uint8_t out[16]) const;
  String toString() const;

 private:
  mbedtls_md5_context ctx_;
  uint8_t digest_[16] = {};
  bool calculated_ = false;
};
