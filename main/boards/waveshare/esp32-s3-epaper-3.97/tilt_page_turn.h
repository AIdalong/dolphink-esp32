#ifndef __TILT_PAGE_TURN_H__
#define __TILT_PAGE_TURN_H__

#include <driver/i2c_master.h>

class CustomEpdDisplay;

namespace dolphink {
namespace tilt {

// 阅读页倾斜翻页（QMI8658 加速度计）：
// 进入阅读页（微信读书移交书 / 电子书阅读器）时启动检测任务，
// 设备绕 X 轴倾斜超过阈值并保持 → 经 Application::Schedule 投递主任务翻页：
//   向右倾斜（绕 X 轴顺时针）= 向后翻页（上一页）
//   向左倾斜（绕 X 轴逆时针）= 向前翻页（下一页）
// 基准姿态进入时采样，并随静止持握角缓慢自适应（冷却期冻结）。
// 退出阅读页时停止任务并关闭加速度计省电。
//
// on_turn：每次触发翻页时在检测任务上下文回调（板级用于延迟省电休眠），可为 nullptr。
// 本模块内部调用 ReadingNavUp/Down（自带显示锁），display 指针仅存用。
void StartPageTurnTilt(i2c_master_bus_handle_t i2c_bus, CustomEpdDisplay* display,
                       void (*on_turn)(void* ctx), void* on_turn_ctx);
void StopPageTurnTilt();

// 晃动翻书总开关（NVS "dolphink"/"tilt_turn" 持久，默认开启）：
// 状态来源为云端设备配置同步（开机 POST /config/sync 双向同步），设备本地无
// 切换入口；关闭后进入阅读页不启动检测任务。
bool IsTiltTurnEnabled();
void SetTiltTurnEnabled(bool enabled);

}  // namespace tilt
}  // namespace dolphink

#endif  // __TILT_PAGE_TURN_H__
