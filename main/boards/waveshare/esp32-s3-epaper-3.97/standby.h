#ifndef __BOARD_STANDBY_H__
#define __BOARD_STANDBY_H__

// 模式二/三 deep sleep 待机循环（docs/289需求文档.md §3.3）的 RTC 状态。
// 仅本板使用：RTC 变量跨 deep sleep 保留，冷启动/正常重启为随机值，靠 magic 判定。
#include <stdint.h>
#include <time.h>

namespace board_standby {

constexpr uint32_t kMagic = 0x53544259;  // "STBY"

struct State {
    uint32_t magic;       // 有效标记（kMagic）
    int32_t mode;         // 参与待机的屏保模式（2/3）
    uint32_t wake_count;  // 已完成的快速唤醒次数（诊断用）
    int64_t last_calib;   // 上次联网校准时刻（epoch 秒；0=待校准，首次唤醒即尝试）
};

extern State rtc;  // RTC_DATA_ATTR 定义在 standby.cc

// timer 唤醒且待机标记有效 → 本次唤醒走快速路径（渲染当前模式页后重新入睡）
bool IsStandbyWake();

}  // namespace board_standby

#endif  // __BOARD_STANDBY_H__
