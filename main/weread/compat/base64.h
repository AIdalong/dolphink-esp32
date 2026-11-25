#pragma once

// Arduino base64 shim backed by mbedTLS. Only base64::encode is used by the
// ported code (ObfuscationUtils).

#include <mbedtls/base64.h>

#include <cstddef>
#include <cstdint>
#include <string>

#include "WString.h"

namespace base64 {

inline String encode(const uint8_t* data, size_t len) {
  if (!data || len == 0) return String();
  size_t olen = 0;
  const int sizeQuery = mbedtls_base64_encode(nullptr, 0, &olen, data, len);
  if (sizeQuery != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL) return String();
  std::string out(olen, '\0');
  if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(out.data()), olen, &olen, data, len) != 0) {
    return String();
  }
  out.resize(olen);
  return String(out);
}

}  // namespace base64
