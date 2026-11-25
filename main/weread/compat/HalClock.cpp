#include "HalClock.h"

#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_sntp.h>

#include <Logging.h>
#include <ctime>

namespace {
constexpr const char* kTag = "wr:CLK";
// 2020-02-01T00:00:00Z — anything earlier means the wall clock is not real.
constexpr time_t kMinValidEpoch = 1580515200;
}  // namespace

HalClock halClock;

bool HalClock::ensureStarted() {
  if (initialized_) return true;
  // This target sets CONFIG_LWIP_SNTP_MAX_SERVERS=1: single server only.
  esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
  const esp_err_t err = esp_netif_sntp_init(&config);
  if (err == ESP_OK || err == ESP_ERR_INVALID_STATE) {
    initialized_ = true;
    return true;
  }
  LOG_ERR("CLK", "SNTP init failed: %s", esp_err_to_name(err));
  return false;
}

bool HalClock::requestSync() {
  if (!ensureStarted()) return false;
  state_ = ClockSyncState::Syncing;
  // IDF 5.5 has no restart(); start() is a no-op when already running.
  esp_netif_sntp_start();
  return true;
}

ClockSyncState HalClock::syncState() const {
  if (state_ == ClockSyncState::Syncing) {
    if (hasValidTime()) {
      state_ = ClockSyncState::Succeeded;
    } else if (esp_sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
      state_ = ClockSyncState::Succeeded;
    } else if (!esp_sntp_enabled()) {
      state_ = ClockSyncState::Failed;
    }
  }
  return state_;
}

bool HalClock::hasValidTime() const {
  const time_t now = time(nullptr);
  return now > kMinValidEpoch;
}

bool HalClock::syncNow(uint32_t timeoutMs) {
  if (!requestSync()) return false;
  if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(timeoutMs)) != ESP_OK) {
    state_ = ClockSyncState::Failed;
    return false;
  }
  state_ = ClockSyncState::Succeeded;
  return true;
}
