#pragma once

// CrossMux BuildScratch shim. CrossMux lends the 48KB framebuffer to cold-path
// workers while the screen is not being refreshed; this firmware has no such
// scratch pool, so claim() always fails and callers fall back to their heap
// allocation path (which every claim call site already handles).

#include <cstddef>
#include <cstdint>

namespace buildscratch {

inline uint8_t* claim(size_t /*bytes*/) { return nullptr; }

inline void release(uint8_t* /*ptr*/) {}

}  // namespace buildscratch
