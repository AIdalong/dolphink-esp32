#include "shtc3.h"

#include <esp_log.h>
#include <esp_rom_sys.h>

static const char* TAG = "Shtc3";

// SHTC3 命令（Sensirion 数据手册 4.3 节）
static constexpr uint16_t kCmdWakeUp = 0x3517;         // 唤醒（睡眠模式下必须先发）
static constexpr uint16_t kCmdMeasureTFirst = 0x7CA2;  // normal 模式测量，温度在前
static constexpr uint16_t kCmdSleep = 0xB098;          // 进入睡眠（自动省电）
static constexpr uint16_t kCmdSoftReset = 0x805D;      // 软复位（唤醒后可发，兜底恢复）

static constexpr int kMeasTimeoutMs = 50;  // 单次 I2C 事务超时
// 本项目 CONFIG_FREERTOS_HZ=100（tick 10ms），pdMS_TO_TICKS 向下截断：<10ms 的延时全为
// 0 tick，15ms 只有 1 tick（0~10ms）。真机日志证实：唤醒后"1ms"实为不等待，测量命令在
// 240µs 内就发出而稳定 NACK；每轮 attempt 1 靠重试路径的时间累积侥幸成功，反复 NACK 中止
// 最终诱发 I2C 总线卡死（传感器不可用直至重启）。所有短延时改用忙等保证真实时序。
static constexpr int kWakeDelayMs = 1;       // 唤醒后稳定延时（手册 max 240us）
static constexpr int kMeasDelayMs = 15;      // normal 模式测量耗时（典型 12ms，max 13.5ms）
static constexpr int kSoftResetDelayMs = 2;  // 软复位恢复时间（手册/Sensirion 参考驱动 1.3ms）
static constexpr int kReadAttempts = 2;      // 单次 Read 最多尝试次数（失败间软复位恢复）

// 忙等毫秒：不依赖 FreeRTOS tick（FREERTOS_HZ=100 时 vTaskDelay 精度只有 10ms 且小值截断为 0）
static void Shtc3DelayMs(int ms) { esp_rom_delay_us(static_cast<uint32_t>(ms) * 1000U); }

// Sensirion CRC-8：多项式 0x31，初值 0xFF，无反射无终异或
static bool Shtc3CrcOk(const uint8_t* data) {
    uint8_t crc = 0xFF;
    for (int i = 0; i < 2; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x80) ? static_cast<uint8_t>((crc << 1) ^ 0x31)
                               : static_cast<uint8_t>(crc << 1);
        }
    }
    return crc == data[2];
}

Shtc3::Shtc3(i2c_master_bus_handle_t bus, uint8_t addr) {
    i2c_device_config_t cfg = {};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address = addr;
    cfg.scl_speed_hz = 100 * 1000;
    if (i2c_master_bus_add_device(bus, &cfg, &dev_) != ESP_OK) {
        ESP_LOGW(TAG, "add device failed");
        dev_ = nullptr;
    }
    // 在线诊断：探针结果进日志，方便真机排查接线/地址问题（不阻断构造）
    if (dev_ != nullptr) {
        esp_err_t probe = i2c_master_probe(bus, addr, kMeasTimeoutMs);
        if (probe != ESP_OK) {
            ESP_LOGW(TAG, "no ACK at 0x%02X (%s), check wiring/address", addr,
                     esp_err_to_name(probe));
        }
    }
}

Shtc3::~Shtc3() {
    if (dev_ != nullptr) {
        i2c_master_bus_rm_device(dev_);
    }
}

bool Shtc3::SendCommand(uint16_t cmd) {
    const uint8_t tx[2] = {static_cast<uint8_t>(cmd >> 8), static_cast<uint8_t>(cmd & 0xFF)};
    return i2c_master_transmit(dev_, tx, sizeof(tx), kMeasTimeoutMs) == ESP_OK;
}

bool Shtc3::Read(float& temperature_c, float& humidity_rh) {
    if (dev_ == nullptr) {
        return false;
    }
    for (int attempt = 0; attempt < kReadAttempts; ++attempt) {
        // 标准测量序列（Sensirion 参考驱动）：唤醒 → 测量 → 读数 → 睡眠，
        // 不在热路径里插软复位
        if (!SendCommand(kCmdWakeUp)) {
            ESP_LOGW(TAG, "wake NACK (attempt %d)", attempt);
        }
        Shtc3DelayMs(kWakeDelayMs);

        if (!SendCommand(kCmdMeasureTFirst)) {
            ESP_LOGW(TAG, "measure cmd NACK (attempt %d)", attempt);
        } else {
            Shtc3DelayMs(kMeasDelayMs);
            uint8_t rx[6];  // T_msb T_lsb T_crc RH_msb RH_lsb RH_crc
            esp_err_t err = i2c_master_receive(dev_, rx, sizeof(rx), kMeasTimeoutMs);
            if (err == ESP_OK) {
                if (!Shtc3CrcOk(rx) || !Shtc3CrcOk(rx + 3)) {
                    ESP_LOGW(TAG, "crc mismatch (attempt %d)", attempt);
                } else {
                    const uint16_t raw_t = static_cast<uint16_t>((rx[0] << 8) | rx[1]);
                    const uint16_t raw_rh = static_cast<uint16_t>((rx[3] << 8) | rx[4]);
                    temperature_c = -45.0f + 175.0f * static_cast<float>(raw_t) / 65535.0f;
                    humidity_rh = 100.0f * static_cast<float>(raw_rh) / 65535.0f;
                    // 读数越界（传感器异常）按失败处理
                    if (temperature_c < -45.0f || temperature_c > 130.0f || humidity_rh < 0.0f ||
                        humidity_rh > 100.0f) {
                        ESP_LOGW(TAG, "reading out of range (attempt %d)", attempt);
                    } else {
                        SendCommand(kCmdSleep);  // 测量完成即睡眠（失败无碍）
                        return true;
                    }
                }
            } else {
                ESP_LOGW(TAG, "read data failed: %s (attempt %d)", esp_err_to_name(err), attempt);
            }
        }
        // 本轮失败：软复位恢复到确定状态（睡眠模式），等足恢复时间再重试
        SendCommand(kCmdSoftReset);
        Shtc3DelayMs(kSoftResetDelayMs);
    }
    SendCommand(kCmdSleep);  // 异常路径也尝试归位睡眠
    return false;
}
