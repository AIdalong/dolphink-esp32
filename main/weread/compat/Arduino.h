#pragma once

// Minimal Arduino.h stand-in for the ported CrossMux WeRead core.
// Provides the exact API surface the core uses: millis/micros/delay/yield,
// random(), the ESP heap introspection object, and the Print/String types.

#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#include "Print.h"
#include "WString.h"

inline unsigned long millis() {
  return static_cast<unsigned long>(esp_timer_get_time() / 1000ULL);
}

inline unsigned long micros() {
  return static_cast<unsigned long>(esp_timer_get_time());
}

inline void delay(unsigned long ms) {
  vTaskDelay(pdMS_TO_TICKS(ms));
}

inline void yield() {
  vTaskDelay(1);
}

inline long random(long howbig) {
  if (howbig <= 1) return 0;
  return static_cast<long>(esp_random() % static_cast<uint32_t>(howbig));
}

inline long random(long howsmall, long howbig) {
  if (howsmall >= howbig) return howsmall;
  return howsmall + random(howbig - howsmall);
}

inline void randomSeed(unsigned long) {}

namespace weread_compat {

// Mirrors the Arduino ESP class members used by the WeRead core.
struct EspCompat {
  size_t getFreeHeap() const { return esp_get_free_heap_size(); }
  size_t getMaxAllocHeap() const {
    return heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
  }
  size_t getFreePsram() const { return heap_caps_get_free_size(MALLOC_CAP_SPIRAM); }
  size_t getMaxAllocPsram() const { return heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM); }
};

inline const EspCompat& esp() {
  static const EspCompat instance;
  return instance;
}

}  // namespace weread_compat

// Code migrated from CrossMux references the global `ESP` object.
#define ESP weread_compat::esp()
