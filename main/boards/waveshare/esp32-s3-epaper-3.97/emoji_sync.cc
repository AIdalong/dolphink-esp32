#include "emoji_sync.h"
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rom_crc.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "application.h"
#include "board.h"
#include "custom_lcd_display.h"
#include "dolphink_sync.h"
#include "http.h"
#include "lvgl_display/lvgl_image.h"

#define TAG "EmojiSync"

namespace emoji_sync {

namespace {

// ---------------------------------------------------------------------------
// 路径与常量
// ---------------------------------------------------------------------------

const char* kEmojiDir = "/sdcard/emoji";
const char* kManifestPath = "/sdcard/emoji/manifest.json";
// 单张贴纸上限：协议建议 ≤32KB（内置 emoji_reading.png 22KB），放宽到 64KB 兜底
constexpr size_t kMaxStickerBytes = 64 * 1024;
// PSRAM 常驻缓存上限（协议 §4：单图解码 ~141KB，缓存 PNG 原始字节 ≤32KB/张，
// 6~9 张状态+情绪 key 全量驻留远小于 8MB PSRAM 预算）
constexpr size_t kMaxCachedStickers = 9;

struct StickerMeta {
    std::string key;
    std::string crc;  // 8 位小写 hex，一致性判据
    long size = 0;    // PNG 文件字节数（下载校验）
};

// ---------------------------------------------------------------------------
// 显示侧 PSRAM 常驻缓存（仅主任务经 GetDecodedSticker 触碰，无锁）
// ---------------------------------------------------------------------------

struct CacheEntry {
    std::string key;
    std::unique_ptr<LvglAllocatedImage> img;
    uint32_t last_use = 0;  // LRU 刻度：最近取用条目可能正被 home_emoji_img_ src 引用
};

std::deque<CacheEntry> s_cache;
uint32_t s_cache_tick = 0;
// 同步落盘新贴纸后置位：下次主任务取图前惰性清理缓存（保留最近取用条目——其
// 缓冲被 lv_img src 引用，立即释放会野指针；被清理条目下次取用重读新文件）
std::atomic<bool> s_cache_stale{false};

// ---------------------------------------------------------------------------
// CRC32（IDF 现成 esp_rom_crc32_le，与 custom_font / 服务端口径一致）
// ---------------------------------------------------------------------------

std::string CrcHex(uint32_t crc) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%08x", (unsigned)crc);
    return buf;
}

std::string ToLower(std::string s) {
    for (auto& c : s)
        c = (char)tolower((unsigned char)c);
    return s;
}

// key 合法性：[a-z0-9_]{1,31}（挡住路径穿越/异常下发；协议现役 key 均为小写
// 字母+下划线，数字预留）
bool ValidKey(const std::string& key) {
    if (key.empty() || key.size() > 31)
        return false;
    for (char c : key) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
            return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// manifest（{version, stickers:[{key,crc,size},...]}，增量判断依据；
// tmp + rename 原子写：meta 最后写，断电最坏回到旧 manifest 下轮重拉，同
// custom_font 组 meta 的自愈语义）
// ---------------------------------------------------------------------------

bool ReadLocalManifest(int& version, std::vector<StickerMeta>& out) {
    version = 0;
    out.clear();
    FILE* f = fopen(kManifestPath, "rb");
    if (f == nullptr)
        return false;
    std::string body;
    char buf[512];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) {
        body.append(buf, got);
    }
    fclose(f);
    cJSON* root = cJSON_ParseWithLength(body.c_str(), body.size());
    if (root == nullptr)
        return false;
    bool ok = false;
    do {
        cJSON* j_ver = cJSON_GetObjectItem(root, "version");
        cJSON* j_arr = cJSON_GetObjectItem(root, "stickers");
        if (!cJSON_IsNumber(j_ver) || !cJSON_IsArray(j_arr))
            break;
        version = j_ver->valueint;
        if (version <= 0)
            break;
        cJSON* it = nullptr;
        cJSON_ArrayForEach (it, j_arr) {
            cJSON* j_key = cJSON_GetObjectItem(it, "key");
            cJSON* j_crc = cJSON_GetObjectItem(it, "crc");
            cJSON* j_size = cJSON_GetObjectItem(it, "size");
            if (!cJSON_IsString(j_key) || j_key->valuestring == nullptr || !cJSON_IsString(j_crc) ||
                j_crc->valuestring == nullptr || !cJSON_IsNumber(j_size)) {
                continue;
            }
            out.push_back({j_key->valuestring, j_crc->valuestring, (long)j_size->valuedouble});
        }
        ok = true;
    } while (false);
    cJSON_Delete(root);
    return ok;
}

bool WriteLocalManifest(int version, const std::vector<StickerMeta>& stickers) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr)
        return false;
    cJSON_AddNumberToObject(root, "version", version);
    cJSON* arr = cJSON_AddArrayToObject(root, "stickers");
    for (const auto& s : stickers) {
        cJSON* it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "key", s.key.c_str());
        cJSON_AddStringToObject(it, "crc", s.crc.c_str());
        cJSON_AddNumberToObject(it, "size", (double)s.size);
        cJSON_AddItemToArray(arr, it);
    }
    char* printed = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (printed == nullptr)
        return false;
    const std::string tmp = std::string(kManifestPath) + ".tmp";
    FILE* f = fopen(tmp.c_str(), "w");
    bool ok = false;
    if (f != nullptr) {
        ok = fprintf(f, "%s", printed) > 0;
        fclose(f);
    }
    cJSON_free(printed);
    if (!ok) {
        remove(tmp.c_str());
        return false;
    }
    remove(kManifestPath);  // FATFS rename 目标存在返回 EEXIST，先删旧文件
    if (rename(tmp.c_str(), kManifestPath) != 0) {
        ESP_LOGE(TAG, "rename manifest failed (errno=%d)", errno);
        remove(tmp.c_str());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// 共享 HTTP：单个长生命周期 keep-alive 客户端（复用 dolphink_sync::DoRequest
// 的销毁竞态规避模式），全部请求仅在同步任务内串行发生，互斥为防御性兜底。
// 组件每次请求后不保留请求头：复用同一客户端每次 Open 前必须重设 MAC 鉴权
// ---------------------------------------------------------------------------

std::mutex s_http_mutex;
std::unique_ptr<Http> s_http;

Http* AcquireSharedHttp() {
    std::lock_guard<std::mutex> lock(s_http_mutex);
    if (s_http == nullptr) {
        s_http.reset(Board::GetInstance().GetNetwork()->CreateHttp(0).release());
        if (s_http != nullptr) {
            s_http->SetKeepAlive(true);
        }
    }
    return s_http.get();
}

// GET 小响应（check）：成功返回 true 并带出 status；body 仅在 200 时读取
bool DoGet(const std::string& url, int timeout_ms, int& status, std::string* body_out) {
    status = -1;
    if (!dolphink::NetworkReady())
        return false;
    Http* http = AcquireSharedHttp();
    if (http == nullptr)
        return false;
    http->SetTimeout(timeout_ms);
    http->SetHeader("Authorization", "Bearer " + dolphink::GetDeviceMac());
    if (!http->Open("GET", url)) {
        ESP_LOGD(TAG, "GET %s open failed", url.c_str());
        return false;
    }
    status = http->GetStatusCode();
    if (body_out != nullptr && status == 200) {
        *body_out = http->ReadAll();
    }
    ESP_LOGD(TAG, "GET %s -> %d", url.c_str(), status);
    return true;
}

// ---------------------------------------------------------------------------
// check 响应解析
// ---------------------------------------------------------------------------

struct CheckResult {
    bool enabled = false;
    int version = 0;
    std::vector<StickerMeta> stickers;
};

bool ParseCheckResponse(const std::string& body, CheckResult& out) {
    out = CheckResult{};
    cJSON* root = cJSON_ParseWithLength(body.c_str(), body.size());
    if (root == nullptr)
        return false;
    bool ok = false;
    do {
        cJSON* j_enabled = cJSON_GetObjectItem(root, "enabled");
        cJSON* j_ver = cJSON_GetObjectItem(root, "version");
        cJSON* j_arr = cJSON_GetObjectItem(root, "stickers");
        out.enabled = cJSON_IsBool(j_enabled) && cJSON_IsTrue(j_enabled);
        out.version = cJSON_IsNumber(j_ver) ? j_ver->valueint : 0;
        if (!out.enabled || out.version <= 0 || !cJSON_IsArray(j_arr))
            break;
        bool valid = true;
        cJSON* it = nullptr;
        cJSON_ArrayForEach (it, j_arr) {
            cJSON* j_key = cJSON_GetObjectItem(it, "key");
            cJSON* j_size = cJSON_GetObjectItem(it, "size");
            cJSON* j_crc = cJSON_GetObjectItem(it, "crc");
            StickerMeta s;
            s.key =
                cJSON_IsString(j_key) && j_key->valuestring != nullptr ? j_key->valuestring : "";
            s.size = cJSON_IsNumber(j_size) ? (long)j_size->valuedouble : 0;
            s.crc = ToLower(
                cJSON_IsString(j_crc) && j_crc->valuestring != nullptr ? j_crc->valuestring : "");
            if (!ValidKey(s.key) || s.size <= 0 || (size_t)s.size > kMaxStickerBytes ||
                s.crc.size() != 8) {
                ESP_LOGD(TAG, "check: invalid sticker entry (key=%s size=%ld)", s.key.c_str(),
                         s.size);
                valid = false;
                break;
            }
            out.stickers.push_back(std::move(s));
        }
        ok = valid && !out.stickers.empty();
    } while (false);
    cJSON_Delete(root);
    return ok;
}

// ---------------------------------------------------------------------------
// 增量判断与下载（仅同步任务调用）
// ---------------------------------------------------------------------------

std::string StickerPath(const std::string& key) {
    return std::string(kEmojiDir) + "/" + key + ".png";
}

// 本地文件存在且 CRC32 与服务端一致（增量跳过判据，协议 §3.3）
bool LocalFileMatches(const StickerMeta& s) {
    const std::string path = StickerPath(s.key);
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || st.st_size <= 0 || (long)st.st_size != s.size) {
        return false;
    }
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr)
        return false;
    uint32_t crc = 0;
    uint8_t buf[1024];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0) {
        crc = esp_rom_crc32_le(crc, buf, got);
    }
    fclose(f);
    return s.crc == CrcHex(crc);
}

// 单贴纸流式下载到 .part → size+CRC 复核 → rename 落盘（custom_font 同款写法：
// 必须带 Content-Length，chunked 会导致校验链失效；失败清理 .part 本轮跳过）
bool DownloadSticker(const StickerMeta& s) {
    if (!dolphink::NetworkReady())
        return false;
    std::lock_guard<std::mutex> lock(s_http_mutex);
    Http* http = s_http.get();
    if (http == nullptr)
        return false;
    const std::string path = StickerPath(s.key);
    const std::string part = path + ".part";
    const std::string url = std::string(dolphink::kApiBase) + "/emoji/" + s.key;
    http->SetTimeout(20000);
    http->SetHeader("Authorization", "Bearer " + dolphink::GetDeviceMac());
    if (!http->Open("GET", url)) {
        ESP_LOGD(TAG, "GET %s open failed", url.c_str());
        return false;
    }
    if (http->GetStatusCode() != 200) {
        ESP_LOGD(TAG, "GET %s -> %d", url.c_str(), http->GetStatusCode());
        return false;
    }
    const size_t total = http->GetBodyLength();
    if (total == 0 || (size_t)s.size != total || total > kMaxStickerBytes) {
        ESP_LOGD(TAG, "%s: bad Content-Length %u (want %ld)", s.key.c_str(), (unsigned)total,
                 s.size);
        return false;
    }
    FILE* f = fopen(part.c_str(), "wb");
    if (f == nullptr) {
        ESP_LOGD(TAG, "open %s failed (errno=%d)", part.c_str(), errno);
        return false;
    }
    uint32_t crc = 0;
    size_t received = 0;
    bool dl_ok = true;
    char buf[2048];
    while (true) {
        int got = http->Read(buf, sizeof(buf));
        if (got > 0) {
            crc = esp_rom_crc32_le(crc, reinterpret_cast<const uint8_t*>(buf), (size_t)got);
            received += (size_t)got;
            fwrite(buf, 1, (size_t)got, f);
        } else if (got == 0) {
            break;  // EOF
        } else {
            dl_ok = false;
            break;
        }
    }
    fclose(f);
    // CRC 逐块算完统一复核；不一致即丢弃该文件，本轮跳过，下次开机重试（协议 §3.2）
    if (!dl_ok || received != total || CrcHex(crc) != s.crc) {
        ESP_LOGD(TAG, "%s mismatch: %u/%u bytes crc %s (want %s)", s.key.c_str(),
                 (unsigned)received, (unsigned)total, CrcHex(crc).c_str(), s.crc.c_str());
        unlink(part.c_str());
        return false;
    }
    remove(path.c_str());  // FATFS rename 目标存在返回 EEXIST，先删旧文件
    if (rename(part.c_str(), path.c_str()) != 0) {
        ESP_LOGD(TAG, "rename %s failed (errno=%d)", s.key.c_str(), errno);
        remove(part.c_str());
        return false;
    }
    ESP_LOGD(TAG, "%s.png saved (%u bytes)", s.key.c_str(), (unsigned)received);
    return true;
}

void EmojiSyncTaskEntry(void* arg) {
    auto cb = std::shared_ptr<std::function<void()>>(static_cast<std::function<void()>*>(arg));
    do {
        // 等待联网（开机 Wi-Fi 连接最长等 2 分钟，同 FontCheckTaskEntry）
        for (int i = 0; i < 60 && !dolphink::NetworkReady(); i++) {
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        if (!dolphink::NetworkReady()) {
            ESP_LOGD(TAG, "emoji sync: network not ready, skip");
            break;
        }
        // 落盘前先挂载 TF 卡（懒挂载，同 custom_font 的 errno=2 教训）；
        // 无卡/卡故障静默退出——贴纸是纯增强功能，语音对话不受影响
        auto* epd = dynamic_cast<CustomEpdDisplay*>(Board::GetInstance().GetDisplay());
        if (epd == nullptr || !epd->MountSdCard()) {
            ESP_LOGD(TAG, "emoji sync: SD card unavailable, skip this boot");
            break;
        }
        int status = -1;
        std::string body;
        if (!DoGet(std::string(dolphink::kApiBase) + "/emoji/check", 15000, status, &body) ||
            status != 200) {
            // 404/其他非 200/超时：服务端未上线或异常，静默（保留 TF 卡现有贴纸）
            break;
        }
        CheckResult chk;
        if (!ParseCheckResponse(body, chk)) {
            break;  // enabled=false / 字段异常：静默
        }
        int local_version = 0;
        std::vector<StickerMeta> local;
        ReadLocalManifest(local_version, local);
        // version 相同且服务端清单全部在本地校验一致 → 0 下载结束
        bool all_present = (local_version == chk.version);
        for (const auto& s : chk.stickers) {
            if (!LocalFileMatches(s)) {
                all_present = false;
                break;
            }
        }
        if (all_present) {
            ESP_LOGD(TAG, "emoji stickers up to date (ver %d)", chk.version);
            break;
        }
        // 增量拉取：本地存在且 CRC 一致 → 跳过；缺失/不一致 → 下载（单文件失败
        // 本轮跳过，manifest 只收录本地校验通过的贴纸，下次开机补拉缺口）
        mkdir(kEmojiDir, 0777);  // 已存在时返回 EEXIST，忽略
        int downloaded = 0;
        std::vector<StickerMeta> verified;
        for (const auto& s : chk.stickers) {
            if (LocalFileMatches(s)) {
                verified.push_back(s);
                continue;
            }
            if (DownloadSticker(s)) {
                verified.push_back(s);
                downloaded++;
            }
        }
        if (WriteLocalManifest(chk.version, verified)) {
            ESP_LOGI(TAG, "emoji sync done: ver %d, %d downloaded, %d/%d ready", chk.version,
                     downloaded, (int)verified.size(), (int)chk.stickers.size());
            if (downloaded > 0) {
                // 新贴纸落盘：惰性失效 PSRAM 缓存（下次主任务取图时清理）并通知
                // 显示层按当前阶段重解析中心图（经 Application::Schedule 投递主任务）
                s_cache_stale.store(true);
                if (cb && *cb) {
                    Application::GetInstance().Schedule([cb]() { (*cb)(); });
                }
            }
        }
    } while (false);
    ESP_LOGD(TAG, "emoji sync task exit (HWM %u)", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    vTaskDelete(nullptr);
}

}  // namespace

bool GetDecodedSticker(const char* key, const LvglImage** out_image) {
    if (key == nullptr || *key == '\0' || out_image == nullptr)
        return false;
    // 惰性缓存失效（见 s_cache_stale 注释）
    if (s_cache_stale.exchange(false)) {
        uint32_t newest = 0;
        for (const auto& e : s_cache) {
            newest = std::max(newest, e.last_use);
        }
        for (auto it = s_cache.begin(); it != s_cache.end();) {
            if (it->last_use == newest) {
                ++it;
            } else {
                it = s_cache.erase(it);
            }
        }
    }
    // 命中缓存直接返回（PSRAM 常驻，零读卡）
    for (auto& e : s_cache) {
        if (e.key == key) {
            e.last_use = ++s_cache_tick;
            *out_image = e.img.get();
            return true;
        }
    }
    // 未命中：读 TF 卡 PNG（懒挂载）→ PSRAM 常驻
    auto* epd = dynamic_cast<CustomEpdDisplay*>(Board::GetInstance().GetDisplay());
    if (epd == nullptr || !epd->MountSdCard()) {
        ESP_LOGD(TAG, "sticker %s: SD unavailable", key);
        return false;
    }
    const std::string path = StickerPath(key);
    struct stat st;
    if (stat(path.c_str(), &st) != 0 || st.st_size <= 0 || (size_t)st.st_size > kMaxStickerBytes) {
        ESP_LOGD(TAG, "sticker %s: file missing/invalid", key);
        return false;
    }
    const size_t want = (size_t)st.st_size;
    uint8_t* buf = static_cast<uint8_t*>(heap_caps_malloc(want, MALLOC_CAP_SPIRAM));
    if (buf == nullptr) {
        ESP_LOGD(TAG, "sticker %s: alloc %u bytes PSRAM failed", key, (unsigned)want);
        return false;
    }
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) {
        ESP_LOGD(TAG, "open %s failed (errno=%d)", path.c_str(), errno);
        heap_caps_free(buf);
        return false;
    }
    const size_t got = fread(buf, 1, want, f);
    fclose(f);
    if (got != want) {
        ESP_LOGD(TAG, "sticker %s: short read %u/%u", key, (unsigned)got, (unsigned)want);
        heap_caps_free(buf);
        return false;
    }
    // LVGL 解码管线包装（与 ShowBootLogo 对内置 emoji 的处理一致）：RGBA 由
    // LVGL 渲染时解码；失败释放缓冲回退内置图
    std::unique_ptr<LvglAllocatedImage> img;
    try {
        img = std::make_unique<LvglAllocatedImage>(buf, want);
    } catch (...) {
        ESP_LOGD(TAG, "sticker %s: decode failed (%u bytes)", key, (unsigned)want);
        heap_caps_free(buf);
        return false;
    }
    // 超限淘汰 LRU（淘汰条目必然不是刚插入的最新刻度——正在显示的贴纸即最近
    // 取用条目，绝不释放其缓冲，防 lv_img src 悬空）
    CacheEntry entry;
    entry.key = key;
    entry.img = std::move(img);
    entry.last_use = ++s_cache_tick;
    s_cache.push_back(std::move(entry));
    while (s_cache.size() > kMaxCachedStickers) {
        auto oldest = s_cache.begin();
        for (auto it = s_cache.begin(); it != s_cache.end(); ++it) {
            if (it->last_use < oldest->last_use) {
                oldest = it;
            }
        }
        ESP_LOGD(TAG, "sticker cache evict %s", oldest->key.c_str());
        s_cache.erase(oldest);
    }
    ESP_LOGD(TAG, "sticker %s cached (%u bytes, %u resident)", key, (unsigned)want,
             (unsigned)s_cache.size());
    *out_image = s_cache.back().img.get();
    return true;
}

void StartEmojiSync(const std::function<void()>& on_updated) {
    static std::atomic<bool> s_started{false};
    if (s_started.exchange(true))
        return;
    auto* cb = new std::function<void()>(on_updated);
    if (xTaskCreatePinnedToCore(EmojiSyncTaskEntry, "dphk_emoji", 8192, cb, 1, nullptr, 1) !=
        pdPASS) {
        ESP_LOGE(TAG, "create emoji sync task failed");
        delete cb;
        s_started.store(false);
    }
}

}  // namespace emoji_sync
