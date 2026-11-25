#pragma once

#include <lvgl.h>
#include <string>

namespace weread {

// 从 SD 卡加载微信读书封面 BMP（下载管线自产的 1/2/8 位灰度或 24 位产物），
// 解码为 LVGL RGB565 图像描述符。像素缓冲用 PSRAM（失败时回退内部 RAM），
// 由 Release()/析构释放。LVGL 对象生命周期内必须保持本对象存活。
class CoverImage {
public:
    CoverImage() = default;
    ~CoverImage();
    CoverImage(const CoverImage&) = delete;
    CoverImage& operator=(const CoverImage&) = delete;

    bool Load(const std::string& path);
    void Release();

    // 未成功加载时返回 nullptr，调用方需判空并绘制占位框
    const lv_image_dsc_t* dsc() const { return loaded_ ? &dsc_ : nullptr; }

private:
    lv_image_dsc_t dsc_ = {};
    uint8_t* data_ = nullptr;
    bool loaded_ = false;
};

}  // namespace weread
