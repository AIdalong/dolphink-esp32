#pragma once

#include <lvgl.h>

namespace weread {

// 用 vendor/qrcode（ricmoo QRCode）渲染登录二维码为 LVGL RGB565 图像描述符。
// 白底黑点 + 2 模块静区，像素缓冲在 PSRAM，由 Release()/析构释放。
class QrImage {
public:
    QrImage() = default;
    ~QrImage();
    QrImage(const QrImage&) = delete;
    QrImage& operator=(const QrImage&) = delete;

    bool Render(const char* url);
    void Release();

    const lv_image_dsc_t* dsc() const { return ok_ ? &dsc_ : nullptr; }

private:
    lv_image_dsc_t dsc_ = {};
    uint8_t* data_ = nullptr;
    bool ok_ = false;
};

}  // namespace weread
