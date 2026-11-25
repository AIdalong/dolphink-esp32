#ifndef LVGL_DISPLAY_H
#define LVGL_DISPLAY_H

#include "display.h"
#include "lvgl_image.h"

#include <esp_log.h>
#include <esp_pm.h>
#include <esp_timer.h>
#include <lvgl.h>

#include <chrono>
#include <memory>
#include <string>

class DynamicGlyphCache;
class LvglFont;

class LvglDisplay : public Display {
public:
    LvglDisplay();
    virtual ~LvglDisplay();

    virtual void SetStatus(const char* status);
    virtual void ShowNotification(const char* notification, int duration_ms = 3000);
    virtual void ShowNotification(const std::string& notification, int duration_ms = 3000);
    virtual void SetPreviewImage(std::unique_ptr<LvglImage> image);
    virtual void UpdateStatusBar(bool update_all = false);
    virtual void SetPowerSaveMode(bool on);
    virtual bool SnapshotToJpeg(std::string& jpeg_data, int quality = 80);
    virtual bool AddTextGlyphs(const std::vector<TextGlyph>& glyphs, uint8_t bpp) override;
    virtual void ClearTextGlyphs() override;
    bool SetTextFont(std::shared_ptr<LvglFont> text_font);
    // 字体覆盖锁：设置后所有后续 SetTextFont 调用（如激活流程重新加载内置资产字体）
    // 都被透明重定向到覆盖字体，防止开机时序把已生效的自定义字体冲掉。
    // ClearTextFontOverride 恢复覆盖前的主题字体并重绑全部样式——供释放 TF 卡
    // 字体 blob 前回绑（cbin 字形原地引用 blob，释放即野指针）。
    // explicit_restore：调用方持有的覆盖前字体（内置）。传入后回绑必然发生，
    // 返回 true 表示已安全解除（覆盖字体零引用可释放）；未传/回绑失败返回
    // false 时覆盖对象被内部兜底持有（泄漏式安全），调用方禁止释放。
    void SetTextFontOverride(std::shared_ptr<LvglFont> text_font);
    bool ClearTextFontOverride(std::shared_ptr<LvglFont> explicit_restore = nullptr);
    // 当前主题字体（覆盖未生效时即内置字体，供板级在设置覆盖前抓取回绑目标）
    std::shared_ptr<LvglFont> GetThemeTextFont() const;

protected:
    esp_pm_lock_handle_t pm_lock_ = nullptr;
    lv_display_t* display_ = nullptr;

    lv_obj_t* network_label_ = nullptr;
    lv_obj_t* status_label_ = nullptr;
    lv_obj_t* notification_label_ = nullptr;
    lv_obj_t* mute_label_ = nullptr;
    lv_obj_t* battery_label_ = nullptr;
    lv_obj_t* low_battery_popup_ = nullptr;
    lv_obj_t* low_battery_label_ = nullptr;

    const char* battery_icon_ = nullptr;
    const char* network_icon_ = nullptr;
    bool muted_ = false;

    std::chrono::system_clock::time_point last_status_update_time_;
    std::shared_ptr<LvglFont> text_font_override_;
    std::shared_ptr<LvglFont> pre_override_font_;  // 覆盖前的主题字体（Clear 回绑用）
    esp_timer_handle_t notification_timer_ = nullptr;
    std::unique_ptr<DynamicGlyphCache> dynamic_glyph_cache_;

    friend class DisplayLockGuard;
    virtual bool Lock(int timeout_ms = 0) = 0;
    virtual void Unlock() = 0;
};

#endif
