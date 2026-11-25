#include "standby.h"

#include <esp_sleep.h>

namespace board_standby {

// RTC 慢速内存：deep sleep 期间保持供电，esp_deep_sleep_start() 后不丢失；
// 电源上电/软重启时为随机值，magic 不匹配即视为正常开机
RTC_DATA_ATTR State rtc = {};

bool IsStandbyWake() {
    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
    // TIMER 唤醒 + magic 有效：60s 周期待机刷新循环，唯一继续待机的路径
    if (cause == ESP_SLEEP_WAKEUP_TIMER) {
        return rtc.magic == kMagic;
    }
    // 按键唤醒（EXT0=PWR 高电平 / EXT1=BOOT 低电平）：用户想退出屏保 →
    // 清待机标记，走完整开机流程回首页。之前 EXT1 被当作待机快速唤醒
    //（重绘屏保又睡下），用户按键看起来毫无反应
    if (cause == ESP_SLEEP_WAKEUP_EXT0 || cause == ESP_SLEEP_WAKEUP_EXT1) {
        rtc.magic = 0;
        return false;
    }
    return false;
}

}  // namespace board_standby
