#include "custom_lcd_display.h"
#include <driver/sdspi_host.h>
#include <esp_app_desc.h>
#include <esp_lcd_panel_io.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <dirent.h>
#include <fcntl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <vector>
#include "application.h"
#include "assets/lang_config.h"
#include "board.h"
#include "config.h"
#include "custom_font.h"
#include "dolphink_sync.h"
#include "draw/lv_draw_label.h"
#include "draw/lv_draw_line.h"
#include "draw/lv_draw_rect.h"  // 表盘 canvas 层绘制原语（本 LVGL 版本无 lv_canvas_draw_*）
#include "emoji_sync.h"
#include "esp_lvgl_port.h"
#include "esp_rom_crc.h"
#include "esp_vfs_fat.h"
#include "lvgl_theme.h"
#include "misc/lv_text_private.h"  // lv_text_get_next_line：与 get_size 同一换行原语（组件版本锁定）
#include "reading_session.h"
#include "sdmmc_cmd.h"
#include "settings.h"
#include "weread/reader/epub_lite.h"
#include "weread/ui/weread_qr.h"
#if CONFIG_WEREAD_ENABLE
#include "weread/core/WeReadHttpClient.h"
#include "weread/core/WeReadStore.h"
#include "weread/ui/weread_app.h"
#endif
#include <esp_heap_caps.h>
#include <cmath>
#include <cstring>
#include <ctime>

#define TAG "CustomEpdDisplay"

// 开机图（CMake EMBED_FILES 嵌入 assets/boot_logo.png 产生的符号，
// 由 scripts/build_boot_logo.js 从 assets/logo.png 缩放生成）
extern const uint8_t boot_bg_png_start[] asm("_binary_boot_logo_png_start");
extern const uint8_t boot_bg_png_end[] asm("_binary_boot_logo_png_end");

// 屏保模式四阅读记录底图（assets/reading_mem_bg.png，由
// scripts/build_reading_mem_bg.js 从 assets/readingmem.PNG 缩放灰度化并把
// 动态数字区域挖空生成，槽位坐标见 RenderScreensaverReadingImagePage）
extern const uint8_t reading_mem_bg_png_start[] asm("_binary_reading_mem_bg_png_start");
extern const uint8_t reading_mem_bg_png_end[] asm("_binary_reading_mem_bg_png_end");

// 首页四宫格中心 emoji（CMake EMBED_FILES 嵌入 assets/emoji_reading.png 产生的符号，
// 由 scripts/build_home_emoji.js 从 assets/emojiReading.png 上中格裁剪生成）
extern const uint8_t home_emoji_png_start[] asm("_binary_emoji_reading_png_start");
extern const uint8_t home_emoji_png_end[] asm("_binary_emoji_reading_png_end");

#define BYTES_PER_PIXEL (LV_COLOR_FORMAT_GET_SIZE(LV_COLOR_FORMAT_RGB565))
// LVGL 竖屏 buffer 大小（480x800，与横屏 800x480 像素数相同）
#define BUFF_SIZE (kLvglWidth * kLvglHeight * BYTES_PER_PIXEL)

void CustomEpdDisplay::lvgl_flush_cb(lv_display_t* disp, const lv_area_t* area, uint8_t* color_p) {
    assert(disp != NULL);
    CustomEpdDisplay* driver = (CustomEpdDisplay*)lv_display_get_user_data(disp);
    if (driver->ss4_capture_pending_) {
        // 屏保模式四底图页：LVGL 刚把底图+槽位文本渲染进整屏 framebuffer，
        // 捕获量化为 4 灰双平面直驱面板（不走下方 BW 上屏路径）
        driver->ss4_capture_pending_ = false;
        driver->CaptureReadingGrayFrame((const uint16_t*)color_p);
        lv_disp_flush_ready(disp);
        // 模式四 4 灰帧即关机流程等待的终帧（CaptureReadingGrayFrame 内部阻塞
        // 至波形完成）：与下方常规路径一致消费关机等待信号，否则关机切屏保
        // （模式四）等满超时才断电——终帧其实早已上屏
        if (driver->poweroff_flush_pending_.exchange(false) &&
            driver->poweroff_flush_sem_ != nullptr) {
            xSemaphoreGive(driver->poweroff_flush_sem_);
        }
        return;
    }
    // 渲染模式为 FULL：color_p 指向整屏 framebuffer 起点（draw_buf->data），area 只是本次
    // 刷新的子区域。旧实现把 color_p 当作 area 相对数据顺序读取且每帧先清白 epd 缓冲，
    // 只有整屏 flush 碰巧正确；小面积 invalidate（时钟分钟刷新/通知/边框进度）会把
    // 屏幕其余内容抹白或画错位置。现按屏幕坐标取 framebuffer 像素，只更新 epd 帧缓冲
    // 中本次区域（其余字节保留上一帧内容），再整帧发送做局部刷新。
    uint16_t* fb = (uint16_t*)color_p;
    for (int y = area->y1; y <= area->y2; y++) {
        uint16_t* row = fb + (uint32_t)y * kLvglWidth;
        for (int x = area->x1; x <= area->x2; x++) {
            uint8_t color = (row[x] < 0x7fff) ? DRIVER_COLOR_BLACK : DRIVER_COLOR_WHITE;
            // 竖屏(480x800) → 物理横屏(800x480) 逆时针旋转 90 度（用户确认过的正确方向）
            uint16_t x_phys = y;
            uint16_t y_phys = kLvglWidth - 1 - x;
            driver->EPD_DrawColorPixel(x_phys, y_phys, color);
        }
    }
    if (driver->four_gray_active_) {
        // 4 灰模式：面板由屏保路径直接驱动（OTP 波形全刷），LVGL 层只更新
        // 内存基帧 buffer，不碰 EPD——否则会用黑白波形刷出花屏。
        // buffer 保持与 LVGL 同步，退出 4 灰时才有正确的重建基准
        lv_disp_flush_ready(disp);
        // 4 灰期间面板由直驱负责且终帧已上屏（模式一 4 灰图/模式四底图页）；
        // 若此刻有关机等待者挂起，立即释放——等 flush 没有意义（长按关机在
        // 已显示 4 灰屏保的屏上按原逻辑必等满超时）
        if (driver->poweroff_flush_pending_.exchange(false) &&
            driver->poweroff_flush_sem_ != nullptr) {
            xSemaphoreGive(driver->poweroff_flush_sem_);
        }
        return;
    }
    if (driver->standby_full_flush_pending_) {
        // deep sleep 待机全刷（进入待机/整点校准后重绘）：同时写 0x24/0x26 双平面
        // 基帧 + 全刷波形，兼防残影；与 4 灰互斥（待机页均为黑白 LVGL 渲染）
        driver->standby_full_flush_pending_ = false;
        driver->EPD_DisplayPartBaseImage();
    } else if (driver->bw_base_pending_) {
        // 刚从 4 灰退出：直接以当前 UI 帧全刷重建 base（顺带清除 4 灰残影），
        // 而不是先把 buffer 里的旧画面刷上屏再局部覆盖（会闪现旧屏保）
        driver->bw_base_pending_ = false;
        driver->EPD_DisplayPartBaseImage();
    } else if (driver->shelf_full_refresh_pending_) {
        // 进入书架后的一次性全刷：以当前书架帧重建 base 并走全刷波形，
        // 清除此前浏览/翻页累积的残影
        driver->shelf_full_refresh_pending_ = false;
        driver->EPD_DisplayPartBaseImage();
    } else {
        driver->EPD_DisplayPart();
    }
    lv_disp_flush_ready(disp);
    // 关机画面刷新完成信号：调用方（关机流程）据此断电，替代固定长延时。
    // 渲染始终发生在 LVGL 任务（ShowPowerOffScreen 只 invalidate），
    // 关机流程经 WaitPowerOffFlushed 等待，不再用固定 5s 长延时
    if (driver->poweroff_flush_pending_.exchange(false)) {
        if (driver->poweroff_flush_sem_ != nullptr) {
            xSemaphoreGive(driver->poweroff_flush_sem_);
        }
    }
}

CustomEpdDisplay::CustomEpdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                                   int width, int height, int offset_x, int offset_y, bool mirror_x,
                                   bool mirror_y, bool swap_xy, custom_epd_spi_t _epd_spi_data,
                                   bool standby_resume)
    : LcdDisplay(panel_io, panel, width, height),
      epd_spi_data(_epd_spi_data),
      Width(width),
      Height(height),
      standby_resume_(standby_resume) {
    ESP_LOGI(TAG, "Initialize SPI");
    spi_port_init();
    spi_gpio_init();

    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

    // 优先级 2（与仓库其他墨水屏板一致）：墨水屏刷新本来就慢，UI 调度延迟可接受，
    // 但必须让位于音频链路（audio_input 8 / opus_codec 5 / audio_output 4）——
    // 优先级过高时任何高频重绘（如滚动动画）都会饿死 opus 任务，导致编码队列
    // 堆积丢帧 + TTS 输出断续（见 task_wdt 抓到的 taskLVGL 占满核 0）。
    // timer_period_ms 保持默认 5ms，保证 lv_tick 精度不受影响。
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 2;
    lvgl_port_init(&port_cfg);
    lvgl_port_lock(0);

    buffer = (uint8_t*)heap_caps_malloc(epd_spi_data.buffer_len, MALLOC_CAP_SPIRAM);
    assert(buffer);
    // LVGL 使用竖屏分辨率（480x800），物理 EPD 仍为 800x480，在 flush 回调中做坐标转换
    width_ = kLvglWidth;
    height_ = kLvglHeight;
    display_ = lv_display_create(kLvglWidth, kLvglHeight);
    lv_display_set_flush_cb(display_, lvgl_flush_cb);
    lv_display_set_user_data(display_, this);

    uint8_t* buffer_1 = NULL;
    buffer_1 = (uint8_t*)heap_caps_malloc(BUFF_SIZE, MALLOC_CAP_SPIRAM);
    assert(buffer_1);
    lv_display_set_buffers(display_, buffer_1, NULL, BUFF_SIZE, LV_DISPLAY_RENDER_MODE_FULL);

    ESP_LOGI(TAG, "EPD init");
    EPD_Init();
    if (!standby_resume_) {
        // 待机唤醒不走这里：面板 RAM 保持着上一次的待机帧（PMIC 在 deep sleep
        // 期间持续供电），重新初始化寄存器后直接局刷即可，清屏会白闪一整轮
        ESP_LOGI(TAG, "EPD Clear");
        EPD_Clear();
        EPD_Display();
    }

    lvgl_port_unlock();
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add display");
        return;
    }

    ESP_LOGI(TAG, "ui start");

    SetupUI();
}

CustomEpdDisplay::~CustomEpdDisplay() {
    if (home_clock_timer_ != nullptr) {
        lv_timer_del(home_clock_timer_);
        home_clock_timer_ = nullptr;
    }
    if (ss_clock_buf_ != nullptr) {
        heap_caps_free(ss_clock_buf_);
        ss_clock_buf_ = nullptr;
    }
}

void CustomEpdDisplay::ShowBootLogo() {
    if (boot_logo_ != nullptr)
        return;
    size_t png_size = (size_t)(boot_bg_png_end - boot_bg_png_start);
    // boot_logo.png 为 480x800 灰度 PNG，LVGL lodepng 解码统一转 ARGB8888 显示。
    // EMBED 的 PNG 在 flash rodata，LvglAllocatedImage 析构会 free data，故先复制到 PSRAM
    uint8_t* png_buf = (uint8_t*)heap_caps_malloc(png_size, MALLOC_CAP_SPIRAM);
    if (png_buf == nullptr) {
        ESP_LOGE(TAG, "Failed to alloc boot png buffer (%u)", (unsigned)png_size);
        return;
    }
    memcpy(png_buf, boot_bg_png_start, png_size);

    DisplayLockGuard lock(this);
    // 主页时钟 timer 必须在持锁上下文创建（SetupUI 无锁不可创建）；
    // ShowBootLogo 仅被调用一次，此处兼作 home 区的锁内初始化点
    if (home_clock_timer_ == nullptr) {
        home_clock_timer_ = lv_timer_create(HomeClockTimerCb, 1000, this);
        UpdateHomeDateTime();
    }

    try {
        boot_logo_image_ = std::make_unique<LvglAllocatedImage>(png_buf, png_size);
    } catch (...) {
        ESP_LOGE(TAG, "Failed to decode boot_logo.png (size=%u)", (unsigned)png_size);
        free(png_buf);
        return;
    }
    boot_logo_ = lv_img_create(lv_screen_active());
    lv_img_set_src(boot_logo_, boot_logo_image_->image_dsc());
    lv_obj_align(boot_logo_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_clear_flag(boot_logo_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_invalidate(lv_screen_active());
    ESP_LOGI(TAG, "Show boot background (%u bytes)", (unsigned)png_size);

    // 首页四宫格中心 emoji：与 boot_logo 同模式（flash rodata → PSRAM 副本 → 解码）。
    // 解码/创建需持锁（lv_malloc 与 LVGL 任务并发不安全），故放在此处而非 SetupUI。
    // 失败时优雅降级：保留挖空圆盘与弧线，仅无 emoji 图
    if (home_emoji_img_ != nullptr && home_emoji_image_ == nullptr) {
        size_t emoji_size = (size_t)(home_emoji_png_end - home_emoji_png_start);
        uint8_t* emoji_buf = (uint8_t*)heap_caps_malloc(emoji_size, MALLOC_CAP_SPIRAM);
        if (emoji_buf == nullptr) {
            ESP_LOGE(TAG, "Failed to alloc home emoji buffer (%u)", (unsigned)emoji_size);
        } else {
            memcpy(emoji_buf, home_emoji_png_start, emoji_size);
            try {
                home_emoji_image_ = std::make_unique<LvglAllocatedImage>(emoji_buf, emoji_size);
                lv_img_set_src(home_emoji_img_, home_emoji_image_->image_dsc());
                ESP_LOGI(TAG, "Set home emoji (%u bytes)", (unsigned)emoji_size);
            } catch (...) {
                ESP_LOGE(TAG, "Failed to decode emoji_reading.png (size=%u)", (unsigned)emoji_size);
                free(emoji_buf);
            }
        }
    }
}

void CustomEpdDisplay::HideBootLogo() {
    if (boot_logo_ == nullptr)
        return;
    DisplayLockGuard lock(this);
    lv_obj_del(boot_logo_);
    boot_logo_ = nullptr;
    boot_logo_image_.reset();  // 析构 LvglAllocatedImage，释放 PSRAM
    lv_obj_invalidate(lv_screen_active());
    ESP_LOGI(TAG, "Hide boot background");
}

void CustomEpdDisplay::spi_gpio_init() {
    int rst = epd_spi_data.rst;
    int cs = epd_spi_data.cs;
    int dc = epd_spi_data.dc;
    int busy = epd_spi_data.busy;

    gpio_config_t gpio_conf = {};
    gpio_conf.intr_type = GPIO_INTR_DISABLE;
    gpio_conf.mode = GPIO_MODE_OUTPUT;
    gpio_conf.pin_bit_mask = (0x1ULL << rst) | (0x1ULL << dc) | (0x1ULL << cs);
    gpio_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    gpio_conf.pull_up_en = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&gpio_conf));

    gpio_conf.mode = GPIO_MODE_INPUT;
    gpio_conf.pin_bit_mask = (0x1ULL << busy);
    ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&gpio_conf));

    set_rst_1();
}

void CustomEpdDisplay::spi_port_init() {
    int mosi = epd_spi_data.mosi;
    int scl = epd_spi_data.scl;
    int spi_host = epd_spi_data.spi_host;
    esp_err_t ret;
    spi_bus_config_t buscfg = {};
    buscfg.miso_io_num = -1;
    buscfg.mosi_io_num = mosi;
    buscfg.sclk_io_num = scl;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.max_transfer_sz = 4096;

    spi_device_interface_config_t devcfg = {};
    devcfg.spics_io_num = -1;
    devcfg.clock_speed_hz = 20 * 1000 * 1000;  // Clock out at 10 MHz
    devcfg.mode = 0;                           // SPI mode 0
    devcfg.queue_size = 7;  // We want to be able to queue 7 transactions at a time

    ret = spi_bus_initialize((spi_host_device_t)spi_host, &buscfg, SPI_DMA_CH_AUTO);
    ESP_ERROR_CHECK(ret);
    ret = spi_bus_add_device((spi_host_device_t)spi_host, &devcfg, &spi);
    ESP_ERROR_CHECK(ret);
}

void CustomEpdDisplay::read_busy() {
    int busy = epd_spi_data.busy;
    while (gpio_get_level((gpio_num_t)busy) == 1) {
        vTaskDelay(pdMS_TO_TICKS(5));  // LOW: idle, HIGH: busy
    }
}

void CustomEpdDisplay::SPI_SendByte(uint8_t data) {
    esp_err_t ret;
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length = 8;
    t.tx_buffer = &data;
    ret = spi_device_polling_transmit(spi, &t);  // Transmit!
    assert(ret == ESP_OK);                       // Should have had no issues.
}

void CustomEpdDisplay::EPD_SendData(uint8_t data) {
    set_dc_1();
    set_cs_0();
    SPI_SendByte(data);
    set_cs_1();
}

void CustomEpdDisplay::EPD_SendCommand(uint8_t command) {
    set_dc_0();
    set_cs_0();
    SPI_SendByte(command);
    set_cs_1();
}

void CustomEpdDisplay::writeBytes(uint8_t* buffer, int len) {
    set_dc_1();
    set_cs_0();

    const int MAX_SPI_TRANSFER = 4096;

    int remaining = len;
    int offset = 0;

    while (remaining > 0) {
        int chunk_size = (remaining > MAX_SPI_TRANSFER) ? MAX_SPI_TRANSFER : remaining;

        esp_err_t ret;
        spi_transaction_t t;
        memset(&t, 0, sizeof(t));
        t.length = 8 * chunk_size;
        t.tx_buffer = buffer + offset;
        ret = spi_device_polling_transmit(spi, &t);  // Transmit!

        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SPI transmit failed at offset %d, chunk %d: %s", offset, chunk_size,
                     esp_err_to_name(ret));
            break;
        }

        remaining -= chunk_size;
        offset += chunk_size;
    }

    set_cs_1();
}

void CustomEpdDisplay::writeBytes(const uint8_t* buffer, int len) {
    set_dc_1();
    set_cs_0();

    const int MAX_SPI_TRANSFER = 4096;

    int remaining = len;
    int offset = 0;

    while (remaining > 0) {
        int chunk_size = (remaining > MAX_SPI_TRANSFER) ? MAX_SPI_TRANSFER : remaining;

        esp_err_t ret;
        spi_transaction_t t;
        memset(&t, 0, sizeof(t));
        t.length = 8 * chunk_size;
        t.tx_buffer = buffer + offset;
        ret = spi_device_polling_transmit(spi, &t);  // Transmit!

        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "SPI transmit failed at offset %d, chunk %d: %s", offset, chunk_size,
                     esp_err_to_name(ret));
            break;
        }

        remaining -= chunk_size;
        offset += chunk_size;
    }

    set_cs_1();
}

void CustomEpdDisplay::EPD_SetWindows(uint16_t Xstart, uint16_t Ystart, uint16_t Xend,
                                      uint16_t Yend) {
    EPD_SendCommand(0x44);  // SET_RAM_X_ADDRESS_START_END_POSITION
    EPD_SendData((Xstart * 8) & 0xFF);
    EPD_SendData(((Xstart * 8) >> 8) & 0xFF);
    EPD_SendData((Xend * 8) & 0xFF);
    EPD_SendData(((Xend * 8) >> 8) & 0xFF);

    EPD_SendCommand(0x45);  // SET_RAM_Y_ADDRESS_START_END_POSITION
    EPD_SendData(Yend & 0xFF);
    EPD_SendData((Yend >> 8) & 0xFF);
    EPD_SendData(Ystart & 0xFF);
    EPD_SendData((Ystart >> 8) & 0xFF);
}

void CustomEpdDisplay::EPD_SetCursor(uint16_t Xstart, uint16_t Ystart) {
    EPD_SendCommand(0x4E);
    EPD_SendData((Xstart * 8) & 0xFF);
    EPD_SendData(((Xstart * 8) >> 8) & 0xFF);

    EPD_SendCommand(0x4F);
    EPD_SendData(Ystart & 0xFF);
    EPD_SendData((Ystart >> 8) & 0xFF);
}

void CustomEpdDisplay::EPD_TurnOnDisplay() {
    EPD_SendCommand(0x22);
    EPD_SendData(0xF7);
    EPD_SendCommand(0x20);
    read_busy();
}

void CustomEpdDisplay::EPD_TurnOnDisplayPart() {
    EPD_SendCommand(0x22);
    EPD_SendData(0xFF);
    EPD_SendCommand(0x20);
    read_busy();
}

void CustomEpdDisplay::EPD_Init() {
    set_rst_1();
    vTaskDelay(pdMS_TO_TICKS(50));
    set_rst_0();
    vTaskDelay(pdMS_TO_TICKS(2));
    set_rst_1();
    vTaskDelay(pdMS_TO_TICKS(50));

    read_busy();
    EPD_SendCommand(0x12);  // SWRESET
    read_busy();

    EPD_SendCommand(0x18);
    EPD_SendData(0x80);

    EPD_SendCommand(0x0C);  // Driver output control
    EPD_SendData(0xAE);
    EPD_SendData(0xC7);
    EPD_SendData(0xC3);
    EPD_SendData(0xC0);
    EPD_SendData(0x80);

    EPD_SendCommand(0x01);  // Driver output control
    EPD_SendData((Height - 1) % 256);
    EPD_SendData((Height - 1) / 256);
    EPD_SendData(0x02);

    EPD_SendCommand(0x3C);  // BorderWavefrom
    EPD_SendData(0x01);

    EPD_SendCommand(0x11);  // data entry mode
    EPD_SendData(0x01);

    EPD_SendCommand(0x44);  // set Ram-X address start/end position
    EPD_SendData(0x00);
    EPD_SendData(0x00);
    EPD_SendData((Width - 1) % 256);
    EPD_SendData((Width - 1) / 256);

    EPD_SendCommand(0x45);  // set Ram-Y address start/end position
    EPD_SendData((Height - 1) % 256);
    EPD_SendData((Height - 1) / 256);
    EPD_SendData(0x00);
    EPD_SendData(0x00);

    EPD_SendCommand(0x4E);  // set RAM x address count to 0;
    EPD_SendData(0x00);
    EPD_SendData(0x00);
    EPD_SendCommand(0x4F);  // set RAM y address count to 0X199;
    EPD_SendData(0x00);
    EPD_SendData(0x00);

    read_busy();
}

void CustomEpdDisplay::EPD_Clear() {
    int buffer_len = epd_spi_data.buffer_len;
    memset(buffer, 0xff, buffer_len);
}

void CustomEpdDisplay::EPD_Display() {
    int buffer_len = epd_spi_data.buffer_len;
    EPD_SendCommand(0x24);
    assert(buffer);
    writeBytes(buffer, buffer_len);
    EPD_TurnOnDisplay();
}

void CustomEpdDisplay::EPD_DisplayPartBaseImage() {
    int buffer_len = epd_spi_data.buffer_len;
    EPD_SendCommand(0x24);
    assert(buffer);
    writeBytes(buffer, buffer_len);
    EPD_SendCommand(0x26);
    writeBytes(buffer, buffer_len);
    EPD_TurnOnDisplay();
}

void CustomEpdDisplay::EPD_Init_Partial() {
    set_rst_1();
    vTaskDelay(pdMS_TO_TICKS(50));
    set_rst_0();
    vTaskDelay(pdMS_TO_TICKS(2));
    set_rst_1();
    vTaskDelay(pdMS_TO_TICKS(50));

    read_busy();

    EPD_SendCommand(0x18);
    EPD_SendData(0x80);

    EPD_SendCommand(0x3C);
    EPD_SendData(0x80);

    EPD_SetWindows(0, Width - 1, Height - 1, 0);

    EPD_SetCursor(0, Height - 1);

    read_busy();
}

void CustomEpdDisplay::EPD_DisplayPart() {
    EPD_SendCommand(0x24);
    assert(buffer);
    writeBytes(buffer, 48000);
    EPD_TurnOnDisplayPart();
}

// 四阶灰度初始化：与黑白全刷唯一差异是 0x1A=0x5A（温度寄存器选择 OTP 4 灰波形），
// 参考微雪 EPD_3in97 官方例程 EPD_3in97_Init_4GRAY
void CustomEpdDisplay::EPD_Init_4Gray() {
    set_rst_1();
    vTaskDelay(pdMS_TO_TICKS(50));
    set_rst_0();
    vTaskDelay(pdMS_TO_TICKS(2));
    set_rst_1();
    vTaskDelay(pdMS_TO_TICKS(50));

    read_busy();
    EPD_SendCommand(0x12);  // SWRESET
    read_busy();

    EPD_SendCommand(0x0C);  // booster soft start
    EPD_SendData(0xAE);
    EPD_SendData(0xC7);
    EPD_SendData(0xC3);
    EPD_SendData(0xC0);
    EPD_SendData(0x80);

    EPD_SendCommand(0x01);  // driver output control (gate = Height)
    EPD_SendData((Height - 1) % 256);
    EPD_SendData((Height - 1) / 256);
    EPD_SendData(0x02);

    EPD_SendCommand(0x11);  // data entry mode
    EPD_SendData(0x01);

    EPD_SendCommand(0x44);  // RAM X start/end
    EPD_SendData(0x00);
    EPD_SendData(0x00);
    EPD_SendData((Width - 1) % 256);
    EPD_SendData((Width - 1) / 256);

    EPD_SendCommand(0x45);  // RAM Y start/end
    EPD_SendData((Height - 1) % 256);
    EPD_SendData((Height - 1) / 256);
    EPD_SendData(0x00);
    EPD_SendData(0x00);

    EPD_SendCommand(0x4E);
    EPD_SendData(0x00);
    EPD_SendData(0x00);
    EPD_SendCommand(0x4F);
    EPD_SendData(0x00);
    EPD_SendData(0x00);

    read_busy();

    EPD_SendCommand(0x3C);  // border waveform
    EPD_SendData(0x01);
    EPD_SendCommand(0x18);  // temperature sensor: internal
    EPD_SendData(0x80);
    EPD_SendCommand(0x1A);  // temperature register: 选 OTP 4 灰波形
    EPD_SendData(0x5A);
}

// 发送 4 灰双平面并触发 OTP 波形全刷（约 3 秒，期间 BUSY 拉高）
void CustomEpdDisplay::EPD_Display4Gray() {
    assert(screensaver_plane24_ != nullptr && screensaver_plane26_ != nullptr);
    EPD_SendCommand(0x24);
    writeBytes(screensaver_plane24_, 48000);
    EPD_SendCommand(0x26);
    writeBytes(screensaver_plane26_, 48000);
    EPD_SendCommand(0x22);
    EPD_SendData(0xD7);  // OTP 波形加载 + 全刷
    EPD_SendCommand(0x20);
    read_busy();
}

// 退出 4 灰：SWRESET 恢复 OTP 默认黑白波形。base image 不在这里推——buffer
// 里可能是旧画面（下载替换/4 灰期间未同步），标记 bw_base_pending_ 让下一次
// flush（退出后 lv_obj_invalidate 的全屏重绘）用当前 UI 帧全刷重建 base
void CustomEpdDisplay::EPD_RestoreBW() {
    four_gray_active_ = false;
    bw_base_pending_ = true;
    EPD_Init();
}

void CustomEpdDisplay::EPD_Sleep() {
    EPD_SendCommand(0x10);  // enter deep sleep
    EPD_SendData(0x01);
    vTaskDelay(pdMS_TO_TICKS(10));
    set_rst_0();
    set_cs_0();
    set_dc_0();
}

void CustomEpdDisplay::EPD_DrawColorPixel(uint16_t x, uint16_t y, uint8_t color) {
    if (x >= Width || y >= Height) {
        ESP_LOGE("EPD", "Out of bounds pixel: (%d,%d)", x, y);
        return;
    }

    uint16_t index = y * Width / 8 + (x >> 3);
    uint8_t bit = 7 - (x & 0x07);
    if (color == DRIVER_COLOR_WHITE) {
        buffer[index] |= (0x01 << bit);
    } else {
        buffer[index] &= ~(0x01 << bit);
    }
}

// ============================================================================
// 竖屏 UI：顶部状态栏 + 居中文字区域，无表情符号，文字换行不滚动
// ============================================================================

void CustomEpdDisplay::SetupUI() {
    if (setup_ui_called_) {
        ESP_LOGW(TAG, "SetupUI() called multiple times, skipping duplicate call");
        return;
    }

    Display::SetupUI();  // Mark SetupUI as called
    DisplayLockGuard lock(this);

    LvglTheme* lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lvgl_theme->text_color(), 0);
    lv_obj_set_style_bg_color(screen, lvgl_theme->background_color(), 0);

    /* 背景容器 */
    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_radius(container_, 0, 0);
    lv_obj_set_style_pad_all(container_, 0, 0);
    lv_obj_set_style_border_width(container_, 0, 0);
    lv_obj_set_style_bg_color(container_, lvgl_theme->background_color(), 0);

    /* 顶部状态栏：网络图标 | 状态文字 | 电池图标 */
    top_bar_ = lv_obj_create(screen);
    lv_obj_set_size(top_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(top_bar_, 0, 0);
    lv_obj_set_style_bg_opa(top_bar_, LV_OPA_50, 0);
    lv_obj_set_style_bg_color(top_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_border_width(top_bar_, 0, 0);
    lv_obj_set_style_pad_all(top_bar_, 0, 0);
    lv_obj_set_style_pad_top(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_bottom(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_left(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_pad_right(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_flex_flow(top_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar_, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(top_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(top_bar_, LV_ALIGN_TOP_MID, 0, 0);

    network_label_ = lv_label_create(top_bar_);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);
    lv_obj_set_style_text_color(network_label_, lvgl_theme->text_color(), 0);

    lv_obj_t* right_icons = lv_obj_create(top_bar_);
    lv_obj_set_size(right_icons, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(right_icons, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right_icons, 0, 0);
    lv_obj_set_style_pad_all(right_icons, 0, 0);
    lv_obj_set_flex_flow(right_icons, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right_icons, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    mute_label_ = lv_label_create(right_icons);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);
    lv_obj_set_style_text_color(mute_label_, lvgl_theme->text_color(), 0);

    battery_label_ = lv_label_create(right_icons);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);
    lv_obj_set_style_text_color(battery_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_margin_left(battery_label_, lvgl_theme->spacing(2), 0);

    /* 状态文字层（与 top_bar_ 重叠，居中显示状态/通知文字） */
    status_bar_ = lv_obj_create(screen);
    lv_obj_set_size(status_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(status_bar_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(status_bar_, 0, 0);
    lv_obj_set_style_pad_all(status_bar_, 0, 0);
    lv_obj_set_scrollbar_mode(status_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(status_bar_, LV_LAYOUT_NONE, 0);
    lv_obj_align(status_bar_, LV_ALIGN_TOP_MID, 0, 0);

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(notification_label_, LV_HOR_RES * 0.8);
    lv_label_set_long_mode(notification_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(notification_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(notification_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_align(notification_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(status_label_, LV_HOR_RES * 0.8);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_WRAP);  // 换行，不滚动
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);
    lv_obj_align(status_label_, LV_ALIGN_CENTER, 0, 0);

    /* 对话区：状态栏下方平均分成上下两个圆角框
     * - 上框（ai_box_）：AI 输出内容居中显示
     * - 下框（user_box_）：语音输入内容居中显示 */
    // 状态栏高度估算：图标行高 + 上下 padding
    lv_coord_t top_bar_h = text_font->line_height + lvgl_theme->spacing(4);
    lv_coord_t content_h = LV_VER_RES - top_bar_h;
    lv_coord_t box_h = content_h / 2;
    lv_coord_t box_gap = lvgl_theme->spacing(2);
    lv_coord_t box_side_pad = lvgl_theme->spacing(4);

    content_ = lv_obj_create(screen);
    lv_obj_set_size(content_, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(content_, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(content_, 0, 0);
    lv_obj_set_style_pad_all(content_, 0, 0);
    lv_obj_set_style_border_width(content_, 0, 0);
    lv_obj_set_style_bg_opa(content_, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(content_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(content_, LV_LAYOUT_NONE, 0);

    // 上框：AI 输出
    ai_box_ = lv_obj_create(content_);
    lv_obj_set_size(ai_box_, LV_HOR_RES - box_side_pad * 2, box_h - box_gap);
    lv_obj_align(ai_box_, LV_ALIGN_TOP_LEFT, box_side_pad, top_bar_h);
    lv_obj_set_style_radius(ai_box_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_border_width(ai_box_, 1, 0);
    lv_obj_set_style_border_color(ai_box_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_bg_opa(ai_box_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(ai_box_, lvgl_theme->spacing(4), 0);
    lv_obj_set_scrollbar_mode(ai_box_, LV_SCROLLBAR_MODE_OFF);

    chat_message_label_ = lv_label_create(ai_box_);
    lv_label_set_text(chat_message_label_, "");
    lv_obj_set_width(chat_message_label_, lv_pct(100));
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_WRAP);            // 换行
    lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);  // 居中
    lv_obj_set_style_text_color(chat_message_label_, lvgl_theme->text_color(), 0);
    lv_obj_center(chat_message_label_);  // 框内居中

    // 下框：用户输入
    user_box_ = lv_obj_create(content_);
    lv_obj_set_size(user_box_, LV_HOR_RES - box_side_pad * 2, box_h - box_gap);
    lv_obj_align(user_box_, LV_ALIGN_BOTTOM_LEFT, box_side_pad, -box_gap);
    lv_obj_set_style_radius(user_box_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_border_width(user_box_, 1, 0);
    lv_obj_set_style_border_color(user_box_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_bg_opa(user_box_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(user_box_, lvgl_theme->spacing(4), 0);
    lv_obj_set_scrollbar_mode(user_box_, LV_SCROLLBAR_MODE_OFF);

    chat_message_label_user_ = lv_label_create(user_box_);
    lv_label_set_text(chat_message_label_user_, "");
    lv_obj_set_width(chat_message_label_user_, lv_pct(100));
    lv_label_set_long_mode(chat_message_label_user_, LV_LABEL_LONG_WRAP);            // 换行
    lv_obj_set_style_text_align(chat_message_label_user_, LV_TEXT_ALIGN_CENTER, 0);  // 居中
    lv_obj_set_style_text_color(chat_message_label_user_, lvgl_theme->text_color(), 0);
    lv_obj_center(chat_message_label_user_);  // 框内居中

    /* 低电量弹窗 */
    // 开机默认在应用选择器模式，隐藏对话区（含上下框线）
    lv_obj_add_flag(content_, LV_OBJ_FLAG_HIDDEN);

    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_set_scrollbar_mode(low_battery_popup_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(low_battery_popup_, LV_HOR_RES * 0.9, text_font->line_height * 2);
    lv_obj_align(low_battery_popup_, LV_ALIGN_BOTTOM_MID, 0, -lvgl_theme->spacing(4));
    lv_obj_set_style_bg_color(low_battery_popup_, lvgl_theme->low_battery_color(), 0);
    lv_obj_set_style_radius(low_battery_popup_, lvgl_theme->spacing(4), 0);

    low_battery_label_ = lv_label_create(low_battery_popup_);
    lv_label_set_text(low_battery_label_, Lang::Strings::BATTERY_NEED_CHARGE);
    lv_obj_set_style_text_color(low_battery_label_, lv_color_white(), 0);
    lv_obj_center(low_battery_label_);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);

    // 不创建 emoji_label_、emoji_image_、emoji_box_、preview_image_、bottom_bar_
    // 这些指针保持 nullptr（基类已初始化），析构函数和 SetTheme 会安全跳过

    /* 应用选择器：2x2 网格，覆盖在对话 UI 之上，开机默认显示 */
    app_selector_container_ = lv_obj_create(screen);
    lv_obj_set_size(app_selector_container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(app_selector_container_, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(app_selector_container_, 0, 0);
    lv_obj_set_style_pad_all(app_selector_container_, 0, 0);
    lv_obj_set_style_border_width(app_selector_container_, 0, 0);
    lv_obj_set_style_bg_color(app_selector_container_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_bg_opa(app_selector_container_, LV_OPA_TRANSP, 0);  // 透明背景，不遮挡状态栏
    lv_obj_set_scrollbar_mode(app_selector_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(app_selector_container_, LV_LAYOUT_NONE, 0);

    // 宫格尺寸基量（对话区同名变量作用域不可见，重命名避免重复）
    lv_coord_t sel_top_bar_h = text_font->line_height + lvgl_theme->spacing(4);
    lv_coord_t sel_gap = lvgl_theme->spacing(4);
    lv_coord_t sel_box_w = (LV_HOR_RES - sel_gap * 3) / 2;

    /* 主页信息区：日期+星期（时钟自动刷新）、城市+天气与黄历（mock，待接数据源）。
       作为 app_selector_container_ 子容器随之显隐；不显式设字体，继承 screen 级主题字体。 */
    const lv_coord_t home_pad = lvgl_theme->spacing(4);               // 8
    const lv_coord_t home_row_h = text_font->line_height + home_pad;  // 单行高
    // 黄历三行：农历一行 + 宜一行 + 忌一行（宜忌合并一行易超宽换行，挤压下方宫格）
    const lv_coord_t home_almanac_h = text_font->line_height * 3 + home_pad;
    const lv_coord_t home_h = home_pad + home_row_h * 2 + home_almanac_h + home_pad;
    const lv_coord_t home_x = 16;
    const lv_coord_t home_w = LV_HOR_RES - home_x * 2;

    home_date_label_ = lv_label_create(app_selector_container_);
    lv_obj_set_width(home_date_label_, home_w);
    lv_label_set_long_mode(home_date_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(home_date_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(home_date_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_size(home_date_label_, home_w, home_row_h);
    lv_obj_align(home_date_label_, LV_ALIGN_TOP_LEFT, home_x, sel_top_bar_h + home_pad);

    home_weather_label_ = lv_label_create(app_selector_container_);
    lv_obj_set_width(home_weather_label_, home_w);
    lv_label_set_long_mode(home_weather_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(home_weather_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(home_weather_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_size(home_weather_label_, home_w, home_row_h);
    lv_obj_align(home_weather_label_, LV_ALIGN_TOP_LEFT, home_x,
                 sel_top_bar_h + home_pad + home_row_h);

    home_almanac_label_ = lv_label_create(app_selector_container_);
    lv_obj_set_width(home_almanac_label_, home_w);
    lv_label_set_long_mode(home_almanac_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(home_almanac_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(home_almanac_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_size(home_almanac_label_, home_w, home_almanac_h);
    lv_obj_align(home_almanac_label_, LV_ALIGN_TOP_LEFT, home_x,
                 sel_top_bar_h + home_pad + home_row_h * 2);

    // 占位文案（离线兜底）：联网后由 dashboard 接口经 SetHomeInfo() 更新为真实数据
    lv_label_set_text(home_weather_label_, "杭州 · 多云 18°C");
    lv_label_set_text(home_almanac_label_, "农历七月初三 · 乙巳蛇年\n宜：出行 纳财\n忌：动土 词讼");

    // 宫格起点下移至主页信息区之下（grid_top = 状态栏 + 信息区总高）
    const lv_coord_t grid_top = sel_top_bar_h + home_h;
    lv_coord_t sel_box_h = (LV_VER_RES - grid_top - sel_gap * 3) / 2;

    // 4 个应用框的网格位置（2 列 × 2 行）
    struct {
        lv_coord_t x, y;
    } grid_pos[APP_COUNT] = {
        {sel_gap, grid_top + sel_gap},                                  // 0: 左上（三方阅读）
        {sel_gap * 2 + sel_box_w, grid_top + sel_gap},                  // 1: 右上
        {sel_gap, grid_top + sel_gap * 2 + sel_box_h},                  // 2: 左下
        {sel_gap * 2 + sel_box_w, grid_top + sel_gap * 2 + sel_box_h},  // 3: 右下
    };
    const char* app_names[APP_COUNT] = {"三方\n阅读", "AI\n对话", "AI\n录音", "电子书"};

    for (int i = 0; i < APP_COUNT; i++) {
        app_boxes_[i] = lv_obj_create(app_selector_container_);
        lv_obj_remove_flag(app_boxes_[i], LV_OBJ_FLAG_SCROLLABLE);  // 禁用滚动避免布局计算
        lv_obj_set_size(app_boxes_[i], sel_box_w, sel_box_h);
        lv_obj_align(app_boxes_[i], LV_ALIGN_TOP_LEFT, grid_pos[i].x, grid_pos[i].y);
        lv_obj_set_style_radius(app_boxes_[i], lvgl_theme->spacing(6), 0);
        lv_obj_set_style_border_width(app_boxes_[i], 2, 0);
        lv_obj_set_style_border_color(app_boxes_[i], lvgl_theme->text_color(), 0);
        lv_obj_set_style_bg_opa(app_boxes_[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_pad_all(app_boxes_[i], lvgl_theme->spacing(4), 0);
        lv_obj_set_scrollbar_mode(app_boxes_[i], LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_layout(app_boxes_[i], LV_LAYOUT_NONE, 0);  // 禁用 flex 布局

        app_labels_[i] = lv_label_create(app_boxes_[i]);
        lv_obj_set_width(app_labels_[i], lv_pct(100));
        lv_label_set_long_mode(app_labels_[i], LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(app_labels_[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(app_labels_[i], lvgl_theme->text_color(), 0);
        // 不显式设置字体：让 label 继承 screen 级别字体（lv_obj_set_style_text_font(screen,
        // text_font, 0)） 这样 Assets::Apply() 替换字体时，label 自动跟随更新，避免持有失效字体指针
        lv_label_set_text(app_labels_[i], app_names[i]);
        lv_obj_align(app_labels_[i], LV_ALIGN_CENTER, 0, 0);
    }

    /* 四宫格中心挖空区（参考 ref.png 布局）：白色圆盘遮住各框朝向中心的内角，
       四段圆弧沿挖空边缘延续各框框线，中央圆区贴阅读海豚 emoji（无外框）。
       叠层顺序：宫格框/文字 -> 圆盘 -> 圆弧 -> emoji（后创建者在上）。 */
    const lv_coord_t grid_cx = sel_gap + sel_box_w + sel_gap / 2;
    const lv_coord_t grid_cy = grid_top + sel_gap + sel_box_h + sel_gap / 2;
    // 挖空半径：切入各框边约 45%（盘缘距框内文字角尚有余量）
    const lv_coord_t cut_r = sel_box_w * 45 / 100 + sel_gap / 2;
    const lv_coord_t cut_d = cut_r * 2;

    home_emoji_cut_ = lv_obj_create(app_selector_container_);
    lv_obj_remove_flag(home_emoji_cut_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(home_emoji_cut_, cut_d, cut_d);
    lv_obj_align(home_emoji_cut_, LV_ALIGN_TOP_LEFT, grid_cx - cut_r, grid_cy - cut_r);
    lv_obj_set_style_radius(home_emoji_cut_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(home_emoji_cut_, 0, 0);
    lv_obj_set_style_pad_all(home_emoji_cut_, 0, 0);
    lv_obj_set_style_bg_color(home_emoji_cut_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_bg_opa(home_emoji_cut_, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(home_emoji_cut_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(home_emoji_cut_, LV_LAYOUT_NONE, 0);

    // 四段圆弧：框线沿盘缘的收口。两端各收 δ，使弧线止于框边线处（δ = asin(gap/2/r)，
    // 弧线端点距圆的正上下左右轴 gap/2，恰落在间隙通道内与直框线衔接）
    const int arc_d = (int)(asinf((float)sel_gap / 2 / cut_r) * 180.0f / 3.14159265f);
    // 各框弧段的角区间（0°=3 点钟方向，顺时针；与 grid_pos 的 0/1/2/3 对应）
    const int arc_quad[APP_COUNT][2] = {
        {180, 270},
        {270, 360},
        {90, 180},
        {0, 90},
    };
    for (int i = 0; i < APP_COUNT; i++) {
        home_emoji_arcs_[i] = lv_arc_create(app_selector_container_);
        lv_obj_remove_style_all(home_emoji_arcs_[i]);
        lv_obj_remove_flag(home_emoji_arcs_[i], LV_OBJ_FLAG_CLICKABLE);
        // +2：弧线外缘贴住盘缘，2px 线宽向内画
        lv_obj_set_size(home_emoji_arcs_[i], cut_d + 2, cut_d + 2);
        lv_obj_align(home_emoji_arcs_[i], LV_ALIGN_TOP_LEFT, grid_cx - cut_r - 1,
                     grid_cy - cut_r - 1);
        lv_arc_set_bg_angles(home_emoji_arcs_[i], 0, 360);
        lv_arc_set_angles(home_emoji_arcs_[i], arc_quad[i][0] + arc_d, arc_quad[i][1] - arc_d);
        // 仅画 2px 指示弧作为框线延续，主弧/背景不画
        lv_obj_set_style_arc_width(home_emoji_arcs_[i], 0, LV_PART_MAIN);
        lv_obj_set_style_arc_width(home_emoji_arcs_[i], 2, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(home_emoji_arcs_[i], lvgl_theme->text_color(),
                                   LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(home_emoji_arcs_[i], false, LV_PART_INDICATOR);
    }

    // 中央 emoji 图（无外框）：188x188 RGBA 圆形白底 PNG（scripts/build_home_emoji.js
    // 的 DST=188 与此处的 2*(cut_r-12) 对应）。src 在 ShowBootLogo（持锁）中填充，
    // 此处仅创建占位并定位（无 src 时不绘制）
    const lv_coord_t emoji_side = 2 * (cut_r - 12);
    home_emoji_img_ = lv_img_create(app_selector_container_);
    lv_obj_remove_flag(home_emoji_img_, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(home_emoji_img_, LV_ALIGN_TOP_LEFT, grid_cx - emoji_side / 2,
                 grid_cy - emoji_side / 2);

    // 高亮默认选中项
    UpdateAppSelectorHighlight();

    // 三方阅读选择页：主宫格第 0 项"三方阅读"进入后的二级页，
    // 左右两个应用（微信读书 / 番茄小说），拨轮上下切换、按下进入。
    reader_selector_container_ = lv_obj_create(screen);
    lv_obj_set_size(reader_selector_container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(reader_selector_container_, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(reader_selector_container_, 0, 0);
    lv_obj_set_style_pad_all(reader_selector_container_, 0, 0);
    lv_obj_set_style_border_width(reader_selector_container_, 0, 0);
    lv_obj_set_style_bg_color(reader_selector_container_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_bg_opa(reader_selector_container_, LV_OPA_COVER, 0);  // 不透明，完全覆盖主宫格
    lv_obj_set_scrollbar_mode(reader_selector_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(reader_selector_container_, LV_LAYOUT_NONE, 0);

    lv_obj_t* reader_title = lv_label_create(reader_selector_container_);
    lv_obj_set_width(reader_title, lv_pct(100));
    lv_label_set_long_mode(reader_title, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(reader_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(reader_title, lvgl_theme->text_color(), 0);
    lv_label_set_text(reader_title, "三方阅读");
    lv_obj_align(reader_title, LV_ALIGN_TOP_MID, 0, sel_top_bar_h + sel_gap);

    static const char* reader_names[2] = {"微信\n读书", "番茄\n小说"};
    lv_coord_t rd_box_w = (LV_HOR_RES - sel_gap * 3) / 2;
    lv_coord_t rd_box_h = rd_box_w * 3 / 4;
    lv_coord_t rd_y = (LV_VER_RES - rd_box_h) / 2;
    for (int i = 0; i < 2; i++) {
        reader_boxes_[i] = lv_obj_create(reader_selector_container_);
        lv_obj_remove_flag(reader_boxes_[i], LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(reader_boxes_[i], rd_box_w, rd_box_h);
        lv_obj_align(reader_boxes_[i], LV_ALIGN_TOP_LEFT, sel_gap + i * (rd_box_w + sel_gap), rd_y);
        lv_obj_set_style_radius(reader_boxes_[i], lvgl_theme->spacing(6), 0);
        lv_obj_set_style_border_width(reader_boxes_[i], 2, 0);
        lv_obj_set_style_border_color(reader_boxes_[i], lvgl_theme->text_color(), 0);
        lv_obj_set_style_bg_opa(reader_boxes_[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_pad_all(reader_boxes_[i], lvgl_theme->spacing(4), 0);
        lv_obj_set_scrollbar_mode(reader_boxes_[i], LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_layout(reader_boxes_[i], LV_LAYOUT_NONE, 0);

        reader_labels_[i] = lv_label_create(reader_boxes_[i]);
        lv_obj_set_width(reader_labels_[i], lv_pct(100));
        lv_label_set_long_mode(reader_labels_[i], LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(reader_labels_[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(reader_labels_[i], lvgl_theme->text_color(), 0);
        lv_label_set_text(reader_labels_[i], reader_names[i]);
        lv_obj_align(reader_labels_[i], LV_ALIGN_CENTER, 0, 0);
    }
    UpdateReaderSelectorHighlight();

    // 顶部提示条（默认隐藏）：本页不透明全屏盖住状态栏，ShowNotification 检测到
    // 二级页时改在这里显示（位置与状态栏文字一致，标题在其下方不重叠）
    reader_selector_notify_label_ = lv_label_create(reader_selector_container_);
    lv_obj_set_width(reader_selector_notify_label_, lv_pct(100));
    lv_label_set_long_mode(reader_selector_notify_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(reader_selector_notify_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(reader_selector_notify_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(reader_selector_notify_label_, "");
    lv_obj_align(reader_selector_notify_label_, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_add_flag(reader_selector_notify_label_, LV_OBJ_FLAG_HIDDEN);

    // 先隐藏应用选择器，等中文字体加载后（SetTheme 被调用）再显示
    // 避免开机时框线先显示、中文文字延后显示的视觉问题
    lv_obj_add_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(reader_selector_container_, LV_OBJ_FLAG_HIDDEN);

    // 注意：此处不可创建 lv_timer / 更新 label —— SetupUI 在主任务无锁上下文执行，
    // 与 LVGL 任务并发操作内核数据（timer 链等）会导致损坏。
    // 主页时钟 timer 在 ShowBootLogo()（持锁）中创建。
}

void CustomEpdDisplay::UpdateAppSelectorHighlight() {
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t text_color = lvgl_theme ? lvgl_theme->text_color() : lv_color_black();

    for (int i = 0; i < APP_COUNT; i++) {
        if (app_boxes_[i] == nullptr)
            continue;
        if (i == selected_app_) {
            // 选中项：纯黑底 + 白字（1-bit 屏上对比最强，突出拨轮选中态）
            lv_obj_set_style_border_width(app_boxes_[i], 2, 0);
            lv_obj_set_style_bg_opa(app_boxes_[i], LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(app_boxes_[i], lv_color_black(), 0);
            if (app_labels_[i]) {
                lv_obj_set_style_text_color(app_labels_[i], lv_color_white(), 0);
            }
        } else {
            // 未选中：透明背景，细边框，正常文字色
            lv_obj_set_style_border_width(app_boxes_[i], 2, 0);
            lv_obj_set_style_bg_opa(app_boxes_[i], LV_OPA_TRANSP, 0);
            if (app_labels_[i]) {
                lv_obj_set_style_text_color(app_labels_[i], text_color, 0);
            }
        }
    }
}

void CustomEpdDisplay::HomeClockTimerCb(lv_timer_t* timer) {
    // lv_timer 回调运行在 LVGL 任务内，无需再取显示锁
    auto* self = static_cast<CustomEpdDisplay*>(lv_timer_get_user_data(timer));
    if (self == nullptr || !self->app_selector_mode_)
        return;  // 主页不可见时零开销
    self->UpdateHomeDateTime();
}

void CustomEpdDisplay::UpdateHomeDateTime() {
    if (home_date_label_ == nullptr)
        return;
    time_t now = time(nullptr);
    struct tm timeinfo;
    localtime_r(&now, &timeinfo);
    if (timeinfo.tm_year + 1900 < 2025)
        return;  // 时间尚未同步（OTA/NTP 前）

    static const char* kWeekdays[] = {"星期日", "星期一", "星期二", "星期三",
                                      "星期四", "星期五", "星期六"};
    char buf[32];
    snprintf(buf, sizeof(buf), "%d月%d日 %s", timeinfo.tm_mon + 1, timeinfo.tm_mday,
             kWeekdays[timeinfo.tm_wday]);
    if (strcmp(buf, cached_home_date_) == 0)
        return;  // 同一分钟内不重绘墨水屏

    strncpy(cached_home_date_, buf, sizeof(cached_home_date_) - 1);
    cached_home_date_[sizeof(cached_home_date_) - 1] = '\0';
    lv_label_set_text(home_date_label_, buf);
    lv_obj_invalidate(home_date_label_);  // 仅日期行局部刷新
}

// TF 卡用量文本（前导空格已含，如 " 56MB/8GB"；不加"TF卡"前缀，状态栏
// 单行放不下版本号+用量+电量）。已用 <0.1GB 改用 MB
// 显示（避免出现 0.0GB），0.1-10GB 保留 1 位小数，≥10GB 取整；总容量 ≥1GB
// 取整 GB。查询失败（未挂载/无卡）返回空串
static std::string TfUsageText() {
    uint64_t total = 0, free_bytes = 0;
    if (esp_vfs_fat_info(SD_MOUNT_POINT, &total, &free_bytes) != ESP_OK || total == 0)
        return "";
    constexpr double kGiB = 1073741824.0;
    constexpr double kMiB = 1048576.0;
    const double used = (double)(total - free_bytes);
    char used_buf[16], tot_buf[16], tf[48];
    if (used >= 10.0 * kGiB) {
        snprintf(used_buf, sizeof(used_buf), "%.0fGB", used / kGiB);
    } else if (used >= 0.1 * kGiB) {
        snprintf(used_buf, sizeof(used_buf), "%.1fGB", used / kGiB);
    } else {
        snprintf(used_buf, sizeof(used_buf), "%.0fMB", used / kMiB);
    }
    if (total >= (uint64_t)kGiB) {
        snprintf(tot_buf, sizeof(tot_buf), "%.0fGB", (double)total / kGiB);
    } else {
        snprintf(tot_buf, sizeof(tot_buf), "%.0fMB", (double)total / kMiB);
    }
    snprintf(tf, sizeof(tf), " %s/%s", used_buf, tot_buf);
    return std::string(tf);
}

// 电量百分比文本（前导空格已含，如 " 87%"）。查询失败/无效返回空串。
// 仅 PWR 单击展示窗口内调用，AXP2101 I2C 读取耗时可忽略
static std::string BatteryPercentText() {
    int level = 0;
    bool charging = false, discharging = false;
    if (!Board::GetInstance().GetBatteryLevel(level, charging, discharging) || level < 0)
        return "";
    if (level > 100)
        level = 100;  // 钳位 0-100：避免 -Werror=format-truncation 与异常读数
    char buf[12];
    snprintf(buf, sizeof(buf), " %d%%", level);
    return std::string(buf);
}

// 后台挂载 SD 并补显首页 TF 用量：PWR 单击时 SD 尚未挂载的场景。挂载耗时
// 数百毫秒，放后台任务避免阻塞主任务；完成后经主任务更新状态栏
struct TfInfoRequest {
    CustomEpdDisplay* self;
};
static std::atomic<bool> s_tf_info_pending{false};

static void TfInfoTaskEntry(void* arg) {
    std::unique_ptr<TfInfoRequest> req(static_cast<TfInfoRequest*>(arg));
    req->self->MountSdCard();  // 幂等；无卡/挂载失败时查询不到容量，自然不补显
    const std::string tf = TfUsageText();
    if (!tf.empty()) {
        Application::GetInstance().Schedule(
            [self = req->self, tf]() { self->ApplyHomeTfUsage(tf); });
    }
    s_tf_info_pending.store(false);
    vTaskDelete(nullptr);  // FreeRTOS 任务函数所有退出路径必须显式删除
}

// 首页单击 power：状态栏显示固件版本号，3 秒后切换为当前时间显示。
// 之后的状态文本由下次 SetStatus（设备状态变化）覆盖。
void CustomEpdDisplay::ShowHomeVersionThenTime() {
    DisplayLockGuard lock(this);
    if (!app_selector_mode_ || status_label_ == nullptr)
        return;  // 仅主页
    std::string text = std::string("v") + esp_app_get_description()->version;
    if (sd_mounted_)
        text += TfUsageText();
    text += BatteryPercentText();
    lv_label_set_text(status_label_, text.c_str());
    lv_obj_invalidate(status_label_);
    if (home_version_timer_ != nullptr)
        lv_timer_del(home_version_timer_);  // 重按重新计时
    home_version_timer_ = lv_timer_create(HomeVersionTimerCb, 3000, this);
    lv_timer_set_repeat_count(home_version_timer_, 1);
    // SD 未挂载：后台挂载后补显 TF 用量（挂载耗时数百毫秒，不阻塞主任务）
    if (!sd_mounted_ && !s_tf_info_pending.exchange(true)) {
        auto* req = new TfInfoRequest{this};
        if (xTaskCreate(TfInfoTaskEntry, "tf_info", 8192, req, 2, nullptr) != pdPASS) {
            delete req;
            s_tf_info_pending.store(false);
        }
    }
}

void CustomEpdDisplay::ApplyHomeTfUsage(const std::string& tf) {
    DisplayLockGuard lock(this);
    if (!app_selector_mode_ || status_label_ == nullptr)
        return;
    if (home_version_timer_ == nullptr)
        return;  // 已切时间显示：不覆盖
    // 与 ShowHomeVersionThenTime 同构：版本号 + TF 用量 + 电量
    std::string text = std::string("v") + esp_app_get_description()->version;
    text += tf;
    text += BatteryPercentText();
    lv_label_set_text(status_label_, text.c_str());
    lv_obj_invalidate(status_label_);
}

void CustomEpdDisplay::HomeVersionTimerCb(lv_timer_t* timer) {
    // lv_timer 回调运行在 LVGL 任务内，无需再取显示锁
    auto* self = static_cast<CustomEpdDisplay*>(lv_timer_get_user_data(timer));
    if (self == nullptr)
        return;
    self->home_version_timer_ = nullptr;  // repeat_count=1：触发后由 LVGL 自动删除
    if (!self->app_selector_mode_ || self->status_label_ == nullptr)
        return;
    time_t now = time(nullptr);
    struct tm ti;
    localtime_r(&now, &ti);
    if (ti.tm_year + 1900 < 2025)
        return;  // 时间尚未同步：保持版本号显示
    lv_label_set_text_fmt(self->status_label_, "%02d:%02d", ti.tm_hour, ti.tm_min);
    lv_obj_invalidate(self->status_label_);
}

// 阅读页的全屏容器盖住标准状态栏，基类 ShowNotification 的提示条会被遮挡，
// 阅读时（书签结果提示等）改在页码行临时显示提示，到时恢复页码。
// 三方阅读二级页与书架页同理（均为不透明全屏容器）：改在页内顶部临时显示。
void CustomEpdDisplay::ShowNotification(const char* notification, int duration_ms) {
    if (reader_selector_mode_ && reader_selector_notify_label_ != nullptr) {
        DisplayLockGuard lock(this);
        lv_label_set_text(reader_selector_notify_label_, notification);
        lv_obj_remove_flag(reader_selector_notify_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(reader_selector_notify_label_);
        if (selector_hint_timer_ != nullptr)
            lv_timer_del(selector_hint_timer_);  // 重入重新计时
        selector_hint_timer_ = lv_timer_create(SelectorHintTimerCb, duration_ms, this);
        lv_timer_set_repeat_count(selector_hint_timer_, 1);
        return;
    }
    if (reading_mode_ == kReadingBookshelf && bookshelf_notify_label_ != nullptr) {
        DisplayLockGuard lock(this);
        lv_label_set_text(bookshelf_notify_label_, notification);
        lv_obj_remove_flag(bookshelf_notify_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(bookshelf_notify_label_);
        if (bookshelf_hint_timer_ != nullptr)
            lv_timer_del(bookshelf_hint_timer_);  // 重入重新计时
        bookshelf_hint_timer_ = lv_timer_create(BookshelfHintTimerCb, duration_ms, this);
        lv_timer_set_repeat_count(bookshelf_hint_timer_, 1);
        return;
    }
    if (reading_mode_ == kReadingReader && reader_page_label_ != nullptr &&
        reader_total_pages_ > 0 && !reader_loading_.load()) {
        DisplayLockGuard lock(this);
        lv_label_set_text(reader_page_label_, notification);
        lv_obj_invalidate(reader_page_label_);
        if (reader_hint_timer_ != nullptr)
            lv_timer_del(reader_hint_timer_);  // 重入重新计时
        reader_hint_timer_ = lv_timer_create(ReaderHintTimerCb, duration_ms, this);
        lv_timer_set_repeat_count(reader_hint_timer_, 1);
        return;
    }
    LvglDisplay::ShowNotification(notification, duration_ms);
}

void CustomEpdDisplay::ShowNotification(const std::string& notification, int duration_ms) {
    ShowNotification(notification.c_str(), duration_ms);
}

// 关机提示：lv_layer_top 置顶首行条带 + 居中 OFF。各页面（阅读/待办/书架/配网）
// 的全屏容器都会盖住状态栏，置顶首行是唯一能保证任何页面可见的位置。
// 屏保/4 灰模式不适用（four_gray_active_ 期间 flush 避让 EPD，画了也上不了面板）。
void CustomEpdDisplay::ShowPowerOffScreen() {
    DisplayLockGuard lock(this);
    if (poweroff_container_ != nullptr) {
        ArmPowerOffFlushNotify();
        lv_obj_invalidate(poweroff_container_);
        return;
    }
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t bg = lvgl_theme ? lvgl_theme->background_color() : lv_color_white();
    lv_color_t fg = lvgl_theme ? lvgl_theme->text_color() : lv_color_black();
    // 与状态栏同高：图标行高 + 上下 padding
    lv_coord_t bar_h = (lvgl_theme && lvgl_theme->text_font())
                           ? lvgl_theme->text_font()->font()->line_height + lvgl_theme->spacing(4)
                           : 40;

    poweroff_container_ = lv_obj_create(lv_layer_top());
    lv_obj_set_size(poweroff_container_, LV_HOR_RES, bar_h);
    lv_obj_align(poweroff_container_, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_radius(poweroff_container_, 0, 0);
    lv_obj_set_style_pad_all(poweroff_container_, 0, 0);
    lv_obj_set_style_border_width(poweroff_container_, 0, 0);
    lv_obj_set_style_bg_color(poweroff_container_, bg, 0);
    lv_obj_set_style_bg_opa(poweroff_container_, LV_OPA_COVER, 0);
    lv_obj_remove_flag(poweroff_container_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(poweroff_container_, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t* label = lv_label_create(poweroff_container_);
    lv_label_set_text(label, "OFF");
    lv_obj_set_style_text_color(label, fg, 0);
    // 置顶层不在 screen 子树内，继承不到 screen 的主题字体样式，
    // 需显式设置（与状态栏同源，自定义字体生效时同样匹配）；
    // 关机发生在 Assets::Apply 之后，per-label 字体设置安全
    if (lvgl_theme && lvgl_theme->text_font()) {
        lv_obj_set_style_text_font(label, lvgl_theme->text_font()->font(), 0);
    }
    lv_obj_center(label);

    // 渲染交给 LVGL 任务异步完成（本函数可能运行在 button/esp_timer 等小栈任务，
    // 禁止在此同步做重渲染）。置 pending 后由 flush_cb 在 OFF 条带真正上屏时
    // Give 信号量，关机流程经 WaitPowerOffFlushed 等待后断电
    ArmPowerOffFlushNotify();
    lv_obj_invalidate(poweroff_container_);
}

// 武装“下一帧已上屏”通知（轻量，任意任务可调）：flush_cb 见到 pending 置位即
// Give，关机流程经 WaitPowerOffFlushed 接收
void CustomEpdDisplay::ArmPowerOffFlushNotify() {
    if (poweroff_flush_sem_ == nullptr) {
        poweroff_flush_sem_ = xSemaphoreCreateBinary();
    }
    poweroff_flush_pending_.store(true);
}

// 关机前切屏保（§3.1）：复用双击进屏保的完整入口（模式一：TF 卡图片 BW 预览 +
// 后台同步；模式二/三/四：信息页），以当前云配置模式的屏保帧替代 OFF 字样。
// 完成信号不在本函数武装：ShowScreensaverPage 持锁需数秒（挂卡+解码），期间
// 可能恰有旧 flush 进行中（如主页时钟跨分钟局刷）会提前消费 pending，导致
// WaitPowerOffFlushed 拿到过期信号后立即断电、真刷被中途打断。改为锁内紧贴
// 最终 invalidate 武装（见 ShowScreensaverPage），首个 flush 必为屏保帧本身。
// final_direct：模式一关机路径同步图片后直驱 4 灰（面板已是终帧，无 flush
// 依赖）时置 true，调用方跳过 WaitPowerOffFlushed 直接断电。
// 不持锁调用：ShowScreensaverPage 内部自持锁（本函数只读 screensaver_mode_ 标志位）
bool CustomEpdDisplay::ShowScreensaverForPowerOff(bool* final_direct) {
    if (final_direct != nullptr) {
        *final_direct = false;
    }
    if (screensaver_mode_) {
        // 已在屏保：可见画面即终帧（4 灰图/信息页均已完整上屏）。若长按路径已
        // 武装等待信号，立即释放——按旧逻辑 OnPressUp 的 WaitPowerOffFlushed
        // 等不到任何 flush，必等满超时才断电
        if (poweroff_flush_pending_.exchange(false) && poweroff_flush_sem_ != nullptr) {
            xSemaphoreGive(poweroff_flush_sem_);
        }
        return false;  // 调用方直接断电
    }
    poweroff_screensaver_pending_ = true;  // ShowScreensaverPage 锁内消费（模式一全刷）
    screensaver_final_direct_ = false;
    ShowScreensaverPage();
    if (final_direct != nullptr) {
        *final_direct = screensaver_final_direct_;
    }
    return true;
}

// 屏保恢复回跳专用：开机后 TF 卡可能尚未挂载（常规开书入口由书架流程先挂载），
// OpenBookFullPath 的落盘 stat 会因此误报"书籍缺失"。先挂载（幂等，主任务可调，
// 卡初始化数百毫秒），失败时让调用方提示并留在主页；再持锁走共用开书链路
bool CustomEpdDisplay::ResumeOpenBookFullPath(const std::string& full_path, long book_id,
                                              bool from_fanqie) {
    if (!MountSdCard()) {
        ESP_LOGE(TAG, "ResumeOpenBookFullPath: MountSdCard failed");
        return false;
    }
    DisplayLockGuard lock(this);
    OpenBookFullPath(full_path, book_id, from_fanqie);
    return true;
}

// 语音开书（MCP self.book.open）：按书架文件名打开云端书（主任务调用）。
// 内部完成挂卡 + 文件存在校验（stat，与 OpenBookFullPath 落盘二次确认同口径），
// 无卡/文件缺失返回 false（调用方提示），存在则持锁走 OpenBookFullPath 链路
bool CustomEpdDisplay::OpenBookFile(const std::string& file, long book_id) {
    if (!MountSdCard()) {
        ESP_LOGE(TAG, "OpenBookFile: MountSdCard failed");
        return false;
    }
    std::string full_path = std::string(dolphink::kBookDir) + "/" + file;
    struct stat st;
    if (stat(full_path.c_str(), &st) != 0 || S_ISDIR(st.st_mode)) {
        ESP_LOGE(TAG, "OpenBookFile: book missing on SD: %s", full_path.c_str());
        return false;
    }
    DisplayLockGuard lock(this);
    OpenBookFullPath(full_path, book_id);
    return true;
}

// 自动关机跳屏保前的页面快照（须在切屏保/断电前、主任务+持锁调用）：
// 阅读页按书类记录到 NVS，开机/退出待机后由板级 OnAssetsApplied 一次性回跳
bool CustomEpdDisplay::SaveAutoShutdownResumeCtx() {
    DisplayLockGuard lock(this);
    if (!IsReadingMode()) {
        return false;  // 非阅读页：调用方按应用态记录或清旧记录
    }
    if (reading_from_weread_) {
        // 微信读书移交 EPUB：路径即恢复钥匙（OpenEpubBook 内建章/页恢复）
        return dolphink::SaveSsResumeCtx(dolphink::SsResumePage::Epub, 0, current_book_path_);
    }
    // 本地文本书（云端书架 TXT / 番茄书）：番茄类由恢复端按路径前缀识别，
    // 进度均走水位链路恢复
    return dolphink::SaveSsResumeCtx(dolphink::SsResumePage::Book, reader_book_id_,
                                     current_book_path_);
}

// 请求下一段 flush 走全刷（EPD_DisplayPartBaseImage）：置位后由 flush_cb 消费。
// 轻量，任意任务可调；重绘触发仍须在主任务做
void CustomEpdDisplay::RequestFullFlushNext() { standby_full_flush_pending_ = true; }

// 待机低电量页（§3.3）：全屏白底置顶容器 + 居中提示，随关机一并消失。
// 字体与主题同 OFF 条带：置顶层继承不到 screen 样式，须显式设置
void CustomEpdDisplay::ShowStandbyLowBatteryPage() {
    DisplayLockGuard lock(this);
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t fg = lvgl_theme ? lvgl_theme->text_color() : lv_color_black();

    lv_obj_t* cont = lv_obj_create(lv_layer_top());
    lv_obj_set_size(cont, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_radius(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 0, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_bg_color(cont, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(cont, LV_OPA_COVER, 0);
    lv_obj_remove_flag(cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t* label = lv_label_create(cont);
    lv_label_set_text(label, "电量不足\n请充电后开机");
    lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(label, LV_HOR_RES - 64);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(label, fg, 0);
    if (lvgl_theme && lvgl_theme->text_font()) {
        lv_obj_set_style_text_font(label, lvgl_theme->text_font()->font(), 0);
    }
    lv_obj_center(label);

    ArmPowerOffFlushNotify();
    lv_obj_invalidate(lv_screen_active());
}

// 等待 OFF 画面刷上屏（flush_cb Give）。超时返回 false（面板刷新异常时仍允许断电）。
// 必须在 ShowPowerOffScreen 之后调用；不持显示锁（flush_cb 需要锁渲染）
bool CustomEpdDisplay::WaitPowerOffFlushed(uint32_t timeout_ms) {
    if (poweroff_flush_sem_ == nullptr)
        return false;
    return xSemaphoreTake(poweroff_flush_sem_, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

void CustomEpdDisplay::ReaderHintTimerCb(lv_timer_t* timer) {
    auto* self = static_cast<CustomEpdDisplay*>(lv_timer_get_user_data(timer));
    if (self == nullptr)
        return;
    self->reader_hint_timer_ = nullptr;  // repeat_count=1：触发后由 LVGL 自动删除
    self->RestoreReaderPageLabel();
}

void CustomEpdDisplay::SelectorHintTimerCb(lv_timer_t* timer) {
    auto* self = static_cast<CustomEpdDisplay*>(lv_timer_get_user_data(timer));
    if (self == nullptr)
        return;
    self->selector_hint_timer_ = nullptr;  // repeat_count=1：触发后由 LVGL 自动删除
    self->HideSelectorHint();
}

void CustomEpdDisplay::HideSelectorHint() {
    DisplayLockGuard lock(this);
    if (selector_hint_timer_ != nullptr) {
        lv_timer_del(selector_hint_timer_);
        selector_hint_timer_ = nullptr;
    }
    if (reader_selector_notify_label_ == nullptr)
        return;
    lv_obj_add_flag(reader_selector_notify_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(reader_selector_notify_label_);
}

void CustomEpdDisplay::BookshelfHintTimerCb(lv_timer_t* timer) {
    auto* self = static_cast<CustomEpdDisplay*>(lv_timer_get_user_data(timer));
    if (self == nullptr)
        return;
    self->bookshelf_hint_timer_ = nullptr;  // repeat_count=1：触发后由 LVGL 自动删除
    self->HideBookshelfHint();
}

void CustomEpdDisplay::HideBookshelfHint() {
    DisplayLockGuard lock(this);
    if (bookshelf_hint_timer_ != nullptr) {
        lv_timer_del(bookshelf_hint_timer_);
        bookshelf_hint_timer_ = nullptr;
    }
    if (bookshelf_notify_label_ == nullptr)
        return;
    lv_obj_add_flag(bookshelf_notify_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(bookshelf_notify_label_);
}

void CustomEpdDisplay::RestoreReaderPageLabel() {
    DisplayLockGuard lock(this);
    if (reader_page_label_ == nullptr)
        return;
    if (reading_mode_ != kReadingReader || reader_total_pages_ <= 0 || reader_finished_) {
        return;  // 已退出阅读/读完页：页脚由对应流程自行处理
    }
    // 降级可见提示（§3.9）：与 ShowReaderPage 页脚文案保持一致
    lv_label_set_text_fmt(reader_page_label_, "第 %d / %d 页%s", reader_current_page_ + 1,
                          reader_total_pages_, reader_font_degraded_ ? " · 内置字体" : "");
    lv_obj_invalidate(reader_page_label_);
}

void CustomEpdDisplay::SetHomeInfo(const HomeInfo& info) {
    DisplayLockGuard lock(this);
    if (info.weather_text != nullptr && home_weather_label_ != nullptr) {
        lv_label_set_text(home_weather_label_, info.weather_text);
        lv_obj_invalidate(home_weather_label_);
    }
    if (info.almanac_text != nullptr && home_almanac_label_ != nullptr) {
        lv_label_set_text(home_almanac_label_, info.almanac_text);
        lv_obj_invalidate(home_almanac_label_);
    }
}

// ---------------------------------------------------------------------------
// 待办事项页（数据经 GET /todos 云端同步，BOOT 双击与主页互切，按住 BOOT 说话）
// ---------------------------------------------------------------------------

void CustomEpdDisplay::EnsureTodoContainer() {
    if (todo_container_ != nullptr)
        return;
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t bg = lvgl_theme ? lvgl_theme->background_color() : lv_color_white();
    lv_color_t fg = lvgl_theme ? lvgl_theme->text_color() : lv_color_black();

    todo_container_ = lv_obj_create(lv_screen_active());
    lv_obj_set_size(todo_container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(todo_container_, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(todo_container_, 0, 0);
    lv_obj_set_style_pad_all(todo_container_, 0, 0);
    lv_obj_set_style_border_width(todo_container_, 0, 0);
    lv_obj_set_style_bg_color(todo_container_, bg, 0);
    lv_obj_set_style_bg_opa(todo_container_, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(todo_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(todo_container_, LV_LAYOUT_NONE, 0);
    lv_obj_remove_flag(todo_container_, LV_OBJ_FLAG_SCROLLABLE);

    // 标题行（文本由 RenderTodoList 按同步结果更新）
    todo_title_label_ = lv_label_create(todo_container_);
    lv_obj_set_width(todo_title_label_, LV_HOR_RES - 32);
    lv_obj_set_style_text_align(todo_title_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(todo_title_label_, fg, 0);
    lv_obj_align(todo_title_label_, LV_ALIGN_TOP_MID, 0, 52);

    // 列表容器：固定行高 cell 手排（LV_LAYOUT_NONE），每屏最多 6 个待办
    todo_list_ = lv_obj_create(todo_container_);
    lv_obj_set_size(todo_list_, LV_HOR_RES - 32, 520);
    lv_obj_align(todo_list_, LV_ALIGN_TOP_MID, 0, 96);
    lv_obj_set_style_radius(todo_list_, 0, 0);
    lv_obj_set_style_pad_all(todo_list_, 0, 0);
    lv_obj_set_style_border_width(todo_list_, 0, 0);
    lv_obj_set_style_bg_opa(todo_list_, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(todo_list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(todo_list_, LV_LAYOUT_NONE, 0);
    lv_obj_remove_flag(todo_list_, LV_OBJ_FLAG_SCROLLABLE);

    // 底行动态行：操作提示 / “正在聆听”提示 / 语音识别文字（超长打点截断，不滚动）
    todo_hint_label_ = lv_label_create(todo_container_);
    lv_label_set_long_mode(todo_hint_label_, LV_LABEL_LONG_DOT);  // 超长打点截断，不滚动
    lv_obj_set_width(todo_hint_label_, LV_HOR_RES - 32);
    lv_label_set_text(todo_hint_label_, "");
    lv_obj_set_style_text_color(todo_hint_label_, fg, 0);
    lv_obj_align(todo_hint_label_, LV_ALIGN_BOTTOM_MID, 0, -16);
}

// 底行动态文案：聆听 > 离线 > 操作提示（单行）
void CustomEpdDisplay::UpdateTodoHint() {
    if (todo_hint_label_ == nullptr)
        return;
    // 单行动态文案：聆听 > 离线 > 操作提示
    if (todo_listening_) {
        lv_label_set_text(todo_hint_label_, "正在聆听，请说话…");
    } else if (todo_offline_) {
        lv_label_set_text(todo_hint_label_, "离线模式 · 联网后自动同步");
    } else {
        lv_label_set_text(todo_hint_label_, "按住BOOT说话 · 按下拨轮完成待办 · 双击BOOT返回");
    }
}

void CustomEpdDisplay::RenderTodoList() {
    if (todo_container_ == nullptr || todo_list_ == nullptr)
        return;
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t fg = lvgl_theme ? lvgl_theme->text_color() : lv_color_black();

    // 标题：完成计数；离线态标注（离线）
    if (todo_status_.empty()) {
        char title[64];
        if (todo_offline_) {
            snprintf(title, sizeof(title), "待办事项（离线）");
        } else {
            snprintf(title, sizeof(title), "待办事项（今日已完成 %d）", todo_done_today_);
        }
        lv_label_set_text(todo_title_label_, title);
    } else {
        lv_label_set_text(todo_title_label_, "待办事项");
    }
    lv_obj_set_style_text_color(todo_title_label_, fg, 0);

    UpdateTodoHint();

    // 全量重建列表行（clean 重建模式）
    lv_obj_clean(todo_list_);
    if (!todo_status_.empty()) {
        // 占位提示（正在同步…/暂无待办/网络未连接/设备未绑定）
        lv_obj_t* status = lv_label_create(todo_list_);
        lv_label_set_text(status, todo_status_.c_str());
        lv_obj_set_style_text_color(status, fg, 0);
        lv_obj_align(status, LV_ALIGN_TOP_MID, 0, 290);
        lv_obj_invalidate(lv_screen_active());
        return;
    }
    // 固定行高布局：每屏最多 6 个待办（行高 80 + 间隙 8 = 6×80+5×8 = 520px），
    // 更多的靠视口滚动（选中行始终可见，循环选择）。待办文字单行截断显示。
    // 列表区 y 96..616，与底部 2 行引导（顶缘 ~704）间距 ~88px
    constexpr lv_coord_t kRowH = 80;
    constexpr lv_coord_t kRowGap = 8;
    const int total = (int)todo_items_.size();
    if (todo_selected_ >= total)
        todo_selected_ = 0;
    // 视口定位：选中行移出可见 6 行窗口时列表整体上/下移
    if (todo_selected_ < todo_scroll_offset_) {
        todo_scroll_offset_ = todo_selected_;
    } else if (todo_selected_ >= todo_scroll_offset_ + 6) {
        todo_scroll_offset_ = todo_selected_ - 5;
    }
    if (todo_scroll_offset_ < 0)
        todo_scroll_offset_ = 0;
    const int view_end = std::min(total, todo_scroll_offset_ + 6);
    lv_coord_t y = 0;
    for (int i = todo_scroll_offset_; i < view_end; ++i) {
        const bool selected = i == todo_selected_;
        lv_obj_t* row = lv_obj_create(todo_list_);
        lv_obj_set_size(row, LV_HOR_RES - 32, kRowH);
        lv_obj_align(row, LV_ALIGN_TOP_LEFT, 0, y);
        lv_obj_set_style_radius(row, 6, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_style_layout(row, LV_LAYOUT_NONE, 0);
        lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        if (selected) {
            // 选中行：纯黑底 + 白字（与主页/书架选中态一致）
            lv_obj_set_style_bg_color(row, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(row, 0, 0);
        } else {
            lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(row, 2, 0);
            lv_obj_set_style_border_color(row, fg, 0);
            lv_obj_set_style_border_opa(row, LV_OPA_COVER, 0);
        }

        // 勾选框：28x28 方框（本页仅展示未完成，按下即标记完成移除，框内恒空）
        lv_obj_t* box = lv_obj_create(row);
        lv_obj_set_size(box, 28, 28);
        lv_obj_align(box, LV_ALIGN_LEFT_MID, 12, 0);
        lv_obj_set_style_radius(box, 2, 0);
        lv_obj_set_style_pad_all(box, 0, 0);
        lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_layout(box, LV_LAYOUT_NONE, 0);
        lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_bg_opa(box, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(box, 2, 0);
        lv_obj_set_style_border_color(box, selected ? lv_color_white() : fg, 0);
        lv_obj_set_style_border_opa(box, LV_OPA_COVER, 0);

        // 待办文字：单行，超长打点截断（勾选框 28 + 边距，文字区约 380px）
        lv_obj_t* label = lv_label_create(row);
        lv_label_set_text(label, todo_items_[i].content.c_str());
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        lv_obj_set_width(label, 380);
        lv_obj_set_style_text_color(label, selected ? lv_color_white() : fg, 0);
        lv_obj_align(label, LV_ALIGN_LEFT_MID, 52, 0);
        y += kRowH + kRowGap;
    }
    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::ShowTodoPage() {
    DisplayLockGuard lock(this);
    if (todo_mode_ || !app_selector_mode_)
        return;  // 仅主页可进入（阅读/微信读书运行中不响应）

    todo_mode_ = true;
    todo_selected_ = 0;
    todo_scroll_offset_ = 0;
    todo_listening_ = false;
    todo_status_ = "正在同步…";  // 板级随后预填缓存并触发云端拉取
    todo_offline_ = false;
    EnsureTodoContainer();
    HideAppSelector();
    lv_obj_move_foreground(todo_container_);
    lv_obj_clear_flag(todo_container_, LV_OBJ_FLAG_HIDDEN);
    RenderTodoList();
}

void CustomEpdDisplay::HideTodoPage() {
    DisplayLockGuard lock(this);
    if (!todo_mode_)
        return;
    todo_mode_ = false;
    todo_listening_ = false;
    if (todo_container_ != nullptr)
        lv_obj_add_flag(todo_container_, LV_OBJ_FLAG_HIDDEN);
    ShowAppSelector();  // 恢复主页（内部递归加锁，安全）
}

void CustomEpdDisplay::SetTodoList(const std::vector<dolphink::TodoEntry>& items, int done_today,
                                   bool offline) {
    DisplayLockGuard lock(this);
    if (!todo_mode_)
        return;
    todo_items_.clear();
    for (const auto& t : items) {
        todo_items_.push_back({t.id, t.content});
    }
    // 全量保留云端列表（截断显示由 RenderTodoList 视口滚动承担——此前 resize
    // 截断会把超出可见行数的待办永久丢弃，勾选/同步都拿不到）
    todo_done_today_ = done_today;
    todo_status_.clear();
    todo_offline_ = offline;
    if (todo_selected_ >= (int)todo_items_.size())
        todo_selected_ = 0;
    RenderTodoList();
}

// 同步失败处理。offline=true 表示真离线（板级按 NetworkReady 判定，请求失败但
// 网络正常时为 false，避免误标“离线”）
void CustomEpdDisplay::SetTodoFetchFailed(bool offline) {
    DisplayLockGuard lock(this);
    if (!todo_mode_)
        return;
    if (offline) {
        if (!todo_items_.empty()) {
            // 已有本地缓存列表：保留展示，仅转离线提示
            todo_offline_ = true;
            todo_status_.clear();
        } else {
            todo_items_.clear();
            todo_done_today_ = 0;
            todo_status_ = "网络未连接";
            todo_offline_ = true;
        }
    } else if (todo_items_.empty()) {
        // 网络正常但请求失败（DNS/服务超时等）且无缓存可显示
        todo_status_ = "同步失败，请稍后重试";
        todo_offline_ = false;
    }
    // 其余情况（有缓存且网络正常）：保留原列表展示，不改状态
    todo_selected_ = 0;
    if (todo_selected_ >= (int)todo_items_.size())
        todo_selected_ = 0;
    RenderTodoList();
}

void CustomEpdDisplay::SetTodoUnauthorized() {
    DisplayLockGuard lock(this);
    if (!todo_mode_)
        return;
    todo_items_.clear();
    todo_done_today_ = 0;
    todo_status_ = "设备未绑定，请在网页端绑定";
    todo_offline_ = false;
    todo_selected_ = 0;
    RenderTodoList();
}

void CustomEpdDisplay::TodoToggleDone() {
    DisplayLockGuard lock(this);
    if (!todo_mode_ || !todo_status_.empty() || todo_items_.empty())
        return;
    if (todo_selected_ < 0 || todo_selected_ >= (int)todo_items_.size())
        return;

    // 本页只展示未完成：按下 = 标记完成，立即从列表移除（屏幕刷新在 2s 内），
    // 状态上报经回调交板级处理（入离线队列 + 联网上报）
    const long done_id = todo_items_[todo_selected_].id;
    todo_items_.erase(todo_items_.begin() + todo_selected_);
    if (todo_selected_ >= (int)todo_items_.size() && todo_selected_ > 0) {
        --todo_selected_;
    }
    todo_done_today_ += 1;  // 本地计数即时 +1，下次云端同步以服务端为准
    RenderTodoList();
    if (todo_done_cb_ != nullptr) {
        todo_done_cb_(todo_done_cb_ctx_, done_id);
    }
}

void CustomEpdDisplay::TodoSetListening(bool on) {
    DisplayLockGuard lock(this);
    if (!todo_mode_ || todo_listening_ == on)
        return;
    todo_listening_ = on;
    UpdateTodoHint();
}

void CustomEpdDisplay::TodoNavUp() {
    DisplayLockGuard lock(this);
    if (!todo_mode_ || todo_items_.empty())
        return;
    // 循环选择：顶行上拨回到底行（视口随 RenderTodoList 跳转）
    todo_selected_ = todo_selected_ > 0 ? todo_selected_ - 1 : (int)todo_items_.size() - 1;
    RenderTodoList();
}

void CustomEpdDisplay::TodoNavDown() {
    DisplayLockGuard lock(this);
    if (!todo_mode_ || todo_items_.empty())
        return;
    todo_selected_ = (todo_selected_ + 1) % (int)todo_items_.size();
    RenderTodoList();
}

void CustomEpdDisplay::ShowAppSelector() {
    DisplayLockGuard lock(this);
    if (app_selector_container_ == nullptr)
        return;
    app_selector_mode_ = true;
    reader_selector_mode_ = false;
    lv_obj_clear_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
    if (reader_selector_container_)
        lv_obj_add_flag(reader_selector_container_, LV_OBJ_FLAG_HIDDEN);  // 关闭二级页
    HideSelectorHint();          // 清除二级页顶部残留提示与未到期的隐藏 timer
    HideBookshelfHint();         // 清除书架页顶部残留提示与未到期的隐藏 timer
    HideWeReadLaunchProgress();  // 回到主页：清除上次启动残留的边框进度
    if (content_)
        lv_obj_add_flag(content_, LV_OBJ_FLAG_HIDDEN);  // 隐藏对话区
    UpdateAppSelectorHighlight();
    // 回首页：非首页期间状态可能已变（只记录了阶段没切图），按最近阶段补摆
    // 中心 emoji（判重保证无变化不刷屏）。清记账强制重解析，覆盖贴纸同步落盘
    // 后进入的场景（NotifyEmojiSyncUpdated 在非首页被跳过）
    home_emoji_applied_key_.clear();
    ApplyHomeEmojiForPhase();
    // 标记全屏脏区域，让 LVGL 下一次刷新用局部刷新覆盖旧内容（不闪烁）
    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::HideAppSelector() {
    DisplayLockGuard lock(this);
    if (app_selector_container_ == nullptr)
        return;
    app_selector_mode_ = false;
    reader_selector_mode_ = false;
    lv_obj_add_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
    if (reader_selector_container_)
        lv_obj_add_flag(reader_selector_container_, LV_OBJ_FLAG_HIDDEN);
    HideSelectorHint();  // 清除二级页顶部残留提示与未到期的隐藏 timer
    HideWeReadLaunchProgress();
    if (content_)
        lv_obj_clear_flag(content_, LV_OBJ_FLAG_HIDDEN);  // 显示对话区
    // 标记全屏脏区域，让 LVGL 下一次刷新用局部刷新覆盖旧内容（不闪烁）
    lv_obj_invalidate(lv_screen_active());
}

// 微信读书启动进度条：图标上方一条横线，从左到右随书架准备进度填充。
// percent<0 = 启动已接收（先给 5% 短线作即时反馈，之后随真实进度平滑充到 100%）。
// 主宫格（app_boxes_[0]）与三方阅读二级页（reader_boxes_[0]）两处生效：进度条
// 挂在当前可见选择页的微信读书图标上方，两页互斥，按模式重挂父容器（进度回调
// 持续到达时会自然跟随用户切页）。位置/厚度固定、宽度单调增长，set_size 的失效
// 区域即增量，无残留像素问题。小面积局部刷新依赖 flush_cb 的局部刷新修复
// （按屏幕坐标取 framebuffer）。
void CustomEpdDisplay::ShowWeReadLaunchProgress(int percent) {
    DisplayLockGuard lock(this);
    lv_obj_t* container = nullptr;
    lv_obj_t* box = nullptr;
    if (app_selector_mode_ && app_boxes_[0] != nullptr) {
        container = app_selector_container_;
        box = app_boxes_[0];
    } else if (reader_selector_mode_ && reader_boxes_[0] != nullptr) {
        container = reader_selector_container_;
        box = reader_boxes_[0];
    } else {
        return;  // 两个选择页均不可见：无挂载点，丢弃本次进度
    }
    if (percent > 100)
        percent = 100;

    constexpr lv_coord_t kMargin = 4;     // 与图标卡片的间隙
    constexpr lv_coord_t kThickness = 5;  // 进度线厚度
    constexpr int kStartPercent = 5;      // 启动确认短线宽度（%）
    const int mapped =
        percent < 0 ? kStartPercent : (kStartPercent + (100 - kStartPercent) * percent / 100);

    if (launch_bar_ == nullptr) {
        launch_bar_ = lv_obj_create(container);
        lv_obj_remove_flag(launch_bar_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(launch_bar_, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_set_style_radius(launch_bar_, 0, 0);
        lv_obj_set_style_border_width(launch_bar_, 0, 0);
        lv_obj_set_style_bg_color(launch_bar_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(launch_bar_, LV_OPA_COVER, 0);
        lv_obj_set_scrollbar_mode(launch_bar_, LV_SCROLLBAR_MODE_OFF);
    } else if (lv_obj_get_parent(launch_bar_) != container) {
        lv_obj_set_parent(launch_bar_, container);  // 跟随当前可见页
    }
    const lv_coord_t bx = lv_obj_get_x(box);
    const lv_coord_t by = lv_obj_get_y(box);
    const lv_coord_t bw = lv_obj_get_width(box);
    const lv_coord_t w = (lv_coord_t)((int32_t)bw * mapped / 100);
    lv_obj_set_pos(launch_bar_, bx, by - kMargin - kThickness);
    lv_obj_set_size(launch_bar_, w, kThickness);
    lv_obj_clear_flag(launch_bar_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(launch_bar_);
}

void CustomEpdDisplay::HideWeReadLaunchProgress() {
    if (launch_bar_ != nullptr) {
        lv_obj_add_flag(launch_bar_, LV_OBJ_FLAG_HIDDEN);
    }
}

void CustomEpdDisplay::SelectNextApp() {
    DisplayLockGuard lock(this);
    // 顺时针路径：左上0 → 右上1 → 右下3 → 左下2 → 回左上0
    static const int cw_order[APP_COUNT] = {0, 1, 3, 2};
    static const int grid_to_cw[APP_COUNT] = {0, 1, 3, 2};
    int cw_idx = grid_to_cw[selected_app_];
    cw_idx = (cw_idx + 1) % APP_COUNT;
    selected_app_ = cw_order[cw_idx];
    UpdateAppSelectorHighlight();
}

void CustomEpdDisplay::SelectPrevApp() {
    DisplayLockGuard lock(this);
    // 逆时针顺序：0→2→3→1→0
    static const int cw_order[APP_COUNT] = {0, 1, 3, 2};
    static const int grid_to_cw[APP_COUNT] = {0, 1, 3, 2};
    int cw_idx = grid_to_cw[selected_app_];
    cw_idx = (cw_idx + APP_COUNT - 1) % APP_COUNT;
    selected_app_ = cw_order[cw_idx];
    UpdateAppSelectorHighlight();
}

void CustomEpdDisplay::ShowReaderSelector() {
    DisplayLockGuard lock(this);
    if (reader_selector_container_ == nullptr)
        return;
    app_selector_mode_ = false;
    reader_selector_mode_ = true;
    lv_obj_add_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(reader_selector_container_, LV_OBJ_FLAG_HIDDEN);
    UpdateReaderSelectorHighlight();
    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::ReaderNavUp() {
    DisplayLockGuard lock(this);
    if (!reader_selector_mode_)
        return;
    reader_selected_ = 0;  // 上拨选左侧（微信读书）
    UpdateReaderSelectorHighlight();
}

void CustomEpdDisplay::ReaderNavDown() {
    DisplayLockGuard lock(this);
    if (!reader_selector_mode_)
        return;
    reader_selected_ = 1;  // 下拨选右侧（番茄小说）
    UpdateReaderSelectorHighlight();
}

void CustomEpdDisplay::UpdateReaderSelectorHighlight() {
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t text_color = lvgl_theme ? lvgl_theme->text_color() : lv_color_black();

    for (int i = 0; i < 2; i++) {
        if (reader_boxes_[i] == nullptr)
            continue;
        if (i == reader_selected_) {
            // 选中项：纯黑底 + 白字（与主宫格选中态一致）
            lv_obj_set_style_border_width(reader_boxes_[i], 2, 0);
            lv_obj_set_style_bg_opa(reader_boxes_[i], LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(reader_boxes_[i], lv_color_black(), 0);
            if (reader_labels_[i]) {
                lv_obj_set_style_text_color(reader_labels_[i], lv_color_white(), 0);
            }
        } else {
            lv_obj_set_style_border_width(reader_boxes_[i], 2, 0);
            lv_obj_set_style_bg_opa(reader_boxes_[i], LV_OPA_TRANSP, 0);
            if (reader_labels_[i]) {
                lv_obj_set_style_text_color(reader_labels_[i], text_color, 0);
            }
        }
    }
}

void CustomEpdDisplay::SetChatMessage(const char* role, const char* content) {
    if (!setup_ui_called_) {
        ESP_LOGW(TAG, "SetChatMessage('%s', '%s') called before SetupUI() - message will be lost!",
                 role, content);
    }
    DisplayLockGuard lock(this);

    // "system" 角色：路由到状态栏（通知/告警），不进对话区
    if (strcmp(role, "system") == 0) {
        if (content == nullptr || content[0] == '\0') {
            // 空内容视为清屏信号
            ClearChatMessages();
        } else if (status_label_ != nullptr) {
            lv_label_set_text(status_label_, content);
        }
        return;
    }

    // "user" 角色：语音输入，缓存并显示在下方居右
    if (strcmp(role, "user") == 0) {
        std::string text = (content != nullptr) ? content : "";
        if (todo_mode_ && todo_hint_label_ != nullptr) {
            // 待办页：底行显示语音识别文字（超长打点截断）
            lv_label_set_text(todo_hint_label_, text.c_str());
            return;
        }
        if (reading_mode_ == kReadingReader && reader_book_id_ > 0 && !reader_menu_active_ &&
            reader_voice_label_ != nullptr) {
            // 云端书正文页（语音跳转）：识别文字显示在顶部状态行，不进对话区
            lv_label_set_text(reader_voice_label_, text.c_str());
            return;
        }
        if (transcript_mode_) {
            // AI录音转写：追加显示，满一页自动清空重开
            AppendTranscriptText(text);
            return;
        }
        last_user_input_ = text;
        new_round_pending_ = true;  // 标记有用户输入，等待新一轮 AI 响应时刷新
        if (chat_message_label_user_ != nullptr) {
            lv_label_set_text(chat_message_label_user_, last_user_input_.c_str());
        }
        return;
    }

    // "assistant" 角色：AI 输出，显示在上方居左
    if (strcmp(role, "assistant") == 0) {
        // 待办页：AI 回复前语音 MCP 增删待办已执行完，此刻触发板级重拉列表，
        // 让语音添加/删除的结果立即反映到页面
        if (todo_mode_ && todo_refresh_cb_ != nullptr) {
            todo_refresh_cb_(todo_refresh_ctx_);
        }
        // 新一轮对话：检测到之前有用户输入，整屏刷新
        if (new_round_pending_) {
            if (chat_message_label_ != nullptr) {
                lv_label_set_text(chat_message_label_, "");
            }
            if (chat_message_label_user_ != nullptr) {
                lv_label_set_text(chat_message_label_user_, last_user_input_.c_str());
            }
            new_round_pending_ = false;
        }
        if (chat_message_label_ != nullptr) {
            lv_label_set_text(chat_message_label_, content != nullptr ? content : "");
        }
        return;
    }

    // 其它未知角色：回退到 AI label
    if (chat_message_label_ != nullptr) {
        lv_label_set_text(chat_message_label_, content != nullptr ? content : "");
    }
}

void CustomEpdDisplay::SetEmotion(const char* emotion) {
    if (emotion == nullptr)
        emotion = "";
    DisplayLockGuard lock(this);
    home_emoji_emotion_ = emotion;
    // §2.3 决策表：情绪图仅在 AI 播报中生效——状态图优先（聆听/连接不被情绪覆盖），
    // 空闲回内置读书海豚。其余阶段只缓存 emotion（Application 在 Idle/Connecting/
    // Listening 状态切换时会以 "neutral" 重置，供进入 Speaking 时取用）
    if (!app_selector_mode_ || home_emoji_phase_ != HomeEmojiPhase::kSpeaking) {
        return;
    }
    ApplyHomeEmojiForPhase();
}

// ---------------------------------------------------------------------------
// 首页中心 emoji 贴纸（协议见 docs/首页emoji贴纸下发协议.md）：
//  - 阶段机由 SetStatus 的状态栏文本关键词驱动（LISTENING→listening、CONNECTING→
//    thinking、SPEAKING→情绪 key/speaking、其余→内置海豚），SetEmotion 缓存
//    LLM emotion 供 Speaking 阶段取用（thinking 视为状态沿用 thinking 贴纸）；
//  - 切图仅主宫格首页可见时执行（转写页/阅读/待办/屏保等页面状态栏逻辑不受
//    污染）；非首页期间只记录阶段，回首页（ShowAppSelector 路径）按最近阶段
//    补摆图；
//  - 回退链（协议 §2.3）：key 贴纸（TF 卡/emoji_sync PSRAM 缓存）→ 情绪 key
//    回退 neutral → 内置读书海豚。判重 + src 指针比对，无变化不刷墨水屏。
// ---------------------------------------------------------------------------

// emotion → 贴纸 key 映射（协议 §2.2）：thinking 视为状态类直接沿用 thinking；
// happy 系 → happy；sad/crying → sad；其余（neutral/angry/surprised/sleepy 等）
// → neutral；空 → 空（调用方回退 speaking 状态图）
static std::string HomeEmotionToKey(const char* emotion) {
    if (emotion == nullptr || *emotion == '\0')
        return "";
    if (strcmp(emotion, "thinking") == 0)
        return "thinking";
    static const char* const kHappySet[] = {"happy", "laughing",  "loving",  "delicious",
                                            "cool",  "confident", "relaxed", "winking"};
    for (const char* e : kHappySet) {
        if (strcmp(emotion, e) == 0)
            return "happy";
    }
    if (strcmp(emotion, "sad") == 0 || strcmp(emotion, "crying") == 0)
        return "sad";
    return "neutral";
}

// SetStatus 联动：更新阶段机并按需切中心图。阶段判定始终执行（回首页按最近
// 阶段补摆图），切图仅首页可见时做。调用方（Application 主任务）无锁进入，
// LVGL 操作内部持显示锁（递归锁，与上方基类 SetStatus 嵌套安全）
void CustomEpdDisplay::TrackHomeEmojiPhase(const char* status) {
    if (status == nullptr)
        return;
    HomeEmojiPhase phase = HomeEmojiPhase::kIdle;
    // 关键词包含判定（状态文本即 Lang 常量，包含匹配兼容后缀变化）
    if (strstr(status, Lang::Strings::LISTENING) != nullptr) {
        phase = HomeEmojiPhase::kListening;
    } else if (strstr(status, Lang::Strings::CONNECTING) != nullptr) {
        phase = HomeEmojiPhase::kConnecting;
    } else if (strstr(status, Lang::Strings::SPEAKING) != nullptr) {
        phase = HomeEmojiPhase::kSpeaking;
    }
    home_emoji_phase_ = phase;
    if (!app_selector_mode_) {
        return;  // 非首页：只记录阶段
    }
    DisplayLockGuard lock(this);
    ApplyHomeEmojiForPhase();
}

// 按当前阶段解析 key 并切图（需持显示锁）
void CustomEpdDisplay::ApplyHomeEmojiForPhase() {
    std::string key;
    switch (home_emoji_phase_) {
        case HomeEmojiPhase::kListening:
            key = "listening";
            break;
        case HomeEmojiPhase::kConnecting:
            key = "thinking";
            break;
        case HomeEmojiPhase::kSpeaking: {
            std::string emo = HomeEmotionToKey(home_emoji_emotion_.c_str());
            key = emo.empty() ? "speaking" : emo;  // 无情绪 → speaking 状态图
            break;
        }
        case HomeEmojiPhase::kIdle:
        default:
            key.clear();  // 首页空闲：内置读书海豚（会话未激活中心图保持常态）
            break;
    }
    ApplyHomeEmojiByKey(key);
}

// key → 贴纸/回退链切图（需持显示锁；仅首页可见时由调用方进入）
void CustomEpdDisplay::ApplyHomeEmojiByKey(const std::string& key) {
    if (home_emoji_img_ == nullptr)
        return;
    if (key == home_emoji_applied_key_)
        return;  // 与当前显示一致：不重复刷（墨水屏局刷也有成本）
    const bool is_emotion_key = key != "listening" && key != "speaking" && key != "thinking";
    const lv_img_dsc_t* target = nullptr;
    std::string applied;
    if (!key.empty()) {
        // TF 卡贴纸（emoji_sync 解码缓存，PSRAM 常驻缓冲不被释放）
        const LvglImage* sticker = nullptr;
        if (emoji_sync::GetDecodedSticker(key.c_str(), &sticker)) {
            target = sticker->image_dsc();
            applied = key;
        } else if (is_emotion_key && emoji_sync::GetDecodedSticker("neutral", &sticker)) {
            target = sticker->image_dsc();  // 情绪 key 缺失回退 neutral（协议 §2.3）
            applied = "neutral";
        }
    }
    if (target == nullptr && home_emoji_image_ != nullptr) {
        target = home_emoji_image_->image_dsc();  // 内置兜底；未解码成功则保持现状
        applied.clear();
    }
    if (target == nullptr)
        return;
    if (target == lv_img_get_src(home_emoji_img_)) {
        home_emoji_applied_key_ = applied;  // 目标图与当前 src 相同：仅记账不重刷
        return;
    }
    lv_img_set_src(home_emoji_img_, target);
    home_emoji_applied_key_ = applied;
}

void CustomEpdDisplay::SetHomeEmojiByKey(const char* key) {
    DisplayLockGuard lock(this);
    if (!app_selector_mode_)
        return;  // 仅首页可见时执行
    ApplyHomeEmojiByKey(key != nullptr ? key : "");
}

void CustomEpdDisplay::NotifyEmojiSyncUpdated() {
    DisplayLockGuard lock(this);
    if (!app_selector_mode_)
        return;
    home_emoji_applied_key_.clear();  // 允许重解析（此前回退内置的场景 key 为空会被判重跳过）
    ApplyHomeEmojiForPhase();
}

void CustomEpdDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    if (chat_message_label_ != nullptr) {
        lv_label_set_text(chat_message_label_, "");
    }
    if (chat_message_label_user_ != nullptr) {
        lv_label_set_text(chat_message_label_user_, "");
    }
    last_user_input_.clear();
    new_round_pending_ = false;
    transcript_text_.clear();  // AI录音转写累积一并清空
}

// 转写模式下状态栏 speaking 显示为「转写中」（其余状态文本原样透传）
void CustomEpdDisplay::SetStatus(const char* status) {
    // 转写模式全程处于 Listening（不进 Speaking），两种状态统一显示为「转写中」
    if (transcript_mode_ && status != nullptr &&
        (strcmp(status, Lang::Strings::SPEAKING) == 0 ||
         strcmp(status, Lang::Strings::LISTENING) == 0)) {
        status = "转写中";
    }
    LvglDisplay::SetStatus(status);
    // 首页中心 emoji 状态联动（§2.3 决策表）：非首页只记录阶段不切图，其他页面
    // 状态栏逻辑不受影响
    TrackHomeEmojiPhase(status);
}

// AI录音转写显示模式开关：只保留一个消息框（隐藏上框，下框扩到整个对话区），退出恢复双框
void CustomEpdDisplay::SetTranscriptMode(bool enable) {
    DisplayLockGuard lock(this);
    transcript_mode_ = enable;
    transcript_text_.clear();
    if (chat_message_label_user_ != nullptr) {
        lv_label_set_text(chat_message_label_user_, "");
    }
    if (ai_box_ == nullptr || user_box_ == nullptr) {
        return;
    }

    // 复算 SetupUI 的对话区布局参数（本地变量无法直接复用）
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t fg = lvgl_theme ? lvgl_theme->text_color() : lv_color_black();
    lv_coord_t line_h =
        (lvgl_theme && lvgl_theme->text_font()) ? lvgl_theme->text_font()->font()->line_height : 20;
    lv_coord_t spacing4 = lvgl_theme ? lvgl_theme->spacing(4) : 4;
    lv_coord_t side_pad = spacing4;
    lv_coord_t box_gap = lvgl_theme ? lvgl_theme->spacing(2) : 2;
    lv_coord_t top_bar_h = line_h + spacing4;
    lv_coord_t content_h = LV_VER_RES - top_bar_h;
    lv_coord_t box_h = content_h / 2;

    if (enable) {
        lv_obj_add_flag(ai_box_, LV_OBJ_FLAG_HIDDEN);
        // 底部保留“转写记录”按钮区：转写框缩短，按钮置于其下（拨轮按下 = 点击）
        lv_coord_t btn_h = line_h + spacing4;
        lv_coord_t user_h = content_h - box_gap * 2 - btn_h - box_gap;
        lv_obj_set_size(user_box_, LV_HOR_RES - side_pad * 2, user_h);
        lv_obj_align(user_box_, LV_ALIGN_TOP_LEFT, side_pad, top_bar_h + box_gap);
        if (transcript_record_btn_ == nullptr) {
            transcript_record_btn_ = lv_obj_create(lv_obj_get_parent(user_box_));
            lv_obj_set_size(transcript_record_btn_, LV_HOR_RES - side_pad * 2, btn_h);
            lv_obj_set_style_radius(transcript_record_btn_, btn_h / 2, 0);
            lv_obj_set_style_pad_all(transcript_record_btn_, 0, 0);
            lv_obj_set_style_layout(transcript_record_btn_, LV_LAYOUT_NONE, 0);
            lv_obj_set_scrollbar_mode(transcript_record_btn_, LV_SCROLLBAR_MODE_OFF);
            lv_obj_remove_flag(transcript_record_btn_, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_style_bg_opa(transcript_record_btn_, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(transcript_record_btn_, 2, 0);
            lv_obj_set_style_border_color(transcript_record_btn_, fg, 0);
            lv_obj_set_style_border_opa(transcript_record_btn_, LV_OPA_COVER, 0);
            lv_obj_t* btn_label = lv_label_create(transcript_record_btn_);
            lv_label_set_text(btn_label, "按下拨轮查看转写记录");
            lv_obj_set_style_text_color(btn_label, fg, 0);
            lv_obj_center(btn_label);
        }
        lv_obj_align(transcript_record_btn_, LV_ALIGN_TOP_LEFT, side_pad,
                     top_bar_h + box_gap + user_h + box_gap);
        lv_obj_clear_flag(transcript_record_btn_, LV_OBJ_FLAG_HIDDEN);
    } else {
        if (transcript_record_btn_ != nullptr) {
            lv_obj_add_flag(transcript_record_btn_, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_clear_flag(ai_box_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(user_box_, LV_HOR_RES - side_pad * 2, box_h - box_gap);
        lv_obj_align(user_box_, LV_ALIGN_BOTTOM_LEFT, side_pad, -box_gap);
    }
    lv_obj_invalidate(lv_screen_active());
}

// 追加一句转写文本到 user 气泡；若超出 user_box_ 可视高度则清空重开（满页自动刷新）
// 先设置再测量再回退，全程在同一个锁内完成，LVGL 只会渲染最终状态，无中间帧
void CustomEpdDisplay::AppendTranscriptText(const std::string& text) {
    if (text.empty() || chat_message_label_user_ == nullptr || user_box_ == nullptr) {
        return;
    }
    std::string next = transcript_text_.empty() ? text : transcript_text_ + "\n" + text;
    lv_label_set_text(chat_message_label_user_, next.c_str());
    lv_obj_update_layout(chat_message_label_user_);
    if (lv_obj_get_height(chat_message_label_user_) > lv_obj_get_content_height(user_box_)) {
        next = text;  // 满页：只保留最新一句，重新开始
        lv_label_set_text(chat_message_label_user_, next.c_str());
    }
    transcript_text_ = std::move(next);
}

// ---------------------------------------------------------------------------
// AI录音转写记录浏览：转写页底部“转写记录”按钮进入（拨轮按下 = 点击）。
// 列表视图：/sdcard/records/*.txt 按时间新→旧，拨轮上下选择、按下查看详情；
// 详情视图：整篇转写文本（64KB 截断），拨轮上下翻页；
// BOOT：详情→列表→关闭回转写页。覆盖层盖在转写页上，转写后台继续。
// 注：以下私有方法均假定调用方已持显示锁。
// ---------------------------------------------------------------------------

static constexpr char kRecordDir[] = "/sdcard/records";

// rec_YYYYmmdd_HHMMSS.txt → "YYYY-MM-DD HH:MM:SS"（不符合命名规则的文件原样显示）
static std::string RecordLabelFromName(const std::string& name) {
    if (name.size() < 21 || name.compare(0, 4, "rec_") != 0)
        return name;
    const std::string d = name.substr(4, 8);
    const std::string t = name.substr(13, 6);
    if (d.find_first_not_of("0123456789") != std::string::npos ||
        t.find_first_not_of("0123456789") != std::string::npos) {
        return name;
    }
    return d.substr(0, 4) + "-" + d.substr(4, 2) + "-" + d.substr(6, 2) + " " + t.substr(0, 2) +
           ":" + t.substr(2, 2) + ":" + t.substr(4, 2);
}

void CustomEpdDisplay::ScanRecordFiles() {
    record_paths_.clear();
    record_labels_.clear();
    if (!MountSdCard())
        return;
    std::vector<std::string> names;
    DIR* dir = opendir(kRecordDir);
    if (dir != nullptr) {
        struct dirent* e;
        while ((e = readdir(dir)) != nullptr) {
            std::string name(e->d_name);
            if (name.size() > 4 && name.compare(name.size() - 4, 4, ".txt") == 0) {
                names.push_back(std::move(name));
            }
        }
        closedir(dir);
    }
    std::sort(names.begin(), names.end(), std::greater<std::string>());  // 新→旧
    for (auto& name : names) {
        record_labels_.push_back(RecordLabelFromName(name));
        record_paths_.push_back(std::string(kRecordDir) + "/" + name);
    }
}

void CustomEpdDisplay::EnsureRecordContainer() {
    if (record_container_ != nullptr)
        return;
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t bg = lvgl_theme ? lvgl_theme->background_color() : lv_color_white();
    lv_color_t fg = lvgl_theme ? lvgl_theme->text_color() : lv_color_black();

    record_container_ = lv_obj_create(lv_screen_active());
    lv_obj_set_size(record_container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(record_container_, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(record_container_, 0, 0);
    lv_obj_set_style_pad_all(record_container_, 0, 0);
    lv_obj_set_style_border_width(record_container_, 0, 0);
    lv_obj_set_style_bg_color(record_container_, bg, 0);
    lv_obj_set_style_bg_opa(record_container_, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(record_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(record_container_, LV_LAYOUT_NONE, 0);
    lv_obj_remove_flag(record_container_, LV_OBJ_FLAG_SCROLLABLE);

    // 标题行（文本由 RenderRecordList 按记录数更新）
    record_title_label_ = lv_label_create(record_container_);
    lv_obj_set_width(record_title_label_, LV_HOR_RES - 32);
    lv_obj_set_style_text_align(record_title_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(record_title_label_, fg, 0);
    lv_obj_align(record_title_label_, LV_ALIGN_TOP_MID, 0, 52);

    // 列表容器：kRecordPageSize 行 cell 手排（LV_LAYOUT_NONE）
    record_list_ = lv_obj_create(record_container_);
    lv_obj_set_size(record_list_, LV_HOR_RES - 32, 560);
    lv_obj_align(record_list_, LV_ALIGN_TOP_MID, 0, 96);
    lv_obj_set_style_radius(record_list_, 0, 0);
    lv_obj_set_style_pad_all(record_list_, 0, 0);
    lv_obj_set_style_border_width(record_list_, 0, 0);
    lv_obj_set_style_bg_opa(record_list_, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(record_list_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(record_list_, LV_LAYOUT_NONE, 0);
    lv_obj_remove_flag(record_list_, LV_OBJ_FLAG_SCROLLABLE);

    // 底部操作提示
    record_hint_label_ = lv_label_create(record_container_);
    lv_label_set_text(record_hint_label_, "拨轮选择 · 按下查看 · BOOT 返回");
    lv_obj_set_style_text_color(record_hint_label_, fg, 0);
    lv_obj_align(record_hint_label_, LV_ALIGN_BOTTOM_MID, 0, -16);

    // 详情视图：可滚动整篇文本，默认隐藏盖在列表上
    record_detail_box_ = lv_obj_create(record_container_);
    lv_obj_set_size(record_detail_box_, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(record_detail_box_, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(record_detail_box_, 0, 0);
    lv_obj_set_style_pad_all(record_detail_box_, 0, 0);
    lv_obj_set_style_border_width(record_detail_box_, 0, 0);
    lv_obj_set_style_bg_color(record_detail_box_, bg, 0);
    lv_obj_set_style_bg_opa(record_detail_box_, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(record_detail_box_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(record_detail_box_, LV_LAYOUT_NONE, 0);
    lv_obj_add_flag(record_detail_box_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t* detail_title = lv_label_create(record_detail_box_);
    lv_label_set_text(detail_title, "转写记录详情");
    lv_obj_set_style_text_color(detail_title, fg, 0);
    lv_obj_align(detail_title, LV_ALIGN_TOP_MID, 0, 12);

    record_detail_label_ = lv_label_create(record_detail_box_);
    lv_obj_set_width(record_detail_label_, LV_HOR_RES - 32);
    lv_obj_align(record_detail_label_, LV_ALIGN_TOP_MID, 0, 12 + 40);
    lv_label_set_long_mode(record_detail_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(record_detail_label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_set_style_text_color(record_detail_label_, fg, 0);
}

void CustomEpdDisplay::RenderRecordList() {
    if (record_container_ == nullptr || record_list_ == nullptr)
        return;
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t fg = lvgl_theme ? lvgl_theme->text_color() : lv_color_black();

    char title[48];
    snprintf(title, sizeof(title), "转写记录（%d）", (int)record_paths_.size());
    lv_label_set_text(record_title_label_, title);

    // 全量重建可见行（clean 重建模式，与待办页一致）
    lv_obj_clean(record_list_);
    if (record_paths_.empty()) {
        lv_obj_t* empty = lv_label_create(record_list_);
        lv_label_set_text(empty, "暂无转写记录");
        lv_obj_set_style_text_color(empty, fg, 0);
        lv_obj_center(empty);
        lv_obj_invalidate(lv_screen_active());
        return;
    }

    // 调整可见窗口，保证选中行在 [record_top_, record_top_+kRecordPageSize) 内
    if (record_selected_ < record_top_)
        record_top_ = record_selected_;
    if (record_selected_ >= record_top_ + kRecordPageSize) {
        record_top_ = record_selected_ - kRecordPageSize + 1;
    }
    constexpr lv_coord_t kRowH = 84;
    constexpr lv_coord_t kRowGap = 8;
    const int end = std::min((int)record_paths_.size(), record_top_ + kRecordPageSize);
    for (int i = record_top_; i < end; ++i) {
        const bool selected = i == record_selected_;
        lv_obj_t* row = lv_obj_create(record_list_);
        lv_obj_set_size(row, LV_HOR_RES - 32, kRowH);
        lv_obj_align(row, LV_ALIGN_TOP_LEFT, 0, (i - record_top_) * (kRowH + kRowGap));
        lv_obj_set_style_radius(row, 6, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_style_layout(row, LV_LAYOUT_NONE, 0);
        lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        if (selected) {
            // 选中行：纯黑底 + 白字（与主页/书架/待办选中态一致）
            lv_obj_set_style_bg_color(row, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(row, 0, 0);
        } else {
            lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(row, 2, 0);
            lv_obj_set_style_border_color(row, fg, 0);
            lv_obj_set_style_border_opa(row, LV_OPA_COVER, 0);
        }
        lv_obj_t* label = lv_label_create(row);
        lv_label_set_text(label, record_labels_[i].c_str());
        lv_obj_set_style_text_color(label, selected ? lv_color_white() : fg, 0);
        lv_obj_align(label, LV_ALIGN_LEFT_MID, 16, 0);
    }
    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::ShowRecordListPage() {
    DisplayLockGuard lock(this);
    if (!transcript_mode_ || record_browse_mode_)
        return;  // 仅转写页内可进入
    ScanRecordFiles();
    record_selected_ = 0;
    record_top_ = 0;
    record_browse_mode_ = true;
    record_detail_ = false;
    EnsureRecordContainer();
    lv_obj_add_flag(record_detail_box_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(record_container_);
    lv_obj_clear_flag(record_container_, LV_OBJ_FLAG_HIDDEN);
    RenderRecordList();
}

void CustomEpdDisplay::HideRecordListPage() {
    DisplayLockGuard lock(this);
    if (!record_browse_mode_)
        return;
    record_browse_mode_ = false;
    record_detail_ = false;
    if (record_container_ != nullptr) {
        lv_obj_add_flag(record_container_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::RecordNavUp() {
    DisplayLockGuard lock(this);
    if (!record_browse_mode_)
        return;
    if (record_detail_) {
        if (record_detail_box_ != nullptr) {
            lv_coord_t pos = lv_obj_get_scroll_y(record_detail_box_);
            lv_obj_scroll_to_y(record_detail_box_, pos - (LV_VER_RES - 120), LV_ANIM_OFF);
        }
        return;
    }
    if (record_selected_ > 0) {
        --record_selected_;
        RenderRecordList();
    }
}

void CustomEpdDisplay::RecordNavDown() {
    DisplayLockGuard lock(this);
    if (!record_browse_mode_)
        return;
    if (record_detail_) {
        if (record_detail_box_ != nullptr) {
            lv_coord_t pos = lv_obj_get_scroll_y(record_detail_box_);
            lv_obj_scroll_to_y(record_detail_box_, pos + (LV_VER_RES - 120), LV_ANIM_OFF);
        }
        return;
    }
    if (record_selected_ < (int)record_paths_.size() - 1) {
        ++record_selected_;
        RenderRecordList();
    }
}

void CustomEpdDisplay::RecordPress() {
    DisplayLockGuard lock(this);
    if (!record_browse_mode_ || record_detail_ || record_paths_.empty())
        return;
    if (record_selected_ < 0 || record_selected_ >= (int)record_paths_.size())
        return;
    ShowRecordDetail();
}

void CustomEpdDisplay::ShowRecordDetail() {
    // 需持显示锁；超长记录截断 64KB，避免 label 内存无界
    FILE* f = fopen(record_paths_[record_selected_].c_str(), "rb");
    std::string text;
    if (f != nullptr) {
        char buf[1024];
        while (text.size() < 64 * 1024) {
            size_t n = fread(buf, 1, sizeof(buf), f);
            if (n == 0)
                break;
            text.append(buf, n);
        }
        fclose(f);
    }
    if (text.empty())
        text = "（空记录）";
    EnsureRecordContainer();
    lv_label_set_text(record_detail_label_, text.c_str());
    lv_obj_scroll_to_y(record_detail_box_, 0, LV_ANIM_OFF);
    record_detail_ = true;
    lv_obj_clear_flag(record_detail_box_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(record_detail_box_);
    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::RecordBack() {
    DisplayLockGuard lock(this);
    if (!record_browse_mode_)
        return;
    if (record_detail_) {
        // 详情 → 列表
        record_detail_ = false;
        if (record_detail_box_ != nullptr) {
            lv_obj_add_flag(record_detail_box_, LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_invalidate(lv_screen_active());
        return;
    }
    // 列表 → 关闭回转写页
    record_browse_mode_ = false;
    if (record_container_ != nullptr) {
        lv_obj_add_flag(record_container_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    (void)image;  // 竖屏 UI 不支持预览图片显示
}

void CustomEpdDisplay::SetTheme(Theme* theme) {
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(theme);

    lv_obj_t* screen = lv_screen_active();

    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    if (text_font->line_height >= 40) {
        if (mute_label_)
            lv_obj_set_style_text_font(mute_label_, large_icon_font, 0);
        if (battery_label_)
            lv_obj_set_style_text_font(battery_label_, large_icon_font, 0);
        if (network_label_)
            lv_obj_set_style_text_font(network_label_, large_icon_font, 0);
    } else {
        if (mute_label_)
            lv_obj_set_style_text_font(mute_label_, icon_font, 0);
        if (battery_label_)
            lv_obj_set_style_text_font(battery_label_, icon_font, 0);
        if (network_label_)
            lv_obj_set_style_text_font(network_label_, icon_font, 0);
    }

    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lvgl_theme->text_color(), 0);

    if (lvgl_theme->background_image() != nullptr) {
        if (container_)
            lv_obj_set_style_bg_image_src(container_, lvgl_theme->background_image()->image_dsc(),
                                          0);
    } else {
        if (container_) {
            lv_obj_set_style_bg_image_src(container_, nullptr, 0);
            lv_obj_set_style_bg_color(container_, lvgl_theme->background_color(), 0);
        }
    }

    if (top_bar_) {
        lv_obj_set_style_bg_opa(top_bar_, LV_OPA_50, 0);
        lv_obj_set_style_bg_color(top_bar_, lvgl_theme->background_color(), 0);
    }

    // 状态栏元素：全部判空，因为我们不创建 emoji_label_/bottom_bar_/preview_image_/emoji_box_
    if (network_label_)
        lv_obj_set_style_text_color(network_label_, lvgl_theme->text_color(), 0);
    if (status_label_)
        lv_obj_set_style_text_color(status_label_, lvgl_theme->text_color(), 0);
    if (notification_label_)
        lv_obj_set_style_text_color(notification_label_, lvgl_theme->text_color(), 0);
    if (mute_label_)
        lv_obj_set_style_text_color(mute_label_, lvgl_theme->text_color(), 0);
    if (battery_label_)
        lv_obj_set_style_text_color(battery_label_, lvgl_theme->text_color(), 0);

    // 对话区双 label 的文字颜色
    if (chat_message_label_) {
        lv_obj_set_style_text_color(chat_message_label_, lvgl_theme->text_color(), 0);
    }
    if (chat_message_label_user_) {
        lv_obj_set_style_text_color(chat_message_label_user_, lvgl_theme->text_color(), 0);
    }

    if (low_battery_popup_) {
        lv_obj_set_style_bg_color(low_battery_popup_, lvgl_theme->low_battery_color(), 0);
    }

    // 主页信息区文字颜色
    if (home_date_label_)
        lv_obj_set_style_text_color(home_date_label_, lvgl_theme->text_color(), 0);
    if (home_weather_label_)
        lv_obj_set_style_text_color(home_weather_label_, lvgl_theme->text_color(), 0);
    if (home_almanac_label_)
        lv_obj_set_style_text_color(home_almanac_label_, lvgl_theme->text_color(), 0);

    // 应用选择器：字体加载完成后才显示（避免开机框线先显示、中文文字延后显示）
    if (app_selector_mode_ && app_selector_container_ != nullptr) {
        lv_obj_clear_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
        UpdateAppSelectorHighlight();
        lv_obj_invalidate(lv_screen_active());
    }

    Display::SetTheme(lvgl_theme);
}

// ============================================================================
// 阅读功能：SD 卡扫描 → 书架 → 阅读器
// ============================================================================

// 魔法书签：取当前页实际显示正文与折算进度（仅本地电子书正文页；微信读书/
// EPUB 书无 Dolphink bookId，返回 false）。progress 按 (当前页/总页数) 折算。
bool CustomEpdDisplay::GetBookmarkContent(long* book_id, float* progress, std::string& content) {
    if (reading_mode_ != kReadingReader || reader_loading_)
        return false;
    if (reader_total_pages_ <= 0 || current_book_path_.empty())
        return false;
    dolphink::LocalBook lb;
    if (!dolphink::FindBookByPath(current_book_path_, lb))
        return false;
    if (book_id == nullptr || progress == nullptr)
        return false;
    float p = (float)(reader_current_page_ + 1) / (float)reader_total_pages_;
    if (p < 0.0f)
        p = 0.0f;
    if (p > 1.0f)
        p = 1.0f;
    *book_id = lb.id;
    *progress = p;
    content = reader_page_content_;
    return !content.empty();
}

// ============================================================================
// 屏保页（主页双击 power 与主页互切）：TF 卡有缓存 BMP 显示图片（进入时后台
// 校验更新，有新图自动重绘），无缓存显示默认信息页并跨分钟刷新时间行
// ============================================================================

void CustomEpdDisplay::EnsureScreensaverContainer() {
    if (screensaver_container_ != nullptr)
        return;
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t text_color = lvgl_theme != nullptr ? lvgl_theme->text_color() : lv_color_black();

    // 全屏白色覆盖容器：位于主页所有 UI 之上，删除即恢复主页
    screensaver_container_ = lv_obj_create(lv_screen_active());
    lv_obj_set_size(screensaver_container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_remove_flag(screensaver_container_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_radius(screensaver_container_, 0, 0);
    lv_obj_set_style_border_width(screensaver_container_, 0, 0);
    lv_obj_set_style_pad_all(screensaver_container_, 0, 0);
    lv_obj_set_style_bg_color(screensaver_container_, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(screensaver_container_, LV_OPA_COVER, 0);

    // BMP 屏保图（480x800 L8，来源 TF 卡 BMP 解码缓存，见 LoadScreensaverImage）
    screensaver_image_ = lv_image_create(screensaver_container_);
    lv_obj_set_size(screensaver_image_, LV_HOR_RES, LV_VER_RES);
    lv_obj_center(screensaver_image_);
    lv_obj_add_flag(screensaver_image_, LV_OBJ_FLAG_HIDDEN);

    // 默认页信息 label：不显式设字体，继承 screen 字体，避免
    // Assets::Apply 字体切换后悬垂指针（同配网页教训）
    screensaver_info_label_ = lv_label_create(screensaver_container_);
    lv_obj_set_width(screensaver_info_label_, LV_HOR_RES - 48);
    lv_label_set_long_mode(screensaver_info_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(screensaver_info_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(screensaver_info_label_, text_color, 0);
    lv_obj_center(screensaver_info_label_);
    lv_obj_add_flag(screensaver_info_label_, LV_OBJ_FLAG_HIDDEN);

    // 默认页时钟：1s 空转，跨分钟才重绘（同主页时钟节流策略）
    cached_screensaver_text_.clear();
    screensaver_clock_timer_ = lv_timer_create(ScreensaverClockTimerCb, 1000, this);
}

// 读 TF 卡 8bpp 灰度 BMP（480x800 竖版直映射 / 800x480 横版旋转 90°）：调色板取
// 亮度 → 128 阈值二值化 → 480x800 L8 缓冲。解码结果缓存在 PSRAM，进出页面不重复
// 加载（服务端更新时由同步回调先释放再重载）。文件无效返回 false，回退默认页。
bool CustomEpdDisplay::LoadScreensaverImage() {
    if (screensaver_image_ready_)
        return true;  // 已有解码缓存：直接复用
    FreeScreensaverImage();
    FILE* f = fopen(dolphink::kScreensaverBmpPath, "rb");
    if (f == nullptr)
        return false;
    bool ok = false;
    do {
        uint8_t hdr[54];
        if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr))
            break;
        const uint32_t off_bits = (uint32_t)hdr[10] | ((uint32_t)hdr[11] << 8) |
                                  ((uint32_t)hdr[12] << 16) | ((uint32_t)hdr[13] << 24);
        const int32_t width = (int32_t)((uint32_t)hdr[18] | ((uint32_t)hdr[19] << 8) |
                                        ((uint32_t)hdr[20] << 16) | ((uint32_t)hdr[21] << 24));
        const int32_t height = (int32_t)((uint32_t)hdr[22] | ((uint32_t)hdr[23] << 8) |
                                         ((uint32_t)hdr[24] << 16) | ((uint32_t)hdr[25] << 24));
        const uint16_t bpp = (uint16_t)(hdr[28] | (hdr[29] << 8));
        const uint16_t compression = (uint16_t)(hdr[30] | (hdr[31] << 8));
        // 服务端 BMP：8bpp 灰度、BI_RGB。接口文档写 800x480 横版，实测输出
        // 480x800 竖版，两种方向都兼容；height<0 为 top-down 行序，同样兼容
        const bool top_down = height < 0;
        const int aw = width;
        const int ah = height < 0 ? -height : height;
        const bool landscape = (aw == 800 && ah == 480);  // 横版：需旋转 90° 摆正
        const bool portrait = (aw == 480 && ah == 800);   // 竖版：直接映射
        if ((!landscape && !portrait) || bpp != 8 || compression != 0) {
            ESP_LOGW(TAG, "screensaver BMP unsupported: w=%d h=%d bpp=%u comp=%u off=%u", width,
                     height, (unsigned)bpp, (unsigned)compression, (unsigned)off_bits);
            break;
        }
        if (off_bits < 54 + 1024)
            break;
        uint8_t pal[256][4];
        if (fseek(f, 54, SEEK_SET) != 0)
            break;
        if (fread(pal, 1, sizeof(pal), f) != sizeof(pal))
            break;
        uint8_t gray[256];
        for (int i = 0; i < 256; i++) {
            const uint32_t lum =
                (uint32_t)pal[i][2] * 299 + (uint32_t)pal[i][1] * 587 + (uint32_t)pal[i][0] * 114;
            gray[i] = (uint8_t)(lum / 1000);
        }
        // 480/800 行宽均 4 字节对齐（stride = 行宽）：整块像素数据一次连续读出。
        // 原逐行 fseek+fread 在 FatFS 上要数百次往返，是加载慢的主因
        const size_t raw_size = (size_t)aw * ah;
        uint8_t* raw = (uint8_t*)heap_caps_malloc(raw_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (raw == nullptr)
            break;
        if (fseek(f, off_bits, SEEK_SET) != 0 || fread(raw, 1, raw_size, f) != raw_size) {
            heap_caps_free(raw);
            ESP_LOGW(TAG, "screensaver BMP pixel read failed");
            break;
        }
        uint8_t* buf = (uint8_t*)heap_caps_malloc(480 * 800, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf == nullptr) {
            heap_caps_free(raw);
            break;
        }
        ok = true;
        // by 为图像自顶行号；bottom-up 文件第 r 行对应自顶第 ah-1-r 行，top-down 对应第 r 行。
        // 横版 (bx,by) → 竖屏 (x=479-by, y=bx)；竖版 (bx,by) → (x=bx, y=by)
        // 保留完整 8 位灰度：4 灰模式直接量化双平面；BW 预览路径在 flush 时
        // 自行按 RGB565 阈值二值化，无需在此预压缩
        for (int by = 0; by < ah; by++) {
            const uint8_t* src = raw + (size_t)(top_down ? by : (ah - 1 - by)) * aw;
            if (landscape) {
                uint8_t* dst = buf + (size_t)(479 - by);
                for (int bx = 0; bx < 800; bx++) {
                    dst[(size_t)bx * 480] = gray[src[bx]];
                }
            } else {
                uint8_t* dst = buf + (size_t)by * 480;
                for (int bx = 0; bx < 480; bx++) {
                    dst[bx] = gray[src[bx]];
                }
            }
        }
        heap_caps_free(raw);
        if (ok) {
            screensaver_image_buf_ = buf;
            screensaver_image_dsc_ = {};
            screensaver_image_dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
            screensaver_image_dsc_.header.cf = LV_COLOR_FORMAT_L8;
            screensaver_image_dsc_.header.w = 480;
            screensaver_image_dsc_.header.h = 800;
            screensaver_image_dsc_.header.stride = 480;
            screensaver_image_dsc_.data = buf;
            screensaver_image_dsc_.data_size = 480 * 800;
            screensaver_image_ready_ = true;
            ESP_LOGI(TAG, "screensaver image loaded (%u KB)", (unsigned)(480 * 800 / 1024));
        } else {
            heap_caps_free(buf);
        }
    } while (false);
    fclose(f);
    return ok;
}

void CustomEpdDisplay::FreeScreensaverImage() {
    if (screensaver_image_buf_ != nullptr) {
        heap_caps_free(screensaver_image_buf_);
        screensaver_image_buf_ = nullptr;
    }
    if (screensaver_plane24_ != nullptr) {
        heap_caps_free(screensaver_plane24_);
        screensaver_plane24_ = nullptr;
    }
    if (screensaver_plane26_ != nullptr) {
        heap_caps_free(screensaver_plane26_);
        screensaver_plane26_ = nullptr;
    }
    screensaver_image_ready_ = false;
    screensaver_image_dsc_ = {};
}

void CustomEpdDisplay::RenderScreensaverImage() {
    if (screensaver_image_ == nullptr || !screensaver_image_ready_)
        return;
    lv_image_set_src(screensaver_image_, &screensaver_image_dsc_);
    lv_obj_remove_flag(screensaver_image_, LV_OBJ_FLAG_HIDDEN);
    if (screensaver_info_label_ != nullptr) {
        lv_obj_add_flag(screensaver_info_label_, LV_OBJ_FLAG_HIDDEN);
    }
    screensaver_showing_image_ = true;
}

// L8 缓存 -> 双平面量化（进屏保/换图后调用一次；模式四底图页传入 flush 捕获的
// 整帧 L8）。灰度值 v = luma>>6（0 黑 / 1 深灰 / 2 浅灰 / 3 白）；
// 平面真值表（微雪 4 灰约定）：p24=(v<2)，p26=(v==0||v==2)。
// 坐标旋转与 lvgl_flush_cb 一致：物理 (x,y) = (ly, 479-lx)
bool CustomEpdDisplay::BuildScreensaverGrayPlanes(const uint8_t* l8) {
    if (l8 == nullptr)
        return false;
    if (screensaver_plane24_ == nullptr) {
        screensaver_plane24_ =
            (uint8_t*)heap_caps_malloc(48000, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        screensaver_plane26_ =
            (uint8_t*)heap_caps_malloc(48000, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (screensaver_plane24_ == nullptr || screensaver_plane26_ == nullptr) {
            ESP_LOGW(TAG, "4-gray plane alloc failed");
            if (screensaver_plane24_ != nullptr) {
                heap_caps_free(screensaver_plane24_);
                screensaver_plane24_ = nullptr;
            }
            if (screensaver_plane26_ != nullptr) {
                heap_caps_free(screensaver_plane26_);
                screensaver_plane26_ = nullptr;
            }
            return false;
        }
    }
    memset(screensaver_plane24_, 0, 48000);
    memset(screensaver_plane26_, 0, 48000);
    for (int ly = 0; ly < 800; ly++) {
        const uint8_t* row = l8 + (size_t)ly * 480;
        for (int lx = 0; lx < 480; lx++) {
            const uint8_t v = row[lx] >> 6;
            // 实机验证：OTP 4 灰波形的深/浅灰极性与微雪例程编码相反，
            // 这里把 v=1(深灰) 与 v=2(浅灰) 对调
            const uint8_t vs = (v == 1) ? 2 : (v == 2) ? 1 : v;
            const uint16_t xp = (uint16_t)ly;
            const uint16_t yp = (uint16_t)(479 - lx);
            const uint16_t idx = yp * 100 + (xp >> 3);
            const uint8_t bit = 7 - (xp & 7);
            if (vs < 2)
                screensaver_plane24_[idx] |= (0x01 << bit);
            if (vs == 0 || vs == 2)
                screensaver_plane26_[idx] |= (0x01 << bit);
        }
    }
    return true;
}

// 四阶灰度显示（全刷约 3 秒）：先置 four_gray_active_ 让 LVGL flush 避让，
// 再隐藏 LVGL 图层（隐藏触发的 invalidate 不会碰面板），最后直接驱动面板
void CustomEpdDisplay::RenderScreensaverImage4Gray() {
    if (!screensaver_image_ready_)
        return;
    if (!BuildScreensaverGrayPlanes(screensaver_image_buf_))
        return;
    four_gray_active_ = true;
    if (screensaver_image_ != nullptr) {
        lv_obj_add_flag(screensaver_image_, LV_OBJ_FLAG_HIDDEN);
    }
    if (screensaver_info_label_ != nullptr) {
        lv_obj_add_flag(screensaver_info_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (screensaver_status_label_ != nullptr) {
        lv_obj_add_flag(screensaver_status_label_, LV_OBJ_FLAG_HIDDEN);
    }
    screensaver_showing_image_ = true;
    EPD_Init_4Gray();
    EPD_Display4Gray();
    ESP_LOGI(TAG, "screensaver 4-gray full refresh done");
}

// 默认信息页：第一行“你怎么这么好看”，空两行，之后为时间/日期/城市天气/农历/
// 宜忌（宜忌各占一行），整体居中。
// 文本未变化（时钟跨分钟/数据到达时才有变化）不重绘，避免墨水屏无谓全刷。
void CustomEpdDisplay::RenderScreensaverDefault() {
    time_t now = time(nullptr);
    struct tm ti;
    localtime_r(&now, &ti);
    const bool time_ok = ti.tm_year + 1900 >= 2025;  // 时钟未同步则不显示时间日期
    static const char* kWeekday[] = {"日", "一", "二", "三", "四", "五", "六"};
    // 第一行“你怎么这么好看”，空两行后为时间/日期/城市天气/农历/宜忌（宜忌各一行）
    std::string text = "你怎么这么好看\n\n\n";
    char buf[96];
    if (time_ok) {
        snprintf(buf, sizeof(buf), "%02d:%02d\n%d年%d月%d日 星期%s\n", ti.tm_hour, ti.tm_min,
                 ti.tm_year + 1900, ti.tm_mon + 1, ti.tm_mday, kWeekday[ti.tm_wday]);
        text += buf;
    }
    const dolphink::DashboardInfo& info = screensaver_info_;
    if (!info.city.empty() || !info.weather.empty()) {
        snprintf(buf, sizeof(buf), "%s · %s %d°C\n",
                 info.city.empty() ? "未知城市" : info.city.c_str(),
                 info.weather.empty() ? "--" : info.weather.c_str(), info.temp);
        text += buf;
    }
    if (!info.lunar_text.empty()) {
        text += info.lunar_text;
        text += "\n";
    }
    if (!info.yi.empty() || !info.ji.empty()) {
        text += "宜：";
        text += info.yi.empty() ? "无" : info.yi;
        text += "\n";
        text += "忌：";
        text += info.ji.empty() ? "无" : info.ji;
        text += "\n";
    }
    while (!text.empty() && text.back() == '\n')
        text.pop_back();  // 去掉行尾空行
    if (text == cached_screensaver_text_)
        return;  // 无变化：不重绘
    cached_screensaver_text_ = text;
    if (screensaver_info_label_ == nullptr)
        return;
    lv_label_set_text(screensaver_info_label_, text.c_str());
    lv_obj_remove_flag(screensaver_info_label_, LV_OBJ_FLAG_HIDDEN);
    if (screensaver_image_ != nullptr) {
        lv_obj_add_flag(screensaver_image_, LV_OBJ_FLAG_HIDDEN);
    }
    screensaver_showing_image_ = false;
}

// 非图片模式分发（模式二/三/四，需持显示锁）：按云配置渲染对应模式页。
// fetch_stats_async=false（关机路径）：模式四不做后台阅读记录回填——关机流程
// 阻塞主任务等待上屏期间，回填回调经 Schedule 永远排队不上；数据由调用方
// 同步预取后写入 screensaver_stats_
void CustomEpdDisplay::RenderScreensaverInfoPage(bool fetch_stats_async) {
    switch (screensaver_page_mode_) {
        case 2:
            RenderScreensaverTimePage();
            break;
        case 3:
            ss_climate_tick_ = 0;
            RenderScreensaverClimatePage();
            break;
        case 4:
            if (!RenderScreensaverReadingImagePage()) {
                // 底图解码失败（PSRAM 紧张等）回退文字版阅读页
                RenderScreensaverReadingPage();
            }
            if (fetch_stats_async) {
                FetchReadingStatsForScreensaver();  // 后台拉取新 stats 后回填重绘
            }
            break;
    }
}

// 模式二表盘：在 360×360 L8 canvas（PSRAM，跨页面复用）上画黑白 E-ink 风格
// 模拟时钟——外圈、60 刻度（整点加粗）、12/3/6/9 数字（montserrat_48 flash 内置
// 字体，深睡快速路径不依赖 TF 卡/PSRAM 字体）、时针/分针（带小尾柄与圆头）、
// 中心圆点。跨分钟整面重绘后 invalidate 局部上屏。
void CustomEpdDisplay::DrawScreensaverClockFace(int hour, int minute) {
    lv_obj_t* canvas = screensaver_clock_canvas_;
    if (canvas == nullptr)
        return;
    static constexpr float kPi = 3.14159265f;
    constexpr float kC = 180.0f;  // 表盘中心（canvas 内坐标）
    auto polar = [kC](float deg, float r, int32_t* x, int32_t* y) {
        const float a = (deg - 90.0f) * kPi / 180.0f;  // 0°=12 点方向，顺时针
        // LV_USE_FLOAT 未启用：lv_point_precise_t 为 int32_t，显式取整避免 narrowing
        *x = (int32_t)lroundf(kC + r * cosf(a));
        *y = (int32_t)lroundf(kC + r * sinf(a));
    };

    lv_canvas_fill_bg(canvas, lv_color_white(), LV_OPA_COVER);

    // 本 LVGL 版本已移除 lv_canvas_draw_* 便捷函数：在 canvas 层上用通用绘制原语
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    auto area = [](int32_t x1, int32_t y1, int32_t w, int32_t h) {
        lv_area_t a = {x1, y1, (int32_t)(x1 + w - 1), (int32_t)(y1 + h - 1)};
        return a;
    };
    // p1 = polar(deg, tail)（可为负 → 指针尾柄），p2 = polar(deg, len)
    auto set_black_line = [&polar](lv_draw_line_dsc_t* ld, float deg, float tail, float len,
                                   int width) {
        ld->color = lv_color_black();
        ld->width = width;
        ld->round_start = true;
        ld->round_end = true;
        polar(deg, tail, &ld->p1.x, &ld->p1.y);
        polar(deg, len, &ld->p2.x, &ld->p2.y);
    };

    // 外圈（圆角矩形边框 = 圆环）
    lv_draw_rect_dsc_t ring;
    lv_draw_rect_dsc_init(&ring);
    ring.bg_opa = LV_OPA_TRANSP;
    ring.border_color = lv_color_black();
    ring.border_width = 2;
    ring.radius = LV_RADIUS_CIRCLE;
    lv_area_t ring_a = area(4, 4, 352, 352);
    lv_draw_rect(&layer, &ring, &ring_a);

    // 60 刻度：整点加粗加长，其余细刻
    lv_draw_line_dsc_t ld;
    lv_draw_line_dsc_init(&ld);
    for (int i = 0; i < 60; ++i) {
        const bool major = (i % 5 == 0);
        set_black_line(&ld, i * 6.0f, major ? 150.0f : 164.0f, 176.0f, major ? 4 : 1);
        lv_draw_line(&layer, &ld);
    }

    // 数字 12/3/6/9（montserrat_48 居中于刻度内侧 r=112）
    lv_draw_label_dsc_t num_dsc;
    lv_draw_label_dsc_init(&num_dsc);
    num_dsc.font = &lv_font_montserrat_48;
    num_dsc.color = lv_color_black();
    num_dsc.align = LV_TEXT_ALIGN_CENTER;
    struct NumPos {
        int32_t px, py;
        const char* txt;
    };
    static const NumPos kNums[] = {
        {180, 68, "12"}, {292, 180, "3"}, {180, 292, "6"}, {68, 180, "9"}};
    for (const NumPos& n : kNums) {
        num_dsc.text = n.txt;
        lv_area_t na = area(n.px - 50, n.py - 26, 100, 48);
        lv_draw_label(&layer, &num_dsc, &na);
    }

    // 指针：时针（粗短）/ 分针（细长），带小尾柄与圆头
    const float hour_deg = (hour % 12) * 30.0f + minute * 0.5f;
    const float minute_deg = minute * 6.0f;
    set_black_line(&ld, hour_deg, -22.0f, 92.0f, 7);
    lv_draw_line(&layer, &ld);
    set_black_line(&ld, minute_deg, -26.0f, 142.0f, 4);
    lv_draw_line(&layer, &ld);

    // 中心圆点
    lv_draw_rect_dsc_t dot;
    lv_draw_rect_dsc_init(&dot);
    dot.bg_color = lv_color_black();
    dot.bg_opa = LV_OPA_COVER;
    dot.radius = LV_RADIUS_CIRCLE;
    lv_area_t dot_a = area(171, 171, 18, 18);
    lv_draw_rect(&layer, &dot, &dot_a);

    lv_canvas_finish_layer(canvas, &layer);
}

// 模式二时间页（480×800 竖屏）：模拟表盘（canvas，360×360，跨分钟整面重绘）
// → 日期星期（主题字体）→ 城市·天气·气温 → 农历行 → 宜/忌
// （后三者共用主题字体信息 label）。时间跨分钟只重绘表盘/日期区域；信息区文本
// 变化才重绘。表盘 canvas 分配失败回退大字时间（montserrat_48）。
void CustomEpdDisplay::RenderScreensaverTimePage() {
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t text_color = lvgl_theme != nullptr ? lvgl_theme->text_color() : lv_color_black();

    time_t now = time(nullptr);
    struct tm ti;
    localtime_r(&now, &ti);
    const bool time_ok = ti.tm_year + 1900 >= 2025;  // 时钟未同步则显示占位
    static const char* kWeekday[] = {"日", "一", "二", "三", "四", "五", "六"};

    // ---- 时间串（表盘指针/日期行共用，跨分钟判重）----
    char tbuf[8];
    if (time_ok) {
        snprintf(tbuf, sizeof(tbuf), "%02d:%02d", ti.tm_hour, ti.tm_min);
    } else {
        snprintf(tbuf, sizeof(tbuf), "--:--");
    }

    // ---- 模拟表盘（懒创建，整面重绘判重）----
    if (screensaver_clock_canvas_ == nullptr && ss_clock_buf_ == nullptr) {
        ss_clock_buf_ = (uint8_t*)heap_caps_malloc(360 * 360, MALLOC_CAP_SPIRAM);
        if (ss_clock_buf_ == nullptr) {
            ESP_LOGE(TAG, "Failed to alloc clock canvas buffer, fallback to digital time");
        }
    }
    if (screensaver_clock_canvas_ == nullptr && ss_clock_buf_ != nullptr) {
        screensaver_clock_canvas_ = lv_canvas_create(screensaver_container_);
        lv_canvas_set_buffer(screensaver_clock_canvas_, ss_clock_buf_, 360, 360,
                             LV_COLOR_FORMAT_L8);
        lv_obj_align(screensaver_clock_canvas_, LV_ALIGN_TOP_MID, 0, 70);
        lv_obj_add_flag(screensaver_clock_canvas_, LV_OBJ_FLAG_HIDDEN);
    }
    if (screensaver_clock_canvas_ != nullptr) {
        if (strcmp(tbuf, cached_ss_time_) != 0) {
            strncpy(cached_ss_time_, tbuf, sizeof(cached_ss_time_) - 1);
            cached_ss_time_[sizeof(cached_ss_time_) - 1] = '\0';
            // 时钟未同步画经典 10:08 摆位占位，避免指针指向无意义位置
            DrawScreensaverClockFace(time_ok ? ti.tm_hour : 10, time_ok ? ti.tm_min : 8);
            lv_obj_remove_flag(screensaver_clock_canvas_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_invalidate(screensaver_clock_canvas_);  // 局部刷新表盘区域
        }
    } else if (ss_clock_buf_ == nullptr) {
        // 回退：大字数字时间（montserrat_48，原布局）
        if (screensaver_time_label_ == nullptr) {
            screensaver_time_label_ = lv_label_create(screensaver_container_);
            // montserrat_48 为编译期内置字体，非 cbin 指针，不受 Assets::Apply 影响
            lv_obj_set_style_text_font(screensaver_time_label_, &lv_font_montserrat_48, 0);
            lv_obj_set_style_text_color(screensaver_time_label_, text_color, 0);
            lv_obj_align(screensaver_time_label_, LV_ALIGN_TOP_MID, 0, 160);
            lv_obj_add_flag(screensaver_time_label_, LV_OBJ_FLAG_HIDDEN);
        }
        if (strcmp(tbuf, cached_ss_time_) != 0) {
            strncpy(cached_ss_time_, tbuf, sizeof(cached_ss_time_) - 1);
            cached_ss_time_[sizeof(cached_ss_time_) - 1] = '\0';
            lv_label_set_text(screensaver_time_label_, tbuf);
            lv_obj_remove_flag(screensaver_time_label_, LV_OBJ_FLAG_HIDDEN);
            lv_obj_invalidate(screensaver_time_label_);  // 局部刷新时间区域
        }
    }

    // ---- 日期星期行（跨分钟刷新，判重）；数字时间不再重复显示，看表盘指针 ----
    char dbuf[48] = "--";
    if (time_ok) {
        snprintf(dbuf, sizeof(dbuf), "%d年%d月%d日 星期%s", ti.tm_year + 1900, ti.tm_mon + 1,
                 ti.tm_mday, kWeekday[ti.tm_wday]);
    }
    if (screensaver_date_label_ == nullptr) {
        screensaver_date_label_ = lv_label_create(screensaver_container_);
        // 不显式设字体：继承 screen 字体，避免 Assets::Apply 字体切换悬垂指针
        lv_obj_set_style_text_color(screensaver_date_label_, text_color, 0);
        lv_obj_align(screensaver_date_label_, LV_ALIGN_TOP_MID, 0, 470);
        lv_obj_add_flag(screensaver_date_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (strcmp(dbuf, cached_ss_date_) != 0) {
        strncpy(cached_ss_date_, dbuf, sizeof(cached_ss_date_) - 1);
        cached_ss_date_[sizeof(cached_ss_date_) - 1] = '\0';
        lv_label_set_text(screensaver_date_label_, dbuf);
        lv_obj_remove_flag(screensaver_date_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(screensaver_date_label_);  // 局部刷新日期区域
    }

    // ---- 信息区（城市/天气/气温 + 农历 + 宜忌）----
    const dolphink::DashboardInfo& info = screensaver_info_;
    std::string text;
    char buf[96];
    if (!info.city.empty() || !info.weather.empty()) {
        snprintf(buf, sizeof(buf), "%s · %s %d°C",
                 info.city.empty() ? "未知城市" : info.city.c_str(),
                 info.weather.empty() ? "--" : info.weather.c_str(), info.temp);
        text += buf;
    }
    if (!info.lunar_text.empty()) {
        if (!text.empty())
            text += "\n";
        text += info.lunar_text;
    }
    if (!info.yi.empty() || !info.ji.empty()) {
        if (!text.empty())
            text += "\n";
        text += "宜：";
        text += info.yi.empty() ? "无" : info.yi;
        text += "\n忌：";
        text += info.ji.empty() ? "无" : info.ji;
    }
    if (text == cached_screensaver_text_)
        return;  // 无变化：不重绘
    cached_screensaver_text_ = text;
    if (screensaver_info_label_ == nullptr)
        return;
    lv_obj_set_width(screensaver_info_label_, LV_HOR_RES - 48);
    lv_obj_align(screensaver_info_label_, LV_ALIGN_TOP_MID, 0, 530);  // 表盘下方
    lv_label_set_text(screensaver_info_label_, text.c_str());
    lv_obj_remove_flag(screensaver_info_label_, LV_OBJ_FLAG_HIDDEN);
    if (screensaver_image_ != nullptr) {
        lv_obj_add_flag(screensaver_image_, LV_OBJ_FLAG_HIDDEN);
    }
    screensaver_showing_image_ = false;
    lv_obj_invalidate(screensaver_info_label_);
}

// 模式三温湿度页（480×800 竖屏）：温度/湿度大字（montserrat_48，flash 内置
// 字体，深睡快速路径不依赖 TF 卡/PSRAM 字体）+ 小字标签 + 底部更新时间
// （主题字体）。读数经板级注入的 SHTC3 回调获取；读失败显示 "--" 占位。
void CustomEpdDisplay::RenderScreensaverClimatePage() {
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t text_color = lvgl_theme != nullptr ? lvgl_theme->text_color() : lv_color_black();

    // ---- 读传感器（阻塞约 20ms，主任务持锁上下文，可接受）----
    float temperature_c = 0.0f;
    float humidity_rh = 0.0f;
    const bool ok =
        screensaver_climate_reader_ != nullptr &&
        screensaver_climate_reader_(screensaver_climate_ctx_, &temperature_c, &humidity_rh);

    char vbuf[40];
    char footer[32];
    if (ok) {
        snprintf(vbuf, sizeof(vbuf), "%.1f°C\n%.0f%%RH", temperature_c, humidity_rh);
        time_t now = time(nullptr);
        struct tm ti;
        localtime_r(&now, &ti);
        snprintf(footer, sizeof(footer), "更新 %02d:%02d", ti.tm_hour, ti.tm_min);
    } else {
        snprintf(vbuf, sizeof(vbuf), "--°C\n--%%RH");
        snprintf(footer, sizeof(footer), "传感器不可用");
    }

    // ---- 大字数值（判重，读数未变不重绘）----
    if (strcmp(vbuf, cached_ss_climate_) != 0) {
        strncpy(cached_ss_climate_, vbuf, sizeof(cached_ss_climate_) - 1);
        cached_ss_climate_[sizeof(cached_ss_climate_) - 1] = '\0';
        if (screensaver_climate_temp_label_ == nullptr) {
            // 懒创建四个标签：小字标签继承主题字体；大字用 montserrat_48
            screensaver_climate_temp_cap_ = lv_label_create(screensaver_container_);
            lv_obj_set_style_text_color(screensaver_climate_temp_cap_, text_color, 0);
            lv_label_set_text(screensaver_climate_temp_cap_, "温度");
            lv_obj_align(screensaver_climate_temp_cap_, LV_ALIGN_TOP_MID, 0, 200);
            screensaver_climate_temp_label_ = lv_label_create(screensaver_container_);
            lv_obj_set_style_text_font(screensaver_climate_temp_label_, &lv_font_montserrat_48, 0);
            lv_obj_set_style_text_color(screensaver_climate_temp_label_, text_color, 0);
            lv_obj_align(screensaver_climate_temp_label_, LV_ALIGN_TOP_MID, 0, 250);
            screensaver_climate_rh_cap_ = lv_label_create(screensaver_container_);
            lv_obj_set_style_text_color(screensaver_climate_rh_cap_, text_color, 0);
            lv_label_set_text(screensaver_climate_rh_cap_, "湿度");
            lv_obj_align(screensaver_climate_rh_cap_, LV_ALIGN_TOP_MID, 0, 420);
            screensaver_climate_rh_label_ = lv_label_create(screensaver_container_);
            lv_obj_set_style_text_font(screensaver_climate_rh_label_, &lv_font_montserrat_48, 0);
            lv_obj_set_style_text_color(screensaver_climate_rh_label_, text_color, 0);
            lv_obj_align(screensaver_climate_rh_label_, LV_ALIGN_TOP_MID, 0, 470);
        }
        // 拆两行分别写（两块数值独立变化时只重绘各自区域）
        char temp_line[20];
        char rh_line[20];
        const char* nl = strchr(vbuf, '\n');
        const size_t temp_len = nl != nullptr ? (size_t)(nl - vbuf) : strlen(vbuf);
        snprintf(temp_line, sizeof(temp_line), "%.*s", (int)temp_len, vbuf);
        snprintf(rh_line, sizeof(rh_line), "%s", nl != nullptr ? nl + 1 : "");
        lv_label_set_text(screensaver_climate_temp_label_, temp_line);
        lv_label_set_text(screensaver_climate_rh_label_, rh_line);
        if (screensaver_info_label_ != nullptr) {
            lv_label_set_text(screensaver_info_label_, footer);
            lv_obj_align(screensaver_info_label_, LV_ALIGN_BOTTOM_MID, 0, -60);
            lv_obj_remove_flag(screensaver_info_label_, LV_OBJ_FLAG_HIDDEN);
        }
        if (screensaver_image_ != nullptr) {
            lv_obj_add_flag(screensaver_image_, LV_OBJ_FLAG_HIDDEN);
        }
        screensaver_showing_image_ = false;
        // 局部刷新：数值 + 标签 + 底部更新时间区域
        lv_obj_invalidate(screensaver_climate_temp_label_);
        lv_obj_invalidate(screensaver_climate_rh_label_);
        if (screensaver_info_label_ != nullptr)
            lv_obj_invalidate(screensaver_info_label_);
    }
}

// 秒 → 中文时长（<1h "X 分钟"；≥1h "X 小时 Y 分钟"）
static std::string FormatReadingDuration(int sec) {
    const int minutes = sec / 60;
    char buf[32];
    if (minutes < 60) {
        snprintf(buf, sizeof(buf), "%d 分钟", minutes);
    } else {
        snprintf(buf, sizeof(buf), "%d 小时 %d 分钟", minutes / 60, minutes % 60);
    }
    return buf;
}

// 模式四阅读记录页（480×800 竖屏）："最近阅读"小字 → 书名 → 进度条 + 百分比 →
// 行式统计（今日/连续/累计，主题字体）。数据来自缓存的 stats；服务端字段缺失
// 时逐行隐藏；完全无数据显示"暂无阅读记录"。
void CustomEpdDisplay::RenderScreensaverReadingPage() {
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t text_color = lvgl_theme != nullptr ? lvgl_theme->text_color() : lv_color_black();

    const dolphink::ReadingStats& s = screensaver_stats_;
    const bool has_recent = !s.recent_title.empty();
    const bool has_stats = s.today_sec > 0 || s.total_sec > 0;

    // ---- 组装内容（判重，相同不重绘）----
    char stats_buf[128] = "";
    if (has_stats) {
        snprintf(stats_buf, sizeof(stats_buf), "今日阅读 %s\n连续阅读 %d 天\n累计阅读 %s",
                 FormatReadingDuration(s.today_sec).c_str(), s.streak_current,
                 FormatReadingDuration(s.total_sec).c_str());
    }
    const std::string content =
        s.recent_title + "|" + stats_buf + "|" +
        (s.recent_progress >= 0 ? std::to_string((int)(s.recent_progress * 100 + 0.5)) : "hide");
    if (content == cached_ss_reading_)
        return;
    cached_ss_reading_ = content;

    // ---- 懒创建标签 ----
    if (screensaver_reading_cap_ == nullptr) {
        screensaver_reading_cap_ = lv_label_create(screensaver_container_);
        lv_obj_set_style_text_color(screensaver_reading_cap_, text_color, 0);
        lv_label_set_text(screensaver_reading_cap_, "最近阅读");
        lv_obj_align(screensaver_reading_cap_, LV_ALIGN_TOP_MID, 0, 180);
        screensaver_reading_title_ = lv_label_create(screensaver_container_);
        lv_obj_set_style_text_color(screensaver_reading_title_, text_color, 0);
        lv_obj_set_width(screensaver_reading_title_, LV_HOR_RES - 64);
        lv_label_set_long_mode(screensaver_reading_title_, LV_LABEL_LONG_WRAP);
        lv_obj_align(screensaver_reading_title_, LV_ALIGN_TOP_MID, 0, 240);
        screensaver_reading_bar_ = lv_bar_create(screensaver_container_);
        lv_obj_set_size(screensaver_reading_bar_, LV_HOR_RES - 96, 10);
        lv_obj_set_style_bg_color(screensaver_reading_bar_, lv_color_hex(0xCCCCCC), LV_PART_MAIN);
        lv_obj_set_style_bg_color(screensaver_reading_bar_, text_color, LV_PART_INDICATOR);
        lv_bar_set_range(screensaver_reading_bar_, 0, 100);
        lv_obj_align(screensaver_reading_bar_, LV_ALIGN_TOP_MID, 0, 360);
    }

    // ---- 书名 ----
    lv_label_set_text(screensaver_reading_title_,
                      has_recent ? s.recent_title.c_str() : "暂无阅读记录");
    lv_obj_remove_flag(screensaver_reading_title_, LV_OBJ_FLAG_HIDDEN);

    // ---- 进度条 + 百分比（无进度则隐藏）----
    if (s.recent_progress >= 0) {
        lv_bar_set_value(screensaver_reading_bar_, (int)(s.recent_progress * 100 + 0.5),
                         LV_ANIM_OFF);
        lv_obj_remove_flag(screensaver_reading_bar_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(screensaver_reading_bar_, LV_OBJ_FLAG_HIDDEN);
    }

    // ---- 行式统计（无数据隐藏）----
    if (screensaver_info_label_ != nullptr) {
        if (has_stats) {
            lv_obj_set_width(screensaver_info_label_, LV_HOR_RES - 64);
            lv_obj_align(screensaver_info_label_, LV_ALIGN_TOP_MID, 0, 440);
            lv_label_set_text(screensaver_info_label_, stats_buf);
            lv_obj_remove_flag(screensaver_info_label_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(screensaver_info_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (screensaver_image_ != nullptr) {
        lv_obj_add_flag(screensaver_image_, LV_OBJ_FLAG_HIDDEN);
    }
    screensaver_showing_image_ = false;
    lv_obj_invalidate(screensaver_reading_title_);
    lv_obj_invalidate(screensaver_reading_bar_);
    if (screensaver_info_label_ != nullptr)
        lv_obj_invalidate(screensaver_info_label_);
}

// ---------------------------------------------------------------------------
// 模式四底图页：reading_mem_bg.png（数字区挖空）+ 槽位动态数字
// 槽位坐标与 scripts/build_reading_mem_bg.js 的 BLANK_REGIONS 一一对应，
// 换底图/微调位置时两处需同步修改；真机微调只需改这里与脚本坐标。
// ---------------------------------------------------------------------------

namespace dolphink_ss4 {

// 槽位下标（ss4_slots_ 数组）
enum Ss4Slot {
    kHeroVal = 0,
    kHeroUnit,  // 今日阅读 X 分钟
    kTotalVal,
    kTotalUnit,  // 累计阅读时长 X 分钟
    kDaysVal,
    kDaysUnit,  // 累计阅读天数 X 天
    kBooksVal,
    kBooksUnit,  // 读完的书 X 本
    kMonthVal,
    kMonthUnit,   // 本月阅读时长 X 分钟
    kMonthDelta,  // 比上月多/少 X%
    kRankVal,     // 今日阅读时长排名：只显示数字
    kClock,       // 顶部时间（进入屏保时刻）
    kSlotCount,
};

// 固定位置槽位：下标 / x / y / 是否 montserrat_48 大字（其余继承 screen 字体）
struct SlotDef {
    int idx;
    int16_t x, y;
    bool big;
};
constexpr SlotDef kSlotDefs[] = {
    {kHeroVal, 52, 132, true},       // 印死"48"位于 (50,136)-(141,199)
    {kTotalVal, 94, 378, true},      // 印死"1868"位于 (98,391)-(177,421)
    {kDaysVal, 306, 382, true},      // 印死"42"位于 (308,395)-(347,426)
    {kBooksVal, 94, 490, true},      // 印死"18"位于 (98,504)-(145,536)
    {kMonthVal, 306, 490, true},     // 印死"628"位于 (310,504)-(367,538)
    {kMonthDelta, 298, 540, false},  // 印死"比上月多 32%"位于 (302,544)-(390,556)
    {kRankVal, 94, 626, true},       // 印死"2"位于 (115,639)-(141,673)；挖空区 x 80~172
    {kClock, 342, 22, false},        // 印死"20:30"位于 (345,25)-(390,38)
};

}  // namespace dolphink_ss4

bool CustomEpdDisplay::LoadReadingMemBg() {
    if (ss4_bg_image_ != nullptr)
        return true;
    if (ss4_bg_failed_)
        return false;
    size_t png_size = (size_t)(reading_mem_bg_png_end - reading_mem_bg_png_start);
    // EMBED 的 PNG 在 flash rodata，LvglAllocatedImage 析构会 free data，先复制到 PSRAM
    uint8_t* png_buf = (uint8_t*)heap_caps_malloc(png_size, MALLOC_CAP_SPIRAM);
    if (png_buf == nullptr) {
        ESP_LOGW(TAG, "alloc reading_mem_bg png buffer failed (%u)", (unsigned)png_size);
        ss4_bg_failed_ = true;
        return false;
    }
    memcpy(png_buf, reading_mem_bg_png_start, png_size);
    try {
        ss4_bg_image_ = std::make_unique<LvglAllocatedImage>(png_buf, png_size);
    } catch (...) {
        ESP_LOGW(TAG, "decode reading_mem_bg.png failed (%u bytes)", (unsigned)png_size);
        free(png_buf);
        ss4_bg_failed_ = true;
        return false;
    }
    ESP_LOGI(TAG, "reading_mem_bg ready (%u KB png)", (unsigned)(png_size / 1024));
    return true;
}

// 模式四底图页（480×800）：底图为嵌入资产（动态数字区域已离线挖空），按槽位
// 叠加今日/累计/天数/读完/本月/排名/今日最长书/时间等动态文本；文本就绪后置
// ss4_capture_pending_，由 flush_cb 把整帧量化 4 灰直驱面板（比文字页多保住
// 底图灰阶）。返回 false = 底图不可用，调用方回退文字版阅读页。
bool CustomEpdDisplay::RenderScreensaverReadingImagePage() {
    if (!LoadReadingMemBg() || screensaver_container_ == nullptr || screensaver_image_ == nullptr)
        return false;
    using namespace dolphink_ss4;
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t text_color = lvgl_theme != nullptr ? lvgl_theme->text_color() : lv_color_black();

    const dolphink::ReadingStats& s = screensaver_stats_;
    const int today_min = s.today_sec / 60;
    const int total_min = s.total_sec / 60;
    const int month_min = s.month_sec / 60;

    // ---- 组装内容指纹（判重，相同不重绘不重刷）----
    time_t now = time(nullptr);
    struct tm ti;
    localtime_r(&now, &ti);
    const bool time_ok = ti.tm_year + 1900 >= 2025;
    char key[128];
    snprintf(key, sizeof(key), "%d|%d|%d|%d|%d|%d|%d|%02d:%02d", today_min, total_min, s.total_days,
             s.finished_books, month_min, s.month_delta_pct, s.today_rank,
             time_ok ? ti.tm_hour : -1, time_ok ? ti.tm_min : -1);
    if (key == cached_ss4_content_)
        return true;
    cached_ss4_content_ = key;

    // ---- 懒创建槽位标签（固定位置）----
    if (ss4_slots_[kHeroVal] == nullptr) {
        for (const SlotDef& d : kSlotDefs) {
            lv_obj_t* l = lv_label_create(screensaver_container_);
            lv_obj_set_style_text_color(l, text_color, 0);
            if (d.big) {
                // montserrat_48 为编译期内置字体，非 cbin 指针，不受 Assets::Apply 影响
                lv_obj_set_style_text_font(l, &lv_font_montserrat_48, 0);
            }
            lv_obj_set_pos(l, d.x, d.y);
            ss4_slots_[d.idx] = l;
        }
        // 单位/后缀槽位：继承 screen 字体，无固定位置（跟随值标签排列）
        const int follow_slots[] = {kHeroUnit, kTotalUnit, kDaysUnit, kBooksUnit, kMonthUnit};
        for (int idx : follow_slots) {
            lv_obj_t* l = lv_label_create(screensaver_container_);
            lv_obj_set_style_text_color(l, text_color, 0);
            ss4_slots_[idx] = l;
        }
    }

    // ---- 文本填充 ----
    auto set_big = [&](int idx, const std::string& text) {
        lv_label_set_text(ss4_slots_[idx], text.c_str());
        lv_obj_remove_flag(ss4_slots_[idx], LV_OBJ_FLAG_HIDDEN);
    };
    auto set_follow = [&](int idx, const char* text, lv_obj_t* anchor) {
        lv_label_set_text(ss4_slots_[idx], text);
        lv_obj_remove_flag(ss4_slots_[idx], LV_OBJ_FLAG_HIDDEN);
        lv_obj_align_to(ss4_slots_[idx], anchor, LV_ALIGN_OUT_RIGHT_MID, 8, -6);
    };

    // 今日阅读分钟数（底图"48 分钟"位置）
    set_big(kHeroVal, today_min > 999 ? "999" : std::to_string(today_min));
    set_follow(kHeroUnit, "分钟", ss4_slots_[kHeroVal]);

    // 累计阅读时长（"≈ X 小时"按需求取消显示，底图挖空区留白）
    set_big(kTotalVal, total_min > 9999 ? "9999" : std::to_string(total_min));
    set_follow(kTotalUnit, "分钟", ss4_slots_[kTotalVal]);

    // 累计阅读天数
    set_big(kDaysVal, s.total_days > 999 ? "999" : std::to_string(s.total_days));
    set_follow(kDaysUnit, "天", ss4_slots_[kDaysVal]);

    // 读完的书
    set_big(kBooksVal, s.finished_books > 999 ? "999" : std::to_string(s.finished_books));
    set_follow(kBooksUnit, "本", ss4_slots_[kBooksVal]);

    // 本月阅读时长
    set_big(kMonthVal, month_min > 9999 ? "9999" : std::to_string(month_min));
    set_follow(kMonthUnit, "分钟", ss4_slots_[kMonthVal]);

    // 本月环比（服务端未提供 month.deltaPct 时隐藏该行）
    if (s.month_delta_pct == INT32_MIN) {
        lv_obj_add_flag(ss4_slots_[kMonthDelta], LV_OBJ_FLAG_HIDDEN);
    } else {
        char buf[48];
        if (s.month_delta_pct > 0) {
            snprintf(buf, sizeof(buf), "比上月多 %d%%", s.month_delta_pct);
        } else if (s.month_delta_pct < 0) {
            snprintf(buf, sizeof(buf), "比上月少 %d%%", -s.month_delta_pct);
        } else {
            snprintf(buf, sizeof(buf), "与上月持平");
        }
        set_big(kMonthDelta, buf);
    }

    // 今日阅读时长排名（0 = 未上榜）：只显示数字，不带"第/名"
    if (s.today_rank > 0 && s.today_rank <= 99) {
        set_big(kRankVal, std::to_string(s.today_rank));
    } else {
        set_big(kRankVal, s.today_rank > 99 ? "99+" : "-");
    }

    // 顶部时间（进入屏保时刻的快照，本页为静态页不跨分钟刷新）
    if (time_ok) {
        char tbuf[8];
        snprintf(tbuf, sizeof(tbuf), "%02d:%02d", ti.tm_hour, ti.tm_min);
        set_big(kClock, tbuf);
    } else {
        lv_obj_add_flag(ss4_slots_[kClock], LV_OBJ_FLAG_HIDDEN);
    }

    // ---- 显示底图并请求 4 灰捕获 ----
    lv_image_set_src(screensaver_image_, ss4_bg_image_->image_dsc());
    lv_obj_remove_flag(screensaver_image_, LV_OBJ_FLAG_HIDDEN);
    if (screensaver_info_label_ != nullptr) {
        lv_obj_add_flag(screensaver_info_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (screensaver_reading_cap_ != nullptr) {
        lv_obj_add_flag(screensaver_reading_cap_, LV_OBJ_FLAG_HIDDEN);
    }
    if (screensaver_reading_title_ != nullptr) {
        lv_obj_add_flag(screensaver_reading_title_, LV_OBJ_FLAG_HIDDEN);
    }
    if (screensaver_reading_bar_ != nullptr) {
        lv_obj_add_flag(screensaver_reading_bar_, LV_OBJ_FLAG_HIDDEN);
    }
    if (screensaver_status_label_ != nullptr) {
        lv_obj_add_flag(screensaver_status_label_, LV_OBJ_FLAG_HIDDEN);
    }
    screensaver_showing_image_ = false;
    // 整屏失效 → flush_cb 捕获整帧（底图灰阶 + 槽位文本）→ 4 灰直驱
    ss4_capture_pending_ = true;
    lv_obj_invalidate(screensaver_container_);
    return true;
}

// flush_cb 捕获路径：LVGL 渲染好的整屏 RGB565 帧 → 灰度 4 级量化 L8 → 双平面
// → 4 灰全刷直驱面板（约 3 秒）。在 flush_cb（LVGL 任务持锁）上下文执行，
// 内部只做像素运算与 SPI 传输，无 LVGL 调用
void CustomEpdDisplay::CaptureReadingGrayFrame(const uint16_t* fb) {
    if (ss4_compose_buf_ == nullptr) {
        ss4_compose_buf_ =
            (uint8_t*)heap_caps_malloc(480 * 800, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ss4_compose_buf_ == nullptr) {
            ESP_LOGW(TAG, "ss4 compose buffer alloc failed");
            return;
        }
    }
    // RGB565 → BT.601 灰度（与离线脚本同权重），量化口径与 BuildScreensaverGrayPlanes
    // 一致（>>6 取 4 级），底图灰阶与槽位黑字一次成型
    for (int y = 0; y < 800; y++) {
        const uint16_t* row = fb + (size_t)y * 480;
        uint8_t* dst = ss4_compose_buf_ + (size_t)y * 480;
        for (int x = 0; x < 480; x++) {
            const uint16_t px = row[x];
            const uint32_t r5 = (px >> 11) & 0x1F;
            const uint32_t g6 = (px >> 5) & 0x3F;
            const uint32_t b5 = px & 0x1F;
            dst[x] = (uint8_t)((r5 * 11 + g6 * 59 + b5 * 30) * 255 / (31 * 11 + 63 * 59 + 31 * 30));
        }
    }
    if (!BuildScreensaverGrayPlanes(ss4_compose_buf_))
        return;
    four_gray_active_ = true;
    EPD_Init_4Gray();
    EPD_Display4Gray();
    ESP_LOGI(TAG, "ss4 reading frame 4-gray refresh done");
}

void CustomEpdDisplay::FetchReadingStatsForScreensaver() {
    dolphink::StartReadingStatsFetch(
        [this](const dolphink::ReadingStats& stats) { SetScreensaverReadingStats(stats); });
}

void CustomEpdDisplay::ScreensaverClockTimerCb(lv_timer_t* timer) {
    auto* self = static_cast<CustomEpdDisplay*>(lv_timer_get_user_data(timer));
    if (self == nullptr || !self->screensaver_mode_)
        return;
    // 模式二：跨分钟局部刷新时间行；模式三每 60s 重测；模式四静态页不刷新
    if (self->screensaver_page_mode_ == 2 && !self->screensaver_showing_image_) {
        self->RenderScreensaverTimePage();
    } else if (self->screensaver_page_mode_ == 3) {
        if (++self->ss_climate_tick_ >= 60) {
            self->ss_climate_tick_ = 0;
            self->RenderScreensaverClimatePage();
        }
    }
    // 模式四不再周期刷新：锁屏期间无阅读活动，进入屏保时拉取一次即为最终快照
    // （§4.3.2 每小时刷新条款按设备端修订取消），与模式一图片屏保同为静态页，
    // 超时/长按直接断电关机
}

// 主页 dashboard 更新后缓存到屏保默认页（进入屏保立即可用，无需等当次拉取）
void CustomEpdDisplay::SetScreensaverDashboard(const dolphink::DashboardInfo& info) {
    DisplayLockGuard lock(this);
    screensaver_info_ = info;
}

// 屏保模式四数据回填（主任务上下文；屏保显示中且为模式四时立即重绘）
void CustomEpdDisplay::SetScreensaverReadingStats(const dolphink::ReadingStats& stats) {
    DisplayLockGuard lock(this);
    screensaver_stats_ = stats;
    if (screensaver_mode_ && screensaver_page_mode_ == 4) {
        // 底图页优先（内部判重，内容未变不重绘不重刷）；底图不可用回退文字页
        if (!RenderScreensaverReadingImagePage()) {
            RenderScreensaverReadingPage();  // 内部判重，内容未变不重绘
        }
    }
}

// 屏保页底部状态行：检查/下载进度/结果文本（须在主任务上下文调用，notify 已
// 经 Application::Schedule 切回主任务）。每次整屏进入同步时才出现，退出随容器销毁。
void CustomEpdDisplay::ShowScreensaverStatus(const std::string& status) {
    DisplayLockGuard lock(this);
    if (!screensaver_mode_ || screensaver_container_ == nullptr)
        return;
    if (screensaver_status_label_ == nullptr) {
        auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
        lv_color_t text_color = lvgl_theme != nullptr ? lvgl_theme->text_color() : lv_color_black();
        // 不显式设字体：继承 screen 字体，避免 Assets::Apply 字体切换悬垂指针
        screensaver_status_label_ = lv_label_create(screensaver_container_);
        lv_obj_set_width(screensaver_status_label_, LV_HOR_RES - 32);
        lv_label_set_long_mode(screensaver_status_label_, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(screensaver_status_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(screensaver_status_label_, text_color, 0);
        lv_obj_align(screensaver_status_label_, LV_ALIGN_BOTTOM_MID, 0, -12);
        lv_obj_add_flag(screensaver_status_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (status.empty()) {
        lv_obj_add_flag(screensaver_status_label_, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_label_set_text(screensaver_status_label_, status.c_str());
        lv_obj_remove_flag(screensaver_status_label_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_invalidate(screensaver_status_label_);  // 局部刷新状态行区域
}

void CustomEpdDisplay::ShowScreensaverPage() {
    DisplayLockGuard lock(this);
    EnsureScreensaverContainer();
    screensaver_mode_ = true;
    dolphink::reading_session::Flush();  // 上报时机之一：进屏保（§3.4，无待报数据静默）
    // 云配置屏保模式（NVS，冷生效）：模式一走图片/同步流程；模式二/三/四为
    // 信息页，不加载 BMP、不做图片同步（数据来自缓存 dashboard + 本地时钟/
    // 传感器/服务端接口）
    screensaver_page_mode_ = dolphink::GetScreensaverMode();
    // 关机切屏保的全刷请求：模式二/三由 EnterStandby 的 RequestFullFlushNext 覆盖，
    // 模式四走 ss4 捕获 4 灰直驱；模式一关机路径终帧一次成型（见下），仅无图
    // 回退默认页时需要全刷重建基帧（兼防残影，与信息页全刷语义一致）。
    // 锁内置位避免被无关 flush 抢走
    const bool poweroff_full = poweroff_screensaver_pending_;
    poweroff_screensaver_pending_ = false;
    if (screensaver_page_mode_ != 1) {
        if (poweroff_full && screensaver_page_mode_ == 4) {
            // 关机切屏保（模式四）：同步预取阅读记录（有界：HTTP 超时 10s，离线
            // 失败沿用缓存数据）后终帧一次成型。原流程先进页、后台任务拉新数据
            // 回填，但回填回调经 Application::Schedule 排主任务，而关机流程正阻塞
            // 在 WaitPowerOffFlushed 里——回调永远排队不上，断电前定格旧数据
            dolphink::ReadingStats stats;
            if (dolphink::GetReadingStatsSync(&stats)) {
                screensaver_stats_ = stats;
            }
            RenderScreensaverInfoPage(/*fetch_stats_async=*/false);
        } else {
            RenderScreensaverInfoPage();
        }
        // 锁内武装 → invalidate：武装到 flush 之间持锁，无任何 flush 可插队消费
        // pending（挂卡/解码等长操作已在武装之前完成）；首个 flush 即本屏保帧
        ArmPowerOffFlushNotify();
        lv_obj_invalidate(lv_screen_active());
        return;
    }
    // TF 卡可能尚未挂载（屏保可从主页直接进入，SD 通常在阅读/录音时才挂载），
    // 先挂载再同步；已挂载时立即返回。可能阻塞主任务约 1 秒（仅首次）。
    MountSdCard();
    if (poweroff_full) {
        // 关机切屏保（模式一）：同步完成图片同步（有界：HTTP 超时 10s；离线
        // NetworkReady=false 直接跳过，沿用 TF 卡缓存）后终帧一次成型。原流程
        // 先 BW 预览 flush → 断电，后台同步回调的 4 灰终帧 Schedule 在主任务被
        // WaitPowerOffFlushed 阻塞期间永远排队不上：新图/灰阶升级全部丢失
        bool updated = false;
        dolphink::DashboardInfo sync_info;
        const bool has_image = dolphink::ScreensaverSyncOnce(&updated, &sync_info, 10000);
        // 只用非空数据覆盖缓存（同步失败时保留开机时数据）
        if (!sync_info.city.empty() || !sync_info.weather.empty() ||
            !sync_info.lunar_text.empty()) {
            screensaver_info_ = sync_info;
        }
        bool need_render = false;
        if (updated || (has_image && !screensaver_showing_image_)) {
            // 下载了新图，或 TF 卡缓存有图尚未加载：加载渲染
            if (updated) {
                FreeScreensaverImage();  // 强制丢弃缓存解码结果，重新读文件
            }
            need_render = LoadScreensaverImage();
        }
        if (need_render || (has_image && screensaver_image_ready_)) {
            // 有图即终帧：直接 4 灰全刷（EPD_Display4Gray 阻塞至波形完成），
            // 无 flush 依赖——BW 预览 + 后台 4 灰终帧的两段式不适用于关机路径
            RenderScreensaverImage4Gray();
            screensaver_final_direct_ = true;
            // 释放已武装的等待者（长按路径 OnPressUp 的 WaitPowerOffFlushed）：
            // 面板已是终帧，继续等 flush 没有意义。自动关机路径尚未武装则无操作
            // （调用方按 final_direct 跳过等待）
            if (poweroff_flush_pending_.exchange(false) && poweroff_flush_sem_ != nullptr) {
                xSemaphoreGive(poweroff_flush_sem_);
            }
            return;
        }
        // 服务端未设置图/下载失败且无缓存：默认信息页走常规 flush 等待路径
        standby_full_flush_pending_ = true;
        RenderScreensaverDefault();
        ArmPowerOffFlushNotify();
        lv_obj_invalidate(lv_screen_active());
        return;
    }
    // 先用 TF 卡缓存渲染（无缓存/文件无效显示默认页），后台同步回调里更新
    if (LoadScreensaverImage()) {
        RenderScreensaverImage();
    } else {
        RenderScreensaverDefault();
    }
    lv_obj_invalidate(lv_screen_active());
    // 锁内武装（语义同上分支）：首个 flush 必为本屏保帧，其 flush_cb 在面板
    // 波形完成后才 Give，断电不会打断刷新
    ArmPowerOffFlushNotify();
    dolphink::StartScreensaverSync(
        [this](bool has_image, bool updated, const dolphink::DashboardInfo& info) {
            Application::GetInstance().Schedule([this, has_image, updated, info]() {
                if (!screensaver_mode_)
                    return;  // 同步完成前已退出：丢弃
                DisplayLockGuard lock(this);
                // 只用非空数据覆盖缓存（下载失败时本次拉取为空，保留开机时数据）
                if (!info.city.empty() || !info.weather.empty() || !info.lunar_text.empty()) {
                    screensaver_info_ = info;
                }
                bool need_render = false;
                if (updated || (has_image && !screensaver_showing_image_)) {
                    // 下载了新图，或早前无图可显示现在有了：重新加载渲染
                    if (updated) {
                        FreeScreensaverImage();  // 强制丢弃缓存解码结果，重新读文件
                    }
                    need_render = LoadScreensaverImage();
                }
                if (need_render) {
                    // 新图就绪：直接四阶灰度全刷（终态，BW 预览只是同步期间的占位）
                    RenderScreensaverImage4Gray();
                } else if (!has_image || !screensaver_image_ready_) {
                    // 服务端未设置/下载失败/新图加载失败：默认信息页
                    // （文本比较器去重，避免重复全刷）；不能沿用旧图，否则
                    // 换图失败时用户会看到已废弃的旧屏保
                    RenderScreensaverDefault();
                } else {
                    // 无更新且本地有图：进入时是 BW 阈值预览，同步结束后切 4 灰全刷
                    RenderScreensaverImage4Gray();
                }
                lv_obj_invalidate(lv_screen_active());
            });
        },
        [this](const std::string& status) {
            ShowScreensaverStatus(status);  // 检查/下载进度/结果，底部状态行
        });
}

void CustomEpdDisplay::HideScreensaverPage() {
    DisplayLockGuard lock(this);
    if (!screensaver_mode_)
        return;
    screensaver_mode_ = false;
    screensaver_showing_image_ = false;
    if (screensaver_clock_timer_ != nullptr) {
        lv_timer_del(screensaver_clock_timer_);
        screensaver_clock_timer_ = nullptr;
    }
    if (screensaver_container_ != nullptr) {
        lv_obj_del(screensaver_container_);
        screensaver_container_ = nullptr;
    }
    screensaver_image_ = nullptr;
    screensaver_info_label_ = nullptr;
    screensaver_date_label_ = nullptr;
    screensaver_time_label_ = nullptr;
    // 表盘 canvas 随容器销毁；PSRAM 缓冲保留跨页面复用（析构时释放）
    screensaver_clock_canvas_ = nullptr;
    screensaver_climate_temp_label_ = nullptr;
    screensaver_climate_rh_label_ = nullptr;
    screensaver_climate_temp_cap_ = nullptr;
    screensaver_climate_rh_cap_ = nullptr;
    ss_climate_tick_ = 0;
    screensaver_reading_cap_ = nullptr;
    screensaver_reading_title_ = nullptr;
    screensaver_reading_bar_ = nullptr;
    screensaver_status_label_ = nullptr;
    cached_ss_time_[0] = '\0';
    cached_ss_date_[0] = '\0';
    cached_ss_climate_[0] = '\0';
    cached_ss_reading_.clear();
    // 模式四底图页：槽位标签随容器销毁；底图/捕获缓冲与判重键一并释放，
    // 再次进入时重新解码（LVGL 绘制时还要用解码器，持有过期引用有风险）
    for (lv_obj_t*& slot : ss4_slots_) {
        slot = nullptr;
    }
    ss4_bg_image_.reset();
    ss4_bg_failed_ = false;
    ss4_capture_pending_ = false;
    cached_ss4_content_.clear();
    if (ss4_compose_buf_ != nullptr) {
        heap_caps_free(ss4_compose_buf_);
        ss4_compose_buf_ = nullptr;
    }
    // 4 灰模式下退出：恢复黑白局刷（SWRESET + 重写 base image），随后
    // invalidate 让 LVGL 重绘当前 UI 覆盖到面板
    if (four_gray_active_) {
        EPD_RestoreBW();
    }
    // 保留已解码的 384KB PSRAM 缓存：再次进入无需重读 TF 卡，8MB PSRAM 代价可忽略；
    // 服务端更新时同步回调会主动释放重载
    lv_obj_invalidate(lv_screen_active());
}

bool CustomEpdDisplay::MountSdCard() {
    // 幂等 + 并发安全：主任务开书/屏保回跳与 custom_font 后台任务（开机预载字体的
    // 第一步就是挂卡）几乎同时进入时，后到者在锁内等先到者挂完（几百 ms），锁内
    // 复查 sd_mounted_ 直接返回 true。此前无锁时后者 spi_bus_initialize 报
    // INVALID_STATE 直接失败，屏保回跳被误判成"TF 卡未就绪"
    std::lock_guard<std::mutex> lock(sd_mount_mutex_);
    if (sd_mounted_)
        return true;

    ESP_LOGI(TAG, "Mounting SD card...");

    // 初始化 SPI2 总线用于 SD 卡
    spi_bus_config_t buscfg = {};
    buscfg.miso_io_num = SD_MISO_PIN;
    buscfg.mosi_io_num = SD_MOSI_PIN;
    buscfg.sclk_io_num = SD_SCK_PIN;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.max_transfer_sz = 4096;

    esp_err_t ret = spi_bus_initialize(SD_SPI_NUM, &buscfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init failed: %s", esp_err_to_name(ret));
        return false;
    }

    // SDSPI 挂载（参考 nologo/xingzhi-abs-2.0 实现）
    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.host_id = SPI2_HOST;
    slot_config.gpio_cs = SD_CS_PIN;
    slot_config.gpio_cd = SDSPI_SLOT_NO_CD;
    slot_config.gpio_wp = GPIO_NUM_NC;
    slot_config.gpio_int = GPIO_NUM_NC;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {};
    mount_config.format_if_mount_failed = false;
    // 微信读书会同时持有 shelf.bin、划线书评的索引/正文页文件与 EPUB 压缩包，
    // 需要比 5 个描述符更宽裕的上限，避免运行期 ENFILE。
    mount_config.max_files = 16;  // 阅读器+字体+manifest+屏保+EPUB 并发，8 会句柄耗尽
    mount_config.allocation_unit_size = 16 * 1024;

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    // 10 MHz：2.2MB 自定义字体读卡 ~3s（1MHz 需 ~28s），屏保/书籍下载同步提速；
    // 个别卡不稳时由上层 CRC 校验兜底，最差回退内置字体/重新下载
    host.max_freq_khz = 10000;

    sdmmc_card_t* card = NULL;
    ret = esp_vfs_fat_sdspi_mount(SD_MOUNT_POINT, &host, &slot_config, &mount_config, &card);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SD card mount failed: %s", esp_err_to_name(ret));
        spi_bus_free(SD_SPI_NUM);
        return false;
    }

    sd_mounted_ = true;
    sd_card_ = card;
    ESP_LOGI(TAG, "SD card mounted at %s", SD_MOUNT_POINT);

    // 打印卡信息
    sdmmc_card_print_info(stdout, card);

    return true;
}

void CustomEpdDisplay::UnmountSdCard() {
    std::lock_guard<std::mutex> lock(sd_mount_mutex_);
    if (!sd_mounted_)
        return;
    esp_vfs_fat_sdcard_unmount(SD_MOUNT_POINT, sd_card_);
    sd_mounted_ = false;
    sd_card_ = nullptr;
    ESP_LOGI(TAG, "SD card unmounted");
    // 释放 SPI 总线
    spi_bus_free(SD_SPI_NUM);
}

void CustomEpdDisplay::HideReadingView() {
    if (reading_container_ == nullptr)
        return;
    lv_obj_add_flag(reading_container_, LV_OBJ_FLAG_HIDDEN);
}

void CustomEpdDisplay::EnsureReadingContainer() {
    // 创建阅读容器（如果不存在）；调用方负责隐藏/显示与 invalidate
    if (reading_container_ != nullptr)
        return;

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();

    auto screen = lv_screen_active();
    reading_container_ = lv_obj_create(screen);
    lv_obj_set_size(reading_container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(reading_container_, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(reading_container_, 0, 0);
    lv_obj_set_style_pad_all(reading_container_, 0, 0);
    lv_obj_set_style_border_width(reading_container_, 0, 0);
    lv_obj_set_style_bg_color(reading_container_, lvgl_theme->background_color(), 0);
    lv_obj_set_scrollbar_mode(reading_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(reading_container_, LV_LAYOUT_NONE, 0);

    // 创建书架容器（使用普通对象 + label 列表，不依赖 lv_list 组件）
    bookshelf_list_ = lv_obj_create(reading_container_);
    lv_obj_set_size(bookshelf_list_, LV_HOR_RES, LV_VER_RES * 0.85);
    lv_obj_align(bookshelf_list_, LV_ALIGN_TOP_LEFT, 0,
                 text_font->line_height + lvgl_theme->spacing(4));  // 避开状态栏
    lv_obj_set_style_bg_opa(bookshelf_list_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bookshelf_list_, 0, 0);
    lv_obj_set_style_pad_all(bookshelf_list_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_layout(bookshelf_list_, LV_LAYOUT_NONE, 0);
    lv_obj_set_scrollbar_mode(bookshelf_list_, LV_SCROLLBAR_MODE_OFF);

    // 底部提示
    bookshelf_hint_label_ = lv_label_create(reading_container_);
    lv_obj_set_width(bookshelf_hint_label_, LV_HOR_RES);
    lv_obj_set_style_text_align(bookshelf_hint_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(bookshelf_hint_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(bookshelf_hint_label_, "上拨/下拨 选择  按下打开  BOOT返回");
    lv_obj_align(bookshelf_hint_label_, LV_ALIGN_BOTTOM_MID, 0, lvgl_theme->spacing(2));

    // 顶部提示条（默认隐藏）：阅读容器不透明全屏盖住状态栏，书架态的
    // ShowNotification 改在这里显示（书架列表起始行在其下方，不重叠）
    bookshelf_notify_label_ = lv_label_create(reading_container_);
    lv_obj_set_width(bookshelf_notify_label_, LV_HOR_RES);
    lv_obj_set_style_text_align(bookshelf_notify_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(bookshelf_notify_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(bookshelf_notify_label_, "");
    lv_obj_align(bookshelf_notify_label_, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_add_flag(bookshelf_notify_label_, LV_OBJ_FLAG_HIDDEN);
}

// 阅读模式统一收口：reading_mode_ 只能经此修改。
// 进入/退出阅读页（kReadingReader/kReadingEpub）时触发激活回调
// （主任务上下文、持显示锁；回调要求快速返回，重活由回调实现方自行处理）。
void CustomEpdDisplay::SetReadingMode(ReadingMode mode) {
    if (reading_mode_ == mode)
        return;
    const bool was_reader_page = IsReaderPageMode();
    reading_mode_ = mode;
    const bool is_reader_page = IsReaderPageMode();
    if (was_reader_page != is_reader_page && reader_page_active_cb_ != nullptr) {
        reader_page_active_cb_(reader_page_active_ctx_, is_reader_page);
    }
}

void CustomEpdDisplay::ShowBookshelf() {
    DisplayLockGuard lock(this);

    // 隐藏应用选择器和对话区
    if (app_selector_container_)
        lv_obj_add_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
    if (content_)
        lv_obj_add_flag(content_, LV_OBJ_FLAG_HIDDEN);

    EnsureReadingContainer();
    HideReadingView();
    lv_obj_clear_flag(reading_container_, LV_OBJ_FLAG_HIDDEN);

    SetReadingMode(kReadingBookshelf);
    bookshelf_selected_ = 0;
    bookshelf_page_ = 0;

    // 确保书单列表可见（防御性显式清除隐藏标志，避免首次创建后误隐藏）
    if (bookshelf_list_)
        lv_obj_clear_flag(bookshelf_list_, LV_OBJ_FLAG_HIDDEN);
    if (bookshelf_hint_label_)
        lv_obj_clear_flag(bookshelf_hint_label_, LV_OBJ_FLAG_HIDDEN);
    if (reader_text_label_)
        lv_obj_add_flag(reader_text_label_, LV_OBJ_FLAG_HIDDEN);
    if (reader_page_label_)
        lv_obj_add_flag(reader_page_label_, LV_OBJ_FLAG_HIDDEN);

    // 书架只展示云端同步的书籍（由 manifest 本地重建，无网络操作）
    dolphink::RefreshLocalShelf();
    bookshelf_items_ = dolphink::SnapshotShelf();
    ESP_LOGI(TAG, "ShowBookshelf: enter, %d cloud books, page=%d", (int)bookshelf_items_.size(),
             bookshelf_page_);

    // 强制布局计算，让新创建的 reading_container_ 子对象几何定稿后再渲染
    lv_obj_update_layout(reading_container_);

    // 渲染书架列表
    UpdateBookshelfHighlight();
    lv_obj_invalidate(lv_screen_active());
    // 精确标记容器脏区（首次创建后尤其需要）
    lv_obj_invalidate(reading_container_);
    // 进入书架后第一次 flush 用全刷波形上屏（清除残留影像）
    shelf_full_refresh_pending_ = true;
}

// UTF-8 字符数
static int Utf8Len(const std::string& s) {
    int n = 0;
    for (size_t i = 0; i < s.size();) {
        ++n;
        ++i;
        while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80)
            ++i;
    }
    return n;
}

// 书名展示规则：每行 4 个字；不超过 12 个字完整显示，
// 超过 12 个字显示前三行（12 字），第四行显示省略号
static std::string FormatBookTitle(const std::string& s) {
    int n = Utf8Len(s);
    int limit = (n <= 12) ? n : 12;
    std::string out;
    size_t i = 0;
    for (int c = 0; c < limit && i < s.size(); c++) {
        out += s[i];
        ++i;
        while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) {
            out += s[i++];
        }
        if ((c + 1) % 4 == 0 && c + 1 < limit)
            out += '\n';
    }
    if (n > 12)
        out += "\n…";
    return out;
}

void CustomEpdDisplay::UpdateBookshelfHighlight() {
    // 清除旧列表
    if (bookshelf_list_) {
        lv_obj_clean(bookshelf_list_);
    } else {
        return;
    }

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();

    // 强制布局计算，确保 lv_obj_get_width/height 返回准确值（修复首次创建几何未定稿）
    lv_obj_update_layout(bookshelf_list_);

    int total = (int)bookshelf_items_.size();

    // 修正越界的选中索引，并由选中索引推导当前页
    if (total > 0) {
        if (bookshelf_selected_ >= total)
            bookshelf_selected_ = total - 1;
        if (bookshelf_selected_ < 0)
            bookshelf_selected_ = 0;
    } else {
        bookshelf_selected_ = 0;
    }
    bookshelf_page_ = (total > 0) ? (bookshelf_selected_ / kBookshelfPageSize) : 0;

    ESP_LOGI(TAG, "UpdateBookshelfHighlight: %d books, selected=%d, page=%d", total,
             bookshelf_selected_, bookshelf_page_);

    // 更新底部提示（多页时显示页码）
    if (bookshelf_hint_label_ != nullptr) {
        int total_pages = (total + kBookshelfPageSize - 1) / kBookshelfPageSize;
        if (total_pages > 1) {
            char hint[96];
            snprintf(hint, sizeof(hint), "第 %d/%d 页  上拨/下拨选择 按下打开 BOOT返回",
                     bookshelf_page_ + 1, total_pages);
            lv_label_set_text(bookshelf_hint_label_, hint);
        } else {
            lv_label_set_text(bookshelf_hint_label_, "上拨/下拨选择  按下打开  BOOT返回");
        }
    }

    if (total == 0) {
        lv_obj_t* label = lv_label_create(bookshelf_list_);
        // 书单未拉到前显示同步中（拉取失败会 10s 自动重试），拉到过才确认云端无书
        lv_label_set_text(label, dolphink::HasSyncedOnce() ? "云端暂无书籍" : "正在同步云端书籍…");
        lv_obj_set_style_text_font(label, text_font, 0);
        lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(label, LV_HOR_RES);
        lv_obj_center(label);
        return;
    }

    // 固定 3 行 × 3 列 = 9 格
    const int cols = 3;
    const int rows = 3;
    const int slots = kBookshelfPageSize;

    lv_coord_t list_w = lv_obj_get_width(bookshelf_list_);
    lv_coord_t list_h = lv_obj_get_height(bookshelf_list_);
    lv_coord_t gap = lvgl_theme->spacing(2);
    lv_coord_t margin = lvgl_theme->spacing(2);
    lv_coord_t cell_w = (list_w - 2 * margin - (cols - 1) * gap) / cols;
    lv_coord_t cell_h = (list_h - 2 * margin - (rows - 1) * gap) / rows;

    int slot = bookshelf_selected_ % kBookshelfPageSize;

    for (int i = 0; i < slots; i++) {
        int row = i / cols;
        int col = i % cols;
        lv_coord_t x_off = margin + col * (cell_w + gap);
        lv_coord_t y_off = margin + row * (cell_h + gap);

        lv_obj_t* cell = lv_obj_create(bookshelf_list_);
        lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(cell, cell_w, cell_h);
        lv_obj_align(cell, LV_ALIGN_TOP_LEFT, x_off, y_off);
        // 书脊状大圆角（与 app_selector 框一致的 spacing(6)）
        lv_obj_set_style_radius(cell, lvgl_theme->spacing(6), 0);
        lv_obj_set_style_pad_all(cell, lvgl_theme->spacing(2), 0);
        lv_obj_set_scrollbar_mode(cell, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_layout(cell, LV_LAYOUT_NONE, 0);

        int gidx = bookshelf_page_ * kBookshelfPageSize + i;
        bool is_filled = (gidx < total);
        bool is_selected = (is_filled && i == slot);

        if (is_filled) {
            const auto& item = bookshelf_items_[gidx];
            const bool is_ready = (item.state == dolphink::BookState::kReady);
            const bool is_downloading = (item.state == dolphink::BookState::kDownloading);

            // 标题（每行 4 字，≤12 字完整显示，超长第 4 行显示省略号）
            std::string display_name = FormatBookTitle(item.title);
            const int name_chars = Utf8Len(item.title);
            const int name_lines = (name_chars <= 12) ? ((name_chars + 3) / 4) : 4;

            // 填充格：边框 2px
            lv_obj_set_style_bg_opa(cell, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(cell, 2, 0);
            lv_obj_set_style_border_color(cell, lvgl_theme->text_color(), 0);
            lv_obj_set_style_border_opa(cell, LV_OPA_COVER, 0);

            if (is_selected) {
                // 选中格：纯黑底 + 白字（1-bit 屏上对比最强，突出拨轮选中态）
                lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
                lv_obj_set_style_bg_color(cell, lv_color_black(), 0);
                lv_obj_set_style_border_width(cell, 2, 0);
            }

            // 标题 label（居中偏上，给下载进度留出第二行）
            lv_obj_t* name_label = lv_label_create(cell);
            lv_obj_set_style_text_font(name_label, text_font, 0);
            lv_obj_set_style_text_color(
                name_label, is_selected ? lv_color_white() : lvgl_theme->text_color(), 0);
            lv_obj_set_style_text_align(name_label, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_width(name_label, lv_pct(100));
            lv_label_set_long_mode(name_label, LV_LABEL_LONG_WRAP);
            // 已下载：标题加下划线；下载中/待下载：不加下划线
            if (is_ready) {
                lv_obj_set_style_text_decor(name_label, LV_TEXT_DECOR_UNDERLINE, 0);
            }
            lv_label_set_text(name_label, display_name.c_str());
            if (is_downloading) {
                // 多行标题顶格显示，进度行紧随其后，避免重叠
                lv_obj_align(name_label, LV_ALIGN_TOP_MID, 0, lvgl_theme->spacing(2));
            } else {
                lv_obj_align(name_label, LV_ALIGN_CENTER, 0, 0);
            }

            // 下载中：标题下方第二行显示进度
            if (is_downloading) {
                lv_obj_t* prog_label = lv_label_create(cell);
                lv_obj_set_style_text_font(prog_label, text_font, 0);
                lv_obj_set_style_text_color(
                    prog_label, is_selected ? lv_color_white() : lvgl_theme->text_color(), 0);
                lv_obj_set_style_text_align(prog_label, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_set_width(prog_label, lv_pct(100));
                char prog[24];
                if (item.percent < 0) {
                    snprintf(prog, sizeof(prog), "下载中…");
                } else {
                    snprintf(prog, sizeof(prog), "下载 %d%%", item.percent);
                }
                lv_label_set_text(prog_label, prog);
                lv_obj_align(prog_label, LV_ALIGN_TOP_MID, 0,
                             lvgl_theme->spacing(2) + name_lines * text_font->line_height);
            }

            ESP_LOGI(TAG, "  cell[%d] gidx=%d: %s state=%d pct=%d%s", i, gidx, display_name.c_str(),
                     (int)item.state, item.percent, is_selected ? " (sel)" : "");
        } else {
            // 空位格：淡边框
            lv_obj_set_style_bg_opa(cell, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(cell, 1, 0);
            lv_obj_set_style_border_color(cell, lvgl_theme->text_color(), 0);
            lv_obj_set_style_border_opa(cell, LV_OPA_30, 0);
        }
    }
}

// 后台打开任务请求（所有权约定——任务持有流式阅读资源（fd/页表/reader_text_），
// 取消（reader_open_seq_ 变化）时任务自身不碰共享资源，由退出路径统一释放）
struct BookOpenRequest {
    CustomEpdDisplay* self;
    uint32_t seq;
    std::string path;
    uint32_t restore_off = 0;  // 恢复定位：页首字节偏移（0 = 走 RestoreReadingPosition 页码恢复）
};

void CustomEpdDisplay::OpenCloudBook(const dolphink::ShelfItem& item) {
    // 需持锁调用（ReadingPress）。书架只含云端书：未就绪不可打开，绝不再报“SD 卡为空”。
    if (item.state != dolphink::BookState::kReady) {
        if (item.state == dolphink::BookState::kDownloading) {
            ShowNotification("正在下载，请稍候", 1500);
        } else {
            ShowNotification("等待下载", 1500);
            dolphink::Sync::GetInstance().RequestRetry();  // 触发后台同步尽快补下载
        }
        return;
    }

    OpenBookFullPath(std::string(dolphink::kBookDir) + "/" + item.file, item.id);
}

// 按完整路径打开文本书（云端书与番茄书共用打开链路：占位页 → 后台建页表
// → FinishBookOpen；语音跳转上下文按 manifest 记录的 id/updatedAt 装配）。
// 需持锁调用（OpenCloudBook / OpenFanqieBook 提交）。
void CustomEpdDisplay::OpenBookFullPath(const std::string& full_path, long book_id,
                                        bool from_fanqie) {
    ESP_LOGI(TAG, "OpenBookFullPath: id=%ld loading=%d busy=%d path=%s", book_id,
             reader_loading_ ? 1 : 0, reader_open_task_running_ ? 1 : 0, full_path.c_str());
    // 落盘二次确认（manifest 有记录但文件缺失时给出明确提示，而不是进入空白阅读页）
    struct stat st;
    if (stat(full_path.c_str(), &st) != 0 || S_ISDIR(st.st_mode)) {
        ESP_LOGE(TAG, "book missing on SD: %s", full_path.c_str());
        ShowNotification("书籍缺失，稍后重下", 2000);
        return;
    }

    current_book_path_ = full_path;
    reading_from_weread_ = false;        // 云端书架自有书，退出回本书架
    reading_from_fanqie_ = from_fanqie;  // 番茄移交书：退出回番茄书架并重新拉取列表

    // 语音跳转（§13）：缓存本书 id/updatedAt（轮询上下文上报 + 指令二次校验用）。
    // manifest 与书架同源，正常必命中；缺记录时置 0（本本书不响应语音跳转）
    reader_book_id_ = 0;
    reader_book_updated_at_.clear();
    for (const auto& lb : dolphink::LoadManifest()) {
        if (lb.id == book_id) {
            reader_book_id_ = lb.id;
            reader_book_updated_at_ = lb.updatedAt;
            break;
        }
    }

    // 重活（整读 / 建页表 + idx 缓存，7MB 书可达数秒）放后台任务执行，
    // 不持显示锁：加载期间书架 UI、滚轮、音频回调照常运行。
    // 先展示“加载中”占位页，完成后由任务持锁提交（FinishBookOpen）
    if (reader_loading_) {
        ShowNotification("正在加载书籍…", 1200);  // 单任务串行：加载中不接受新打开
        return;
    }
    LoadReaderTypography();  // NVS 载入字号/行距（后续分页、字体请求、idx 指纹都依赖）
    reader_open_seq_++;      // 使任何残余任务过期（防御）
    reader_loading_ = true;
    reader_turn_flush_cnt_ = 0;  // 新开书：翻页全刷计数重新累计
    // 番茄移交书：占位屏自移交 overlay 起持续在屏（base 已全刷），仅换文案；
    // 下载期间用户退出（阅读容器被隐藏）则退回强制全刷，避免占位叠在主页
    // base 上局刷出残影。书架路径首占位仍是深度切换，恒全刷清残影
    const bool placeholder_on_screen = from_fanqie && reading_container_ != nullptr &&
                                       !lv_obj_has_flag(reading_container_, LV_OBJ_FLAG_HIDDEN);
    ShowReaderLoading(!placeholder_on_screen);
    // 正文字体就绪后再开后台任务（ProceedBookOpenWithFont 回调链），此处不再直接建任务
    ProceedBookOpenWithFont();
}

// 番茄书移交阅读请求（番茄 App"开始阅读"回调；书可能尚未落盘，需先下载）
struct FanqieOpenRequest {
    CustomEpdDisplay* self;
    long books_id;
    std::string title;
};

void CustomEpdDisplay::FanqieDownloadTaskEntry(void* arg) {
    std::unique_ptr<FanqieOpenRequest> req(static_cast<FanqieOpenRequest*>(arg));
    CustomEpdDisplay* self = req->self;

    // 下载重活（串行抓取链路已由服务端完成，此处仅拉取整书 md，长文可达数十 MB）
    std::string path;
    dolphink::HttpResult r = dolphink::DownloadFanqieBook(req->books_id, req->title, path);
    const bool ok = (r == dolphink::HttpResult::Ok);
    ESP_LOGI(TAG, "fanqie dl done: id=%ld r=%d ok=%d path=%s", req->books_id, (int)r, ok ? 1 : 0,
             path.c_str());

    // 经 Application::Schedule 在主任务提交结果（LVGL 持锁操作）
    const long books_id = req->books_id;
    Application::GetInstance().Schedule([self, ok, books_id, path]() {
        DisplayLockGuard lock(self);
        if (self->reader_loading_) {
            self->reader_loading_ = false;
        }
        if (!ok) {
            ESP_LOGE(TAG, "fanqie book download failed (books_id=%ld)", books_id);
            self->ShowNotification("番茄书籍获取失败，请稍后重试", 3000);
            self->ShowAppSelector();  // 回主页（番茄书缺失属临时态，下次可重试）
            return;
        }
        self->OpenBookFullPath(path, books_id, /*from_fanqie=*/true);
    });
    vTaskDelete(nullptr);
}

void CustomEpdDisplay::OpenFanqieBook(long books_id, const std::string& title) {
    // 需持锁调用（番茄 App 移交回调，经 Application::Schedule 在主任务执行）
    ESP_LOGI(TAG, "OpenFanqieBook enter: id=%ld loading=%d", books_id, reader_loading_ ? 1 : 0);
    if (reader_loading_) {
        ShowNotification("正在加载书籍…", 1200);
        return;
    }
    // 本地已缓存快路径：manifest 有记录且文件在盘 → 直接打开（离线也能读），
    // 不再显示"正在下载"占位/起下载任务（DownloadFanqieBook 虽会在文件在盘时
    // 跳过下载，但占位文案错误且多绕一道后台任务）。文件缺失走下载链路补下
    for (const auto& lb : dolphink::LoadManifest()) {
        if (lb.source != "fanqie" || lb.id != books_id)
            continue;
        const std::string path = std::string(dolphink::kFanqieDir) + "/" + lb.file;
        struct stat st;
        if (stat(path.c_str(), &st) == 0 && !S_ISDIR(st.st_mode) && st.st_size > 0) {
            OpenBookFullPath(path, books_id, /*from_fanqie=*/true);
            return;
        }
        ESP_LOGW(TAG, "fanqie book file missing on SD: %s — re-download", path.c_str());
        break;
    }
    // 展示下载占位页（长文整书下载可达数十 MB，期间明示进度语义）。
    // 移交回调的 ShowReaderLoadingOverlay 已全刷重建 base 并显示占位，
    // 此处仅换文案（rebuild_base=false），不再重复全刷同一占位屏
    ShowReaderLoading(false);
    lv_label_set_text(reader_text_label_, "正在下载番茄书籍…\n首次打开可能需要数分钟");
    lv_label_set_text(reader_page_label_, "下载中…");
    reader_open_seq_++;
    reader_loading_ = true;  // 互斥：下载期间不接受重复打开
    auto* req = new FanqieOpenRequest{this, books_id, title};
    if (xTaskCreate(FanqieDownloadTaskEntry, "fanqie_dl", 8192, req, 4, nullptr) != pdPASS) {
        reader_loading_ = false;
        delete req;
        ShowNotification("内存不足，无法打开书籍", 2000);
        ShowAppSelector();
        return;
    }
}

// 后台打开任务：重活在此执行，不持显示锁
void CustomEpdDisplay::BookOpenTaskEntry(void* arg) {
    std::unique_ptr<BookOpenRequest> req(static_cast<BookOpenRequest*>(arg));
    CustomEpdDisplay* self = req->self;
    ESP_LOGI(TAG, "book_open start: seq=%lu off=%lu", (unsigned long)req->seq,
             (unsigned long)req->restore_off);

    // 重活：读文件（>128KB 建页表 + idx 缓存），循环内带取消检查点
    self->ReadFileContent(req->path, req->seq);
    ESP_LOGI(TAG, "book_open read done: seq=%lu", (unsigned long)req->seq);

    // 先无锁清存活标志（退出路径持锁等待此标志，若在锁内置位会互等）
    self->reader_open_task_running_ = false;
    if (req->seq == self->reader_open_seq_) {
        DisplayLockGuard lock(self);
        if (req->seq == self->reader_open_seq_) {
            self->FinishBookOpen(req->restore_off);  // 仍是最新的打开请求：提交结果并定位
        }
        // 拿锁期间代数变化（刚被退出/换书取消）：不碰共享资源，静默退出
    }
    // 过期请求：不碰任何共享资源（退出路径已释放/接管），静默退出
    vTaskDelete(nullptr);  // FreeRTOS 任务函数所有退出路径必须显式删除
}

void CustomEpdDisplay::FinishBookOpen(uint32_t restore_off) {
    // 需持锁调用（BookOpenTaskEntry）
    ESP_LOGI(TAG, "FinishBookOpen: off=%lu", (unsigned long)restore_off);
    reader_loading_ = false;
    CalculateReaderLayout();
    if (restore_off > 0) {
        // 排版不变的重开（流式 reflow）：页码已失效，按字节偏移定位页首
        reader_current_page_ = ReaderFindPageByOffset(restore_off);
    } else {
        RestoreReadingPosition();  // 跳转到上次阅读的页码（v3：字节偏移，含旧页码键迁移）
    }
    ApplyDolphinkProgress();  // 云端书：服务端进度水位更高时跳转（与网页端互通）
    ShowReaderPage();
    // 阅读会话计时起点（docs/289需求文档.md §3.4）：云端书带 bookId，
    // manifest 缺记录时仅书名（从路径推导）
    dolphink::LocalBook book;
    if (dolphink::FindBookByPath(current_book_path_, book)) {
        dolphink::reading_session::Begin(current_book_path_, book.title, book.id);
    } else {
        dolphink::reading_session::Begin(current_book_path_, "", 0);
    }
}

void CustomEpdDisplay::ShowReaderLoading(bool rebuild_base) {
    // 需持锁调用（OpenCloudBook）。进入阅读器 UI 并显示加载占位，
    // 页码 0/0：任务完成后 ShowReaderPage 会用真实数据覆盖
    if (bookshelf_list_)
        lv_obj_add_flag(bookshelf_list_, LV_OBJ_FLAG_HIDDEN);
    if (bookshelf_hint_label_)
        lv_obj_add_flag(bookshelf_hint_label_, LV_OBJ_FLAG_HIDDEN);
    EnsureReaderWidgets();
    // 三方 App 开书不经过 ShowBookshelf，而绑定页/退出主页路径会给容器加 HIDDEN：
    // 开书占位前显式恢复容器可见（与 OpenEpubFile 同口径）
    lv_obj_clear_flag(reading_container_, LV_OBJ_FLAG_HIDDEN);
    reader_finished_ = false;  // 新开书：清除读完页状态
    if (reader_finish_label_)
        lv_obj_add_flag(reader_finish_label_, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(reader_text_label_, "正在加载书籍…");
    lv_label_set_text(reader_page_label_, "加载中…");
    if (reading_mode_ != kReadingEpub)
        SetReadingMode(kReadingReader);
    ApplyReaderLabelStyle();  // 占位文案即用正文字号/行距渲染（避免先小字再跳变）
    // 开书是深度界面切换（书架列表 → 阅读正文），历史局刷残影最明显：
    // 占位帧强制全刷重建 base（复用 4 灰退出机制），正文在干净基线上局刷。
    // 全刷约 1-3s，恰好落在用户等待加载的空档。
    // 占位屏已在屏（rebuild_base=false）时跳过：base 刚全刷过，重复全刷
    // 只会重刷同一占位内容（番茄移交链 overlay → 下载 → 加载 三连全刷）
    if (rebuild_base)
        bw_base_pending_ = true;
    lv_obj_invalidate(lv_screen_active());
}

// 将文件路径哈希为 NVS 键（NVS 键最长 15 字符，仅允许 [a-zA-Z0-9_]）
std::string CustomEpdDisplay::MakeBookKey(const std::string& path) {
    // FNV-1a 32-bit 哈希，确定性跨编译/运行
    uint32_t h = 2166136261u;
    for (char c : path) {
        h ^= static_cast<uint8_t>(c);
        h *= 16777619u;
    }
    char buf[16];
    snprintf(buf, sizeof(buf), "rp_%08lx", (unsigned long)h);
    return buf;
}

void CustomEpdDisplay::SaveReadingPosition() {
    if (reader_loading_)
        return;  // 后台加载中：页码还是上一本书的，禁止写入
    if (current_book_path_.empty() || reader_total_pages_ <= 0)
        return;
    Settings settings("reader", true);
    if (reading_mode_ == kReadingEpub && epub_reader_ != nullptr && epub_chapter_ >= 0) {
        // EPUB：章号与章内页码分开存（rp_XXXXXXXX_ch / rp_XXXXXXXX_pg，各 ≤15 字符）
        settings.SetInt(MakeBookKey(current_book_path_) + "_ch", epub_chapter_);
        settings.SetInt(MakeBookKey(current_book_path_) + "_pg", reader_current_page_);
        ESP_LOGI(TAG, "Saved epub position: %s -> ch %d page %d/%d", current_book_path_.c_str(),
                 epub_chapter_, reader_current_page_ + 1, reader_total_pages_);
        return;
    }
    // v3：普通书存页首字节偏移（rp_XXXXXXXX_ro，14 字符 ≤ NVS 15 上限）。
    // 排版（字号/行距）变化后页码失效，字节偏移 + ReaderFindPageByOffset 可跨排版恢复；
    // 旧裸 rp_XXXXXXXX 页码键不再写入，仅由 RestoreReadingPosition 作迁移回退
    int32_t off = 0;
    if (reader_current_page_ >= 0 && reader_current_page_ < (int)reader_page_offsets_.size()) {
        off = (int32_t)reader_page_offsets_[reader_current_page_];
    }
    settings.SetInt(MakeBookKey(current_book_path_) + "_ro", off);
    ESP_LOGI(TAG, "Saved position: %s -> page %d/%d (offset %d)", current_book_path_.c_str(),
             reader_current_page_ + 1, reader_total_pages_, off);
}

void CustomEpdDisplay::RestoreReadingPosition() {
    if (current_book_path_.empty() || reader_total_pages_ <= 0)
        return;
    Settings settings("reader", true);
    // v3：优先字节偏移（_ro）——字号/行距变化后仍能恢复到同一内容位置
    const int32_t saved_ro = settings.GetInt(MakeBookKey(current_book_path_) + "_ro", -1);
    if (saved_ro > 0 && !reader_page_offsets_.empty()) {
        reader_current_page_ = ReaderFindPageByOffset((uint32_t)saved_ro);
        ESP_LOGI(TAG, "Restored position: %s -> page %d/%d (offset %d)", current_book_path_.c_str(),
                 reader_current_page_ + 1, reader_total_pages_, saved_ro);
        return;
    }
    // 迁移回退：旧裸 rp_XXXXXXXX 页码键（v2 及以前；普通书从未写过 _pg，无歧义）
    int32_t saved = settings.GetInt(MakeBookKey(current_book_path_), 0);
    if (saved < 0)
        saved = 0;
    if (saved >= reader_total_pages_)
        saved = reader_total_pages_ - 1;
    reader_current_page_ = saved;
    ESP_LOGI(TAG, "Restored position (legacy page key): %s -> page %d/%d",
             current_book_path_.c_str(), reader_current_page_ + 1, reader_total_pages_);
}

// ---------------------------------------------------------------------------
// Markdown 剥标记：书架云端书均为服务端按 md 规范生成的 .md 文本，阅读前把
// 标记剥成纯文本。全程只删字符、绝不增长（无序列表标记等宽替换为 '·'），
// 故流式路径页表仍基于原始文件分页（原文页高测量恒 ≥ 剥后实际高度，不会
// 溢出裁字），仅在页文本显示前对当前页剥离；小文件则在分页前整篇剥离。
// 表格按行原样保留（墨水屏无法渲染表格）；跨页被切开的行内标记会残留符号，
// 属可接受降级。有序列表保留编号。
// ---------------------------------------------------------------------------

// 行内标记剥离（单趟）：转义还原 \x→x、![alt](url)→alt、[text](url)→text、
// 强调/行内代码标记（* ** _ __ `）删除。词内下划线（如 a_b）按普通字符保留。
static void ReaderStripInlineMarkdown(std::string& s) {
    if (s.find_first_of("\\![*_`") == std::string::npos)
        return;  // 无标记特征：原样返回
    std::string out;
    out.reserve(s.size());
    auto is_alnum = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    };
    for (size_t i = 0; i < s.size();) {
        const char c = s[i];
        if (c == '\\' && i + 1 < s.size()) {  // 转义还原
            out += s[i + 1];
            i += 2;
            continue;
        }
        if (c == '[' || (c == '!' && i + 1 < s.size() && s[i + 1] == '[')) {
            const size_t label = (c == '!') ? i + 1 : i;  // '[' 位置
            const size_t close = s.find(']', label + 1);
            if (close != std::string::npos && close + 1 < s.size() && s[close + 1] == '(') {
                const size_t url_end = s.find(')', close + 2);
                if (url_end != std::string::npos) {
                    out.append(s, label + 1, close - label - 1);  // 保留链接文字/图片 alt
                    i = url_end + 1;
                    continue;
                }
            }
        }
        if (c == '`' || c == '*') {  // 强调/行内代码标记：删除
            ++i;
            continue;
        }
        if (c == '_') {  // CommonMark 口径：词内下划线非强调，保留
            if (i > 0 && i + 1 < s.size() && is_alnum(s[i - 1]) && is_alnum(s[i + 1])) {
                out += c;
            }
            ++i;
            continue;
        }
        out += c;
        ++i;
    }
    s.swap(out);
}

// 整篇剥离：逐行处理，保留 \n 行结构与 \n\n 段落分隔（CRLF 行尾归一为 LF）。
// 行级：去 ATX 标题/引用/无序列表前缀、删除代码围栏行、水平线转空行；
// 行内交由 ReaderStripInlineMarkdown。输出恒不长于输入。
static void ReaderStripMarkdown(std::string& text) {
    if (text.empty())
        return;
    std::string out;
    out.reserve(text.size());
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t eol = text.find('\n', pos);
        const bool has_nl = eol != std::string::npos;
        size_t content_end = has_nl ? eol : text.size();
        if (content_end > pos && text[content_end - 1] == '\r')
            content_end--;  // CRLF

        size_t lead = pos;
        while (lead < content_end && (text[lead] == ' ' || text[lead] == '\t'))
            lead++;
        std::string line = text.substr(lead, content_end - lead);

        bool drop_line = false;
        if (line.size() >= 3) {
            const char c0 = line[0];
            if (line.find_first_not_of(c0) == std::string::npos) {
                if (c0 == '-' || c0 == '*' || c0 == '_') {
                    out += '\n';  // 水平线 → 空行（保持段落分隔）
                    pos = has_nl ? eol + 1 : text.size();
                    continue;
                }
                if (c0 == '`' || c0 == '~')
                    drop_line = true;  // 代码围栏行：整行删除
            }
        }

        if (!drop_line) {
            // 嵌套前缀剥离（> 引用 / # 标题 / - * + 无序列表，可叠加）
            for (;;) {
                size_t l = 0;
                while (l < line.size() && (line[l] == ' ' || line[l] == '\t'))
                    l++;
                if (l >= line.size())
                    break;
                if (line[l] == '>') {
                    line.erase(0, l + 1);
                    continue;
                }
                if (line[l] == '#') {
                    size_t h = l;
                    while (h < line.size() && line[h] == '#')
                        h++;
                    if (h - l <= 6 && (h >= line.size() || line[h] == ' ' || line[h] == '\t')) {
                        line.erase(0, h);  // 删 # 串，残留空白由循环/下方统一去除
                        continue;
                    }
                }
                if ((line[l] == '-' || line[l] == '*' || line[l] == '+') && l + 1 < line.size() &&
                    (line[l + 1] == ' ' || line[l + 1] == '\t')) {
                    if (l > 0)
                        line.erase(0, l);  // 缩进：删（收缩）
                    // 标记+空格 → '·'：2 字节等宽替换，保证只删不加
                    if (line.size() >= 2)
                        line.replace(0, 2, "\xC2\xB7");
                    continue;
                }
                break;
            }
            size_t l2 = 0;
            while (l2 < line.size() && (line[l2] == ' ' || line[l2] == '\t'))
                l2++;
            if (l2 > 0)
                line.erase(0, l2);  // 标记删除后的残留缩进
            ReaderStripInlineMarkdown(line);
            out += line;
            if (has_nl)
                out += '\n';
        }
        pos = has_nl ? eol + 1 : text.size();
    }
    text.swap(out);
}

// ---------------------------------------------------------------------------
// 显示形态归一化（空行折叠 + 段首缩进）：书源 md/txt 用空行或换行分隔段落，
// 原样渲染会让网文短段落页面近半是空白行。归一化规则：
//  - 空行（仅 ASCII 空白）折叠为段界，连续空行丢弃；
//  - 段界后的首行与 indent_first 指示的页首段剥掉已有缩进（全角/半角空格）
//    后统一加两个全角空格「　　」；段内续行不动；
//  - 行首尾 ASCII 空白裁剪；输出恒以 '\n' 结尾（末行补齐）。
// every_nl=true 时每个 '\n' 都是段界（EPUB 块级文本 / 中文 txt 每行一段），
// false 时空行才是段界（markdown 硬换行段落内保留单换行）。
// 测量与渲染共用本函数（分页器逐段喂入、ShowReaderPage 逐页处理），口径一致；
// 全程只删不加（缩进为等宽替换已有缩进或固定前缀，页高测量按归一化后文本）。
// ---------------------------------------------------------------------------

static constexpr const char* kReaderParaIndent = "\xE3\x80\x80\xE3\x80\x80";  // 全角空格×2

// .txt → 每换行即段（中文 txt 惯例每行一段）；.md 等 → 空行段界
static bool ReaderIsPlainTextPath(const std::string& path) {
    if (path.size() < 4)
        return false;
    const char* tail = path.c_str() + path.size() - 4;
    return tail[0] == '.' && (tail[1] | 0x20) == 't' && (tail[2] | 0x20) == 'x' &&
           (tail[3] | 0x20) == 't';
}

// 判定一行是否为空行（仅 ASCII 空白；'\r' 视为空白）
static bool ReaderIsBlankLine(const std::string& line) {
    for (char c : line) {
        if (c != ' ' && c != '\t' && c != '\r')
            return false;
    }
    return true;
}

static bool ReaderIsAsciiSpace(char c) { return c == ' ' || c == '\t' || c == '\r'; }

// 段首行剥已有缩进：先 ASCII 空白，再整组全角空格（U+3000，3 字节），可混合叠加
static void ReaderStripLeadingIndent(std::string& line) {
    size_t l = 0;
    while (l < line.size() && ReaderIsAsciiSpace(line[l]))
        l++;
    line.erase(0, l);
    while (line.size() >= 3 && (uint8_t)line[0] == 0xE3 && (uint8_t)line[1] == 0x80 &&
           (uint8_t)line[2] == 0x80) {
        line.erase(0, 3);
        l = 0;
        while (l < line.size() && ReaderIsAsciiSpace(line[l]))
            l++;
        line.erase(0, l);
    }
}

// 归一化显示文本。strip_md=true 时先剥 markdown（流式页切片按原始字节读取）。
// 返回归一化文本（可能为空：输入全为空白行）。
static std::string ReaderNormalizeDisplay(const std::string& in, bool strip_md, bool indent_first,
                                          bool every_nl) {
    std::string s = in;
    if (strip_md)
        ReaderStripMarkdown(s);
    std::string out;
    out.reserve(s.size() + 64);
    size_t pos = 0;
    bool para_start = indent_first;
    while (pos < s.size()) {
        const size_t eol = s.find('\n', pos);
        const size_t line_end = (eol == std::string::npos) ? s.size() : eol;
        size_t content_end = line_end;
        if (content_end > pos && s[content_end - 1] == '\r')
            content_end--;  // CRLF
        std::string line = s.substr(pos, content_end - pos);
        pos = (eol == std::string::npos) ? s.size() : eol + 1;

        // 行首尾 ASCII 空白裁剪（尾部残留空格会造成幻影换行宽度）
        size_t l = 0;
        while (l < line.size() && ReaderIsAsciiSpace(line[l]))
            l++;
        size_t r = line.size();
        while (r > l && ReaderIsAsciiSpace(line[r - 1]))
            r--;
        if (r > l)
            line = line.substr(l, r - l);
        else
            line.clear();

        if (line.empty()) {
            para_start = true;  // 空行 → 段界
            continue;
        }
        if (para_start) {
            ReaderStripLeadingIndent(line);
            if (line.empty())
                continue;  // 整行只有缩进空白 → 空行
            out += kReaderParaIndent;
            para_start = false;
        }
        out += line;
        out += '\n';
        if (every_nl)
            para_start = true;  // 每换行即段：下一行也是段首
    }
    return out;
}

void CustomEpdDisplay::ReadFileContent(const std::string& path, uint32_t open_seq) {
    CloseStreamingReader();  // 换书时释放上一本的流式资源（幂等）

    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        ESP_LOGE(TAG, "Failed to open file: %s", path.c_str());
        reader_text_ = "无法打开文件";
        reader_total_pages_ = 1;
        return;
    }

    struct stat st;
    fstat(fd, &st);
    size_t file_size = st.st_size;

    // >128KB 改走流式阅读：页表常驻内存（带 .idx 缓存，重复打开秒开），
    // 正文按页从 SD 卡读取，内存占用与书体积无关；小文件整读进内存（原路径）
    if (file_size > 128 * 1024) {
        close(fd);
        if (OpenStreamingBook(path, open_seq))
            return;
        if (open_seq != reader_open_seq_)
            return;  // 已取消：不写共享状态
        ESP_LOGE(TAG, "OpenStreamingBook failed: %s", path.c_str());
        reader_text_ = "书籍打开失败";
        reader_total_pages_ = 1;
        return;
    }

    std::vector<char> buf(file_size + 1, 0);
    ssize_t nread = read(fd, buf.data(), file_size);
    close(fd);
    if (open_seq != reader_open_seq_)
        return;  // 已被换书/退出取消：丢弃结果
    size_t read_len = (nread > 0) ? (size_t)nread : 0;

    // 用 assign 而非 std::string(buf.data())：后者遇空字节会截断（UTF-16/含 null 文件）
    reader_text_.assign(buf.data(), read_len);

    // 剥除 UTF-8 BOM，避免首页出现乱码字符
    if (reader_text_.size() >= 3 && (uint8_t)reader_text_[0] == 0xEF &&
        (uint8_t)reader_text_[1] == 0xBB && (uint8_t)reader_text_[2] == 0xBF) {
        reader_text_.erase(0, 3);
    }

    // 小文件路径（流式大文件在显示页文本时剥标记）：分页前整篇剥 md 标记，
    // 页表/偏移/书签内容均基于剥后纯文本
    ReaderStripMarkdown(reader_text_);

    // 归一化显示形态（空行折叠 + 段首缩进）：页表/偏移/书签均基于归一化文本，
    // 渲染直接切片显示（小文件路径无逐页二次变换，口径天然一致）
    reader_para_every_nl_ = ReaderIsPlainTextPath(path);
    std::string normalized = ReaderNormalizeDisplay(reader_text_, /*strip_md=*/false,
                                                    /*indent_first=*/true, reader_para_every_nl_);
    reader_text_.swap(normalized);

    ESP_LOGI(TAG, "Read file %s, size=%d bytes, text_len=%d", path.c_str(), (int)read_len,
             (int)reader_text_.size());
}

// ---------------------------------------------------------------------------
// 大文件流式阅读：文件超过内存上限时启用。打开时顺序扫描一遍文件建立页表
// （每页起始字节偏移），页边界由 lv_txt_get_size 实测换行高度得出（见
// BuildStreamingPageTable），与 label 渲染同口径，杜绝页尾裁剪丢字。
// 翻页时按 [页表[p], 页表[p+1]) 字节区间从 SD 卡直接读取当前页。
// 云端进度按 页码/总页数 比例换算，与非流式路径互通。
// ---------------------------------------------------------------------------

bool CustomEpdDisplay::OpenStreamingBook(const std::string& path, uint32_t open_seq) {
    CloseStreamingReader();
    ComputeCharsPerPage();  // cps 仅作为超长段伪段截断粒度与 idx 指纹
    // 段界口径：.txt 每换行即段（中文 txt 惯例），.md 等 = 空行段界
    reader_para_every_nl_ = ReaderIsPlainTextPath(path);
    const int cps = reader_chars_per_page_;
    if (cps < 1)
        return false;

    struct stat st;
    if (stat(path.c_str(), &st) != 0 || st.st_size <= 0)
        return false;
    reader_file_size_ = st.st_size;

    reader_fd_ = open(path.c_str(), O_RDONLY);
    if (reader_fd_ < 0) {
        CloseStreamingReader();
        return false;
    }

    // 页表缓存命中（.idx，按大小/mtime/cps/首尾CRC 校验）直接跳过全文件扫描：
    // 7MB 书只需读 ~35KB 索引，重复打开秒开
    if (LoadPageTableCache(path, st)) {
        reader_streaming_ = true;
        ESP_LOGI(TAG, "OpenStreamingBook(cache): %s pages=%d cps=%d", path.c_str(),
                 (int)reader_page_offsets_.size(), cps);
        return true;
    }
    if (open_seq != reader_open_seq_)
        return false;  // 已取消：不释放，由退出路径统一接管

    // 剥除 UTF-8 BOM（与非流式路径 ReadFileContent 的处理一致）
    size_t start_off = 0;
    uint8_t head[3];
    if (lseek(reader_fd_, 0, SEEK_SET) == 0 && read(reader_fd_, head, 3) == 3 && head[0] == 0xEF &&
        head[1] == 0xBB && head[2] == 0xBF) {
        start_off = 3;
    }

    // 实测分页建表（边扫描边按段落喂给分页器，不整读文件）
    if (!BuildStreamingPageTable(open_seq, start_off)) {
        CloseStreamingReader();
        return false;
    }
    reader_streaming_ = true;
    SavePageTableCache(path, st);  // 落盘页表缓存，下次打开免扫描；失败不影响本次阅读
    ESP_LOGI(TAG, "OpenStreamingBook: %s size=%zu pages=%d cps=%d", path.c_str(), reader_file_size_,
             (int)reader_page_offsets_.size(), cps);
    return true;
}

bool CustomEpdDisplay::LoadStreamingPage(int page, std::string& out) {
    if (reader_fd_ < 0 || page < 0 || page >= (int)reader_page_offsets_.size())
        return false;
    const size_t start = reader_page_offsets_[page];
    const size_t end = (page + 1 < (int)reader_page_offsets_.size())
                           ? reader_page_offsets_[page + 1]
                           : reader_file_size_;
    if (end <= start) {
        out.clear();
        return true;
    }
    out.resize(end - start);
    if (lseek(reader_fd_, (off_t)start, SEEK_SET) < 0)
        return false;
    const ssize_t n = read(reader_fd_, out.data(), out.size());
    if (n < 0)
        return false;
    out.resize((size_t)n);
    return true;
}

void CustomEpdDisplay::CloseStreamingReader() {
    reader_streaming_ = false;
    if (reader_fd_ >= 0) {
        close(reader_fd_);
        reader_fd_ = -1;
    }
    reader_file_size_ = 0;
    reader_page_offsets_.clear();
    reader_page_offsets_.shrink_to_fit();
    reader_page_flags_.clear();
    reader_page_flags_.shrink_to_fit();
}

void CustomEpdDisplay::StopStreamingOrPendingOpen() {
    // 需持锁调用（BackToBookshelf / BackToAppSelector）
    if (!reader_loading_) {
        CloseStreamingReader();  // 幂等，非流式时无动作
        return;
    }
    // 后台加载中：流式资源由任务持有，递增代数让任务在检查点取消，
    // 并等待任务退出（检查点粒度 = 32KB 读取，通常 <100ms）后再释放。
    // 存活标志为 atomic 无锁置位，此处的持锁等待不会与任务提交互等
    reader_open_seq_++;
    const TickType_t wait_start = xTaskGetTickCount();
    while (reader_open_task_running_ && xTaskGetTickCount() - wait_start < pdMS_TO_TICKS(2000)) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!reader_open_task_running_)
        reader_loading_ = false;
    CloseStreamingReader();  // 任务已退出（或极端 SD 卡死超时），此时释放是安全的
}

// ---------------------------------------------------------------------------
// 页表缓存（书旁 <book>.f<字号>s<行距>.idx）：记录流式页表，重复打开免全文件扫描。
// 有效性键 = 文件大小 + mtime + cps + 首尾 4KB CRC32（内容被同尺寸覆盖时兜底）
//          + v3 排版指纹（字号/行距/正文字行高/chrome 字行高）。
// 指纹中行高字段兜底「同字号不同字体文件」：cbin 重下载或主题字体随版本变化时，
// 行高变化会连带 cps/页高变化，直接判失效重建。
// ---------------------------------------------------------------------------

namespace {
constexpr char kPageIdxMagic[8] = {
    'D', 'B', 'I', 'K',
    'v', '0', '0', '5'};  // v5 = v4 + 空行折叠/段首缩进排版口径（页界语义不变，逐页
                          // 增加 1 字节页首标志；旧缓存渲染口径不符，全量失效重建）

struct PageIdxHeader {
    char magic[8];
    uint32_t cps;         // 建表时的每页字符数（字体变化 → 缓存失效）
    uint32_t file_size;   // 源文件字节数
    int32_t mtime;        // 源文件修改时间（FAT 秒级时间戳）
    uint32_t head_crc;    // 源文件头部 4KB CRC32
    uint32_t tail_crc;    // 源文件尾部 4KB CRC32
    uint32_t page_count;  // 页数（= 偏移数组元素数）
    // ---- v3 排版指纹（字号/行距变化 → 缓存失效）----
    uint16_t font_size;   // 正文字号（30/34/38）
    uint16_t line_space;  // 行距（0/2/4/6/8）
    uint16_t body_lh;     // 正文字体行高（同字号换字体文件兜底）
    uint16_t chrome_lh;   // chrome（顶底栏）字体行高（主题字体变化 → 页高变化）
};
static_assert(sizeof(PageIdxHeader) == 40, "PageIdxHeader layout");

// 计算源文件头/尾 4KB 的 CRC32（复用已打开的源文件 fd）
uint32_t ReaderRangeCrc(int fd, size_t file_size, bool tail) {
    uint8_t buf[4096];
    const size_t len = std::min<size_t>(sizeof(buf), file_size);
    const off_t off = tail ? (off_t)(file_size - len) : 0;
    if (lseek(fd, off, SEEK_SET) < 0)
        return 0;
    if (read(fd, buf, len) != (ssize_t)len)
        return 0;
    return esp_rom_crc32_le(0, buf, len);
}
}  // namespace

bool CustomEpdDisplay::LoadPageTableCache(const std::string& path, const struct stat& st) {
    // 需已打开源文件（reader_fd_，用于 CRC 校验读取）
    if (reader_fd_ < 0 || reader_chars_per_page_ < 1)
        return false;

    const std::string idx_path = ReaderIdxPath(path);
    int fd = open(idx_path.c_str(), O_RDONLY);
    if (fd < 0)
        return false;

    bool ok = false;
    uint32_t* offsets = nullptr;
    uint8_t* flagbuf = nullptr;
    do {
        PageIdxHeader hdr;
        if (read(fd, &hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr))
            break;
        if (memcmp(hdr.magic, kPageIdxMagic, sizeof(hdr.magic)) != 0)
            break;
        auto chrome_font = static_cast<LvglTheme*>(current_theme_)->text_font()->font();
        if (hdr.cps != (uint32_t)reader_chars_per_page_ || hdr.file_size != (uint32_t)st.st_size ||
            hdr.mtime != (int32_t)st.st_mtime ||
            hdr.font_size != (uint16_t)EffectiveReaderFontSize() ||
            hdr.line_space != (uint16_t)reader_line_space_ ||
            hdr.body_lh != (uint16_t)ReaderBodyFont()->line_height ||
            hdr.chrome_lh != (uint16_t)chrome_font->line_height) {
            break;
        }
        // 每页至少 1 个字符：页数上界 = size/cps + 1（同时防损坏索引的大额分配）
        if (hdr.page_count == 0 ||
            hdr.page_count > (uint32_t)st.st_size / (uint32_t)reader_chars_per_page_ + 1) {
            break;
        }
        offsets = (uint32_t*)malloc(hdr.page_count * sizeof(uint32_t));
        if (offsets == nullptr)
            break;
        const ssize_t want = (ssize_t)(hdr.page_count * sizeof(uint32_t));
        if (read(fd, offsets, want) != want)
            break;
        // v5：页首标志（每页 1 字节，与偏移等长）
        flagbuf = (uint8_t*)malloc(hdr.page_count);
        if (flagbuf == nullptr)
            break;
        const ssize_t fwant = (ssize_t)hdr.page_count;
        if (read(fd, flagbuf, fwant) != fwant)
            break;

        // 首尾 CRC 校验：同尺寸覆盖的内容变化兜底（mtime 未变时）
        if (hdr.head_crc != ReaderRangeCrc(reader_fd_, st.st_size, false))
            break;
        if (hdr.tail_crc != ReaderRangeCrc(reader_fd_, st.st_size, true))
            break;

        // 偏移单调递增且落在文件范围内，首页起点为 0 或 BOM 后的 3
        if (offsets[0] != 0 && offsets[0] != 3)
            break;
        bool mono = true;
        for (uint32_t i = 1; i < hdr.page_count; i++) {
            if (offsets[i] <= offsets[i - 1] || offsets[i] >= (uint32_t)st.st_size) {
                mono = false;
                break;
            }
        }
        if (!mono)
            break;

        reader_page_offsets_.assign(offsets, offsets + hdr.page_count);
        reader_page_flags_.assign(flagbuf, flagbuf + hdr.page_count);
        ok = true;
    } while (false);

    free(offsets);
    free(flagbuf);
    close(fd);
    if (!ok) {
        ESP_LOGW(TAG, "Page index cache invalid, rebuilding: %s", idx_path.c_str());
    }
    return ok;
}

void CustomEpdDisplay::SavePageTableCache(const std::string& path, const struct stat& st) {
    // 需已打开源文件（reader_fd_，用于 CRC 计算）
    if (reader_fd_ < 0 || reader_page_offsets_.empty())
        return;

    const std::string idx_path = ReaderIdxPath(path);
    const std::string tmp_path = idx_path + ".tmp";
    int fd = open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return;

    bool ok = false;
    do {
        PageIdxHeader hdr = {};
        memcpy(hdr.magic, kPageIdxMagic, sizeof(hdr.magic));
        hdr.cps = (uint32_t)reader_chars_per_page_;
        hdr.file_size = (uint32_t)st.st_size;
        hdr.mtime = (int32_t)st.st_mtime;
        hdr.head_crc = ReaderRangeCrc(reader_fd_, st.st_size, false);
        hdr.tail_crc = ReaderRangeCrc(reader_fd_, st.st_size, true);
        hdr.page_count = (uint32_t)reader_page_offsets_.size();
        hdr.font_size = (uint16_t)EffectiveReaderFontSize();
        hdr.line_space = (uint16_t)reader_line_space_;
        hdr.body_lh = (uint16_t)ReaderBodyFont()->line_height;
        hdr.chrome_lh =
            (uint16_t)static_cast<LvglTheme*>(current_theme_)->text_font()->font()->line_height;
        if (write(fd, &hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr))
            break;
        const size_t bytes = reader_page_offsets_.size() * sizeof(uint32_t);
        if (write(fd, reader_page_offsets_.data(), bytes) != (ssize_t)bytes)
            break;
        // v5：页首标志（与偏移等长）
        if (reader_page_flags_.size() != reader_page_offsets_.size())
            reader_page_flags_.resize(reader_page_offsets_.size(), 0);
        if (write(fd, reader_page_flags_.data(), reader_page_flags_.size()) !=
            (ssize_t)reader_page_flags_.size())
            break;
        ok = true;
    } while (false);

    close(fd);
    if (ok) {
        // 先写临时文件再改名：避免写一半被当作有效缓存读入。
        // FATFS rename 目标已存在时返回 EEXIST，需先 unlink；
        // 顺带清理 v2 及更早的旧格式 <book>.idx（按文件名无法区分排版，不可复用）
        unlink(idx_path.c_str());
        unlink((path + ".idx").c_str());
        if (rename(tmp_path.c_str(), idx_path.c_str()) != 0) {
            unlink(tmp_path.c_str());
            ESP_LOGW(TAG, "Failed to rename page index cache: %s", idx_path.c_str());
        }
    } else {
        unlink(tmp_path.c_str());
        ESP_LOGW(TAG, "Failed to write page index cache: %s", idx_path.c_str());
    }
}

// ---------------------------------------------------------------------------
// UTF-8 字符级分页辅助：reader_text_ 是 UTF-8 字节串，分页计数按"字符"进行，
// 切片/统计必须按字符边界推进。若直接按字节 substr，CJK（每字符 3 字节）的
// 页面内容会缩水到预期的 1/3（表现为一页只有 6-8 行文字）。
// ---------------------------------------------------------------------------

// 从 byte_offset 起按字符推进 count 个字符，返回新的字节偏移（对齐字符边界）
static size_t ReaderAdvanceChars(const std::string& text, size_t byte_offset, int count) {
    size_t i = std::min(byte_offset, text.size());
    while (count-- > 0 && i < text.size()) {
        ++i;  // 当前字符首字节
        while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80)
            ++i;
    }
    return i;
}

// 统计 UTF-8 字符数
static int ReaderCountChars(const std::string& text) {
    int count = 0;
    for (size_t i = 0; i < text.size();) {
        ++count;
        ++i;
        while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80)
            ++i;
    }
    return count;
}

// ---------------------------------------------------------------------------
// 实测分页：分页边界由 lv_txt_get_size 按 label 的实际换行口径测量得出，
// 而非"每行字数 × 行数"估算。估算模型无法覆盖 \n 段落换行与标点避头尾，
// 实际行数超过估算时页尾被固定高度 label 裁掉，且翻页后不再出现（丢字）。
// ---------------------------------------------------------------------------

// 整段文本按 label 同口径（宽 = LV_HOR_RES-16、WRAP、左对齐、行距）测出的换行高度
static lv_coord_t ReaderMeasurePageHeight(const std::string& text, const lv_font_t* font,
                                          lv_coord_t line_space) {
    lv_point_t size;
    lv_txt_get_size(&size, text.c_str(), font, 0, line_space, LV_HOR_RES - 16, LV_TEXT_FLAG_NONE);
    return size.y;
}

// 返回 from 之后第一个段落边界之后的位置（= 新段起点），无边界则返回 text.size()。
// every_nl=false（md）：边界 = 空行 \n\n 或 \r\n\r\n（\r\n 与 \n 混排同样按空行处理）；
// every_nl=true（txt/EPUB）：每个 '\n' 即段界（中文 txt 惯例每行一段）
static size_t ReaderNextParagraphEnd(const std::string& text, size_t from, bool every_nl) {
    if (every_nl) {
        for (size_t i = from; i < text.size(); ++i) {
            if (text[i] == '\n')
                return i + 1;
        }
        return text.size();
    }
    size_t i = from;
    while (i < text.size()) {
        if (text[i] != '\n') {
            ++i;
            continue;
        }
        if (i + 1 < text.size() && text[i + 1] == '\n')
            return i + 2;  // \n\n
        if (i + 2 < text.size() && text[i + 1] == '\r' && text[i + 2] == '\n') {
            return i + 3;  // \n\r\n（\r\n\r\n 的尾部）
        }
        ++i;
    }
    return text.size();
}

// 实测分页器：逐段装入当前页，装不下则开新页；整段超页按行走页截断。
// 输出每页起始字节偏移（首页起点由调用方压入），页文本 = [offsets[p], offsets[p+1])
//
// 性能关键（首次建表快约一个数量级）：acc 恒以换行结尾或为空（段落自带段尾
// 换行），段落首行必然起始于新行，整页行数可直接算术叠加——段落行数由单段
// 一次 lv_txt_get_size 实测（O(段长)），换页判断与页组装 O(1)。旧实现每段
// 都把 acc+para 整页重排（O(页长)/段），建表耗时随页数成倍放大。
// 行数口径与整页实测严格等价：get_size 行数 = 换行迭代数 + 末尾换行的幻影
// 行；幻影行会被下一段首行吸收，故 page_lines 只累计迭代数。
//
// 排版口径（空行折叠 + 段首缩进）：流式路径喂入的是原始段字节，经
// AddParaDisplay 归一化（剥 md + 折叠空行 + 段首缩进）后实测；渲染端
// ShowReaderPage 对页切片走同一个 ReaderNormalizeDisplay——口径一致。
// 页界仍是原始文件字节偏移（进度/页表契约不变），段内超页截断时以每页
// 1 字节的 page_flags 记录「页首为段内续行」（渲染页首段不加缩进）。
struct MeasuredPageBuilder {
    std::vector<uint32_t>& offsets;
    std::vector<uint8_t>*
        page_flags;  // 页首标志（与 offsets 等长）；内存路径无逐页变换，传 nullptr
    const lv_font_t* font;
    lv_coord_t page_h;
    int lines_per_page;     // 页容量（整行数）= (page_h + line_space) / pitch
    lv_coord_t line_space;  // 行距（与 label style 一致）
    lv_coord_t pitch;       // 行距步进 = line_height + line_space
    uint32_t page_start;    // 当前页起始字节
    int page_lines;         // 当前页已装完整行数（迭代数，不含末尾幻影行）
    std::string acc;        // 当前页已装文本
    bool every_nl = false;  // 段界口径：true=每 \n 即段（txt/EPUB），false=空行段界（md）

    // 页界入表。flag bit0=页首为段内续行（渲染页首段不加缩进）。
    // 与上一页界重合时不重复推入（连续截断场景），否则产生 [X,X) 空白页
    // 且令 .idx 严格递增校验失效
    void PushBoundary(uint32_t off, uint8_t flag) {
        if (offsets.empty() || offsets.back() != off) {
            offsets.push_back(off);
            if (page_flags != nullptr)
                page_flags->push_back(flag);
        }
        page_start = off;
        acc.clear();
        page_lines = 0;
    }

    // 装入一段显示形态文本（段首缩进已含，恒以 '\n' 结尾或为 EOF 残段）。
    // 仅内存路径直接调用（disp 即归一化文本切片，偏移同域，整段超页走
    // SplitOversizedPara 按行走页）；流式路径统一从 AddParaDisplay 进入。
    // 段落首行起始于新行（acc 恒以换行结尾），行数算术叠加：
    // lines(acc+para) = page_lines + it(para) + 幻影(para)
    // get_size 高度 = N×pitch − line_space（N 含幻影行）：整除前必须补回
    // line_space 才等于 N。行距>0 时直接整除会吞掉每段一行，容量判定偏松
    // → 页尾溢出被 label 裁掉且不再出现（丢字）
    void AddPara(uint32_t para_start, const std::string& para, uint8_t boundary_flag = 0) {
        if (para.empty())
            return;
        uint32_t cur_start = para_start;
        for (;;) {
            const int para_lines =
                (ReaderMeasurePageHeight(para, font, line_space) + line_space) / pitch;
            // 段末换行的幻影行会被下一段首行吸收，只累计迭代数
            const int counted = para_lines - ((para.back() == '\n' || para.back() == '\r') ? 1 : 0);
            if (page_lines + counted <= lines_per_page) {
                acc += para;
                page_lines += counted;
                return;
            }
            if (!acc.empty()) {
                PushBoundary(cur_start, boundary_flag);  // 换页后整段重试
                continue;
            }
            SplitOversizedPara(cur_start, para);  // 整段超页：按行走页
            return;
        }
    }

    // 流式路径：喂入原始段字节（含 markdown 标记与段尾空行分隔符）。
    // 归一化为显示形态（剥 md + 空行折叠 + 段首缩进）后实测组页；纯空白段
    // 整段丢弃（连续空行折叠的载体）。整段超页时先断页再按原始可视行分片，
    // 页界保持原始文件字节偏移。
    void AddParaDisplay(uint32_t raw_start, const std::string& raw_para, bool indent_first,
                        uint8_t boundary_flag) {
        std::string disp =
            ReaderNormalizeDisplay(raw_para, /*strip_md=*/true, indent_first, every_nl);
        if (disp.empty())
            return;
        const int disp_lines =
            (ReaderMeasurePageHeight(disp, font, line_space) + line_space) / pitch -
            ((disp.back() == '\n' || disp.back() == '\r') ? 1 : 0);
        if (disp_lines <= lines_per_page) {
            AddPara(raw_start, disp, boundary_flag);
            return;
        }
        // 超页段：当前页已装内容则先断页（新页自段首起，flag 随段首口径）
        if (!acc.empty())
            PushBoundary(raw_start, boundary_flag);
        AddOversizedParaRaw(raw_start, raw_para, indent_first);
    }

    // 超页段按原始可视行分片组页（流式专用）：
    //  - 页界 = 原始可视行起点（lv_text_get_next_line 与 lv_text_get_size 内部
    //    是同一换行原语，见 lvgl lv_text.c；单次顺序扫描即可，无需逐页二分）；
    //  - 测量用原始行文本（不剥标记：剥只删不增 → 测量行数 ≥ 剥后渲染行数，
    //    页尾不溢出）；段首行加缩进与渲染页首段同口径，续页页首不加缩进；
    //  - 空白可视行（段尾空行分隔符）渲染折叠为空：不计行、不作页界；
    //  - 行数口径与整页实测等价（每行幻影被下一行吸收），逐行 O(段长)。
    void AddOversizedParaRaw(uint32_t raw_start, const std::string& raw_para, bool indent_first) {
        lv_text_attributes_t attrs;
        lv_text_attributes_init(&attrs);
        attrs.letter_space = 0;  // 与 ReaderMeasurePageHeight / label 口径一致
        attrs.line_space = line_space;
        attrs.max_width = LV_HOR_RES - 16;
        attrs.text_flags = LV_TEXT_FLAG_NONE;
        size_t ls = 0;      // 段内当前原始行起点
        bool first = true;  // 段首行（渲染含缩进）
        while (ls < raw_para.size()) {
            const size_t frag_raw_start = ls;
            uint32_t next = lv_text_get_next_line(
                raw_para.data() + ls, (uint32_t)(raw_para.size() - ls), font, nullptr, &attrs);
            if (next == 0)
                next = 1;  // 防御：保证推进
            const size_t le = std::min(ls + (size_t)next, raw_para.size());
            const bool ends_nl = raw_para[le - 1] == '\n' || raw_para[le - 1] == '\r';
            std::string frag = raw_para.substr(ls, le - ls);
            ls = le;
            if (ReaderIsBlankLine(frag))
                continue;  // 空行分隔符：渲染折叠为空
            if (first && indent_first)
                frag = std::string(kReaderParaIndent) + frag;  // 段首缩进（渲染同口径）
            if (!ends_nl)
                frag += '\n';  // 可视行止于换行点：补行界（幻影被下一行吸收）
            const int frag_lines =
                (ReaderMeasurePageHeight(frag, font, line_space) + line_space) / pitch - 1;
            if (page_lines + frag_lines > lines_per_page && page_lines > 0) {
                // 段内续行页 flag=1（页首不缩进）；首片恰逢新页（上一段恰好
                // 填满当前页）时该页起于段首，flag=0 与测量缩进口径一致
                PushBoundary(raw_start + (uint32_t)frag_raw_start, (first && indent_first) ? 0 : 1);
            }
            acc += frag;
            page_lines += frag_lines;
            first = false;
        }
    }

    // 整段超过一页容量（内存路径）：按行走页。lv_text_get_next_line 与
    // lv_text_get_size 内部是同一换行原语（见 lvgl lv_text.c），单次顺序
    // 扫描得到的页界与逐页二分实测完全一致（每页装满 lines_per_page 个
    // 整行，页界 = 溢出行起点），避免逐页二分的重复测量。
    void SplitOversizedPara(uint32_t para_start, const std::string& para) {
        lv_text_attributes_t attrs;
        lv_text_attributes_init(&attrs);
        attrs.letter_space = 0;  // 与 ReaderMeasurePageHeight / label 口径一致
        attrs.line_space = line_space;
        attrs.max_width = LV_HOR_RES - 16;
        attrs.text_flags = LV_TEXT_FLAG_NONE;

        size_t line_start = 0;   // 段内当前行起点
        size_t group_begin = 0;  // 当前页内容的段内起点
        int lines = 0;           // 当前页已装迭代行数
        while (line_start < para.size()) {
            uint32_t next =
                lv_text_get_next_line(para.data() + line_start,
                                      (uint32_t)(para.size() - line_start), font, nullptr, &attrs);
            if (next == 0)
                next = 1;  // 防御：保证推进
            const size_t line_end = std::min(line_start + (size_t)next, para.size());
            const bool ends_nl = para[line_end - 1] == '\n' || para[line_end - 1] == '\r';
            ++lines;
            // 行尾换行的幻影行计入溢出检查；当前页仅有一行时强制装入
            // （对齐二分保底，保证推进不卡死）
            if (lines + (ends_nl ? 1 : 0) > lines_per_page && lines > 1) {
                offsets.push_back((uint32_t)(para_start + line_start));
                page_start = (uint32_t)(para_start + line_start);
                group_begin = line_start;
                lines = 1;  // 本行成为新页首行
            }
            line_start = line_end;
        }
        acc.assign(para, group_begin, para.size() - group_begin);
        page_lines = lines;
    }
};

// 正文可用高度：与 EnsureReaderWidgets 中 reader_text_label_ 的高度完全一致，
// 实测分页以它为页高上限
lv_coord_t CustomEpdDisplay::ReaderTextHeight() const {
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    const lv_coord_t top_bar_h = text_font->line_height + lvgl_theme->spacing(4);
    const lv_coord_t bottom_h = text_font->line_height + lvgl_theme->spacing(4);
    return kLvglHeight - top_bar_h - lvgl_theme->spacing(2) - bottom_h - lvgl_theme->spacing(2);
}

// 对 reader_text_（小文件整读 / EPUB 章节文本）建实测页表
bool CustomEpdDisplay::BuildMemoryPageTable() {
    const lv_font_t* font = ReaderBodyFont();
    const lv_coord_t page_h = ReaderTextHeight();
    if (font == nullptr || reader_text_.empty())
        return false;
    const lv_coord_t pitch = font->line_height + reader_line_space_;
    if (page_h < pitch)
        return false;

    reader_page_offsets_.clear();
    reader_page_offsets_.push_back(0);  // 首页从 0 开始（调用前已剥 BOM）
    // n 行占用 = n×pitch − line_space ≤ page_h → 容量 = (page_h + line_space) / pitch
    MeasuredPageBuilder builder{reader_page_offsets_,
                                nullptr,  // 内存路径无逐页变换，无页首标志
                                font,
                                page_h,
                                (page_h + reader_line_space_) / pitch,
                                reader_line_space_,
                                pitch,
                                0,
                                0,
                                {}};
    // 归一化文本以单换行分段（段首缩进已内嵌），逐行喂入；单行超页走
    // SplitOversizedPara（显示文本同域，页界精确）
    size_t para_begin = 0;
    while (para_begin < reader_text_.size()) {
        const size_t eol = reader_text_.find('\n', para_begin);
        const size_t para_end = (eol == std::string::npos) ? reader_text_.size() : eol + 1;
        builder.AddPara(para_begin, reader_text_.substr(para_begin, para_end - para_begin));
        para_begin = para_end;
    }
    ESP_LOGI(TAG, "Measured page table: %d pages (memory, %d bytes)",
             (int)reader_page_offsets_.size(), (int)reader_text_.size());
    return true;
}

// 流式实测分页：顺序扫描 fd，按段落（md 空行段界 / txt 单换行段界；超长段按
// 32KB 伪段截断）喂给分页器归一化实测，不整读文件、不持锁、带取消检查点
bool CustomEpdDisplay::BuildStreamingPageTable(uint32_t open_seq, size_t start_off) {
    const lv_font_t* font = ReaderBodyFont();
    const lv_coord_t page_h = ReaderTextHeight();
    if (font == nullptr || reader_fd_ < 0)
        return false;
    const lv_coord_t pitch = font->line_height + reader_line_space_;
    if (page_h < pitch)
        return false;

    reader_page_offsets_.clear();
    reader_page_flags_.clear();
    reader_page_offsets_.push_back(start_off);
    reader_page_flags_.push_back(0);  // 首页 = 文件起点（段首，页首段加缩进）
    // n 行占用 = n×pitch − line_space ≤ page_h → 容量 = (page_h + line_space) / pitch
    MeasuredPageBuilder builder{reader_page_offsets_,
                                &reader_page_flags_,
                                font,
                                page_h,
                                (page_h + reader_line_space_) / pitch,
                                reader_line_space_,
                                pitch,
                                (uint32_t)start_off,
                                0,
                                {},
                                reader_para_every_nl_};

    static constexpr size_t kBlockBytes = 32 * 1024;
    std::string buf;  // 待切段字节（对应文件偏移 buf_file_off）
    // 一次预留上限容量：append 不再触发扩容重分配（大字号 blob 驻留时
    // PSRAM 水位紧张，扩容的「新块+拷贝」临时双倍曾直接 bad_alloc abort）
    buf.reserve(kBlockBytes * 2);
    size_t buf_file_off = start_off;
    size_t off = start_off;
    bool chunk_at_para_start = true;       // 下一 chunk 是否起于真实段首（伪段截断的余部为 false）
    std::vector<char> block(kBlockBytes);  // 堆上读缓冲（任务栈仅 8KB，禁用栈上大缓冲）
    if (lseek(reader_fd_, (off_t)start_off, SEEK_SET) < 0)
        return false;  // BOM 探测后复位
    // 内存不足兜底：38 号 blob（3.79MB）驻留时 PSRAM 水位紧张，任何大块分配
    // 失败都会抛 bad_alloc——任务里未捕获异常直接 abort。捕获后按建表失败
    // 处理，走上层既有降级链（字号内存不足 ≈ 字号不可用）
    for (;;) {
        try {
            if (open_seq != reader_open_seq_)
                return false;  // 已取消：不释放，由退出路径接管
            // 提取 buf 中的完整段
            if (!buf.empty()) {
                const size_t para_end = ReaderNextParagraphEnd(buf, 0, reader_para_every_nl_);
                if (para_end < buf.size()) {
                    builder.AddParaDisplay((uint32_t)buf_file_off, buf.substr(0, para_end),
                                           chunk_at_para_start, chunk_at_para_start ? 0 : 1);
                    buf.erase(0, para_end);
                    buf_file_off += para_end;
                    chunk_at_para_start = true;  // 段界之后必是新段起点
                    continue;
                }
                if (buf.size() > kBlockBytes) {
                    // 超长段截断为伪段（字符边界）：段内按原始可视行分页；
                    // 余部仍属同一段 → 无段首缩进，若成新页页首 flag=1
                    const size_t cut = ReaderAdvanceChars(buf, 0, reader_chars_per_page_ * 8);
                    builder.AddParaDisplay((uint32_t)buf_file_off, buf.substr(0, cut),
                                           /*indent_first=*/false, /*boundary_flag=*/1);
                    buf.erase(0, cut);
                    buf_file_off += cut;
                    chunk_at_para_start = false;
                    continue;
                }
            }
            if (off >= reader_file_size_) {
                if (!buf.empty())  // EOF 残段
                    builder.AddParaDisplay((uint32_t)buf_file_off, buf, chunk_at_para_start,
                                           chunk_at_para_start ? 0 : 1);
                break;
            }
            // 继续读入 32KB
            const size_t want = std::min<size_t>(block.size(), reader_file_size_ - off);
            const ssize_t n = read(reader_fd_, block.data(), want);
            if (n <= 0) {
                if (!buf.empty())
                    builder.AddParaDisplay((uint32_t)buf_file_off, buf, chunk_at_para_start,
                                           chunk_at_para_start ? 0 : 1);
                break;
            }
            buf.append(block.data(), (size_t)n);
            off += (size_t)n;
            if (buf.size() > kBlockBytes) {
                // append 后立即截断超长段（字符边界），把 buf 峰值钉在 2×32KB，
                // 不等下一轮循环顶部检查——38 号 blob 驻留时曾因 buf 无界增长
                // 到 64KB+ 扩容失败抛 bad_alloc abort
                const size_t cut = ReaderAdvanceChars(buf, 0, reader_chars_per_page_ * 8);
                builder.AddParaDisplay((uint32_t)buf_file_off, buf.substr(0, cut),
                                       /*indent_first=*/false, /*boundary_flag=*/1);
                buf.erase(0, cut);
                buf_file_off += cut;
                chunk_at_para_start = false;
            }
        } catch (const std::bad_alloc&) {
            ESP_LOGE(TAG, "page table rebuild OOM (font %d)", EffectiveReaderFontSize());
            return false;
        }
    }

    // 空文件或全部内容装不进任何页（字体异常）视为失败
    if (reader_page_offsets_.size() < 1 || reader_page_offsets_[0] >= reader_file_size_) {
        return false;
    }
    ESP_LOGI(TAG, "Measured page table: %d pages (streaming, %zu bytes)",
             (int)reader_page_offsets_.size(), reader_file_size_);
    return true;
}

void CustomEpdDisplay::ComputeCharsPerPage() {
    // 每页字符数：由可用区域高度与实测字宽推导（随正文字体/行距自适应）。
    // 顶/底栏 chrome 仍用主题字体；正文测宽用 ReaderBodyFont()（cbin 槽位或主题字体）
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    const lv_font_t* body_font = ReaderBodyFont();

    // 与 ShowReaderPage 保持一致的可用区域计算
    lv_coord_t top_bar_h = text_font->line_height + lvgl_theme->spacing(4);
    lv_coord_t bottom_h = text_font->line_height + lvgl_theme->spacing(4);
    lv_coord_t avail_h =
        kLvglHeight - top_bar_h - bottom_h - lvgl_theme->spacing(4);  // 顶部+底部额外间距

    // 每行字数按当前字体实测（'中' 的字宽）：原硬编码 20 是 24px 字号的标定值，
    // 30px 霞鹜文楷实际约 15 字/行，按 20 估算的页会超出可显示行数，
    // 整页底部数行被裁掉且翻页后不再出现（阅读内容丢失）
    const uint16_t cjk_w = lv_font_get_glyph_width(body_font, 0x4E2D, 0);  // '中'
    int chars_per_line = cjk_w > 0 ? (LV_HOR_RES - 16) / cjk_w : 20;
    if (chars_per_line < 1)
        chars_per_line = 20;
    // n 行占用 = n×pitch − line_space ≤ avail_h → 行容量 = (avail_h + ls) / pitch
    // （流式估算与 EPUB 章节共用：行距对两种阅读页一致生效）
    const int pitch = body_font->line_height + reader_line_space_;
    int lines_per_page = (avail_h + reader_line_space_) / pitch;

    reader_chars_per_page_ = lines_per_page * chars_per_line;
    if (reader_chars_per_page_ < 100)
        reader_chars_per_page_ = 200;
}

void CustomEpdDisplay::CalculateReaderLayout() {
    reader_finished_ = false;  // 新开/重开书：清除读完页状态
    ComputeCharsPerPage();

    if (reader_streaming_) {
        // 流式模式：实测页表在 OpenStreamingBook 建表时已确定
        reader_total_pages_ = (int)reader_page_offsets_.size();
        reader_current_page_ = 0;
        ESP_LOGI(TAG, "Reader(streaming): %d pages, %d chars/page", reader_total_pages_,
                 reader_chars_per_page_);
        return;
    }

    // 小文件整读 / EPUB 章节：实测分页（边界与渲染同口径，不丢字）
    if (BuildMemoryPageTable()) {
        reader_total_pages_ = (int)reader_page_offsets_.size();
        reader_current_page_ = 0;
        return;
    }
    reader_page_offsets_.clear();

    // 兜底：旧 cps 等分估算（实测建表失败时，如主题字体未就绪）
    const int total_chars = ReaderCountChars(reader_text_);
    reader_total_pages_ = total_chars / reader_chars_per_page_;
    if (total_chars % reader_chars_per_page_ != 0) {
        reader_total_pages_++;
    }
    if (reader_total_pages_ < 1)
        reader_total_pages_ = 1;

    reader_current_page_ = 0;
    ESP_LOGI(TAG, "Reader: %d chars, %d pages, %d chars/page", total_chars, reader_total_pages_,
             reader_chars_per_page_);
}

void CustomEpdDisplay::EnsureReaderWidgets() {
    // 需持锁调用。创建/复用阅读器文本与页码控件（ShowReaderPage / ShowReaderLoading 共用）
    // 阅读器控件统一挂在 reading_container_ 下。三方 App（番茄/微信读书）可跳过书架页
    // 直接开书，此时容器尚未创建；而 LVGL 对 parent==NULL 的 lv_*_create 会把对象
    // 当作"屏幕"创建（parent=NULL），首次对它 clear_flag(HIDDEN) 时
    // mark_layout_as_dirty(NULL) 直接崩溃（EXCVADDR=0x2a），故先确保容器存在。
    EnsureReadingContainer();
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();

    // 创建阅读器 UI（如果不存在）
    if (reader_text_label_ == nullptr) {
        // 计算顶部和底部区域高度
        lv_coord_t top_bar_h = text_font->line_height + lvgl_theme->spacing(4);
        lv_coord_t text_area_top = top_bar_h + lvgl_theme->spacing(2);
        // 页高与实测分页共享同一计算（ReaderTextHeight），保证测量与渲染一致
        lv_coord_t text_area_h = ReaderTextHeight();

        // 创建文本容器（带高度限制，防止与页码重叠）
        reader_text_label_ = lv_label_create(reading_container_);
        lv_obj_set_width(reader_text_label_, LV_HOR_RES - 16);
        lv_obj_set_height(reader_text_label_, text_area_h);
        lv_label_set_long_mode(reader_text_label_, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(reader_text_label_, LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_set_style_text_color(reader_text_label_, lvgl_theme->text_color(), 0);
        lv_obj_set_style_text_font(reader_text_label_, text_font, 0);
        lv_obj_align(reader_text_label_, LV_ALIGN_TOP_LEFT, 8, text_area_top);

        // 页码 label（固定在底部）
        reader_page_label_ = lv_label_create(reading_container_);
        lv_obj_set_width(reader_page_label_, LV_HOR_RES);
        lv_obj_set_style_text_align(reader_page_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(reader_page_label_, lvgl_theme->text_color(), 0);
        lv_obj_set_style_text_font(reader_page_label_, text_font, 0);
        lv_obj_align(reader_page_label_, LV_ALIGN_BOTTOM_MID, 0, -lvgl_theme->spacing(2));

        // 顶部语音状态行（语音跳转 PTT 状态/操作提示，云端书常驻，见
        // ShowReaderPage/SetReaderVoiceStatus）：单行打点截断，识别文字可能较长
        reader_voice_label_ = lv_label_create(reading_container_);
        lv_obj_set_width(reader_voice_label_, LV_HOR_RES);
        lv_label_set_long_mode(reader_voice_label_, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_align(reader_voice_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(reader_voice_label_, lvgl_theme->text_color(), 0);
        lv_obj_set_style_text_font(reader_voice_label_, text_font, 0);
        lv_obj_align(reader_voice_label_, LV_ALIGN_TOP_MID, 0, 0);
        lv_obj_add_flag(reader_voice_label_, LV_OBJ_FLAG_HIDDEN);

        // 读完页 label：正文区水平+垂直居中，默认隐藏（reader_finished_ 时显示）
        reader_finish_label_ = lv_label_create(reading_container_);
        lv_obj_set_width(reader_finish_label_, LV_HOR_RES - 32);
        lv_label_set_long_mode(reader_finish_label_, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(reader_finish_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(reader_finish_label_, lvgl_theme->text_color(), 0);
        lv_obj_set_style_text_font(reader_finish_label_, text_font, 0);
        // label 高度随内容：用正文区中心相对整屏中心的偏移做垂直居中
        lv_obj_align(reader_finish_label_, LV_ALIGN_CENTER, 0,
                     text_area_top + text_area_h / 2 - LV_VER_RES / 2);
        lv_obj_add_flag(reader_finish_label_, LV_OBJ_FLAG_HIDDEN);
    }

    // 正文区几何随 chrome 字体行高联动刷新：自定义字体在线更新、PSRAM 水位兜底
    // 回绑内置字体（release_ui）都会改 theme text_font 行高，而页表/正文按当前
    // ReaderTextHeight 实测分页；label 高度与 y 偏移若停留在旧值，会裁掉页尾
    // 行或底部留白。EnsureReaderWidgets 每次翻页都会调用，重算幂等开销可忽略
    {
        const lv_coord_t refresh_top =
            text_font->line_height + lvgl_theme->spacing(4) + lvgl_theme->spacing(2);
        const lv_coord_t refresh_h = ReaderTextHeight();
        lv_obj_set_height(reader_text_label_, refresh_h);
        lv_obj_align(reader_text_label_, LV_ALIGN_TOP_LEFT, 8, refresh_top);
        lv_obj_align(reader_finish_label_, LV_ALIGN_CENTER, 0,
                     refresh_top + refresh_h / 2 - LV_VER_RES / 2);
    }

    // 无条件清除隐藏标志：BackToBookshelf() 会隐藏这两个 label，
    // 重新进入阅读器时必须重新显示，否则点开书会一直空白
    lv_obj_clear_flag(reader_text_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(reader_page_label_, LV_OBJ_FLAG_HIDDEN);
}

void CustomEpdDisplay::ShowReaderPage() {
    DisplayLockGuard lock(this);

    // 隐藏书架列表
    if (bookshelf_list_)
        lv_obj_add_flag(bookshelf_list_, LV_OBJ_FLAG_HIDDEN);
    if (bookshelf_hint_label_)
        lv_obj_add_flag(bookshelf_hint_label_, LV_OBJ_FLAG_HIDDEN);

    EnsureReaderWidgets();
    // 阅读容器可能仍带 HIDDEN（绑定页/退出主页路径加的）：翻页/重开时恢复可见
    lv_obj_clear_flag(reading_container_, LV_OBJ_FLAG_HIDDEN);

    // 顶部语音状态行：云端书常驻显示（空闲=操作提示「按住BOOT对话」；语音交互
    // 期间保留实时状态文本，翻页不打断），本地书/EPUB 隐藏
    if (reader_voice_label_ != nullptr) {
        if (reader_book_id_ > 0) {
            if (!reader_voice_active_)
                lv_label_set_text(reader_voice_label_, "按住BOOT对话");
            lv_obj_clear_flag(reader_voice_label_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(reader_voice_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }

    // 读完页：正文区居中"本书已读完"，最后一行居中"按下重新开始"（拨轮按下重开本书）
    if (reader_finished_) {
        lv_obj_add_flag(reader_text_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(reader_page_label_, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(reader_finish_label_, "本书已读完\n\n按下重新开始");
        lv_obj_clear_flag(reader_finish_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_invalidate(lv_screen_active());
        return;
    }
    lv_obj_add_flag(reader_finish_label_, LV_OBJ_FLAG_HIDDEN);

    // 显示当前页文本（按 UTF-8 字符切片：reader_chars_per_page_ 是字符数，
    // 直接按字节 substr 会把 CJK 页面内容缩水到预期的 1/3）
    std::string page_text;
    if (reader_streaming_) {
        // 流式模式：页表给出当前页的精确字节区间，直接从 SD 卡读取。
        // 页表/偏移基于原始文件字节（建表端 AddParaDisplay 与此处走同一个
        // ReaderNormalizeDisplay 归一化：剥 md + 空行折叠 + 段首缩进，口径
        // 一致）；段内续行页（flag bit0）页首段不加缩进
        if (LoadStreamingPage(reader_current_page_, page_text)) {
            const bool mid_para = reader_current_page_ < (int)reader_page_flags_.size() &&
                                  (reader_page_flags_[reader_current_page_] & 0x01) != 0;
            page_text = ReaderNormalizeDisplay(page_text, /*strip_md=*/true,
                                               /*indent_first=*/!mid_para, reader_para_every_nl_);
        } else {
            page_text = "读取失败";
        }
    } else if (!reader_page_offsets_.empty()) {
        // 实测页表：直接按字节偏移切片（建表测量口径与渲染一致，不丢字）
        const size_t n = reader_page_offsets_.size();
        const size_t start = reader_page_offsets_[reader_current_page_];
        const size_t end = (reader_current_page_ + 1 < (int)n)
                               ? reader_page_offsets_[reader_current_page_ + 1]
                               : reader_text_.size();
        page_text = reader_text_.substr(start, end - start);
    } else {
        const int first_char = reader_current_page_ * reader_chars_per_page_;
        const size_t start = ReaderAdvanceChars(reader_text_, 0, first_char);
        const size_t end = ReaderAdvanceChars(reader_text_, start, reader_chars_per_page_);
        page_text = reader_text_.substr(start, end - start);
    }
    // 魔法书签：记录当前页实际显示正文（读取失败时不覆盖旧内容）
    if (page_text != "读取失败")
        reader_page_content_ = page_text;

    lv_label_set_text(reader_text_label_, page_text.c_str());

    // 更新页码（EPUB 附加章号）
    const bool epub =
        reading_mode_ == kReadingEpub && epub_reader_ != nullptr && epub_chapter_ >= 0;
    char page_buf[80];
    if (epub) {
        snprintf(page_buf, sizeof(page_buf), "第 %d / %d 页 · 第 %d / %d 章",
                 reader_current_page_ + 1, reader_total_pages_, epub_chapter_ + 1,
                 epub_reader_->chapterCount());
    } else {
        // 降级可见提示（§3.9）：期望字号加载失败/文件缺失时，正文实际为内置字体
        snprintf(page_buf, sizeof(page_buf), "第 %d / %d 页%s", reader_current_page_ + 1,
                 reader_total_pages_, reader_font_degraded_ ? " · 内置字体" : "");
    }
    lv_label_set_text(reader_page_label_, page_buf);

    if (reading_mode_ != kReadingEpub)
        SetReadingMode(kReadingReader);
    ApplyReaderLabelStyle();  // 渲染出口统一对齐正文字体/行距（幂等；EPUB 恒主题字体+行距0）
    ESP_LOGI(TAG, "ShowReaderPage: text_len=%d, page=%d/%d, page_text_len=%d",
             (int)reader_text_.size(), reader_current_page_ + 1, reader_total_pages_,
             (int)page_text.size());
    lv_obj_invalidate(lv_screen_active());
}

// 阅读页局刷翻页累计满阈值 → 置位一次全刷：借下一次 flush 走
// EPD_DisplayPartBaseImage 重建基帧清除残影（bw_base_pending_ 由 flush_cb 消费，
// 与摇晃/书架全刷同一机制，多请求天然合并）。仅成功翻页路径调用（持锁上下文）
static constexpr int kReaderTurnFlushInterval = 50;

void CustomEpdDisplay::BumpReaderTurnFlush() {
    if (++reader_turn_flush_cnt_ >= kReaderTurnFlushInterval) {
        reader_turn_flush_cnt_ = 0;
        bw_base_pending_ = true;
    }
}

void CustomEpdDisplay::ForceFullRefresh() {
    DisplayLockGuard lock(this);
    bw_base_pending_ = true;  // 下一段 flush 全刷重建 base（优先于 shelf 标志消费）
    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::ReaderPrevPage() {
    if (reader_loading_)
        return;                             // 后台加载中：页表/文本未就绪
    dolphink::reading_session::PageTurn();  // 活跃锚点（§3.4：以翻页判定阅读活跃）
    if (reading_mode_ == kReadingEpub) {
        if (reader_current_page_ > 0) {
            reader_current_page_--;
        } else if (epub_reader_ != nullptr && epub_chapter_ > 0) {
            const int prev = epub_chapter_ - 1;
            SaveReadingPosition();
            if (!LoadEpubChapter(prev))
                return;  // 加载失败保持原地
            epub_chapter_ = prev;
            reader_current_page_ = reader_total_pages_ - 1;  // 新章从最后一页进入
        } else {
            return;
        }
        BumpReaderTurnFlush();
        ShowReaderPage();
        SaveReadingPosition();  // 每次翻页即保存，断电也不丢进度
        return;
    }
    if (reading_mode_ != kReadingReader)
        return;
    if (reader_finished_) {
        reader_finished_ = false;  // 读完页向前翻：回到最后一页
        BumpReaderTurnFlush();
        ShowReaderPage();
        return;
    }
    if (reader_current_page_ > 0) {
        reader_current_page_--;
        BumpReaderTurnFlush();
        ShowReaderPage();
        SaveReadingPosition();  // 每次翻页即保存，断电也不丢进度
    }
}

void CustomEpdDisplay::ReaderNextPage() {
    if (reader_loading_)
        return;                             // 后台加载中：页表/文本未就绪
    dolphink::reading_session::PageTurn();  // 活跃锚点（§3.4：以翻页判定阅读活跃）
    if (reading_mode_ == kReadingEpub) {
        if (reader_current_page_ < reader_total_pages_ - 1) {
            reader_current_page_++;
        } else if (epub_reader_ != nullptr && epub_chapter_ + 1 < epub_reader_->chapterCount()) {
            const int next = epub_chapter_ + 1;
            SaveReadingPosition();
            if (!LoadEpubChapter(next))
                return;  // 加载失败保持原地
            epub_chapter_ = next;
        } else {
            return;
        }
        BumpReaderTurnFlush();
        ShowReaderPage();
        SaveReadingPosition();  // 每次翻页即保存，断电也不丢进度
        return;
    }
    if (reading_mode_ != kReadingReader)
        return;
    if (reader_finished_)
        return;
    if (reader_current_page_ < reader_total_pages_ - 1) {
        reader_current_page_++;
        BumpReaderTurnFlush();
        ShowReaderPage();
        SaveReadingPosition();  // 每次翻页即保存，断电也不丢进度
    } else {
        reader_finished_ = true;                    // 最后一页再向后翻：进入读完页（进度保持末页）
        dolphink::reading_session::MarkFinished();  // finished 首报胜出，仅云端书生效
        BumpReaderTurnFlush();
        ShowReaderPage();
    }
}

void CustomEpdDisplay::BackToBookshelf() {
    bool exit_to_weread = false;
    bool exit_to_fanqie = false;
    char bookId[64] = {};
    float fraction = 0.0f;
    uint32_t tocIndex = 0;
    {
        DisplayLockGuard lock(this);

        // 微信读书产物：必须在 CloseEpub 前收集本地进度（清理后阅读器状态不可得）
        if (reading_from_weread_) {
            exit_to_weread = GetCurrentWereadProgress(bookId, sizeof(bookId), &fraction, &tocIndex);
        }

        // 退出阅读器前保存当前页码
        SaveReadingPosition();
        MarkDolphinkProgress();            // 云端书：进度水位合并 + 触发后台上传（非云端书无动作）
        dolphink::reading_session::End();  // 会话段收尾 + 触发批量上报（§3.4）
        if (reading_mode_ == kReadingEpub)
            CloseEpub();               // 释放 EPUB 与章节文本
        StopStreamingOrPendingOpen();  // 取消在途加载并释放流式资源
        OnReaderExited();  // 排版菜单关闭 + 正文槽位释放 + UI 字体回载（无副作用于 EPUB）
        current_book_path_.clear();

        if (reading_from_weread_) {
            // 微信读书移交的书：退出阅读 = 回到微信读书（书架），不进本书架。
            // 进度已收集，回调（锁外）由板级发起云端同步，完成后经 done 回调显示书架。
            reading_from_weread_ = false;
            SetReadingMode(kReadingNone);
            bookshelf_items_.clear();
            reader_text_.clear();
            HideReadingView();
        } else if (reading_from_fanqie_) {
            // 番茄移交的书：退出阅读 = 回到番茄书架，不进本书架。
            // 回调（锁外）由板级重启番茄应用，书架列表由应用重新拉取刷新。
            reading_from_fanqie_ = false;
            exit_to_fanqie = true;
            SetReadingMode(kReadingNone);
            bookshelf_items_.clear();
            reader_text_.clear();
            HideReadingView();
        } else {
            exit_to_weread = false;
            // 隐藏阅读器
            reader_finished_ = false;      // 清除读完页状态
            reader_voice_active_ = false;  // 清除语音交互状态（回书架后重新提示）
            if (reader_finish_label_)
                lv_obj_add_flag(reader_finish_label_, LV_OBJ_FLAG_HIDDEN);
            if (reader_text_label_)
                lv_obj_add_flag(reader_text_label_, LV_OBJ_FLAG_HIDDEN);
            if (reader_page_label_)
                lv_obj_add_flag(reader_page_label_, LV_OBJ_FLAG_HIDDEN);
            if (reader_voice_label_)
                lv_obj_add_flag(reader_voice_label_, LV_OBJ_FLAG_HIDDEN);

            // 显示书架（从云端快照取最新下载状态）
            bookshelf_items_ = dolphink::SnapshotShelf();
            if (bookshelf_list_)
                lv_obj_clear_flag(bookshelf_list_, LV_OBJ_FLAG_HIDDEN);
            if (bookshelf_hint_label_)
                lv_obj_clear_flag(bookshelf_hint_label_, LV_OBJ_FLAG_HIDDEN);

            SetReadingMode(kReadingBookshelf);
            UpdateBookshelfHighlight();
            lv_obj_invalidate(lv_screen_active());
        }
    }
    if (exit_to_weread && exit_to_we_read_cb_ != nullptr) {
        exit_to_we_read_cb_(exit_to_we_read_ctx_, bookId, fraction, tocIndex);
    } else if (exit_to_fanqie && exit_to_fanqie_cb_ != nullptr) {
        exit_to_fanqie_cb_(exit_to_fanqie_ctx_);
    }
}

void CustomEpdDisplay::BackToAppSelector() {
    DisplayLockGuard lock(this);

    // 防御性保存（若仍处于阅读器模式直接退出）
    SaveReadingPosition();
    MarkDolphinkProgress();            // 云端书：进度水位合并 + 触发后台上传（非云端书无动作）
    dolphink::reading_session::End();  // 会话段收尾 + 触发批量上报（§3.4）
    if (reading_mode_ == kReadingEpub)
        CloseEpub();   // 释放 EPUB 与章节文本
    OnReaderExited();  // 排版菜单关闭 + 正文槽位释放 + UI 字体回载
    current_book_path_.clear();
    reading_from_weread_ = false;
    reading_from_fanqie_ = false;

    // 退出 Dolphink 同步（非阻塞：置停止位，在途网络请求自行收尾，
    // 过期 UI 回调由代数守卫丢弃）并清理绑定页
    dolphink::Sync::GetInstance().StopAsync();
    HideBindScreen();

    // 隐藏阅读容器
    HideReadingView();

    // 重置阅读状态
    SetReadingMode(kReadingNone);
    StopStreamingOrPendingOpen();  // 取消在途加载并释放流式资源（幂等）
    bookshelf_items_.clear();
    reader_text_.clear();

    // 显示应用选择器
    app_selector_mode_ = true;
    lv_obj_clear_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
    UpdateAppSelectorHighlight();
    lv_obj_invalidate(lv_screen_active());
}

// ============================================================================
// 阅读排版（字号 30/34/38 + 行距 0/2/4/6/8，方案 §3.6/§3.7/§3.9/§3.10）：
//  - 字号/行距仅设备端 NVS 持久化（"reader" ns），不上云；
//  - 30 号正文 = 当前生效 30 号字体（主题字体 / UI 覆盖字体），零 blob 流转；
//    34/38 正文 = TF 卡 cbin blob，生命周期收口在 custom_font 管理任务，
//    槽位仅持 shared_ptr；cbin 字形原地引用 blob，释放前必须零引用回绑；
//  - 分页四处行距口径：ReaderMeasurePageHeight / SplitOversizedPara /
//    lines_per_page / reader_text_label_ style（本文件上方实测分页区）；
//  - .idx 排版指纹 v3：<书>.f<字号>s<行距>.idx，字号或行距变化自动重建。
// ============================================================================

// 排版菜单样张（预览字号渲染；菜单固定行距 0，避免样张行数随行距误导）
static constexpr char kReaderMenuSample[] =
    "春眠不觉晓，处处闻啼鸟。夜来风雨声，花落知多少。拨动滚轮调整字号与行间距，"
    "按下确认立即生效，阅读进度自动保持。";

std::string CustomEpdDisplay::ReaderIdxPath(const std::string& book_path) const {
    // 排版指纹入文件名：不同字号/行距的页表互不复用（旧 <书>.idx 由保存路径清理）
    return book_path + ".f" + std::to_string(EffectiveReaderFontSize()) + "s" +
           std::to_string(reader_line_space_) + ".idx";
}

void CustomEpdDisplay::LoadReaderTypography() {
    // 需持锁调用（OpenCloudBook）。非法值归零默认（旧版本/损坏数据兜底）
    Settings settings("reader", true);
    int size = settings.GetInt("rd_font_sz", 30);
    if (size != custom_font::kFontSmall && size != custom_font::kFontMedium &&
        size != custom_font::kFontLarge) {
        size = 30;
    }
    int space = settings.GetInt("rd_line_sp", 0);
    if (space < 0 || space > 8 || space % 2 != 0)
        space = 0;
    reader_font_size_ = size;
    reader_line_space_ = space;
    reader_font_degraded_ = false;  // 新开书重试上次降级的档位
    ESP_LOGI(TAG, "Reader typography: size=%d line_space=%d", reader_font_size_,
             reader_line_space_);
}

int CustomEpdDisplay::EffectiveReaderFontSize() const {
    // 实际生效字号：34/38 仅在槽位驻留同号 blob 时成立；否则（30 号/降级/槽位
    // 被换出）恒 30 —— 分页、idx 指纹、label 样式统一走本口径，杜绝错位。
    // 普通阅读页与 EPUB 阅读页共用同一排版档位（菜单入口一致）
    if (IsReadingMode() && reader_font_size_ != 30 && reader_body_font_ != nullptr &&
        reader_font_slot_size_ == reader_font_size_) {
        return reader_font_size_;
    }
    return 30;
}

const lv_font_t* CustomEpdDisplay::ReaderBodyFont() const {
    if (EffectiveReaderFontSize() != 30 && reader_body_font_ != nullptr) {
        return reader_body_font_->font();
    }
    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    return lvgl_theme->text_font()->font();
}

void CustomEpdDisplay::ApplyReaderLabelStyle() {
    // 需持锁调用。正文 label 字体/行距的唯一写入口（开书占位/正文渲染/菜单共用）。
    // 普通阅读页与 EPUB 阅读页共用同一排版档位（EffectiveReaderFontSize/行距）
    if (reader_text_label_ == nullptr)
        return;
    if (IsReadingMode()) {
        lv_obj_set_style_text_font(reader_text_label_, ReaderBodyFont(), 0);
        lv_obj_set_style_text_line_space(reader_text_label_, reader_line_space_, 0);
        return;
    }
    // 非阅读模式（退出收口等）：还原主题字体、行距 0
    lv_obj_remove_local_style_prop(reader_text_label_, LV_STYLE_TEXT_FONT, 0);
    lv_obj_set_style_text_line_space(reader_text_label_, 0, 0);
}

void CustomEpdDisplay::DetachReaderFontSlot() {
    // 需持锁调用。清空正文槽位并把正文 label 回绑当前生效字体（30 号 = 主题字体）。
    // 仅解 label 引用，不动 UI 覆盖锁与字形缓存——由调用方按场景补齐
    reader_body_font_.reset();
    reader_font_slot_size_ = 30;
    if (IsReadingMode()) {
        ApplyReaderLabelStyle();
    }
}

void CustomEpdDisplay::StripLocalFontRefs(lv_obj_t* obj, const lv_font_t* font) {
    if (obj == nullptr || font == nullptr)
        return;
    uint32_t n = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < n; i++) {
        StripLocalFontRefs(lv_obj_get_child(obj, i), font);
    }
    // 局部样式优先于主题：重绑后仍解析出 font 的对象必挂局部字体（悬空源），
    // 摘除后回归主题继承（已重绑内置）。无局部样式的对象 remove 为 no-op
    if (lv_obj_get_style_text_font(obj, LV_PART_MAIN) == font) {
        lv_obj_remove_local_style_prop(obj, LV_STYLE_TEXT_FONT, 0);
    }
}

bool CustomEpdDisplay::DetachReaderFontsForSwap(bool release_ui) {
    // 字体管理任务换载 blob 前，经 RunOnMainAndWait 在主任务调用（DisplayLockGuard
    // 为 lvgl_port 递归锁，SetTextFont 内部再取锁安全）。两阶段执行：
    //
    // 阶段1（菜单打开时）：用槽内旧字号渲染「新字号数字 + 预览加载中」帧——
    //   此时旧 blob 仍活着，RenderReaderMenu 的 loading 判定成立（请求在途、
    //   槽位≠目标字号），preview 取槽内字体，整页不会回落 30 号。
    // 等待：解锁后 vTaskDelay 等 LVGL 渲染 + EPD 局刷完成（运行在主任务
    //   Schedule 回调中，短暂阻塞主任务 1.2s 可接受）。
    // 阶段2：冻结屏幕——label 加 LV_OBJ_FLAG_HIDDEN（hidden 对象不被绘制，
    //   之后即使任意 invalidate 也不会解引用悬空指针），移除局部字体样式、
    //   清槽、清动态字形缓存，解除对旧 blob 的一切引用后返回，管理任务即可
    //   安全释放。新字号就绪回调 OnReaderFontReady 统一解冻 + 整页重绘。
    //
    // release_ui=true（仅释放 30 号 UI cbin 的水位兜底路径）：额外解除 UI 覆盖
    // 锁——显式回绑内置字体（FallbackFont），保证 30 号 blob 可安全释放。
    // release_ui=false（换阅读字号常规路径）：覆盖锁不动，30 号常驻（内置 30px
    // 与 cbin 同源，即使后续被兜底释放 UI 视觉也无跳变）。返回值：release_ui 时
    // 表示覆盖锁是否成功解除；否则表示清扫是否完成。
    //
    // 菜单未开（开书链路换载）走原路径：直接解绑 + 整屏刷新。
    bool menu_open;
    {
        DisplayLockGuard lock(this);
        CancelReaderMenuRender();
        menu_open = reader_menu_active_ && reader_text_label_ != nullptr;
        if (menu_open) {
            RenderReaderMenu();  // 阶段1：旧字号渲染「加载中」帧（blob 仍有效）
        }
    }
    if (menu_open) {
        // LVGL 渲染 + EPD 局刷一屏 ~1s；刷不完也有 hidden 冻结兜底（保持旧帧）
        vTaskDelay(pdMS_TO_TICKS(1200));
    }
    // 即将释放的字体（阅读槽位 + 水位兜底时的 UI 覆盖 30 号）：释放前按
    // lv_font_t 指针全屏清扫局部样式引用。真机教训：reader_page_label_/
    // reader_finish_label_ 创建时指向当时主题字体（= 30 号 cbin 覆盖字体），
    // 只摘正文 label 的局部样式，s_ui_font.reset() 后渲染周期一画页脚即
    // Cache error（MMU fault）
    const lv_font_t* doomed[2] = {};
    int doomed_n = 0;
    {
        DisplayLockGuard lock(this);
        if (reader_body_font_ != nullptr && reader_body_font_->font() != nullptr) {
            doomed[doomed_n++] = reader_body_font_->font();
        }
        if (release_ui && text_font_override_ != nullptr &&
            text_font_override_->font() != nullptr &&
            (doomed_n == 0 || doomed[0] != text_font_override_->font())) {
            doomed[doomed_n++] = text_font_override_->font();
        }
    }
    bool ui_cleared = true;
    {
        DisplayLockGuard lock(this);
        if (menu_open) {
            reader_menu_freeze_ = true;
            // 抑制脏区累积：hidden/样式回绑变更不再产生 invalidate。否则渲染
            // 周期会重绘这些区域——hidden 的 label 位置被重绘成白背景，经局刷
            // 把菜单抹白（EPD 局刷按 buffer 覆盖，不是"保持旧内容"）
            lv_display_enable_invalidation(display_, false);
            if (reader_text_label_ != nullptr) {
                lv_obj_add_flag(reader_text_label_, LV_OBJ_FLAG_HIDDEN);
            }
            ClearTextGlyphs();  // 先失效字形缓存（可能引用旧 blob）再释放 blob
            reader_body_font_.reset();
            reader_font_slot_size_ = 30;
            if (release_ui) {
                ui_cleared = ClearTextFontOverride(custom_font::FallbackFont());
            }
            // 全屏清扫指向待释放字体的局部样式（正文/页码/读完页/绑定页/screen
            // 级字体等创建时都可能指向 cbin）；新字号就绪后
            // ApplyReaderLabelStyle 重新挂正文，其余回归主题字体
            for (int i = 0; i < doomed_n; i++) {
                StripLocalFontRefs(lv_screen_active(), doomed[i]);
            }
            lv_display_enable_invalidation(display_, true);  // 期间的脏区全部被忽略
            // 冻结期间不 invalidate：EPD 保持阶段1 已刷出的旧字号帧
        } else {
            ClearTextGlyphs();
            reader_body_font_.reset();
            reader_font_slot_size_ = 30;
            if (release_ui) {
                ui_cleared = ClearTextFontOverride(custom_font::FallbackFont());
            }
            for (int i = 0; i < doomed_n; i++) {
                StripLocalFontRefs(lv_screen_active(), doomed[i]);
            }
            lv_obj_invalidate(lv_screen_active());
        }
    }
    if (release_ui && !ui_cleared) {
        ESP_LOGW(TAG, "ui font detach failed, keep 30px blob resident");
    }
    ESP_LOGI(TAG, "Reader fonts detached for blob swap (menu=%d, release_ui=%d, ui_cleared=%d)",
             menu_open ? 1 : 0, release_ui ? 1 : 0, ui_cleared ? 1 : 0);
    return ui_cleared;
}

void CustomEpdDisplay::StartBookOpenTask() { StartBookOpenTaskWithOffset(0); }

void CustomEpdDisplay::StartBookOpenTaskWithOffset(uint32_t off) {
    // 需持锁调用（ProceedBookOpenWithFont / OnReaderFontReady / ReflowReader）
    ESP_LOGI(TAG, "StartBookOpenTask: seq=%lu off=%lu loading=%d busy=%d",
             (unsigned long)reader_open_seq_, (unsigned long)off, reader_loading_ ? 1 : 0,
             reader_open_task_running_ ? 1 : 0);
    BookOpenRequest* req = new BookOpenRequest{this, reader_open_seq_, current_book_path_, off};
    reader_open_task_running_ = true;
    if (xTaskCreate(BookOpenTaskEntry, "book_open", 8192, req, 2, nullptr) != pdPASS) {
        delete req;
        reader_open_task_running_ = false;
        reader_loading_ = false;
        ESP_LOGE(TAG, "Failed to create book_open task");
        ShowNotification("书籍加载失败", 1500);
    }
}

void CustomEpdDisplay::ProceedBookOpenWithFont() {
    // 需持锁调用（OpenCloudBook）。正文字体就绪后才启动后台开书任务：
    // 分页四处口径都依赖 EffectiveReaderFontSize/ReaderBodyFont 稳定
    const int want = reader_font_size_;
    // 注意不能拿 ReaderBodyFont() 判空——它恒有主题字体兜底；驻留判断必须看槽位
    const bool slot_ready =
        (want != 30 && reader_body_font_ != nullptr && reader_font_slot_size_ == want);
    ESP_LOGI(TAG, "ProceedBookOpenWithFont: want=%d slot_ready=%d avail=%d", want,
             slot_ready ? 1 : 0, custom_font::SizeAvailable(want) ? 1 : 0);
    if (want == 30 || slot_ready) {
        // 30 号（零流转）或 34/38 已驻留：直接开书
        ApplyReaderLabelStyle();
        StartBookOpenTask();
        return;
    }
    if (!custom_font::SizeAvailable(want)) {
        // 整组未下载 / 目标字号文件缺失：降级 30 号内置开书，面板可见提示（§3.9）
        reader_font_degraded_ = true;
        ApplyReaderLabelStyle();
        StartBookOpenTask();
        return;
    }
    reader_font_action_ = ReaderFontAction::kOpenBook;
    const uint32_t gen = reader_font_gen_;
    reader_font_req_gen_ = gen;
    reader_font_req_size_ = want;
    custom_font::RequestReaderFont(want, gen, [this, want, gen](std::shared_ptr<LvglFont> font) {
        OnReaderFontReady(want, gen, std::move(font));
    });
}

void CustomEpdDisplay::OnReaderFontReady(int size, uint32_t token, std::shared_ptr<LvglFont> font) {
    // 主任务回调（custom_font 管理任务经 Application::Schedule 触发），持显示锁
    DisplayLockGuard lock(this);
    if (token != reader_font_gen_ || size != reader_font_req_size_) {
        return;  // 过期请求（退出/换书/预览换档取代）：直接丢弃
    }
    if (font != nullptr) {
        reader_body_font_ = font;
        reader_font_slot_size_ = size;
        if (size != 30)
            reader_font_degraded_ = false;
    } else {
        // 加载失败：槽位清空回 30 号内置，面板可见提示；期望档位保留，下次重试
        reader_body_font_.reset();
        reader_font_slot_size_ = 30;
        if (size != 30)
            reader_font_degraded_ = true;
    }
    // 解冻换载窗口：新 blob（或失败回落）已挂槽，label 可安全重绘
    if (reader_menu_freeze_)
        reader_menu_freeze_ = false;
    if (reader_text_label_ != nullptr) {
        lv_obj_clear_flag(reader_text_label_, LV_OBJ_FLAG_HIDDEN);
    }
    ApplyReaderLabelStyle();
    switch (reader_font_action_) {
        case ReaderFontAction::kOpenBook:
            reader_font_action_ = ReaderFontAction::kNone;
            StartBookOpenTask();
            break;
        case ReaderFontAction::kOpenBookEpub:
            // EPUB 同步开书（OpenEpubFile 等待路径；失败也以 30 号+提示落到阅读页）
            reader_font_action_ = ReaderFontAction::kNone;
            reader_loading_ = false;
            OpenEpubBook(current_book_path_);
            break;
        case ReaderFontAction::kReflow:
            reader_font_action_ = ReaderFontAction::kNone;
            ReflowReader(reader_font_reflow_off_);
            break;
        case ReaderFontAction::kRestore:
            // 双击放弃调整后的原档位回载：正文页重建
            reader_font_action_ = ReaderFontAction::kNone;
            if (!reader_loading_ && !reader_menu_active_)
                ShowReaderPage();
            break;
        case ReaderFontAction::kNone:
        default:
            // 菜单预览请求：用新槽位重绘菜单
            if (reader_menu_active_)
                RenderReaderMenu();
            break;
    }
    reader_font_req_size_ = 0;  // 请求已收口：清在途标记（菜单"加载中"提示据此消除）
}

void CustomEpdDisplay::ReflowReader(uint32_t orig_off) {
    // 需持锁调用（OnReaderFontReady / ApplyReaderTypography）。
    // 排版生效后保持阅读位置重排：字节偏移跨排版定位（方案 §3.10）
    if (reader_loading_)
        return;  // 开书链路未收口，状态由其接管
    if (reader_streaming_) {
        // 流式：整表重算必须回后台任务（持锁扫描会冻结 UI 数秒）
        reader_open_seq_++;            // 使旧页表任务过期（Stop 只在 loading 时 bump，此处手动）
        StopStreamingOrPendingOpen();  // 释放 fd/页表资源
        reader_loading_ = true;        // 重排期间封锁翻页/菜单，FinishBookOpen 收口复位
        ShowReaderLoading();
        StartBookOpenTaskWithOffset(orig_off);
        return;
    }
    // 内存模式（小文件）：同步重排，耗时可忽略
    CalculateReaderLayout();
    reader_current_page_ = ReaderFindPageByOffset(orig_off);
    ShowReaderPage();
    SaveReadingPosition();
}

void CustomEpdDisplay::ApplyReaderTypography() {
    // 需持锁调用（ReaderMenuConfirm）。菜单确认后排版生效：
    // NVS 持久化 → 代数作废在途请求 → 按目标档位流转 blob → 重排
    if (reader_loading_)
        return;
    const int new_size = reader_menu_font_;
    const int new_space = reader_menu_space_;
    if (new_size == reader_font_size_ && new_space == reader_line_space_) {
        CloseReaderTypographyMenu();  // 无变化（防御路径）：走恢复逻辑（预览可能换载过槽位）
        return;
    }

    uint32_t orig_off = 0;
    if (reader_current_page_ >= 0 && reader_current_page_ < (int)reader_page_offsets_.size()) {
        orig_off = reader_page_offsets_[reader_current_page_];
    }
    reader_font_size_ = new_size;
    reader_line_space_ = new_space;
    reader_font_degraded_ = false;
    {
        Settings settings("reader", true);
        settings.SetInt("rd_font_sz", reader_font_size_);
        settings.SetInt("rd_line_sp", reader_line_space_);
    }
    reader_font_gen_++;  // 作废全部在途字体请求
    CloseReaderMenuWidgets();

    if (reader_font_size_ == 30) {
        // 回 30 号：释放正文槽位 → 回载 UI 字体（进入中/大号时 UI blob 已被释放）→ 重排
        DetachReaderFontSlot();
        custom_font::ReleaseReaderFont(reader_font_gen_);
        custom_font::ReloadUiFont();
        ReflowReader(orig_off);
        return;
    }
    if (!custom_font::SizeAvailable(reader_font_size_)) {
        // 目标字号文件不可用：降级 30 号重排（期望档位已持久化，面板提示兜底）
        reader_font_degraded_ = true;
        DetachReaderFontSlot();
        ReflowReader(orig_off);
        return;
    }
    if (reader_font_slot_size_ == reader_font_size_ && reader_body_font_ != nullptr) {
        ReflowReader(orig_off);  // 槽位即目标字号（菜单预览已换载）：直接重排
        return;
    }
    reader_font_action_ = ReaderFontAction::kReflow;
    reader_font_reflow_off_ = orig_off;
    const int want = reader_font_size_;
    const uint32_t gen = reader_font_gen_;
    reader_font_req_gen_ = gen;
    reader_font_req_size_ = want;
    custom_font::RequestReaderFont(want, gen, [this, want, gen](std::shared_ptr<LvglFont> font) {
        OnReaderFontReady(want, gen, std::move(font));
    });
}

void CustomEpdDisplay::OpenReaderTypographyMenu() {
    // 需持锁调用（ReadingPress）。列表态初值 = 当前生效档位。
    // 普通阅读页与 EPUB 阅读页共用（EPUB 按下拨轮原进度同步面板已取消）
    if (!IsReadingMode() || reader_loading_ || reader_finished_)
        return;
    reader_menu_active_ = true;
    reader_menu_adjusting_ = false;
    reader_menu_sel_ = 0;
    reader_menu_font_ = reader_font_size_;
    reader_menu_space_ = reader_line_space_;
    RenderReaderMenu();
}

void CustomEpdDisplay::CloseReaderMenuWidgets() {
    // 需持锁调用。纯关闭菜单态（确认路径复用；不动字体槽位）。
    // 解除换载冻结并恢复 label 可见性（换载窗口中途关菜单的兜底）
    CancelReaderMenuRender();
    reader_menu_active_ = false;
    reader_menu_adjusting_ = false;
    reader_menu_freeze_ = false;
    if (reader_text_label_ != nullptr) {
        lv_obj_clear_flag(reader_text_label_, LV_OBJ_FLAG_HIDDEN);
    }
}

void CustomEpdDisplay::CloseReaderTypographyMenu() {
    // 需持锁调用（ReaderMenuConfirm 无变化路径 / 退出阅读防御）。关闭菜单并
    // 恢复到 reader_font_size_ 档位。注意不能只比对菜单值——预览可能换载过
    // 非生效字号的 blob（如 34 预览 38 后关闭）
    if (!reader_menu_active_)
        return;
    CancelReaderMenuRender();
    reader_menu_active_ = false;
    reader_menu_adjusting_ = false;
    reader_font_gen_++;  // 作废在途预览请求（回调按代数丢弃）

    // 槽位已驻留生效档位 → 直接回正文；否则按档位恢复
    const bool slot_ok = (reader_font_size_ == 30 && reader_body_font_ == nullptr) ||
                         (reader_font_size_ != 30 && reader_body_font_ != nullptr &&
                          reader_font_slot_size_ == reader_font_size_);
    if (slot_ok) {
        ApplyReaderLabelStyle();
        ShowReaderPage();
        return;
    }
    if (reader_font_size_ == 30) {
        // 原 30 号但槽位驻留预览 blob：释放 → 回载 UI 字体 → 正文回主题字体
        DetachReaderFontSlot();
        custom_font::ReleaseReaderFont(reader_font_gen_);
        custom_font::ReloadUiFont();
        ApplyReaderLabelStyle();
        ShowReaderPage();
        return;
    }
    // 原档位（34/38）blob 被预览换出：重新请求，就绪后恢复正文显示（kRestore）
    reader_font_action_ = ReaderFontAction::kRestore;
    const int want = reader_font_size_;
    const uint32_t gen = reader_font_gen_;
    reader_font_req_gen_ = gen;
    reader_font_req_size_ = want;
    custom_font::RequestReaderFont(want, gen, [this, want, gen](std::shared_ptr<LvglFont> font) {
        OnReaderFontReady(want, gen, std::move(font));
    });
}

void CustomEpdDisplay::RequestMenuPreviewFont() {
    // 需持锁调用（进入调整态 / 调整态换字号）。预览与正文共用同一 blob 槽位：
    // 目标字号未驻留才触发换载（30 号免 blob；34↔38 互切每次重新读卡，§3.6）
    if (!reader_menu_active_ || !reader_menu_adjusting_)
        return;
    const int want = reader_menu_font_;
    if (want == 30) {
        if (reader_body_font_ != nullptr) {
            reader_font_gen_++;
            DetachReaderFontSlot();
            custom_font::ReleaseReaderFont(reader_font_gen_);
        }
        ApplyReaderLabelStyle();  // 主题字体即 30 号效果
        return;
    }
    if (reader_font_slot_size_ == want && reader_body_font_ != nullptr)
        return;  // 已驻留
    if (!custom_font::SizeAvailable(want))
        return;                                     // 不可用：菜单提示行兜底，不发请求
    reader_font_gen_++;                             // 作废其它在途请求（含快速连拨产生的排队请求）
    reader_font_action_ = ReaderFontAction::kNone;  // 预览请求：回调仅重绘菜单
    const uint32_t gen = reader_font_gen_;
    reader_font_req_gen_ = gen;
    reader_font_req_size_ = want;
    custom_font::RequestReaderFont(want, gen, [this, want, gen](std::shared_ptr<LvglFont> font) {
        OnReaderFontReady(want, gen, std::move(font));
    });
}

void CustomEpdDisplay::ReaderMenuNav(int dir) {
    // 需持锁调用（ReadingNavUp/Down）。列表态：拨轮切换选中行；
    // 调整态：上拨 = 增、下拨 = 减（字号三档循环，行距 0↔8 环形）
    if (!reader_menu_active_ || reader_loading_)
        return;
    if (!reader_menu_adjusting_) {
        reader_menu_sel_ = 1 - reader_menu_sel_;  // 两行列表：任意方向切换
        RenderReaderMenu();
        return;
    }
    if (reader_menu_sel_ == 0) {
        static constexpr int kSizes[3] = {custom_font::kFontSmall, custom_font::kFontMedium,
                                          custom_font::kFontLarge};
        int idx = 0;
        for (int i = 0; i < 3; i++) {
            if (kSizes[i] == reader_menu_font_)
                idx = i;
        }
        idx = (idx + (dir > 0 ? 1 : 2)) % 3;  // dir>0（上拨）→ idx+1
        reader_menu_font_ = kSizes[idx];
    } else {
        reader_menu_space_ += (dir > 0 ? 2 : -2);
        if (reader_menu_space_ < 0)
            reader_menu_space_ = 8;
        if (reader_menu_space_ > 8)
            reader_menu_space_ = 0;
    }
    ScheduleReaderMenuRender();  // 防抖：连续拨动停手 600ms 后仅重绘一次
    RequestMenuPreviewFont();
}

void CustomEpdDisplay::ReaderMenuConfirm() {
    // 需持锁调用（ReadingPress）。调整态按下：无变化走恢复路径（槽位可能被预览
    // 换载，不能只对齐样式），有变化生效排版
    if (!reader_menu_active_ || !reader_menu_adjusting_)
        return;
    if (reader_menu_font_ == reader_font_size_ && reader_menu_space_ == reader_line_space_) {
        CloseReaderTypographyMenu();
        return;
    }
    ApplyReaderTypography();
}

void CustomEpdDisplay::RenderReaderMenu() {
    // 需持锁调用。菜单渲染进 reader_text_label_（weread 同款，不新增控件）：
    // 列表态选行；调整态显示档位 + 样张（预览字体）+ 提示行
    if (reader_text_label_ == nullptr || !reader_menu_active_)
        return;
    if (reader_menu_freeze_)
        return;  // 换载窗口：EPD 冻结在旧字号帧，不得重绘

    std::string text;
    if (!reader_menu_adjusting_) {
        char sel0[16], sel1[16];
        snprintf(sel0, sizeof(sel0), "%s 字号   %d", reader_menu_sel_ == 0 ? "＞" : "　",
                 reader_font_size_);
        snprintf(sel1, sizeof(sel1), "%s 行间距 %d", reader_menu_sel_ == 1 ? "＞" : "　",
                 reader_line_space_);
        text = std::string("排版设置\n\n") + sel0 + "\n" + sel1 + "\n\n拨轮选择 · 按下进入调整";
    } else {
        char head[96];
        snprintf(head, sizeof(head), "排版设置\n\n字号   %d %s\n行间距 %d %s\n\n",
                 reader_menu_font_, reader_menu_sel_ == 0 ? "＜" : "　", reader_menu_space_,
                 reader_menu_sel_ == 1 ? "＜" : "　");
        text = head;
        // 提示行（降级可见性，§3.9）：在途加载 / 字号不可用
        const bool loading =
            reader_font_req_gen_ == reader_font_gen_ &&
            reader_font_req_size_ == reader_menu_font_ && reader_menu_font_ != 30 &&
            !(reader_font_slot_size_ == reader_menu_font_ && reader_body_font_ != nullptr);
        if (loading) {
            // 在途：样张照常显示（槽内旧字号渲染，见下方 preview 逻辑），底部
            // 显式提示预览加载中；38 就绪回调 RenderReaderMenu 自动重绘换样张
            text += kReaderMenuSample;
            text += "\n\n";
            text += std::to_string(reader_menu_font_);
            text += " 号预览加载中…\n\n上拨增大 · 下拨减小 · 按下确认";
        } else {
            text += kReaderMenuSample;
            text += "\n\n";
            if (reader_menu_font_ != 30 && !custom_font::SizeAvailable(reader_menu_font_)) {
                text += "该字号文件不可用\n";
            } else if (reader_font_degraded_) {
                text += "当前正文为内置字体\n";
            }
            text += "上拨增大 · 下拨减小 · 按下确认";
        }
    }

    // 预览字体：调整态整页跟随槽内字体渲染（34→38 过渡期保持 34，不回落
    // 30 号——回落后整页含字号数字都会变小，观感是「跳到 30」；槽空（30 号
    // 正文）时才回落主题字体，此时正文本身即主题 30，观感不跳变）
    const lv_font_t* preview = nullptr;
    if (reader_menu_adjusting_ && reader_body_font_ != nullptr && reader_font_slot_size_ != 0) {
        preview = reader_body_font_->font();
    }
    if (preview != nullptr) {
        lv_obj_set_style_text_font(reader_text_label_, preview, 0);
    } else {
        lv_obj_remove_local_style_prop(reader_text_label_, LV_STYLE_TEXT_FONT, 0);
    }
    // 调整态样张用预览行距渲染（与字号预览同思路：所见即所得）；列表态保持 0 紧凑
    lv_obj_set_style_text_line_space(reader_text_label_,
                                     reader_menu_adjusting_ ? reader_menu_space_ : 0, 0);
    lv_label_set_text(reader_text_label_, text.c_str());
    lv_obj_invalidate(reader_text_label_);
}

void CustomEpdDisplay::ReaderMenuRenderTimerCb(lv_timer_t* timer) {
    // lv_timer 回调运行在 LVGL 任务内（端口锁递归持有），无需再取显示锁
    auto* self = static_cast<CustomEpdDisplay*>(lv_timer_get_user_data(timer));
    if (self == nullptr)
        return;
    self->reader_menu_render_timer_ = nullptr;
    lv_timer_del(timer);
    self->RenderReaderMenu();
}

void CustomEpdDisplay::ScheduleReaderMenuRender() {
    // 需持锁调用。防抖合并：停手 600ms 后仅执行一次重绘（连续拨轮不逐格刷屏）
    if (reader_menu_render_timer_ != nullptr) {
        lv_timer_reset(reader_menu_render_timer_);  // 重置倒计时（last_run = now）
        return;
    }
    reader_menu_render_timer_ = lv_timer_create(ReaderMenuRenderTimerCb, 600, this);
}

void CustomEpdDisplay::CancelReaderMenuRender() {
    if (reader_menu_render_timer_ != nullptr) {
        lv_timer_del(reader_menu_render_timer_);
        reader_menu_render_timer_ = nullptr;
    }
}

void CustomEpdDisplay::OnReaderExited() {
    // 需持锁调用（BackToBookshelf / BackToAppSelector）。退出阅读收口：
    // 菜单关闭 + 正文槽位零引用回绑 + 释放 blob + UI 字体回载（幂等，快路径零开销）
    if (!reader_menu_active_ && reader_body_font_ == nullptr &&
        reader_font_action_ == ReaderFontAction::kNone) {
        return;
    }
    CloseReaderMenuWidgets();
    reader_font_action_ = ReaderFontAction::kNone;
    reader_font_degraded_ = false;
    reader_font_gen_++;  // 作废在途字体请求（回调对账失败直接丢弃）
    DetachReaderFontSlot();
    custom_font::ReleaseReaderFont(reader_font_gen_);
    custom_font::ReloadUiFont();
    ApplyReaderLabelStyle();
}

int CustomEpdDisplay::ReaderFindPageByOffset(uint32_t off) const {
    // 字节偏移 → 页号：页表二分，取最后一个 ≤ off 的页界（该页页首）
    if (reader_page_offsets_.empty())
        return 0;
    int lo = 0, hi = (int)reader_page_offsets_.size() - 1, ans = 0;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        if (reader_page_offsets_[mid] <= off) {
            ans = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return ans;
}

// ============================================================================
// 阅读页语音跳转（接口文档 §13 / 方案文档 §2/§6/§7）
// ============================================================================

// 服务端坐标（原始 md utf8 字节偏移）→ 内存模式归一化文本偏移。
// 小文件（≤128KB）页表基于归一化纯文本（ReadFileContent 分页前整篇剥标记+
// 归一化），而服务端 offset/percent 均基于原始 md 字节；剥标记只删不增
// （ReaderStripMarkdown 同款算法），归一化逐段独立（ReaderNormalizeDisplay
// 同款算法），故对原始文件同长度前缀复跑同款变换，输出字节数即归一化偏移
// （前缀截在段中时该段未定形，误差 ≤ 一段，仅影响跳转落页精度）。
// raw_off 超出文件按整个文件处理（→ 末页）。失败返回 SIZE_MAX。
// 主任务一次性调用（跳转瞬间），≤128KB 读卡+变换毫秒级，无性能顾虑。
static size_t ReaderRawOffsetToStripped(const std::string& path, uint32_t raw_off, bool every_nl) {
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr)
        return SIZE_MAX;
    std::string raw;
    raw.resize(raw_off);  // 超出文件长度时 fread 返回实际读到的字节数
    const size_t n = fread(raw.data(), 1, raw_off, f);
    fclose(f);
    raw.resize(n);
    // 与 ReadFileContent 一致：先剥 BOM 再剥 md 标记、归一化
    if (raw.size() >= 3 && (uint8_t)raw[0] == 0xEF && (uint8_t)raw[1] == 0xBB &&
        (uint8_t)raw[2] == 0xBF) {
        raw.erase(0, 3);
    }
    ReaderStripMarkdown(raw);
    std::string normalized =
        ReaderNormalizeDisplay(raw, /*strip_md=*/false, /*indent_first=*/true, every_nl);
    return normalized.size();
}

void CustomEpdDisplay::SetReaderVoiceStatus(const std::string& status) {
    DisplayLockGuard lock(this);
    const bool active = !status.empty();
    if (reading_mode_ != kReadingReader || reader_book_id_ <= 0 || reader_loading_) {
        // 非云端正文页（已退出/书架/加载中）：不渲染，但空串仍复位激活标记，
        // 否则下次进书会残留上一轮的「思考中」文本
        if (!active)
            reader_voice_active_ = false;
        return;
    }
    reader_voice_active_ = active;
    if (reader_voice_label_ == nullptr)
        EnsureReaderWidgets();
    lv_label_set_text(reader_voice_label_, active ? status.c_str() : "按住BOOT对话");
    lv_obj_clear_flag(reader_voice_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_invalidate(reader_voice_label_);
}

CustomEpdDisplay::VoiceJumpContext CustomEpdDisplay::GetVoiceJumpContext() {
    VoiceJumpContext out;
    DisplayLockGuard lock(this);
    if (reading_mode_ != kReadingReader || reader_book_id_ <= 0)
        return out;  // 非正文页（书架/EPUB/微信读书）或非云端书：不响应
    if (reader_loading_) {
        // 书籍后台加载中：上下文有效但页表未就绪，按接口约定上报 totalPages=0
        // （服务端对页码意图回「稍后再试」，chapter/plot 检索不受影响）
        out.valid = true;
        out.book_id = reader_book_id_;
        out.updated_at = reader_book_updated_at_;
        return out;
    }
    if (reader_page_offsets_.empty() || reader_total_pages_ <= 0)
        return out;  // 页表未就绪（异常路径）：不响应
    out.valid = true;
    out.book_id = reader_book_id_;
    out.updated_at = reader_book_updated_at_;
    out.total_pages = reader_total_pages_;
    out.current_page = reader_current_page_ + 1;  // 1 起人类页码（与服务端换算口径一致）
    return out;
}

bool CustomEpdDisplay::ExecuteVoiceJump(long book_id, const std::string& updated_at,
                                        const std::string& pos_type, long pos_value, double percent,
                                        const std::string& snippet) {
    // 主任务调用（板级经 Schedule 投递）
    DisplayLockGuard lock(this);
    if (reading_mode_ != kReadingReader || reader_loading_)
        return false;  // 执行前已离开阅读页 / 书籍仍在加载
    if (book_id != reader_book_id_ ||
        (!updated_at.empty() && updated_at != reader_book_updated_at_)) {
        // 版本一致性二次校验（§6.4，理论上不出现：开书前必先同步）
        ESP_LOGW(TAG, "VoiceJump: book/version mismatch (cmd %ld@%s vs local %ld@%s)", book_id,
                 updated_at.c_str(), reader_book_id_, reader_book_updated_at_.c_str());
        return false;
    }
    if (reader_page_offsets_.empty() || reader_total_pages_ <= 0)
        return false;

    // 坐标 → 原始 md 字节偏移（§6.1：优先 offset，percent 兜底）
    size_t raw_total = reader_streaming_ ? reader_file_size_ : 0;
    if (!reader_streaming_) {
        struct stat st;
        if (stat(current_book_path_.c_str(), &st) != 0 || st.st_size <= 0)
            return false;
        raw_total = (size_t)st.st_size;
    }
    uint32_t raw_off = 0;
    if (pos_type == "offset") {
        if (pos_value < 0)
            return false;
        raw_off = (uint32_t)pos_value;
    } else if (pos_type == "percent" && percent >= 0.0 && percent <= 1.0) {
        raw_off = (uint32_t)((double)raw_total * percent);
    } else {
        ESP_LOGW(TAG, "VoiceJump: bad position type=%s percent=%.3f", pos_type.c_str(), percent);
        return false;
    }
    if (raw_off >= raw_total)
        raw_off = raw_total > 0 ? (uint32_t)raw_total - 1 : 0;  // 越界钳制（§9.2）

    // 原始 md 偏移 → 页号：流式页表本就基于原始文件字节，直接二分；
    // 内存模式页表基于归一化文本，需前缀同款变换换算
    uint32_t page_off = raw_off;
    if (!reader_streaming_) {
        const size_t stripped =
            ReaderRawOffsetToStripped(current_book_path_, raw_off, reader_para_every_nl_);
        if (stripped == SIZE_MAX)
            return false;
        page_off = (uint32_t)stripped;
    }
    int page = ReaderFindPageByOffset(page_off);
    if (page >= reader_total_pages_)
        page = reader_total_pages_ - 1;
    if (page < 0)
        page = 0;

    if (reader_finished_)
        reader_finished_ = false;  // 读完页跳转：退出读完页
    if (reader_menu_active_)
        CloseReaderMenuWidgets();           // 防御（PTT 已挡菜单态）：跳转前先关菜单
    dolphink::reading_session::PageTurn();  // 活跃锚点（§3.4，同翻页口径）
    reader_current_page_ = page;
    ShowReaderPage();
    SaveReadingPosition();
    ESP_LOGI(TAG, "VoiceJump: book %ld %s=%ld(%.3f) -> raw_off=%u page %d/%d (snippet: %s)",
             book_id, pos_type.c_str(), pos_value, percent, raw_off, page + 1, reader_total_pages_,
             snippet.c_str());
    return true;
}

// ============================================================================
// EPUB 阅读器（微信读书移交 / 电子书书架 .epub 共用）
// ============================================================================

void CustomEpdDisplay::OpenEpubFile(const std::string& path, bool from_we_read) {
    DisplayLockGuard lock(this);
    ESP_LOGI(TAG, "OpenEpubFile: %s from_we_read=%d", path.c_str(), (int)from_we_read);
    reading_from_weread_ = from_we_read;
    reading_from_fanqie_ = false;  // EPUB 书（微信读书移交/本地）不涉及番茄退出路由
    reader_turn_flush_cnt_ = 0;    // 新开书：翻页全刷计数重新累计

    if (!MountSdCard()) {
        ESP_LOGE(TAG, "OpenEpubFile: MountSdCard failed");
        // 移交占位已先显示（ShowReaderLoadingOverlay）：失败也要落到阅读页，
        // 否则永远停留在“正在加载书籍…”
        reading_mode_ = kReadingEpub;
        reader_text_ = "TF卡未加载";
        reader_total_pages_ = 1;
        reader_current_page_ = 0;
        reader_chars_per_page_ = (int)reader_text_.size() + 1;
        ShowReaderPage();
        return;
    }

    // 隐藏应用选择器和对话区，进入阅读容器
    app_selector_mode_ = false;
    if (app_selector_container_)
        lv_obj_add_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
    if (content_)
        lv_obj_add_flag(content_, LV_OBJ_FLAG_HIDDEN);
    EnsureReadingContainer();
    lv_obj_clear_flag(reading_container_, LV_OBJ_FLAG_HIDDEN);

    // 关键：记录书籍路径——SaveReadingPosition（翻页进度持久化）与退出时
    // GetCurrentWereadProgress（bookId/进度收集→云端同步）都依赖它
    current_book_path_ = path;
    reader_book_id_ = 0;  // EPUB 无 Dolphink bookId：清语音跳转上下文（防御残留）
    LoadReaderTypography();
    const int want = reader_font_size_;
    const bool slot_ready =
        (want == 30 || (reader_body_font_ != nullptr && reader_font_slot_size_ == want));
    if (!slot_ready && custom_font::SizeAvailable(want)) {
        // 34/38 未驻留：占位页等待字体就绪后同步开书（EPUB 章节为内存分页，
        // 必须以生效字号分页；reader_loading_ 封锁占位期间的菜单/重排入口）
        reader_font_action_ = ReaderFontAction::kOpenBookEpub;
        reader_loading_ = true;
        const uint32_t gen = reader_font_gen_;
        reader_font_req_gen_ = gen;
        reader_font_req_size_ = want;
        custom_font::RequestReaderFont(want, gen,
                                       [this, want, gen](std::shared_ptr<LvglFont> font) {
                                           OnReaderFontReady(want, gen, std::move(font));
                                       });
        return;
    }
    if (!slot_ready)
        reader_font_degraded_ = true;  // 目标字号文件不可用：30 号开书+提示
    OpenEpubBook(path);
}

void CustomEpdDisplay::ShowReaderLoadingOverlay(bool epub) {
    // 内部持锁。与 OpenEpubFile 前置段同口径：隐藏主应用 UI 并进入阅读容器，
    // 显示加载占位；随后主任务 OpenEpubFile 幂等地重做隐藏并填充真实内容
    DisplayLockGuard lock(this);
    app_selector_mode_ = false;
    if (app_selector_container_)
        lv_obj_add_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
    if (content_)
        lv_obj_add_flag(content_, LV_OBJ_FLAG_HIDDEN);
    EnsureReadingContainer();
    lv_obj_clear_flag(reading_container_, LV_OBJ_FLAG_HIDDEN);
    // 书架控件与阅读 widget 同挂 reading_container_ 下，靠标志互斥。
    // 本会话进过系统书架时 bookshelf_list_ 留在可见态，不隐藏则加载占位帧
    // 会把书架和“正在加载书籍…”一起刷出（与 ShowReaderLoading 同口径）
    if (bookshelf_list_)
        lv_obj_add_flag(bookshelf_list_, LV_OBJ_FLAG_HIDDEN);
    if (bookshelf_hint_label_)
        lv_obj_add_flag(bookshelf_hint_label_, LV_OBJ_FLAG_HIDDEN);
    EnsureReaderWidgets();
    reader_finished_ = false;
    if (reader_finish_label_)
        lv_obj_add_flag(reader_finish_label_, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(reader_text_label_, "正在加载书籍…");
    lv_label_set_text(reader_page_label_, "加载中…");
    SetReadingMode(epub ? kReadingEpub : kReadingReader);
    ApplyReaderLabelStyle();  // 占位文案即用目标排版渲染（字号/行距与普通阅读页同档）
    // 同 ShowReaderLoading：占位帧全刷重建 base，清除书架/微信读书界面残影
    bw_base_pending_ = true;
    lv_obj_invalidate(lv_screen_active());
}

bool CustomEpdDisplay::OpenEpubBook(const std::string& path) {
    // 需持锁调用（OpenEpubFile / 书架 OpenCloudBook）。失败时以错误文本进入阅读页。
    SetReadingMode(kReadingEpub);
    StopStreamingOrPendingOpen();  // 防御：确保文本流式资源不跨书泄漏（含取消在途加载）
    epub_chapter_ = -1;

    if (epub_reader_ == nullptr) {
        epub_reader_.reset(new (std::nothrow) EpubLiteReader());
    }
    if (epub_reader_ == nullptr || !epub_reader_->open(path)) {
        ESP_LOGE(TAG, "OpenEpubBook: parse failed: %s", path.c_str());
        reader_text_ = "EPUB 解析失败";
        reader_total_pages_ = 1;
        reader_current_page_ = 0;
        reader_chars_per_page_ = (int)reader_text_.size() + 1;
        ShowReaderPage();
        return false;
    }

    // 恢复上次阅读位置：先定位章，再载入章内文本
    {
        Settings settings("reader", true);
        int32_t ch = settings.GetInt(MakeBookKey(path) + "_ch", 0);
        if (ch < 0)
            ch = 0;
        if (ch >= epub_reader_->chapterCount())
            ch = epub_reader_->chapterCount() - 1;
        epub_chapter_ = (int)ch;
    }

    if (!LoadEpubChapter(epub_chapter_)) {
        ESP_LOGE(TAG, "OpenEpubBook: load chapter %d failed", epub_chapter_);
        reader_page_offsets_.clear();  // 防止残留上一章节页表被错误切片
        reader_text_ = "章节加载失败";
        reader_total_pages_ = 1;
        reader_current_page_ = 0;
        reader_chars_per_page_ = (int)reader_text_.size() + 1;
    } else {
        Settings settings("reader", true);
        int32_t pg = settings.GetInt(MakeBookKey(path) + "_pg", 0);
        if (pg < 0)
            pg = 0;
        if (pg >= reader_total_pages_)
            pg = reader_total_pages_ - 1;
        reader_current_page_ = (int)pg;
    }

    ShowReaderPage();
    // 阅读会话计时起点（EPUB：本地书/微信读书移交书无 bookId，仅书名）
    dolphink::reading_session::Begin(path, "", 0);
    ESP_LOGI(TAG, "OpenEpubBook: chapters=%d chapter=%d page=%d/%d", epub_reader_->chapterCount(),
             epub_chapter_, reader_current_page_ + 1, reader_total_pages_);
    return true;
}

bool CustomEpdDisplay::LoadEpubChapter(int chapter) {
    if (epub_reader_ == nullptr || !epub_reader_->isOpen())
        return false;
    std::string text;
    if (!epub_reader_->loadChapterText(chapter, text))
        return false;
    reader_text_ = std::move(text);
    // EPUB 块级文本每个 '\n' 即一个段落（无空行分隔），归一化为
    // 「段首缩进 + 空白块折叠」显示形态，页表/偏移/书签均基于归一化文本
    reader_para_every_nl_ = true;
    std::string normalized = ReaderNormalizeDisplay(reader_text_, /*strip_md=*/false,
                                                    /*indent_first=*/true, /*every_nl=*/true);
    reader_text_.swap(normalized);
    ComputeCharsPerPage();
    // 实测分页：边界与渲染同口径（估算模型会因 \n 段落与标点避头尾丢页尾字）
    if (BuildMemoryPageTable()) {
        reader_total_pages_ = (int)reader_page_offsets_.size();
    } else {
        reader_page_offsets_.clear();
        const int total_chars = ReaderCountChars(reader_text_);
        reader_total_pages_ = total_chars / reader_chars_per_page_;
        if (total_chars % reader_chars_per_page_ != 0)
            reader_total_pages_++;
        if (reader_total_pages_ < 1)
            reader_total_pages_ = 1;
    }
    reader_current_page_ = 0;
    ESP_LOGI(TAG, "LoadEpubChapter: ch=%d bytes=%d pages=%d", chapter, (int)reader_text_.size(),
             reader_total_pages_);
    return true;
}

void CustomEpdDisplay::CloseEpub() {
    if (epub_reader_ != nullptr)
        epub_reader_->close();
    epub_chapter_ = -1;
    // 章节文本可达数百 KB，及时归还堆
    reader_text_.clear();
    reader_text_.shrink_to_fit();
}

// ============================================================================
// 阅读应用入口和导航（由拨动开关调用）
// ============================================================================

void CustomEpdDisplay::OpenReadApp() {
    DisplayLockGuard lock(this);
    ESP_LOGI(TAG, "OpenReadApp: enter, sd_mounted_=%d", sd_mounted_);

    // 绑定流程：未绑定 → 绑定页（绑定页不依赖 SD，无卡也允许进入激活）；
    // 已绑定 → 挂载 SD 后进书架（书籍文件都在卡上）
    const bool bound = dolphink::LoadBoundFlag();
    const bool sd_ok = MountSdCard();
    if (!sd_ok) {
        ESP_LOGE(TAG, "OpenReadApp: MountSdCard failed");
        ShowNotification("TF卡未加载", 2000);
        // 本地缓存"已绑定"+无卡时不能就此 return：绑定状态以云端为准，服务端
        // 可能已解绑——同步任务必须照常启动做绑定检查（解绑 → onUnbound 回调
        // 切换到绑定页重新激活）。UI 停留在选择器；服务端确认仍绑定/离线时
        // 维持现状，用户插卡后重新进入即可
    }

    bookshelf_selected_ = 0;
    // 本地已绑定且有卡 → 书架先行（离线可读，联网后后台同步）；
    // 未绑定 → 绑定页；已绑定但无卡 → 停在选择器等云端确认（见上）
    if (bound && sd_ok) {
        app_selector_mode_ = false;
        if (app_selector_container_)
            lv_obj_add_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
        if (content_)
            lv_obj_add_flag(content_, LV_OBJ_FLAG_HIDDEN);
        ShowBookshelf();
    } else if (!bound) {
        app_selector_mode_ = false;
        if (app_selector_container_)
            lv_obj_add_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
        if (content_)
            lv_obj_add_flag(content_, LV_OBJ_FLAG_HIDDEN);
        ShowBindScreen(dolphink::NetworkReady());
    }

    // 启动/复用 Dolphink 同步任务（幂等）。UI 回调均在主任务执行（经 Schedule 投递）
    dolphink::Sync::Callbacks cbs;
    cbs.onBound = [this]() {
        DisplayLockGuard lock(this);
        if (reading_mode_ == kReadingBind) {
            HideBindScreen();
            ShowBookshelf();  // 绑定确认 → 进入书架（无卡时书架为空，插卡后重进刷新）
            // 先进书架再提示：阅读容器不透明全屏盖住状态栏，页内顶部提示才可见
            if (!MountSdCard())
                ShowNotification("TF卡未加载，书架为空", 2000);
        }
    };
    cbs.onUnbound = [this](bool networkOk) {
        // require_sd=false：绑定页容器独立于 SD，无卡（含挂卡失败）也必须放行，
        // 否则"服务端解绑 + 无卡"永远无法重新激活。关机场景由即将断电兜底
        // （PowerOffClean 后设备秒级下电），残余回调闪现无实害；0c4ed4c 的教训
        // 是无差别防御会把无卡合法路径拦死
        ShowBindScreen(networkOk, false);
    };
    // 下载中 / 进度变化 / 列表更新：只重绘书架（高频，e-paper 按格子脏区刷新）
    cbs.onShelfChanged = [this]() { RefreshBookshelf(); };
    cbs.onBooksSynced = [this](int added, int updated, int removed) {
        if (added > 0 || updated > 0 || removed > 0) {
            // 状态栏提示 ≤10 字，避免换行；新增/删除明细见日志
            char msg[64];
            if (removed > 0) {
                snprintf(msg, sizeof(msg), "同步 +%d -%d 本", added + updated, removed);
            } else {
                snprintf(msg, sizeof(msg), "同步 %d 本书", added + updated);
            }
            ShowNotification(msg, 2000);
        }
        RefreshBookshelf();
    };
    dolphink::Sync::GetInstance().Start(cbs);
}

// ============================================================================
// Dolphink 云端同步 UI（绑定页 / 书架刷新 / 进度水位合并）
// ============================================================================

void CustomEpdDisplay::EnsureBindScreen() {
    // 需持锁调用。独立全屏容器（不挂在 reading_container_ 下，生命周期独立）
    if (bind_container_ != nullptr)
        return;

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    lv_color_t text_color = lvgl_theme->text_color();

    auto screen = lv_screen_active();
    bind_container_ = lv_obj_create(screen);
    lv_obj_set_size(bind_container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(bind_container_, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(bind_container_, 0, 0);
    lv_obj_set_style_pad_all(bind_container_, 0, 0);
    lv_obj_set_style_border_width(bind_container_, 0, 0);
    lv_obj_set_style_bg_color(bind_container_, lvgl_theme->background_color(), 0);
    lv_obj_set_scrollbar_mode(bind_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(bind_container_, LV_LAYOUT_NONE, 0);

    const lv_coord_t line_h = text_font->line_height;
    const lv_coord_t sp = lvgl_theme->spacing(2);

    // 状态行（检查中/等待网络），顶部状态栏下方
    bind_status_label_ = lv_label_create(bind_container_);
    lv_obj_set_style_text_font(bind_status_label_, text_font, 0);
    lv_obj_set_style_text_color(bind_status_label_, text_color, 0);
    lv_obj_set_style_text_align(bind_status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(bind_status_label_, LV_HOR_RES);
    lv_obj_align(bind_status_label_, LV_ALIGN_TOP_MID, 0, line_h + sp * 2);

    // 本机 MAC（绑定凭据，大字居中；lv_label_set_text 会拷贝文本，可用局部缓冲）
    bind_mac_label_ = lv_label_create(bind_container_);
    lv_obj_set_style_text_font(bind_mac_label_, text_font, 0);
    lv_obj_set_style_text_color(bind_mac_label_, text_color, 0);
    lv_obj_set_style_text_align(bind_mac_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(bind_mac_label_, LV_HOR_RES);
    std::string mac_text = "本机 MAC\n" + dolphink::GetDeviceMac();
    lv_label_set_text(bind_mac_label_, mac_text.c_str());
    lv_obj_align(bind_mac_label_, LV_ALIGN_TOP_MID, 0, line_h * 4 + sp * 4);

    // 注册/绑定指引
    bind_url_label_ = lv_label_create(bind_container_);
    lv_obj_set_style_text_font(bind_url_label_, text_font, 0);
    lv_obj_set_style_text_color(bind_url_label_, text_color, 0);
    lv_obj_set_style_text_align(bind_url_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(bind_url_label_,
                      "请用浏览器访问\nwww.dolphink.fun/dolphink/\n注册账号并绑定设备");
    lv_obj_align(bind_url_label_, LV_ALIGN_CENTER, 0, line_h);

    // 底部按键提示
    bind_hint_label_ = lv_label_create(bind_container_);
    lv_obj_set_style_text_font(bind_hint_label_, text_font, 0);
    lv_obj_set_style_text_color(bind_hint_label_, text_color, 0);
    lv_obj_set_style_text_align(bind_hint_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(bind_hint_label_, LV_HOR_RES);
    lv_label_set_text(bind_hint_label_, "绑定成功后自动进入\n拨轮按下：立即重试 · BOOT：返回");
    lv_obj_align(bind_hint_label_, LV_ALIGN_BOTTOM_MID, 0, -sp * 2);
}

void CustomEpdDisplay::ShowBindScreen(bool networkOk, bool require_sd) {
    DisplayLockGuard lock(this);
    // 仅同步回调路径检查（防御关机卸载 SD 后再操作已清理的容器）。
    // ※ 无卡时主动进入绑定页必须放行：12675e6 的意图，0c4ed4c 的无差别防御
    //   曾把它拦死，导致 2.8.8 无卡点电子书/AI录音 = 全空白（选择器已隐藏、
    //   绑定页未显示）。回归修复见此处参数化。
    if (require_sd && !sd_mounted_)
        return;

    const bool entering = (reading_mode_ != kReadingBind);
    EnsureBindScreen();
    SetReadingMode(kReadingBind);
    reading_from_weread_ = false;
    reading_from_fanqie_ = false;

    // 隐藏书架/阅读器元素
    if (bookshelf_list_)
        lv_obj_add_flag(bookshelf_list_, LV_OBJ_FLAG_HIDDEN);
    if (bookshelf_hint_label_)
        lv_obj_add_flag(bookshelf_hint_label_, LV_OBJ_FLAG_HIDDEN);
    if (reader_text_label_)
        lv_obj_add_flag(reader_text_label_, LV_OBJ_FLAG_HIDDEN);
    if (reader_page_label_)
        lv_obj_add_flag(reader_page_label_, LV_OBJ_FLAG_HIDDEN);
    if (reading_container_)
        lv_obj_add_flag(reading_container_, LV_OBJ_FLAG_HIDDEN);
    if (app_selector_container_)
        lv_obj_add_flag(app_selector_container_, LV_OBJ_FLAG_HIDDEN);
    if (content_)
        lv_obj_add_flag(content_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(bind_container_, LV_OBJ_FLAG_HIDDEN);

    // 状态行：仅文本变化才重绘（绑定页每 10s 自动重查，避免 e-paper 无谓刷新）
    const char* status = networkOk ? "正在检查绑定状态..." : "等待网络连接...";
    if (bind_status_shown_ != status) {
        bind_status_shown_ = status;
        lv_label_set_text(bind_status_label_, status);
    }

    if (entering)
        lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::HideBindScreen() {
    // 需持锁调用
    if (bind_container_ != nullptr) {
        lv_obj_del(bind_container_);
        bind_container_ = nullptr;
        bind_status_label_ = nullptr;
        bind_mac_label_ = nullptr;
        bind_url_label_ = nullptr;
        bind_hint_label_ = nullptr;
    }
    bind_status_shown_.clear();
}

void CustomEpdDisplay::ExitBindScreen() {
    DisplayLockGuard lock(this);
    if (reading_mode_ != kReadingBind)
        return;
    HideBindScreen();
    SetReadingMode(kReadingNone);
    lv_obj_invalidate(lv_screen_active());
}

// 电子说明书二维码指向的在线文档（配网页扫码打开，61 字节 ≤ v4-L 容量 78）
static const char kManualDocUrl[] = "https://vw3rk2euau.feishu.cn/wiki/BaxcwJUe0iObA5k9OiGchTG6nRc";

void CustomEpdDisplay::ShowWifiConfigPage(const std::string& ap_ssid, const std::string& web_url) {
    DisplayLockGuard lock(this);
    if (wifi_config_container_ != nullptr)
        return;  // 已在配网页

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t text_color = lvgl_theme->text_color();

    auto screen = lv_screen_active();
    wifi_config_container_ = lv_obj_create(screen);
    lv_obj_set_size(wifi_config_container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(wifi_config_container_, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(wifi_config_container_, 0, 0);
    lv_obj_set_style_pad_all(wifi_config_container_, 0, 0);
    lv_obj_set_style_border_width(wifi_config_container_, 0, 0);
    lv_obj_set_style_bg_color(wifi_config_container_, lvgl_theme->background_color(), 0);
    lv_obj_set_scrollbar_mode(wifi_config_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(wifi_config_container_, LV_LAYOUT_NONE, 0);

    const lv_coord_t sp = lvgl_theme->spacing(2);

    // 注意：不要给 label 设置独立字体样式。开机时本页先于 Assets::Apply 显示，
    // 而字体交换（SetTextFont）会释放旧字体对象；独立样式会持有悬空指针导致
    // MMU entry fault 崩溃。继承 screen 字体即可随 SetTheme 自动重绑。
    // 标题
    wifi_config_title_label_ = lv_label_create(wifi_config_container_);
    lv_obj_set_style_text_color(wifi_config_title_label_, text_color, 0);
    lv_obj_set_style_text_align(wifi_config_title_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(wifi_config_title_label_, LV_HOR_RES);
    lv_label_set_text(wifi_config_title_label_, "配网模式");
    lv_obj_align(wifi_config_title_label_, LV_ALIGN_TOP_MID, 0, sp * 2);

    // 正文：连接热点 + 浏览器访问地址（顶部下排，为下方二维码让出空间）
    wifi_config_body_label_ = lv_label_create(wifi_config_container_);
    lv_obj_set_style_text_color(wifi_config_body_label_, text_color, 0);
    lv_obj_set_style_text_align(wifi_config_body_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(wifi_config_body_label_, LV_HOR_RES);
    wifi_config_body_shown_ = "手机连接热点\n" + ap_ssid + "\n\n浏览器访问\n" + web_url;
    lv_label_set_text(wifi_config_body_label_, wifi_config_body_shown_.c_str());
    lv_obj_align_to(wifi_config_body_label_, wifi_config_title_label_, LV_ALIGN_OUT_BOTTOM_MID, 0,
                    sp * 2);

    // 电子说明书二维码（本地渲染，扫码打开在线文档）
    if (wifi_config_qr_ != nullptr) {
        delete wifi_config_qr_;
        wifi_config_qr_ = nullptr;
    }
    wifi_config_qr_ = new weread::QrImage();
    if (wifi_config_qr_->Render(kManualDocUrl) && wifi_config_qr_->dsc() != nullptr) {
        wifi_config_qr_image_ = lv_image_create(wifi_config_container_);
        lv_image_set_src(wifi_config_qr_image_, wifi_config_qr_->dsc());
        lv_obj_align_to(wifi_config_qr_image_, wifi_config_body_label_, LV_ALIGN_OUT_BOTTOM_MID, 0,
                        sp * 2);

        wifi_config_qr_label_ = lv_label_create(wifi_config_container_);
        lv_obj_set_style_text_color(wifi_config_qr_label_, text_color, 0);
        lv_obj_set_style_text_align(wifi_config_qr_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(wifi_config_qr_label_, "扫码查看电子说明书");
        lv_obj_align_to(wifi_config_qr_label_, wifi_config_qr_image_, LV_ALIGN_OUT_BOTTOM_MID, 0,
                        sp);
    } else {
        delete wifi_config_qr_;
        wifi_config_qr_ = nullptr;
    }

    // 底部提示
    wifi_config_hint_label_ = lv_label_create(wifi_config_container_);
    lv_obj_set_style_text_color(wifi_config_hint_label_, text_color, 0);
    lv_obj_set_style_text_align(wifi_config_hint_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(wifi_config_hint_label_, LV_HOR_RES);
    lv_label_set_text(wifi_config_hint_label_, "无操作 10 分钟后自动关机\n配网成功后自动返回首页");
    lv_obj_align(wifi_config_hint_label_, LV_ALIGN_BOTTOM_MID, 0, -sp * 2);

    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::HideWifiConfigPage() {
    DisplayLockGuard lock(this);
    if (wifi_config_container_ == nullptr)
        return;
    lv_obj_del(wifi_config_container_);
    wifi_config_container_ = nullptr;
    wifi_config_title_label_ = nullptr;
    wifi_config_body_label_ = nullptr;
    wifi_config_hint_label_ = nullptr;
    wifi_config_qr_image_ = nullptr;
    wifi_config_qr_label_ = nullptr;
    if (wifi_config_qr_ != nullptr) {
        delete wifi_config_qr_;
        wifi_config_qr_ = nullptr;
    }
    wifi_config_body_shown_.clear();
    lv_obj_invalidate(lv_screen_active());
}

// 硬件自检结果页：全屏容器盖在配网页之上（创建晚 → z 序更高），自检项逐行
// 追加；HideSelfTestPage 销毁覆盖层即露出下方配网页，无需重绘配网内容
void CustomEpdDisplay::ShowSelfTestPage() {
    DisplayLockGuard lock(this);
    if (selftest_container_ != nullptr)
        return;  // 已在自检页

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    lv_color_t text_color = lvgl_theme->text_color();

    auto screen = lv_screen_active();
    selftest_container_ = lv_obj_create(screen);
    lv_obj_set_size(selftest_container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_align(selftest_container_, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_radius(selftest_container_, 0, 0);
    lv_obj_set_style_pad_all(selftest_container_, 0, 0);
    lv_obj_set_style_border_width(selftest_container_, 0, 0);
    lv_obj_set_style_bg_color(selftest_container_, lvgl_theme->background_color(), 0);
    lv_obj_set_scrollbar_mode(selftest_container_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(selftest_container_, LV_LAYOUT_NONE, 0);

    const lv_coord_t sp = lvgl_theme->spacing(2);

    // 注意：不要给 label 设置独立字体样式（同 ShowWifiConfigPage：继承 screen
    // 字体，随 SetTheme 自动重绑，避免字体交换后持有悬空指针崩溃）
    // 标题
    selftest_title_label_ = lv_label_create(selftest_container_);
    lv_obj_set_style_text_color(selftest_title_label_, text_color, 0);
    lv_obj_set_style_text_align(selftest_title_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(selftest_title_label_, LV_HOR_RES);
    lv_label_set_text(selftest_title_label_, "硬件自检");
    lv_obj_align(selftest_title_label_, LV_ALIGN_TOP_MID, 0, sp * 2);

    // 结果区：逐行追加（自检任务经 AppendSelfTestResult 更新）
    selftest_result_label_ = lv_label_create(selftest_container_);
    lv_obj_set_style_text_color(selftest_result_label_, text_color, 0);
    lv_obj_set_width(selftest_result_label_, LV_HOR_RES - sp * 4);
    lv_obj_set_style_pad_left(selftest_result_label_, sp * 2, 0);
    lv_label_set_long_mode(selftest_result_label_, LV_LABEL_LONG_WRAP);
    selftest_results_shown_ = "正在自检…";
    lv_label_set_text(selftest_result_label_, selftest_results_shown_.c_str());
    lv_obj_align_to(selftest_result_label_, selftest_title_label_, LV_ALIGN_OUT_BOTTOM_MID, 0,
                    sp * 2);

    // 底部提示
    selftest_hint_label_ = lv_label_create(selftest_container_);
    lv_obj_set_style_text_color(selftest_hint_label_, text_color, 0);
    lv_obj_set_style_text_align(selftest_hint_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(selftest_hint_label_, LV_HOR_RES);
    lv_label_set_text(selftest_hint_label_, "自检完成后单击 BOOT 返回配网");
    lv_obj_align(selftest_hint_label_, LV_ALIGN_BOTTOM_MID, 0, -sp * 2);

    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::AppendSelfTestResult(const std::string& line) {
    DisplayLockGuard lock(this);
    if (selftest_result_label_ == nullptr)
        return;  // 页面已关闭（BOOT 返回/配网成功）：丢弃过期结果
    if (!selftest_results_shown_.empty())
        selftest_results_shown_ += "\n";
    selftest_results_shown_ += line;
    lv_label_set_text(selftest_result_label_, selftest_results_shown_.c_str());
    lv_obj_invalidate(selftest_result_label_);  // 结果区局刷
}

void CustomEpdDisplay::HideSelfTestPage() {
    DisplayLockGuard lock(this);
    if (selftest_container_ == nullptr)
        return;
    lv_obj_del(selftest_container_);
    selftest_container_ = nullptr;
    selftest_title_label_ = nullptr;
    selftest_result_label_ = nullptr;
    selftest_hint_label_ = nullptr;
    selftest_results_shown_.clear();
    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::RefreshBookshelf() {
    DisplayLockGuard lock(this);
    if (reading_mode_ != kReadingBookshelf)
        return;
    // 下载会改变列表内容，尽量保持当前选中的书不跳动（按 id 找回）
    long keep_id = (bookshelf_selected_ >= 0 && bookshelf_selected_ < (int)bookshelf_items_.size())
                       ? bookshelf_items_[bookshelf_selected_].id
                       : 0;
    bookshelf_items_ = dolphink::SnapshotShelf();
    if (keep_id > 0) {
        for (int i = 0; i < (int)bookshelf_items_.size(); i++) {
            if (bookshelf_items_[i].id == keep_id) {
                bookshelf_selected_ = i;
                break;
            }
        }
    }
    UpdateBookshelfHighlight();
    lv_obj_invalidate(lv_screen_active());
}

void CustomEpdDisplay::MarkDolphinkProgress() {
    // 需持锁调用。云端书均为 .md 文本（kReadingReader），EPUB/微信读书书无动作
    if (reader_loading_)
        return;  // 后台加载中：页码还是上一本书的，禁止上报
    if (reading_mode_ != kReadingReader)
        return;
    if (current_book_path_.empty() || reader_total_pages_ <= 0)
        return;
    const float frac = (float)(reader_current_page_ + 1) / (float)reader_total_pages_;
    dolphink::MarkLocalProgress(current_book_path_, frac);
}

void CustomEpdDisplay::ApplyDolphinkProgress() {
    // 需持锁调用（OpenCloudBook：布局与本地页码恢复完成后）
    if (current_book_path_.empty() || reader_total_pages_ <= 0)
        return;
    dolphink::LocalBook book;
    if (!dolphink::FindBookByPath(current_book_path_, book))
        return;
    if (book.progress <= 0.0f)
        return;
    const float local = (float)(reader_current_page_ + 1) / (float)reader_total_pages_;
    if (book.progress > local + 0.005f) {
        // 服务端进度（网页端/其它设备）领先：跳转到水位对应页
        int page = (int)(book.progress * (float)reader_total_pages_) - 1;
        if (page < 0)
            page = 0;
        if (page >= reader_total_pages_)
            page = reader_total_pages_ - 1;
        reader_current_page_ = page;
        ESP_LOGI(TAG, "ApplyDolphinkProgress: %s -> page %d/%d (server %.3f > local %.3f)",
                 current_book_path_.c_str(), page + 1, reader_total_pages_, book.progress, local);
    }
}

void CustomEpdDisplay::ReadingNavDown() {
    DisplayLockGuard lock(this);
    if (reader_menu_active_) {
        ReaderMenuNav(-1);  // 排版菜单调整态：下拨 = 减，翻页语义挂起
        return;
    }
    if (reading_mode_ == kReadingBookshelf) {
        if (bookshelf_selected_ < (int)bookshelf_items_.size() - 1) {
            bookshelf_selected_++;
            UpdateBookshelfHighlight();
            lv_obj_invalidate(lv_screen_active());
        }
    } else if (reading_mode_ == kReadingReader || reading_mode_ == kReadingEpub) {
        ReaderNextPage();
    }
}

void CustomEpdDisplay::ReadingNavUp() {
    DisplayLockGuard lock(this);
    if (reader_menu_active_) {
        ReaderMenuNav(1);  // 排版菜单调整态：上拨 = 增，翻页语义挂起
        return;
    }
    if (reading_mode_ == kReadingBookshelf) {
        if (bookshelf_selected_ > 0) {
            bookshelf_selected_--;
            UpdateBookshelfHighlight();
            lv_obj_invalidate(lv_screen_active());
        }
    } else if (reading_mode_ == kReadingReader || reading_mode_ == kReadingEpub) {
        ReaderPrevPage();
    }
}

void CustomEpdDisplay::ReadingPress() {
    DisplayLockGuard lock(this);
    if (reading_mode_ == kReadingBookshelf) {
        if (bookshelf_selected_ >= 0 && bookshelf_selected_ < (int)bookshelf_items_.size()) {
            OpenCloudBook(bookshelf_items_[bookshelf_selected_]);
        }
    } else if (reading_mode_ == kReadingBind) {
        // 绑定页：拨轮按下立即重查绑定状态（同步任务每 10s 也会自动重查）
        dolphink::Sync::GetInstance().RequestRetry();
    } else if (reading_mode_ == kReadingReader) {
        if (reader_menu_active_) {
            // 菜单内按下：列表态 → 进入调整态；调整态 → 确认生效
            if (reader_menu_adjusting_) {
                ReaderMenuConfirm();
            } else {
                reader_menu_adjusting_ = true;
                RequestMenuPreviewFont();
                RenderReaderMenu();
            }
            return;
        }
        if (!reader_finished_) {
            OpenReaderTypographyMenu();  // 阅读页按下：打开排版菜单（读完页保持原语义）
            return;
        }
        // 读完页按下：重新开始（回到第 1 页并保存进度）
        reader_finished_ = false;
        reader_current_page_ = 0;
        ShowReaderPage();
        SaveReadingPosition();
    } else if (reading_mode_ == kReadingEpub) {
        // EPUB 阅读页：按下打开排版菜单（与普通阅读页一致）；
        // 原「按下进入微信读书进度同步面板」动作取消，退出时仍自动同步进度
        if (reader_menu_active_) {
            if (reader_menu_adjusting_) {
                ReaderMenuConfirm();
            } else {
                reader_menu_adjusting_ = true;
                RequestMenuPreviewFont();
                RenderReaderMenu();
            }
            return;
        }
        if (!reader_finished_) {
            OpenReaderTypographyMenu();
        }
    }
}

#if CONFIG_WEREAD_ENABLE
bool CustomEpdDisplay::GetCurrentWereadProgress(char* bookId, size_t bookIdSize, float* fraction,
                                                uint32_t* tocIndex) {
    if (reading_mode_ != kReadingEpub || epub_reader_ == nullptr || epub_chapter_ < 0)
        return false;
    if (bookId == nullptr || fraction == nullptr || tocIndex == nullptr)
        return false;
    if (!WeReadStore::findBookIdForPath(current_book_path_, bookId, bookIdSize)) {
        return false;  // 非微信读书产物
    }

    // 本机进度：章内按页码折算，全书按章均匀折算
    uint32_t toc = (uint32_t)epub_chapter_;
    std::string href;
    if (epub_reader_->spineHref(epub_chapter_, href)) {
        uint32_t parsed = 0;
        if (WeReadStore::parseGeneratedChapterHref(href, parsed))
            toc = parsed;
    }
    float frac = 0.0f;
    const int chapters = epub_reader_->chapterCount();
    if (chapters > 0) {
        const float inChapter = reader_total_pages_ > 0
                                    ? (float)(reader_current_page_ + 1) / (float)reader_total_pages_
                                    : 0.0f;
        frac = ((float)epub_chapter_ + inChapter) / (float)chapters;
        if (frac > 1.0f)
            frac = 1.0f;
    }
    *fraction = frac;
    *tocIndex = toc;
    return true;
}

void CustomEpdDisplay::OpenWereadProgressSync() {
    char bookId[64] = {};
    float fraction = 0.0f;
    uint32_t tocIndex = 0;
    if (!GetCurrentWereadProgress(bookId, sizeof(bookId), &fraction, &tocIndex)) {
        return;  // 非微信读书产物：按下无动作
    }
    if (!WeReadHttpClient::networkReady()) {
        ShowNotification("网络未连接", 2000);
        return;
    }

    auto& app = weread::WeReadApp::GetInstance();
    app.SetApplyProgressCallback(&CustomEpdDisplay::ApplyWereadProgressTrampoline, this);
    app.StartProgressSync(this, bookId, fraction, tocIndex);
}

void CustomEpdDisplay::ApplyWereadProgressTrampoline(void* ctx, const char* bookId,
                                                     uint32_t tocIndex, float chapterFraction) {
    if (ctx == nullptr)
        return;
    static_cast<CustomEpdDisplay*>(ctx)->ApplyWereadProgress(bookId, tocIndex, chapterFraction);
}

void CustomEpdDisplay::ApplyWereadProgress(const char* bookId, uint32_t tocIndex,
                                           float chapterFraction) {
    DisplayLockGuard lock(this);
    if (reading_mode_ != kReadingEpub || epub_reader_ == nullptr)
        return;

    const int chapter = FindEpubChapterForToc(tocIndex);
    if (chapter < 0) {
        ESP_LOGW(TAG, "ApplyWereadProgress: toc %u not found in epub", (unsigned)tocIndex);
        return;
    }
    if (!LoadEpubChapter(chapter))
        return;
    epub_chapter_ = chapter;
    int page = (int)(chapterFraction * (float)reader_total_pages_);
    if (page < 0)
        page = 0;
    if (page >= reader_total_pages_)
        page = reader_total_pages_ - 1;
    reader_current_page_ = page;
    SaveReadingPosition();
    ShowReaderPage();
    ESP_LOGI(TAG, "ApplyWereadProgress: %s toc=%u -> ch=%d page=%d/%d", bookId, (unsigned)tocIndex,
             chapter, page + 1, reader_total_pages_);
}

int CustomEpdDisplay::FindEpubChapterForToc(uint32_t tocIndex) const {
    if (epub_reader_ == nullptr)
        return -1;
    const int chapters = epub_reader_->chapterCount();
    std::string href;
    for (int i = 0; i < chapters; i++) {
        if (!epub_reader_->spineHref(i, href))
            continue;
        uint32_t parsed = 0;
        if (WeReadStore::parseGeneratedChapterHref(href, parsed) && parsed == tocIndex)
            return i;
    }
    return -1;
}
#endif  // CONFIG_WEREAD_ENABLE

void CustomEpdDisplay::ReadingDoubleClick() {
    DisplayLockGuard lock(this);
    // 排版菜单打开：返回 = 取消菜单回阅读页（未确认档位由
    // CloseReaderTypographyMenu 恢复原档位/槽位），不再直接退出阅读。
    // 电子书（云端书/EPUB）与番茄移交阅读共用此路径，行为统一。
    if (reader_menu_active_) {
        CloseReaderTypographyMenu();
        return;
    }
    if (reading_mode_ == kReadingReader || reading_mode_ == kReadingEpub) {
        // 阅读器 → 返回书架
        BackToBookshelf();
    } else if (reading_mode_ == kReadingBookshelf) {
        // 书架 → 返回应用选择器
        BackToAppSelector();
    } else if (reading_mode_ == kReadingBind) {
        // 绑定页 → 返回应用选择器（退出同步任务）
        BackToAppSelector();
    }
    // 应用选择器模式下双击无动作（由板级代码处理）
}
