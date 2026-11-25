#include "TimeUtils.h"

#include <ctime>

#include "HalClock.h"

namespace TimeUtils {

// 2020-02-01T00:00:00Z — SNTP-set clocks are never earlier.
static constexpr uint32_t kMinValidEpoch = 1580515200u;

bool isClockValid() { return halClock.hasValidTime(); }

bool isClockValid(uint32_t epochSeconds) { return epochSeconds > kMinValidEpoch; }

uint32_t getCurrentValidTimestamp() {
  if (!halClock.hasValidTime()) return 0;
  return static_cast<uint32_t>(time(nullptr));
}

uint32_t getAuthoritativeTimestamp() { return getCurrentValidTimestamp(); }

}  // namespace TimeUtils
