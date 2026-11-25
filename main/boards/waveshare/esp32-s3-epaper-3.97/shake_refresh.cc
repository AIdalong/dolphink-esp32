#include "shake_refresh.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <math.h>

#include "application.h"
#include "custom_lcd_display.h"
#include "qmi8658.h"

namespace dolphink {
namespace shake {

static const char* TAG = "shake_refresh";

static constexpr int kSampleMs = 100;             // 采样周期（10Hz；LP128Hz ODR 下
                                                  // 数据 ~8ms 一帧，10Hz 采样足以覆盖
                                                  // 4Hz 内手摇的往复峰值）
static constexpr float kGravityMps2 = 9.8f;       // 静止基准：重力加速度
// 阈值偏小的原因：摇晃是线性往复加速度，对合加速度幅值 |mag|-g ≈ a²/2g（二次
// 缩放）。3.5 m/s² 需要峰值线加速度 ≥0.85g（甩臂级），正常手摇（0.3~0.5g）只能
// 产生 0.5~1.5 m/s² 的幅值偏离。2.0 m/s² 对应 ~0.63g 峰值，轻摇即可累计；
// 静态持握/翻转时 |mag| 恒等于 g 不会误计，拿起放下等瞬态也难以连续 3s
static constexpr float kShakeDevMps2 = 2.0f;      // 偏离 1g 超过该值记为摇晃帧
static constexpr int64_t kShakeDurationUs = 3000000;  // 连续摇晃触发时长：3s
// 间隙容差覆盖慢速摇晃的过零谷值：1~1.5Hz 往复的半周期 330~500ms，
// 300ms 会把慢摇窗口不断作废导致永远凑不满 3s
static constexpr int64_t kGapUs = 500000;         // 摇晃帧最大间隙（超过则连续性中断）
static constexpr int64_t kQuietUs = 800000;       // 触发后静置多久重新武装
static constexpr int kKeepAliveSamples = 10;      // 每 10 拍（1s）保活一次

struct ShakeState {
    qmi8658_dev_t dev = {};
    bool dev_ready = false;
    TaskHandle_t task = nullptr;
    CustomEpdDisplay* display = nullptr;
    bool (*in_scope)(void*) = nullptr;
    void* scope_ctx = nullptr;
};
static ShakeState s;

// 低功耗监视配置（待机态）：QMI8658 无运动唤醒中断（驱动亦无支持），传感器
// 完全不采样就永远检测不到摇晃，监视态只能降档不能断电：
// - 关陀螺仪（qmi8658_init 默认 ACCEL|GYRO 全开，陀螺仪 mA 级是耗电大头，
//   摇晃检测只用合加速度幅值，不需要陀螺仪）
// - 加速度计切 LP128Hz 低功耗 ODR（相对 HP62.5Hz 省一部分 µA 级电流）
// 改 ODR 前先 DISABLE（QMI8658 要求停传感器后才能改 ODR），随后仅开加速度计。
// 仅在非阅读页调用；阅读页工作点由保活分支每秒重申（见 ShakeTask）
static void ApplyWatchConfig() {
    qmi8658_enable_sensors(&s.dev, QMI8658_DISABLE_ALL);
    qmi8658_set_accel_odr(&s.dev, QMI8658_ACCEL_ODR_LOWPOWER_128HZ);
    qmi8658_enable_sensors(&s.dev, QMI8658_ENABLE_ACCEL);
}

static void ShakeTask(void* arg) {
    bool armed = true;
    int64_t shake_start_us = 0;  // 当前连续摇晃窗口起点（0 = 无窗口）
    int64_t last_shake_us = 0;   // 最近一帧摇晃时刻（间隙/静置判定依据）
    int window_sec_logged = 0;   // 已记录的窗口进度秒数（诊断日志节流）
    float last_dev = 0.0f;       // 最近一帧偏离 1g 的幅值（诊断日志展示）
    int keep_alive = 0;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(kSampleMs));
        if (++keep_alive >= kKeepAliveSamples) {
            keep_alive = 0;
            // 保活：倾斜翻页模块退出阅读页时 DISABLE_ALL 省电，周期性重新打开
            // 加速度计（幂等寄存器写入），检测不因两个模块交替启停而失效。
            // 失效窗口 ≤1s < 3s 触发阈值，冻结数据不会造成误触发。
            // 阅读页每秒权威重申倾斜翻页工作点（HP 62.5Hz）：倾斜模块启动配置与
            // 本任务并发写同一芯片，QMI8658 运行态下写 ODR 会被静默忽略，任一方
            // 的保活/重开落在对方 DISABLE 与写 ODR 之间都会让配置失效，且失效后
            // 无处恢复——整个阅读会话卡在 LP128Hz 导致翻页检测退化（2.9.1 真机
            // "开书晃动翻页不灵"根因）。单次配置无法保证生效，改为每秒重申：
            // 任何竞态损坏都在 ≤1s 内自愈，代价是每秒约 0.3ms 采样间隙（20Hz
            // 倾斜采样偶丢 1 帧，150ms 保持窗内无感）
            if (s.display != nullptr && s.display->IsReaderPageMode()) {
                qmi8658_enable_sensors(&s.dev, QMI8658_DISABLE_ALL);
                qmi8658_set_accel_odr(&s.dev, QMI8658_ACCEL_ODR_62_5HZ);
                qmi8658_enable_sensors(&s.dev, QMI8658_ENABLE_ACCEL);
            } else {
                ApplyWatchConfig();
            }
        }

        float ax, ay, az;
        if (qmi8658_read_accel(&s.dev, &ax, &ay, &az) != ESP_OK)
            continue;  // I2C 瞬时失败：跳过本拍
        const int64_t now = esp_timer_get_time();
        const float mag = sqrtf(ax * ax + ay * ay + az * az);
        last_dev = fabsf(mag - kGravityMps2);
        const bool shaking = last_dev >= kShakeDevMps2;

        if (!armed) {
            // 触发后冷却：静置 ≥kQuietUs（无摇晃帧）才重新武装，防连摇连刷
            if (shaking) {
                last_shake_us = now;
            } else if (now - last_shake_us >= kQuietUs) {
                armed = true;
            }
            continue;
        }
        if (shaking) {
            // 首帧开窗；与上一摇晃帧间隙超限视为中断，重新开窗
            if (shake_start_us == 0 || now - last_shake_us > kGapUs) {
                shake_start_us = now;
                window_sec_logged = 0;
            }
            last_shake_us = now;
            const int64_t elapsed = now - shake_start_us;
            const int sec = (int)(elapsed / 1000000);
            if (sec > window_sec_logged) {
                // 窗口进度诊断：确认阅读页摇晃帧是否被持续采到
                window_sec_logged = sec;
                ESP_LOGI(TAG, "shaking %ds/3s (dev %.1f m/s2)", sec, (double)last_dev);
            }
            if (elapsed >= kShakeDurationUs) {
                armed = false;
                shake_start_us = 0;
                ESP_LOGI(TAG, "shake 3s detected -> request full refresh");
                // 检测任务只负责触发；全刷经 Schedule 移到主任务执行，届时重判
                // 页面白名单，防屏保/待机等状态下误刷
                CustomEpdDisplay* display = s.display;
                bool (*in_scope)(void*) = s.in_scope;
                void* scope_ctx = s.scope_ctx;
                Application::GetInstance().Schedule([display, in_scope, scope_ctx]() {
                    const bool ok =
                        display != nullptr && in_scope != nullptr && in_scope(scope_ctx);
                    ESP_LOGI(TAG, "trigger scope check: %s",
                             ok ? "pass -> full refresh" : "rejected (page not whitelisted)");
                    if (!ok) return;
                    display->ForceFullRefresh();
                });
            }
        } else if (shake_start_us != 0 && now - last_shake_us > kGapUs) {
            shake_start_us = 0;  // 间隙超限：连续性中断，窗口作废
        }
    }
}

void StartShakeRefresh(i2c_master_bus_handle_t i2c_bus, CustomEpdDisplay* display,
                       bool (*in_scope)(void* ctx), void* scope_ctx) {
    if (s.task != nullptr) return;  // 常驻任务：仅启动一次
    s.display = display;
    s.in_scope = in_scope;
    s.scope_ctx = scope_ctx;

    if (!s.dev_ready) {
        // 板载 QMI8658 SA0 上拉为 0x6B；个别批次拉低为 0x6A，两种地址兜底
        if (qmi8658_init(&s.dev, i2c_bus, QMI8658_ADDRESS_HIGH) != ESP_OK &&
            qmi8658_init(&s.dev, i2c_bus, QMI8658_ADDRESS_LOW) != ESP_OK) {
            ESP_LOGE(TAG, "QMI8658 init failed, shake refresh disabled");
            s.display = nullptr;
            return;
        }
        s.dev_ready = true;
    }
    // 与倾斜翻页模块同配置：仅加速度计、4G、输出 m/s²；ODR 走低功耗监视档
    qmi8658_set_accel_range(&s.dev, QMI8658_ACCEL_RANGE_4G);
    qmi8658_set_accel_unit_mps2(&s.dev, true);
    ApplyWatchConfig();

    if (xTaskCreate(ShakeTask, "shake_refresh", 4096, nullptr, 2, &s.task) != pdPASS) {
        s.task = nullptr;
        ESP_LOGE(TAG, "create shake task failed");
        return;
    }
    ESP_LOGI(TAG, "shake refresh task started (dev %.1f m/s2, gap %lld ms)",
             kShakeDevMps2, kGapUs / 1000);
}

}  // namespace shake
}  // namespace dolphink
