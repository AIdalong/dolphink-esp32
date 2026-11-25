#pragma once

// CrossMux HalClock shim backed by esp_netif_sntp. WeRead needs wall-clock
// time for signed requests and reading-time reporting.

#include <cstdint>

enum class ClockSyncState : uint8_t { Idle, Syncing, Succeeded, Failed };

class HalClock {
 public:
  // Start the SNTP client (lazy; safe to call repeatedly). Returns false when
  // SNTP cannot be initialized.
  bool requestSync();
  ClockSyncState syncState() const;
  bool hasValidTime() const;
  // Blocking variant used by UI paths that need time immediately.
  bool syncNow(uint32_t timeoutMs);

 private:
  bool ensureStarted();
  mutable ClockSyncState state_ = ClockSyncState::Idle;
  bool initialized_ = false;
};

extern HalClock halClock;
