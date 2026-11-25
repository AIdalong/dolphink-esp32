#pragma once

// CrossMux HalSystem shim: the 6-byte device identity used as the credential
// obfuscation key. We use the eFuse base MAC directly.

#include <esp_mac.h>

#include <array>
#include <cstdint>

namespace HalSystem {

using DeviceId = std::array<uint8_t, 6>;

inline bool getDeviceId(DeviceId& out) {
  return esp_efuse_mac_get_default(out.data()) == ESP_OK;
}

}  // namespace HalSystem
