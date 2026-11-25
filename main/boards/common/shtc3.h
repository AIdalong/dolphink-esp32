#pragma once

// SHTC3 温湿度传感器最小驱动（Sensirion，I2C 地址 0x70）。
// 仅依赖 i2c_master 总线句柄（板级负责创建总线，SHTC3 与音频 codec 同总线时
// 复用即可）；时序：唤醒 0x3517 → 测量 0x7CA2（normal，温度在前）→ CRC8 校验
// → 休眠 0xB098。测量失败（传感器不在/总线忙/CRC 错）返回 false。
// 状态无关、可重入：深睡快速唤醒路径可直接新建总线后调用。

#include <driver/i2c_master.h>

class Shtc3 {
public:
    explicit Shtc3(i2c_master_bus_handle_t bus, uint8_t addr = 0x70);
    ~Shtc3();

    // 阻塞测量（normal 模式约 15ms），成功填充温度（℃）与相对湿度（%RH）
    bool Read(float& temperature_c, float& humidity_rh);

private:
    Shtc3(const Shtc3&) = delete;
    Shtc3& operator=(const Shtc3&) = delete;

    // 发送 16 位命令（大端）
    bool SendCommand(uint16_t cmd);
    i2c_master_dev_handle_t dev_ = nullptr;
};
