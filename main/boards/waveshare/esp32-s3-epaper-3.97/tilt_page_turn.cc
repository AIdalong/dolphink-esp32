#include "tilt_page_turn.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <math.h>

#include "application.h"
#include "custom_lcd_display.h"
#include "qmi8658.h"
#include "settings.h"

namespace dolphink {
namespace tilt {

static const char* TAG = "tilt_page";

// ---- 可调参数 ----
static constexpr int kSampleMs = 50;          // 采样周期（20Hz）
static constexpr int kBaselineSamples = 10;   // 启动时采基准姿态（0.5s 平均，兼容任意持握角）
static constexpr float kTriggerDeg = 20.0f;   // 触发翻页的最小倾角
static constexpr int kHoldSamples = 3;        // 倾角需持续约 150ms，滤掉瞬时晃动
static constexpr float kReleaseDeg = 8.0f;    // 回正到基准 ±8° 内才重新武装
static constexpr int64_t kCooldownUs = 800 * 1000;  // 触发后冷却（墨水屏局部刷新慢，防排队连翻）
static constexpr float kBaseAlpha = 0.02f;    // 基准自适应速率（每拍），时间常数约 2.5s

// 方向开关：rel>0 视为向右倾斜（绕 X 轴顺时针）→ 向后翻页（上一页）。
// 若整机装贴方向导致实测相反，把 kInvert 改为 true 即可。
static constexpr bool kInvert = false;

// 避免 M_PI 宏与 newlib/qmi8658.h 的定义相互冲突
static constexpr float kPi = 3.14159265f;

struct TiltState {
    qmi8658_dev_t dev = {};
    bool dev_ready = false;
    TaskHandle_t task = nullptr;
    volatile bool stop_requested = false;
    CustomEpdDisplay* display = nullptr;
    void (*on_turn)(void*) = nullptr;
    void* on_turn_ctx = nullptr;
};
static TiltState s;

// 归一化到 (-180, 180]，处理 atan2 在 ±180° 的回绕
static float Wrap180(float deg) {
    float d = fmodf(deg + 180.0f, 360.0f);
    if (d < 0.0f) d += 360.0f;
    return d - 180.0f;
}

// 绕 X 轴倾角（度）：由重力在 YZ 平面的方向给出（实测翻页手势即绕 X 轴旋转，
// 该度量对转角严格 1:1，与持握俯仰无关）。
// 注：2.0.1 包的 qmi8658.c 未实现 read_accel_mps2（仅头文件声明），
// 改用 read_accel + 单位设为 m/s²。
static float ReadPitch(float* out_pitch) {
    float ax, ay, az;
    if (qmi8658_read_accel(&s.dev, &ax, &ay, &az) != ESP_OK) {
        return false;  // I2C 忙等瞬时失败：跳过本拍
    }
    *out_pitch = atan2f(ay, az) * 180.0f / kPi;
    return true;
}

static void TiltTask(void* arg) {
    // 启动基准：0.5s 内有效采样的圆周均值。
    // 注意 pitch 是角度量，持握位接近 ±180°（近平放）时算术平均会跨边界出错
    // （+179 与 -179 平均成 0），必须按 sin/cos 分量求均值。
    float sin_sum = 0.0f, cos_sum = 0.0f;
    int base_count = 0;
    for (int i = 0; i < kBaselineSamples; i++) {
        float pitch;
        if (ReadPitch(&pitch)) {
            const float rad = pitch * kPi / 180.0f;
            sin_sum += sinf(rad);
            cos_sum += cosf(rad);
            base_count++;
        }
        vTaskDelay(pdMS_TO_TICKS(kSampleMs));
    }
    float base_pitch = 0.0f;
    if (base_count > 0) base_pitch = atan2f(sin_sum, cos_sum) * 180.0f / kPi;
    ESP_LOGI(TAG, "tilt page turn active, baseline pitch=%.1f (%d/%d samples)",
             (double)base_pitch, base_count, kBaselineSamples);

    bool armed = true;
    int hold = 0;
    int64_t last_fire_us = 0;

    while (!s.stop_requested) {
        vTaskDelay(pdMS_TO_TICKS(kSampleMs));
        float pitch;
        if (!ReadPitch(&pitch)) continue;
        const float rel = Wrap180(pitch - base_pitch);

        if (armed) {
            if (fabsf(rel) >= kTriggerDeg) {
                if (++hold >= kHoldSamples && esp_timer_get_time() - last_fire_us >= kCooldownUs) {
                    armed = false;
                    hold = 0;
                    last_fire_us = esp_timer_get_time();
                    const bool prev_page = kInvert ? (rel < 0.0f) : (rel > 0.0f);
                    ESP_LOGI(TAG, "tilt %.1f deg -> %s page", (double)rel,
                             prev_page ? "prev(向后)" : "next(向前)");
                    if (s.on_turn != nullptr) s.on_turn(s.on_turn_ctx);
                    // 检测任务只负责触发；LVGL/墨水屏操作经 Schedule 移到主任务，
                    // 执行时重新判定模式，防状态已切换
                    CustomEpdDisplay* display = s.display;
                    Application::GetInstance().Schedule([display, prev_page]() {
                        if (display == nullptr || !display->IsReaderPageMode()) return;
                        if (display->IsReaderMenuActive()) return;  // 排版菜单打开：翻页语义挂起
                        if (prev_page) {
                            display->ReadingNavUp();  // 向后翻页（上一页）
                        } else {
                            display->ReadingNavDown();  // 向前翻页（下一页）
                        }
                    });
                }
            } else {
                hold = 0;
            }
        } else if (fabsf(rel) < kReleaseDeg) {
            // 回正：重新武装（倾斜端停留时不误触发）
            armed = true;
            hold = 0;
        }

        // 基准自适应：除触发后冷却期外，让基准缓慢跟随当前姿态（时间常数约 2.5s），
        // 始终收敛到用户的静止持握角。修复旧实现的两个标定缺陷：
        // 1. 基准只在进入阅读页瞬间采一次，若那一刻设备不在阅读持握位（移交书籍/
        //    移动中），rel 恒定偏移，小幅翻页永远达不到阈值，只能甩很大幅度；
        // 2. “回正 ±8°”是相对该基准判定的，基准偏了就永远无法重新武装 → 时灵时不灵。
        // 冷却期冻结是为了避免把翻页动作本身吸收进基准。手势要稍快（~1s 内），
        // 缓慢倾到 20° 附近停留会被基准跟随掉。
        if (esp_timer_get_time() - last_fire_us >= kCooldownUs) {
            base_pitch += kBaseAlpha * Wrap180(pitch - base_pitch);
            base_pitch = Wrap180(base_pitch);
        }
    }

    ESP_LOGI(TAG, "tilt page turn stopped");
    s.task = nullptr;
    vTaskDelete(nullptr);
}

void StartPageTurnTilt(i2c_master_bus_handle_t i2c_bus, CustomEpdDisplay* display,
                       void (*on_turn)(void* ctx), void* on_turn_ctx) {
    StopPageTurnTilt();  // 防御：确保无残留任务（单任务串行）
    s.display = display;
    s.on_turn = on_turn;
    s.on_turn_ctx = on_turn_ctx;

    if (!s.dev_ready) {
        // 板载 QMI8658 SA0 上拉为 0x6B；个别批次拉低为 0x6A，两种地址兜底
        if (qmi8658_init(&s.dev, i2c_bus, QMI8658_ADDRESS_HIGH) != ESP_OK &&
            qmi8658_init(&s.dev, i2c_bus, QMI8658_ADDRESS_LOW) != ESP_OK) {
            ESP_LOGE(TAG, "QMI8658 init failed, tilt page turn disabled");
            s.display = nullptr;
            return;
        }
        s.dev_ready = true;
    }
    // 仅开加速度计：倾角来自重力方向，无需陀螺仪（省电）；62.5Hz 足够 20Hz 检测。
    // 先停传感器再配量程/ODR：QMI8658 要求停机后才能改 ODR（同 shake_refresh
    // ApplyWatchConfig 惯例），2.9.0 起芯片可能被摇晃全刷模块留在 LP128Hz 运行态，
    // 运行中直接写会被静默忽略，检测退化为 LP 档而非 2.8.9 的 HP 62.5Hz 工作点
    qmi8658_enable_sensors(&s.dev, QMI8658_DISABLE_ALL);
    qmi8658_set_accel_range(&s.dev, QMI8658_ACCEL_RANGE_4G);
    qmi8658_set_accel_odr(&s.dev, QMI8658_ACCEL_ODR_62_5HZ);
    qmi8658_set_accel_unit_mps2(&s.dev, true);  // read_accel 输出 m/s²
    qmi8658_enable_sensors(&s.dev, QMI8658_ENABLE_ACCEL);

    s.stop_requested = false;
    if (xTaskCreate(TiltTask, "tilt_page", 4096, nullptr, 2, &s.task) != pdPASS) {
        s.task = nullptr;
        qmi8658_enable_sensors(&s.dev, QMI8658_DISABLE_ALL);
        ESP_LOGE(TAG, "create tilt task failed");
    }
}

void StopPageTurnTilt() {
    if (s.task == nullptr) return;
    s.stop_requested = true;
    while (s.task != nullptr) {
        vTaskDelay(pdMS_TO_TICKS(10));  // 等任务自删（任务不持有显示锁，无死锁风险）
    }
    qmi8658_enable_sensors(&s.dev, QMI8658_DISABLE_ALL);  // 关加速度计省电
}

// 总开关：进程内共享缓存 + NVS 持久（"dolphink"/"tilt_turn"）。
// 读写共用一份缓存（读可能先于云同步写发生）；同值不写 NVS：flash 擦写会
// 长时间挂起调度（见 dolphink_sync.cc SaveBoundFlag 惯例）。
static bool s_tilt_enabled = true;
static bool s_tilt_loaded = false;

bool IsTiltTurnEnabled() {
    if (!s_tilt_loaded) {
        Settings settings("dolphink", false);
        s_tilt_enabled = settings.GetBool("tilt_turn", true);
        s_tilt_loaded = true;
    }
    return s_tilt_enabled;
}

void SetTiltTurnEnabled(bool enabled) {
    if (s_tilt_loaded && s_tilt_enabled == enabled) return;
    Settings settings("dolphink", true);
    settings.SetBool("tilt_turn", enabled);
    s_tilt_enabled = enabled;
    s_tilt_loaded = true;
    ESP_LOGI(TAG, "tilt page turn %s (config sync)", enabled ? "enabled" : "disabled");
}

}  // namespace tilt
}  // namespace dolphink
