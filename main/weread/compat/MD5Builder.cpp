#include "MD5Builder.h"

#include <cstdio>
#include <cstring>

void MD5Builder::begin() {
  calculated_ = false;
  memset(digest_, 0, sizeof(digest_));
  mbedtls_md5_starts(&ctx_);
}

void MD5Builder::add(const uint8_t* data, size_t length) {
  if (!data || length == 0) return;
  mbedtls_md5_update(&ctx_, data, length);
}

void MD5Builder::calculate() {
  if (calculated_) return;
  mbedtls_md5_finish(&ctx_, digest_);
  calculated_ = true;
}

void MD5Builder::getBytes(uint8_t out[16]) const {
  memcpy(out, digest_, 16);
}

String MD5Builder::toString() const {
  char hex[33] = {};
  for (int i = 0; i < 16; ++i) {
    snprintf(hex + i * 2, 3, "%02x", digest_[i]);
  }
  return String(hex);
}
