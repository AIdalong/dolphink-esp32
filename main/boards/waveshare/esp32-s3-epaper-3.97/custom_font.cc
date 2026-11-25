#include "custom_font.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_crc.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <sys/stat.h>
#include <unistd.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include "application.h"
#include "board.h"
#include "custom_lcd_display.h"
#include "display/lvgl_display/lvgl_font.h"
#include "dolphink_sync.h"
#include "http.h"
#include "settings.h"

#define TAG "CustomFont"

namespace custom_font {

namespace {

// ---------------------------------------------------------------------------
// 路径与常量
// ---------------------------------------------------------------------------

const char* kFontDir = "/sdcard/font";
const char* kGroupMetaPath = "/sdcard/font/font_group.meta";
// 旧方案单文件存档（v2.8.6/2.8.7）：升级后首次 check 直接删除，不做回退兼容
const char* kLegacyBinPath = "/sdcard/font/custom_font.bin";
const char* kLegacyMetaPath = "/sdcard/font/font.meta";

constexpr int kGroupSizes[3] = {kFontSmall, kFontMedium, kFontLarge};

// 服务端 MAX_BIN：30/34/38 → 3 / 3.5 / 4.5MB（设备侧按文件放宽，完整性兜底；
// 38 号 3.62MB 在旧 3MB 单文件上限下会被误判 invalid）
size_t MaxBinSize(int size) {
    switch (size) {
        case kFontMedium:
            return (size_t)3584 * 1024;
        case kFontLarge:
            return (size_t)4608 * 1024;
        default:
            return (size_t)3 * 1024 * 1024;
    }
}

std::string FontBinPath(int size) {
    char buf[48];
    snprintf(buf, sizeof(buf), "/sdcard/font/font_%d.bin", size);
    return buf;
}

int SizeIndex(int size) {
    for (int i = 0; i < 3; i++) {
        if (kGroupSizes[i] == size)
            return i;
    }
    return 0;
}

std::string CrcHex(const uint8_t* data, size_t len) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%08x", (unsigned)esp_rom_crc32_le(0, data, len));
    return buf;
}

// ---------------------------------------------------------------------------
// 组 meta（第1行 version，第2行 type，第3~5行三份 CRC32 hex，顺序 30/34/38）
// ---------------------------------------------------------------------------

struct GroupMeta {
    int version = 0;
    bool is_custom = false;
    std::string crc[3];
};

std::string TrimCrlf(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r'))
        s.pop_back();
    return s;
}

bool ReadGroupMeta(GroupMeta& m) {
    FILE* f = fopen(kGroupMetaPath, "r");
    if (f == nullptr)
        return false;
    char lines[5][40] = {};
    bool ok = true;
    for (int i = 0; i < 5 && ok; i++) {
        ok = fgets(lines[i], sizeof(lines[i]), f) != nullptr;
    }
    fclose(f);
    if (!ok)
        return false;
    const std::string ver = TrimCrlf(lines[0]);
    const std::string type = TrimCrlf(lines[1]);
    m.version = atoi(ver.c_str());
    m.is_custom = (type == "custom");
    if (!m.is_custom && type != "builtin")
        return false;
    for (int i = 0; i < 3; i++) {
        m.crc[i] = TrimCrlf(lines[2 + i]);
        if (m.crc[i].size() != 8)
            return false;
    }
    return m.version > 0;
}

bool FilesPresent() {
    for (int size : kGroupSizes) {
        struct stat st;
        if (stat(FontBinPath(size).c_str(), &st) != 0 || st.st_size <= 0 ||
            (size_t)st.st_size > MaxBinSize(size)) {
            return false;
        }
    }
    return true;
}

void DeleteLegacyArchive() {
    // 旧单文件存档视为无效（方案 §3.3）：不做「enabled:false 回退读旧存档」的
    // 兼容——那会出现 30px 旧文件配 34px 新排版的错位状态。幂等，每次 check 执行
    unlink(kLegacyBinPath);
    unlink((std::string(kLegacyBinPath) + ".part").c_str());
    unlink(kLegacyMetaPath);
}

// ---------------------------------------------------------------------------
// TF 卡读入 + CRC 复核 + 建 LvglCBinFont（仅管理任务调用；失败返回 nullptr）。
// cbin 无内置校验头：坏文件必须挡在 cbin_font_create 之前，否则按内存布局解析
// 损坏 blob 直接野指针崩溃；meta 字号绑定挡住「34 的文件被当 38 解析」——CRC 只
// 保证文件与服务端一致，不保证与用途一致。
// ---------------------------------------------------------------------------

std::shared_ptr<LvglFont> LoadCbinFromCard(int size) {
    auto* epd = dynamic_cast<CustomEpdDisplay*>(Board::GetInstance().GetDisplay());
    do {
        if (epd == nullptr || !epd->MountSdCard()) {
            ESP_LOGW(TAG, "font size %d: SD unavailable", size);
            break;
        }
        GroupMeta meta;
        if (!ReadGroupMeta(meta)) {
            ESP_LOGW(TAG, "font size %d: group meta missing, keep builtin font", size);
            break;
        }
        const std::string path = FontBinPath(size);
        struct stat st;
        if (stat(path.c_str(), &st) != 0 || st.st_size <= 0 ||
            (size_t)st.st_size > MaxBinSize(size)) {
            ESP_LOGW(TAG, "font size %d: file missing/invalid, keep builtin font", size);
            break;
        }
        const size_t want = (size_t)st.st_size;
        // blob 常驻 PSRAM：cbin 字形原地引用 blob，释放即野指针（2.35~3.79MB）。
        // 8MB PSRAM 大块连续分配易受碎片影响（真机复现：换载释放后立即重取
        // 同号失败），失败退避重试等在途释放；仍失败回落上层降级链
        uint8_t* buf = nullptr;
        for (int retry = 0; retry < 4 && buf == nullptr; retry++) {
            if (retry > 0)
                vTaskDelay(pdMS_TO_TICKS(500));
            buf = static_cast<uint8_t*>(heap_caps_malloc(want, MALLOC_CAP_SPIRAM));
        }
        if (buf == nullptr) {
            ESP_LOGE(TAG, "font size %d: alloc %u bytes PSRAM failed (largest block %u)", size,
                     (unsigned)want, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
            break;
        }
        // 载入后水位守卫：blob 常驻会长期占据大块 PSRAM，若剩余最大连续块
        // 撑不起全书重排（64KB 流式缓冲 + 32KB 读块 + 页表/LVGL 渲染临时，
        // ~150KB），确认字号时会因分配失败中断开书。此处主动拒绝载入，
        // 调用方按「该字号不可用」降级，比确认后失败体验好
        const size_t largest_after = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
        if (largest_after < 192 * 1024) {
            ESP_LOGE(TAG, "font size %d: PSRAM watermark too low after load (%u bytes), reject",
                     size, (unsigned)largest_after);
            heap_caps_free(buf);
            break;
        }
        // 单次连续 fread（避免逐行读 TF 的数百次往返，同屏保加载教训）
        FILE* f = fopen(path.c_str(), "rb");
        if (f == nullptr) {
            ESP_LOGE(TAG, "open %s failed (errno=%d)", path.c_str(), errno);
            heap_caps_free(buf);
            break;
        }
        const size_t got = fread(buf, 1, want, f);
        fclose(f);
        if (got != want) {
            ESP_LOGE(TAG, "font size %d: short read %u/%u", size, (unsigned)got, (unsigned)want);
            heap_caps_free(buf);
            break;
        }
        // 加载前 CRC32 复核（下载完成时已校验一次）
        const std::string got_hex = CrcHex(buf, want);
        if (got_hex != meta.crc[SizeIndex(size)]) {
            ESP_LOGE(TAG, "font size %d: crc mismatch (file %s, meta %s)", size, got_hex.c_str(),
                     meta.crc[SizeIndex(size)].c_str());
            heap_caps_free(buf);
            break;
        }
        auto font = std::make_shared<LvglCBinFont>(buf);
        if (font->font() == nullptr) {
            ESP_LOGW(TAG, "font size %d: invalid cbin blob", size);
            heap_caps_free(buf);
            break;
        }
        ESP_LOGI(TAG, "font size %d loaded: %u bytes (crc %s)", size, (unsigned)want,
                 got_hex.c_str());
        return font;
    } while (false);
    return nullptr;
}

// ---------------------------------------------------------------------------
// 字体管理任务（单一串行收口，方案 §3.4）
//
// 队列元素为堆指针（FontRequest 含 std::function，禁止按值入队——xQueueSend 按
// 字节拷贝不增引用计数，发送方析构后队列内副本即悬空）。
// 请求语义：
//  - kReaderLoad：出队时若队列中还有后续请求（已被新请求/释放取代）→ 跳过加载
//    直接回调 nullptr（调用方按代数丢弃），避免白读 3~5s 卡；
//  - 任何 blob 释放前：先经 RunOnMainAndWait 在主任务完成零引用回绑（正文/菜单
//    label 重绑主题字体 + UI 覆盖锁回绑内置 + 清动态字形缓存），主任务超时则放弃
//    释放（宁可泄漏不可野指针）；
//  - kUiLoad 与 kReaderLoad 互斥驻留（PSRAM 预算，方案 §3.2）：阅读加载会先释放
//    30 号 UI blob；UI 回载遇队列中已有阅读加载时让路（避免白载再立刻释放）。
// ---------------------------------------------------------------------------

enum class ReqType { kUiLoad, kReaderLoad, kReaderRelease };

struct FontRequest {
    ReqType type;
    int size = 0;
    uint32_t token = 0;  // 调用方代数（过期丢弃在调用方按回调携带的 token 判定）
    std::function<void(std::shared_ptr<LvglFont> font)> cb;
};

void FontManagerTaskEntry(void* arg);
void FontCheckTaskEntry(void* arg);

QueueHandle_t s_req_queue = nullptr;
TaskHandle_t s_manager_task = nullptr;
std::atomic<bool> s_ui_load_requested{false};

std::shared_ptr<LvglFont> s_ui_font;      // 30 号 UI blob（仅管理任务触碰）
std::shared_ptr<LvglFont> s_reader_font;  // 阅读字号 blob（仅管理任务触碰）
int s_reader_font_size = 0;               // s_reader_font 对应字号（0 = 无）
// 覆盖前的内置字体（首次设覆盖前主任务抓取）：换载/释放时显式回绑目标，
// 保证 30 号 UI blob 可安全释放（cbin 对象零引用后 free，largest 恢复）
std::shared_ptr<LvglFont> s_fallback_font;
bool s_ui_release_allowed = false;  // DetachFontsOnMain(true) 结果：true = 可释放 s_ui_font
// 开机预载的上次阅读字号（0 = 无）：先于 30 号 UI 字体加载，抢占 PSRAM 大洞
// 布局——实测开机后最大连续块仅 ~2.7MB，先载字号再挂 30 号才放得下
int s_boot_preload_size = 0;

bool EnsureManagerTask() {
    if (s_manager_task != nullptr)
        return true;
    if (s_req_queue == nullptr) {
        s_req_queue = xQueueCreate(8, sizeof(FontRequest*));
    }
    if (s_req_queue == nullptr)
        return false;
    if (xTaskCreatePinnedToCore(FontManagerTaskEntry, "dphk_fmgr", 6144, nullptr, 1,
                                &s_manager_task, 1) != pdPASS) {
        s_manager_task = nullptr;
        return false;
    }
    return true;
}

bool PostRequest(std::unique_ptr<FontRequest> req) {
    if (!EnsureManagerTask()) {
        ESP_LOGE(TAG, "font manager task create failed");
        return false;
    }
    FontRequest* p = req.release();
    if (xQueueSend(s_req_queue, &p, 0) != pdPASS) {
        delete p;
        return false;
    }
    return true;
}

// 主任务同步点：等 Application::Schedule 的回绑 lambda 执行完成。超时返回 false
// （主任务卡死/高负载：放弃本次操作，绝不带悬空引用继续）
bool RunOnMainAndWait(const std::function<void()>& fn) {
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    Application::GetInstance().Schedule([fn, done]() {
        fn();
        xSemaphoreGive(done);
    });
    const bool ok = xSemaphoreTake(done, pdMS_TO_TICKS(8000)) == pdTRUE;
    vSemaphoreDelete(done);
    if (!ok)
        ESP_LOGE(TAG, "main task sync timeout, abort font operation");
    return ok;
}

void DeliverCb(std::function<void(std::shared_ptr<LvglFont>)> cb, std::shared_ptr<LvglFont> font) {
    if (!cb)
        return;
    Application::GetInstance().Schedule([cb = std::move(cb), font]() { cb(font); });
}

// 主任务：blob 释放前的零引用回绑（防御性、幂等）。实现见 CustomEpdDisplay
// （正文/菜单 label 局部字体样式移除 + 清显示层字体实例引用 + UI 覆盖锁显式回
// 绑内置，含全屏局部样式清扫）。release_ui=true 时额外解除 UI 覆盖锁，结果写
// 入 s_ui_release_allowed：回绑成功才允许释放 s_ui_font；false 时 30 号常驻
void DetachFontsOnMain(bool release_ui) {
    s_ui_release_allowed = false;
    auto* display = dynamic_cast<CustomEpdDisplay*>(Board::GetInstance().GetDisplay());
    if (display != nullptr) {
        s_ui_release_allowed = release_ui && display->DetachReaderFontsForSwap(release_ui);
    }
}

void ReleaseReaderSlot() {
    if (s_reader_font != nullptr) {
        ESP_LOGI(TAG, "reader font blob (size %d) released", s_reader_font_size);
    }
    s_reader_font.reset();
    s_reader_font_size = 0;
}

void HandleUiLoad();
void HandleReaderLoad(const FontRequest& req);

void HandleUiLoad() {
    s_ui_load_requested.store(false);
    if (s_ui_font != nullptr)
        return;  // 已驻留（幂等）
    // 队列中还有阅读加载请求：让路——马上要进中/大号阅读时，白载 30 号 blob
    // 再立刻释放，浪费 3~5s 读卡与一次 PSRAM 大额分配
    if (uxQueueMessagesWaiting(s_req_queue) > 0) {
        ESP_LOGI(TAG, "ui font load deferred: reader load pending");
        return;
    }
    // 开机预载上次阅读字号（先于 30 号 UI 抢占 PSRAM 大洞；type=builtin 也载，
    // 34/38 文件与 meta 独立于 UI 字体类型）。之后首开书命中驻留，零读卡
    if (s_boot_preload_size != 0 && s_reader_font == nullptr) {
        FontRequest preload;
        preload.type = ReqType::kReaderLoad;
        preload.size = s_boot_preload_size;
        s_boot_preload_size = 0;
        HandleReaderLoad(preload);
    }
    auto* epd = dynamic_cast<CustomEpdDisplay*>(Board::GetInstance().GetDisplay());
    if (epd == nullptr || !epd->MountSdCard())
        return;
    GroupMeta meta;
    if (!ReadGroupMeta(meta) || !meta.is_custom) {
        return;  // type=builtin / 无存档：flash 内置 30px 即 UI 字体，无需加载
    }
    auto font = LoadCbinFromCard(kFontSmall);
    if (font == nullptr)
        return;  // 回载失败静默保持内置，下个开机周期重试
    std::shared_ptr<LvglFont> applied;
    RunOnMainAndWait([&applied, font]() {
        auto* display = dynamic_cast<CustomEpdDisplay*>(Board::GetInstance().GetDisplay());
        if (display != nullptr) {
            auto* lvgl_d = dynamic_cast<LvglDisplay*>(display);
            // 首次设覆盖前抓取主题字体（= flash 内置）作为换载回绑目标；
            // 此点 SetupUI 已随构造完成，theme 就绪（抓取失败仅泄漏不崩）
            if (s_fallback_font == nullptr && lvgl_d != nullptr) {
                s_fallback_font = lvgl_d->GetThemeTextFont();
                if (s_fallback_font == font) {
                    // 回载场景兜底持有时 theme 仍指 30 号 cbin 自己——抓到的不
                    // 是内置字体，丢弃（下次真内置路径再抓）
                    s_fallback_font = nullptr;
                }
            }
            display->SetTextFontOverride(font);  // 覆盖锁；Assets::Apply 重载不被冲掉
            applied = font;
        }
    });
    if (applied != nullptr) {
        s_ui_font = applied;
        ESP_LOGI(TAG, "custom 30px ui font applied (override)");
    }
}

void HandleReaderLoad(const FontRequest& req) {
    // 被取代的排队请求：跳过加载直接回调（调用方按代数丢弃 nullptr）
    if (uxQueueMessagesWaiting(s_req_queue) > 0) {
        ESP_LOGI(TAG, "reader load size %d superseded, skip", req.size);
        DeliverCb(req.cb, nullptr);
        return;
    }
    if (req.size <= kFontSmall) {
        // 30 号：正文用当前生效 30 号（主题字体 / UI 覆盖字体），零 blob 流转。
        // 已驻留的 34/38 blob 保留——30↔34/38 来回切换时命中驻留秒切
        if (s_reader_font != nullptr) {
            ESP_LOGI(TAG, "reading at size 30, keep %dpx blob resident", s_reader_font_size);
        }
        DeliverCb(req.cb, nullptr);
        return;
    }
    if (s_reader_font != nullptr && s_reader_font_size == req.size) {
        DeliverCb(req.cb, s_reader_font);  // 命中驻留：就绪即用，无读卡
        return;
    }
    // 换字号：仅清扫并释放旧阅读 blob（主任务清局部样式引用 + 字形缓存）。
    // 30 号 UI 字体常驻不动——阅读字号跨会话驻留后，30 号是唯一的内存大头，
    // 动它就白驻留了。顺序不能反：反向即悬空样式指针 Cache error（方案 §3.5）
    if (s_reader_font != nullptr && !RunOnMainAndWait([] { DetachFontsOnMain(false); })) {
        DeliverCb(req.cb, nullptr);
        return;
    }
    ReleaseReaderSlot();
    auto font = LoadCbinFromCard(req.size);
    if (font == nullptr && s_ui_font != nullptr) {
        // 兜底：largest 装不下新 blob 才释放 30 号 UI cbin（解除覆盖锁回绑内置
        // + 全屏清扫），重试一次；30 号回载靠下个开机周期或退出阅读的
        // ReloadUiFont（内置 30px 与 cbin 同源，UI 视觉无跳变）
        ESP_LOGW(TAG, "size %d alloc failed with ui blob resident, release 30px and retry",
                 req.size);
        if (!RunOnMainAndWait([] { DetachFontsOnMain(true); })) {
            DeliverCb(req.cb, nullptr);
            return;
        }
        s_ui_font.reset();
        font = LoadCbinFromCard(req.size);
    }
    if (font == nullptr) {
        DeliverCb(req.cb, nullptr);  // 调用方回退小号排版（方案 §3.9）
        return;
    }
    s_reader_font = font;
    s_reader_font_size = req.size;
    DeliverCb(req.cb, font);
}

void HandleReaderRelease() {
    // 常驻策略：退出阅读不释放 blob（跨会话驻留，重进零读卡零回绑）。
    // 释放时机只剩字号切换（HandleReaderLoad）与重启（字体更新提交）
    if (s_reader_font != nullptr) {
        ESP_LOGI(TAG, "reader font size %d kept resident", s_reader_font_size);
    }
}

void FontManagerTaskEntry(void* arg) {
    (void)arg;
    for (;;) {
        FontRequest* p = nullptr;
        if (xQueueReceive(s_req_queue, &p, portMAX_DELAY) != pdTRUE || p == nullptr)
            continue;
        std::unique_ptr<FontRequest> req(p);
        switch (req->type) {
            case ReqType::kUiLoad:
                HandleUiLoad();
                break;
            case ReqType::kReaderLoad:
                HandleReaderLoad(*req);
                break;
            case ReqType::kReaderRelease:
                HandleReaderRelease();
                break;
        }
    }
}

// ---------------------------------------------------------------------------
// 联网检查/下载（独立一次性后台任务，同 StartDeviceConfigSync 模式）
// ---------------------------------------------------------------------------

// 重启安全窗口：设备空闲且不在阅读/待办/录音浏览页，避免打断对话与阅读进度
bool SafeToRestart() {
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle)
        return false;
    auto* epd = dynamic_cast<CustomEpdDisplay*>(Board::GetInstance().GetDisplay());
    if (epd == nullptr)
        return true;
    return !epd->IsReadingMode() && !epd->IsTodoMode() && !epd->IsRecordBrowseMode();
}

struct FontEntry {
    int size = 0;
    long bytes = 0;   // 仅供参考与日志
    std::string crc;  // 8 位小写 hex，一致性判据
    std::string url;
};

enum class ParseResult { kOk, kInvalid, kLegacyServer };

// 解析 check?cap=multi 响应：
// {enabled, type:"custom"|"builtin", version, fonts{"30"/"34"/"38":{bytes,crc32,url}}}
ParseResult ParseCheckResponse(const std::string& body, bool& enabled, std::string& type,
                               int& version, FontEntry fonts[3]) {
    cJSON* root = cJSON_ParseWithLength(body.c_str(), body.size());
    if (root == nullptr)
        return ParseResult::kInvalid;
    ParseResult result = ParseResult::kInvalid;
    do {
        cJSON* j_enabled = cJSON_GetObjectItem(root, "enabled");
        cJSON* j_ver = cJSON_GetObjectItem(root, "version");
        cJSON* j_type = cJSON_GetObjectItem(root, "type");
        cJSON* j_fonts = cJSON_GetObjectItem(root, "fonts");
        if (j_fonts == nullptr || !cJSON_IsObject(j_fonts)) {
            // 老服务端（不支持 cap=multi）返回旧单文件格式：新固件不使用单文件
            // 存档，保持本地状态不动，等服务端升级（上线顺序：服务端先行）
            ESP_LOGW(TAG, "font check: legacy server response (no multi fonts), skip");
            result = ParseResult::kLegacyServer;
            break;
        }
        enabled = cJSON_IsBool(j_enabled) && cJSON_IsTrue(j_enabled);
        version = cJSON_IsNumber(j_ver) ? j_ver->valueint : 0;
        type = cJSON_IsString(j_type) && j_type->valuestring != nullptr ? j_type->valuestring : "";
        if (type != "custom" && type != "builtin")
            break;
        if (!enabled) {
            result = ParseResult::kOk;  // enabled:false 只需 type 合法
            break;
        }
        if (version <= 0)
            break;
        bool ok = true;
        for (int i = 0; i < 3 && ok; i++) {
            char key[8];
            snprintf(key, sizeof(key), "%d", kGroupSizes[i]);
            cJSON* item = cJSON_GetObjectItem(j_fonts, key);
            if (item == nullptr || !cJSON_IsObject(item)) {
                ok = false;
                break;
            }
            cJSON* j_bytes = cJSON_GetObjectItem(item, "bytes");
            cJSON* j_crc = cJSON_GetObjectItem(item, "crc32");
            cJSON* j_url = cJSON_GetObjectItem(item, "url");
            fonts[i].size = kGroupSizes[i];
            fonts[i].bytes = cJSON_IsNumber(j_bytes) ? (long)j_bytes->valuedouble : 0;
            fonts[i].crc =
                cJSON_IsString(j_crc) && j_crc->valuestring != nullptr ? j_crc->valuestring : "";
            fonts[i].url =
                cJSON_IsString(j_url) && j_url->valuestring != nullptr ? j_url->valuestring : "";
            // bytes 超 MAX_BIN 判服务端异常（完整性兜底口径与服务端 MAX_BIN 一致）
            if (fonts[i].crc.size() != 8 || fonts[i].bytes <= 0 ||
                (size_t)fonts[i].bytes > MaxBinSize(kGroupSizes[i])) {
                ok = false;
            }
        }
        if (ok)
            result = ParseResult::kOk;
    } while (false);
    cJSON_Delete(root);
    return result;
}

// url 为相对域名根的完整路径（/dolphink/...）或完整 http(s) 地址；缺省按字号构造
std::string BuildDownloadUrl(const FontEntry& e) {
    if (e.url.compare(0, 4, "http") == 0) {
        return e.url;
    }
    if (!e.url.empty() && e.url[0] == '/') {
        const std::string base(dolphink::kApiBase);
        const size_t slash = base.find('/', strlen("https://"));
        return (slash == std::string::npos ? base : base.substr(0, slash)) + e.url;
    }
    return std::string(dolphink::kApiBase) + "/font/download?size=" + std::to_string(e.size);
}

// 单文件流式下载到 .part（必须带 Content-Length：chunked 会导致校验链失效）。
// 进度按三文件整体 10% 步进提示（墨水屏刷屏节流）。
bool DownloadOneFile(Http* http, const FontEntry& e, int index,
                     const std::function<void(const std::string&)>& notify) {
    const std::string part_path = FontBinPath(e.size) + ".part";
    // 组件每次请求后不保留请求头（DoRequest 均在每次 Open 前设置头），
    // 复用同一 HttpClient 第二次 Open 必须重设 MAC 鉴权，否则服务端返回 401
    http->SetHeader("Authorization", "Bearer " + dolphink::GetDeviceMac());
    http->SetTimeout(30000);
    if (!http->Open("GET", BuildDownloadUrl(e))) {
        ESP_LOGE(TAG, "GET size %d: open failed", e.size);
        return false;
    }
    if (http->GetStatusCode() != 200) {
        ESP_LOGW(TAG, "GET size %d -> %d", e.size, http->GetStatusCode());
        return false;
    }
    const size_t total = http->GetBodyLength();
    if (total == 0) {
        ESP_LOGE(TAG, "size %d: no valid Content-Length (chunked?)", e.size);
        return false;
    }
    if (total > MaxBinSize(e.size)) {
        ESP_LOGE(TAG, "size %d: Content-Length %u over limit", e.size, (unsigned)total);
        return false;
    }
    FILE* f = fopen(part_path.c_str(), "wb");
    if (f == nullptr) {
        ESP_LOGE(TAG, "open %s failed (errno=%d)", part_path.c_str(), errno);
        return false;
    }
    uint32_t crc = 0;
    size_t received = 0;
    size_t rate_base = 0;                    // 上次测速起点（已接收字节数）
    int64_t rate_us = esp_timer_get_time();  // 上次进度提示时刻（真实测速）
    bool dl_ok = true;
    char buf[2048];
    while (true) {
        int got = http->Read(buf, sizeof(buf));
        if (got > 0) {
            crc = esp_rom_crc32_le(crc, reinterpret_cast<const uint8_t*>(buf), (size_t)got);
            received += (size_t)got;
            fwrite(buf, 1, (size_t)got, f);
            // 状态栏常驻进度，节奏与 OTA 一致：每秒刷新一次（原 10% 步进太稀，
            // 慢速下载会被误认为卡死）；整体进度 = (已完成文件数 + 当前文件%) / 3
            const int64_t now = esp_timer_get_time();
            const bool final_frame = received >= total;
            if (final_frame || now - rate_us >= 1000000) {
                const int64_t dt = now - rate_us;
                const size_t bytes = received - rate_base;
                rate_base = received;
                rate_us = now;
                const auto kbps = (unsigned)((unsigned long long)bytes * 1000000ULL / 1024ULL /
                                             (unsigned long long)(dt > 0 ? dt : 1));
                const int overall = (index * 100 + (int)(received * 100 / total)) / 3;
                char pbuf[48];
                snprintf(pbuf, sizeof(pbuf), "字体下载中 %d%% %uKB/s", overall, kbps);
                notify(pbuf);
            }
        } else if (got == 0) {
            break;  // EOF
        } else {
            ESP_LOGE(TAG, "size %d: read error", e.size);
            dl_ok = false;
            break;
        }
    }
    fclose(f);
    // CRC 逐块算完再统一复核：一致性判据一律 crc32，size 口径不参与判断
    char got_hex[16];
    snprintf(got_hex, sizeof(got_hex), "%08x", (unsigned)crc);
    if (!dl_ok || received != total || got_hex != e.crc) {
        ESP_LOGE(TAG, "size %d mismatch: %u/%u bytes, crc %s (want %s)", e.size, (unsigned)received,
                 (unsigned)total, got_hex, e.crc.c_str());
        unlink(part_path.c_str());
        return false;
    }
    return true;
}

// 原子提交（all-or-nothing，方案 §3.8）：
// 1) 三份 .bin 先落位（FATFS rename 目标存在返回 EEXIST，先删旧文件）；
// 2) 组 meta 最后写（tmp + rename）。断电最坏回到旧 meta → 下轮版本比对触发
//    整组重下；绝不出现「meta 新 + bin 旧」被误判为最新——meta 最后写是自愈关键
bool CommitGroup(const std::string& type_str, int version, const FontEntry fonts[3]) {
    for (int i = 0; i < 3; i++) {
        const std::string bin = FontBinPath(fonts[i].size);
        const std::string part = bin + ".part";
        remove(bin.c_str());
        if (rename(part.c_str(), bin.c_str()) != 0) {
            ESP_LOGE(TAG, "rename %s -> %s failed (errno=%d)", part.c_str(), bin.c_str(), errno);
            remove(part.c_str());
            return false;
        }
    }
    const std::string tmp = std::string(kGroupMetaPath) + ".tmp";
    FILE* mf = fopen(tmp.c_str(), "w");
    if (mf == nullptr) {
        ESP_LOGE(TAG, "open %s failed (errno=%d)", tmp.c_str(), errno);
        return false;
    }
    fprintf(mf, "%d\n%s\n", version, type_str.c_str());
    for (int i = 0; i < 3; i++) {
        fprintf(mf, "%s\n", fonts[i].crc.c_str());
    }
    fclose(mf);
    remove(kGroupMetaPath);
    if (rename(tmp.c_str(), kGroupMetaPath) != 0) {
        ESP_LOGE(TAG, "rename %s failed (errno=%d)", kGroupMetaPath, errno);
        remove(tmp.c_str());
        return false;
    }
    return true;
}

void DiscardAllParts() {
    for (int size : kGroupSizes) {
        unlink((FontBinPath(size) + ".part").c_str());
    }
}

void FontCheckTaskEntry(void* arg) {
    auto cb = std::shared_ptr<std::function<void(const std::string& status)>>(
        static_cast<std::function<void(const std::string& status)>*>(arg));
    auto notify = [cb](const std::string& status) {
        if (!(*cb))
            return;
        Application::GetInstance().Schedule([cb, status]() { (*cb)(status); });
    };
    do {
        // 等待联网（开机 Wi-Fi 连接最长等 2 分钟，同 StartDeviceConfigSync）
        for (int i = 0; i < 60 && !dolphink::NetworkReady(); i++) {
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        if (!dolphink::NetworkReady()) {
            ESP_LOGW(TAG, "font check: network not ready, skip");
            break;
        }
        // 低频接口：本任务独立 HttpClient，任务结束即销毁
        auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
        if (http == nullptr)
            break;
        http->SetTimeout(15000);
        http->SetHeader("Authorization", "Bearer " + dolphink::GetDeviceMac());
        const std::string check_url = std::string(dolphink::kApiBase) + "/font/check?cap=multi";
        ESP_LOGI(TAG, "checking fonts: %s", check_url.c_str());
        if (!http->Open("GET", check_url)) {
            ESP_LOGE(TAG, "GET %s open failed", check_url.c_str());
            break;
        }
        const int status = http->GetStatusCode();
        std::string body;
        if (status == 200) {
            body = http->ReadAll();
        } else if (status != 404) {
            ESP_LOGW(TAG, "GET %s -> %d", check_url.c_str(), status);
            break;
        }

        Settings cfg_read("dolphink", false);
        const bool cur_enabled = cfg_read.GetBool("font_enabled", false);

        if (status == 404) {
            // 服务端未配置字体：清除本地启用标记，下个开机周期回退内置字体
            if (cur_enabled) {
                Settings w("dolphink", true);
                w.SetBool("font_enabled", false);
                ESP_LOGI(TAG, "font not configured on server, builtin font next boot");
            }
            break;
        }

        bool enabled = false;
        std::string type;
        int version = 0;
        FontEntry fonts[3];
        const auto parsed = ParseCheckResponse(body, enabled, type, version, fonts);
        if (parsed != ParseResult::kOk)
            break;
        if (!enabled) {
            if (cur_enabled) {
                Settings w("dolphink", true);
                w.SetBool("font_enabled", false);
                ESP_LOGI(TAG, "font disabled by server, builtin font next boot");
            }
            break;
        }

        // 落盘前先挂载 TF 卡（懒挂载，同屏保下载的 errno=2 教训）
        auto* epd = dynamic_cast<CustomEpdDisplay*>(Board::GetInstance().GetDisplay());
        if (epd == nullptr || !epd->MountSdCard()) {
            ESP_LOGW(TAG, "font check: SD card unavailable, skip this boot");
            break;
        }
        DeleteLegacyArchive();  // 升级后首次 check：删除旧单文件存档（幂等）

        // 本地整组比对：version + type 与 font_group.meta 一致且三份 CRC 匹配、
        // 文件齐全 → 最新（一致性判据：meta CRC32；版本单调计数，只比整数）
        GroupMeta local;
        bool crc_match = ReadGroupMeta(local) && local.version == version &&
                         local.is_custom == (type == "custom");
        for (int i = 0; i < 3 && crc_match; i++) {
            crc_match = (local.crc[i] == fonts[i].crc);
        }
        if (crc_match && FilesPresent()) {
            ESP_LOGI(TAG, "font group up to date (ver %d, type %s)", version, type.c_str());
            break;
        }
        ESP_LOGI(TAG, "font group update needed: server ver %d type %s", version, type.c_str());

        notify("字体更新中…");
        mkdir(kFontDir, 0777);  // 已存在时返回 EEXIST，忽略
        bool all_ok = true;
        for (int i = 0; i < 3; i++) {
            if (!DownloadOneFile(http.get(), fonts[i], i, notify)) {
                all_ok = false;
                break;
            }
        }
        if (!all_ok) {
            // 整组作废：删除全部 .part，保留旧存档（若有）；本次不改任何生效
            // 状态，下个开机周期重来。运行期不重试（check 风暴告警约束）
            DiscardAllParts();
            notify("字体更新失败");
            break;
        }
        if (!CommitGroup(type, version, fonts)) {
            DiscardAllParts();
            notify("字体更新失败");
            break;
        }
        Settings cfg_write("dolphink", true);
        cfg_write.SetBool("font_enabled", true);
        cfg_write.SetInt("font_ver", version);
        ESP_LOGI(TAG, "font group committed: ver %d, type %s", version, type.c_str());

        // 提交成功统一走「安全窗口 + 重启」：custom 需要 UI 换字体；builtin 虽无
        // UI 字体变化，也统一重启让正文/meta/字形缓存从新档干净加载，
        // 避免「半新半旧」状态残留，且用户可感知更新完成
        notify("字体已更新，即将重启");
        int idle_streak = 0;
        bool safe = false;
        for (int i = 0; i < 600; i++) {  // 最长等 10 分钟，超时留给下个开机周期
            vTaskDelay(pdMS_TO_TICKS(1000));
            if (SafeToRestart()) {
                if (++idle_streak >= 2) {  // 连续两次空闲判定（防短暂间隙误判）
                    safe = true;
                    break;
                }
            } else {
                idle_streak = 0;
            }
        }
        if (safe) {
            ESP_LOGI(TAG, "safe window reached, restarting to apply font group (type %s)",
                     type.c_str());
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
        } else {
            ESP_LOGW(TAG, "no safe window in 10min, keep old font this boot");
            notify("字体已更新，待机中稍后重启");
        }
    } while (false);
    ESP_LOGI(TAG, "font check task exit (HWM %u)", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    vTaskDelete(nullptr);
}

}  // namespace

// ---------------------------------------------------------------------------
// 公共接口
// ---------------------------------------------------------------------------

void StartFontLoad() {
    static std::atomic<bool> s_started{false};
    if (s_started.exchange(true))
        return;
    Settings settings("dolphink", false);
    if (!settings.GetBool("font_enabled", false))
        return;  // 未启用：零开销路径
    // 上次阅读字号（34/38 有效时）开机预载；HandleUiLoad 内联先执行之
    const int last = settings.GetInt("rd_font_sz", 30);
    if ((last == kFontMedium || last == kFontLarge) && SizeAvailable(last)) {
        s_boot_preload_size = last;
    }
    auto req = std::make_unique<FontRequest>();
    req->type = ReqType::kUiLoad;
    if (!PostRequest(std::move(req)))
        s_started.store(false);
}

void RequestReaderFont(int size, uint32_t token,
                       const std::function<void(std::shared_ptr<LvglFont> font)>& cb) {
    auto req = std::make_unique<FontRequest>();
    req->type = ReqType::kReaderLoad;
    req->size = size;
    req->token = token;
    req->cb = cb;
    PostRequest(std::move(req));
}

void ReleaseReaderFont(uint32_t token) {
    (void)token;
    auto req = std::make_unique<FontRequest>();
    req->type = ReqType::kReaderRelease;
    PostRequest(std::move(req));
}

void ReloadUiFont() {
    bool expected = false;
    if (s_ui_font != nullptr)
        return;  // 已驻留
    if (!s_ui_load_requested.compare_exchange_strong(expected, true))
        return;
    auto req = std::make_unique<FontRequest>();
    req->type = ReqType::kUiLoad;
    if (!PostRequest(std::move(req)))
        s_ui_load_requested.store(false);
}

bool GroupReady() {
    Settings cfg("dolphink", false);
    if (!cfg.GetBool("font_enabled", false))
        return false;
    GroupMeta meta;
    return ReadGroupMeta(meta) && FilesPresent();
}

bool SizeAvailable(int size) {
    if (size <= kFontSmall)
        return true;  // 30 号恒可用（内置兜底）
    return GroupReady();
}

std::shared_ptr<LvglFont> FallbackFont() { return s_fallback_font; }

void StartFontUpdateCheck(const std::function<void(const std::string& status)>& on_status) {
    static std::atomic<bool> s_started{false};
    if (s_started.exchange(true))
        return;
    auto* cb = new std::function<void(const std::string& status)>(on_status);
    if (xTaskCreatePinnedToCore(FontCheckTaskEntry, "dphk_font", 8192, cb, 1, nullptr, 1) !=
        pdPASS) {
        ESP_LOGE(TAG, "create font check task failed");
        delete cb;
        s_started.store(false);
    }
}

}  // namespace custom_font
