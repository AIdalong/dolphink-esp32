#pragma once

// CrossMux TimeUtils shim. The WeRead core uses only the clock-validity
// helpers; the analytics-oriented helpers from CrossMux are not ported.

#include <cstdint>

namespace TimeUtils {

// True when the wall clock has been set (SNTP succeeded) and is trustworthy.
bool isClockValid();
bool isClockValid(uint32_t epochSeconds);

// Current epoch seconds if the clock is trustworthy, otherwise 0.
uint32_t getCurrentValidTimestamp();
uint32_t getAuthoritativeTimestamp();

}  // namespace TimeUtils
