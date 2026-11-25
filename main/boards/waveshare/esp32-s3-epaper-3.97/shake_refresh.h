#ifndef __SHAKE_REFRESH_H__
#define __SHAKE_REFRESH_H__

#include <driver/i2c_master.h>

class CustomEpdDisplay;

namespace dolphink {
namespace shake {

// 摇晃消除残影（QMI8658 加速度计）：
// 常驻检测任务以 20Hz 采样合加速度模长，与 1g 静止基准的偏差 ≥3.5 m/s² 记为
// 摇晃帧；摇晃帧间隙 ≤300ms 视为连续（容忍摇晃周期内的过零回落），连续摇晃
// 累计 ≥3s 触发一次全刷：经 Application::Schedule 投递主任务，执行时先由
// in_scope 判定当前页面（白名单由板级注入），命中才调用 display->ForceFullRefresh()。
// 触发后需静置 ≥800ms 才重新武装，防连摇连刷。
//
// 与倾斜翻页模块并存：二者共用同一颗 QMI8658（各自持有独立 I2C 设备句柄，总线
// 事务由驱动互斥）；倾斜翻页退出阅读页时会关加速度计省电，本模块每秒重新打开
// 加速度计保活，检测不因模块交替而失效。开机调用一次即可，无需停止接口。
//
// in_scope：触发时在主任务上下文回调，返回当前页面是否允许全刷；nullptr 等同
// 不允许。scope_ctx 为其透传参数。
void StartShakeRefresh(i2c_master_bus_handle_t i2c_bus, CustomEpdDisplay* display,
                       bool (*in_scope)(void* ctx), void* scope_ctx);

}  // namespace shake
}  // namespace dolphink

#endif  // __SHAKE_REFRESH_H__
