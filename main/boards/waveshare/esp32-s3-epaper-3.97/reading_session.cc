#include "reading_session.h"
#include <esp_log.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sys/time.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <mutex>
#include <vector>
#include <cJSON.h>
#include "dolphink_sync.h"

#define TAG "ReadSession"

namespace dolphink {
namespace reading_session {

namespace {

constexpr const char* kQueuePath = "/sdcard/reading_sessions.jsonl";
constexpr size_t kQueueMax = 200;                    // 队列上限（满丢最旧，§3.4）
constexpr size_t kBatchMax = 100;                    // 服务端单批上限（§4.3.1）
constexpr long long kIdleCloseMs = 5LL * 60 * 1000;  // 无翻页 5 分钟结束段
constexpr long long kHardCutMs = 30LL * 60 * 1000;   // 持续活跃 30 分钟硬切
constexpr long long kMinEpochMs = 1767196800000LL;   // 2026-01-01：此前视为时钟未同步
// 设备系统时钟存"北京墙钟"（真 UTC+8h：ota.cc serverTime+offset 同款，板级 SNTP
// 校时亦 +8h 落钟，见板级 StandbyCalibrate）。内部计时/切段/队列落盘全部用墙钟
// 自洽，仅对外上报契约（epoch 毫秒=真 UTC）在上报出口减去该偏移转换。
// ※ 若全局时钟约定变更（改存真 UTC），此处必须同步调整。
constexpr long long kWallClockOffsetMs = 8LL * 3600 * 1000;

long long NowMs() {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

// 标准 uuid v4（36 字符）：esp_random 随机数 + 版本/变体位
std::string GenUuidV4() {
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    b[6] = (b[6] & 0x0F) | 0x40;  // version 4
    b[8] = (b[8] & 0x3F) | 0x80;  // RFC 4122 variant
    char buf[37];
    snprintf(buf, sizeof(buf),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1],
             b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14],
             b[15]);
    return buf;
}

// 从路径推导书名：取基名并去掉最后一个扩展名，再剥离文件名约定里的 id 段
// （云端书 "<id>_<书名>.md"、微信读书移交 "<书名>-<id>.epub"；云端书平时有
// manifest 书名不走此路径）
std::string DeriveTitleFromPath(const std::string& path) {
    size_t slash = path.find_last_of("/\\");
    std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0)
        name.resize(dot);
    // 尾部 "-<纯数字>"：微信读书移交文件名
    size_t dash = name.find_last_of('-');
    if (dash != std::string::npos && dash > 0 && name.size() > dash + 1) {
        bool digits = true;
        for (size_t i = dash + 1; i < name.size(); i++) {
            if (!isdigit((unsigned char)name[i])) {
                digits = false;
                break;
            }
        }
        if (digits)
            name.resize(dash);
    }
    // 头部 "<纯数字>_"：云端书落盘文件名
    size_t under = name.find('_');
    if (under != std::string::npos && under > 0) {
        bool digits = true;
        for (size_t i = 0; i < under; i++) {
            if (!isdigit((unsigned char)name[i])) {
                digits = false;
                break;
            }
        }
        if (digits)
            name = name.substr(under + 1);
    }
    return name;
}

// 最小 JSON 字符串转义（书名含引号/控制字符时保真）
std::string JsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 16);
    for (char c : in) {
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if ((unsigned char)c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)c);
                    out += buf;
                } else {
                    out += c;
                }
                break;
        }
    }
    return out;
}

std::string SerializeSegment(const ReadingSessionSegment& s) {
    std::string line = "{\"uuid\":\"" + s.uuid + "\"";
    if (s.book_id > 0)
        line += ",\"bookId\":" + std::to_string(s.book_id);
    if (!s.book_title.empty())
        line += ",\"bookTitle\":\"" + JsonEscape(s.book_title) + "\"";
    line += ",\"startedAt\":" + std::to_string(s.started_at_ms);
    line += ",\"endedAt\":" + std::to_string(s.ended_at_ms);
    line += ",\"activeSec\":" + std::to_string(s.active_sec);
    line += std::string(",\"finished\":") + (s.finished ? "true" : "false");
    line += "}";
    return line;
}

// 解析一行 JSONL；坏行静默丢弃（手写文件可能被截断）
bool ParseSegmentLine(const std::string& line, ReadingSessionSegment& out) {
    cJSON* root = cJSON_ParseWithLength(line.c_str(), line.size());
    if (root == nullptr)
        return false;
    bool ok = false;
    do {
        cJSON* v = cJSON_GetObjectItem(root, "uuid");
        if (!cJSON_IsString(v) || v->valuestring == nullptr)
            break;
        out.uuid = v->valuestring;
        v = cJSON_GetObjectItem(root, "bookId");
        if (cJSON_IsNumber(v))
            out.book_id = (long)v->valuedouble;
        v = cJSON_GetObjectItem(root, "bookTitle");
        if (cJSON_IsString(v) && v->valuestring != nullptr)
            out.book_title = v->valuestring;
        v = cJSON_GetObjectItem(root, "startedAt");
        if (!cJSON_IsNumber(v))
            break;
        out.started_at_ms = (long long)v->valuedouble;
        v = cJSON_GetObjectItem(root, "endedAt");
        if (!cJSON_IsNumber(v))
            break;
        out.ended_at_ms = (long long)v->valuedouble;
        v = cJSON_GetObjectItem(root, "activeSec");
        out.active_sec = cJSON_IsNumber(v) ? (int)v->valuedouble : 0;
        v = cJSON_GetObjectItem(root, "finished");
        out.finished = cJSON_IsBool(v) && cJSON_IsTrue(v);
        ok = !out.uuid.empty();
    } while (false);
    cJSON_Delete(root);
    return ok;
}

// 读 TF 卡队列文件（仅 flush 任务访问文件，无锁）
std::vector<ReadingSessionSegment> LoadQueueFile() {
    std::vector<ReadingSessionSegment> out;
    FILE* f = fopen(kQueuePath, "rb");
    if (f == nullptr)
        return out;
    std::string buf(1024, '\0');
    std::string line;
    while (true) {
        size_t n = fread(buf.data(), 1, buf.size(), f);
        if (n == 0)
            break;
        for (size_t i = 0; i < n; i++) {
            char c = buf[i];
            if (c == '\n' || c == '\r') {
                if (!line.empty()) {
                    ReadingSessionSegment s;
                    if (ParseSegmentLine(line, s))
                        out.push_back(std::move(s));
                    line.clear();
                }
            } else {
                line.push_back(c);
            }
        }
    }
    if (!line.empty()) {
        ReadingSessionSegment s;
        if (ParseSegmentLine(line, s))
            out.push_back(std::move(s));
    }
    fclose(f);
    return out;
}

// 整体重写队列文件（.tmp + rename 原子替换，与 manifest 同口径）；
// 超上限时丢最旧。失败返回 false（调用方保留 RAM pending）
bool SaveQueueFile(std::vector<ReadingSessionSegment> queue) {
    if (queue.size() > kQueueMax) {
        queue.erase(queue.begin(), queue.end() - kQueueMax);
    }
    const std::string tmp = std::string(kQueuePath) + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (f == nullptr)
        return false;
    for (const auto& s : queue) {
        std::string line = SerializeSegment(s);
        line.push_back('\n');
        if (fwrite(line.data(), 1, line.size(), f) != line.size()) {
            fclose(f);
            unlink(tmp.c_str());
            return false;
        }
    }
    fclose(f);
    remove(kQueuePath);  // FatFs rename 不覆盖已存在目标：先删后改名（与 SaveManifest 同口径）
    if (rename(tmp.c_str(), kQueuePath) != 0) {
        unlink(tmp.c_str());
        return false;
    }
    return true;
}

// ---- 会话状态（互斥保护；PageTurn/Begin 在持显示锁的主任务调用，临界区极短）----
std::mutex s_mutex;
struct ActiveSession {
    bool active = false;
    std::string key;  // book_path 去重键
    std::string uuid;
    long book_id = 0;
    std::string title;
    long long start_ms = 0;
    long long last_turn_ms = 0;
    bool turned = false;  // 本段是否已有翻页（首翻页为计时起点）
    bool finished = false;
};
ActiveSession s_active;
std::vector<ReadingSessionSegment> s_pending;  // 已结束、尚未落盘的会话段

// 结束当前段并入 pending（需持锁）。ended_ms 为段止时刻（翻页锚点时刻，
// 非检测时刻：静默 5 分钟不应计成阅读时长）
void CloseActiveLocked(long long ended_ms) {
    ReadingSessionSegment s;
    s.uuid = s_active.uuid;
    s.book_id = s_active.book_id;
    s.book_title = s_active.title;
    s.started_at_ms = s_active.start_ms;
    s.ended_at_ms = ended_ms > s_active.start_ms ? ended_ms : s_active.start_ms;
    s.active_sec = (int)((s.ended_at_ms - s.started_at_ms) / 1000);
    s.finished = s_active.finished && s_active.book_id > 0;
    s_pending.push_back(std::move(s));
    s_active.active = false;
}

// 结束当前段并开启同书新段（30 分钟硬切续段，需持锁）
void RotateActiveLocked(long long now) {
    std::string key = s_active.key;
    long book_id = s_active.book_id;
    std::string title = s_active.title;
    CloseActiveLocked(s_active.last_turn_ms);
    s_active.active = true;
    s_active.key = std::move(key);
    s_active.uuid = GenUuidV4();
    s_active.book_id = book_id;
    s_active.title = std::move(title);
    s_active.start_ms = now;
    s_active.last_turn_ms = now;
    s_active.turned = true;
    s_active.finished = false;
}

// ---- 无翻页检测（esp_timer 周期任务，回调只做状态判定与任务触发）----
void InactivityTimerCb(void* arg) {
    long long now = NowMs();
    bool closed = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_active.active && now - s_active.last_turn_ms > kIdleCloseMs) {
            CloseActiveLocked(s_active.last_turn_ms);
            closed = true;
        }
    }
    if (closed)
        Flush();
}

void EnsureTimer() {
    static esp_timer_handle_t s_timer = nullptr;
    if (s_timer != nullptr)
        return;
    esp_timer_create_args_t args = {};
    args.callback = InactivityTimerCb;
    args.name = "rd_sess";
    if (esp_timer_create(&args, &s_timer) == ESP_OK) {
        esp_timer_start_periodic(s_timer, 15 * 1000000ULL);
    } else {
        s_timer = nullptr;
        ESP_LOGE(TAG, "create inactivity timer failed");
    }
}

// ---- 批量上报（一次性后台任务，仿待办状态队列 flush 模式）----
std::atomic<bool> s_flush_running{false};

// 解析 sync 响应：accepted/duplicated/rejected 的 uuid 全部出队
bool ParseSyncResponse(const std::string& body, std::vector<std::string>& done_uuids) {
    cJSON* root = cJSON_ParseWithLength(body.c_str(), body.size());
    if (root == nullptr)
        return false;
    auto collect = [&done_uuids](cJSON* arr) {
        if (!cJSON_IsArray(arr))
            return;
        cJSON* it = nullptr;
        cJSON_ArrayForEach (it, arr) {
            if (cJSON_IsString(it) && it->valuestring != nullptr)
                done_uuids.push_back(it->valuestring);
        }
    };
    collect(cJSON_GetObjectItem(root, "accepted"));
    collect(cJSON_GetObjectItem(root, "duplicated"));
    cJSON* rejected = cJSON_GetObjectItem(root, "rejected");
    if (cJSON_IsArray(rejected)) {
        cJSON* it = nullptr;
        cJSON_ArrayForEach (it, rejected) {
            cJSON* u = cJSON_GetObjectItem(it, "uuid");
            if (cJSON_IsString(u) && u->valuestring != nullptr)
                done_uuids.push_back(u->valuestring);
        }
    }
    cJSON_Delete(root);
    return true;
}

void FlushTaskEntry(void* arg) {
    do {
        // 1. 把 RAM pending 会话段落盘（失败则塞回 pending，等下次触发）
        std::vector<ReadingSessionSegment> pending;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            pending = std::move(s_pending);
            s_pending.clear();
        }
        if (!pending.empty()) {
            std::vector<ReadingSessionSegment> all = LoadQueueFile();
            all.insert(all.end(), pending.begin(), pending.end());
            if (!SaveQueueFile(std::move(all))) {
                ESP_LOGW(TAG, "persist reading queue failed (%u segments)",
                         (unsigned)pending.size());
                std::lock_guard<std::mutex> lock(s_mutex);
                s_pending.insert(s_pending.begin(), pending.begin(), pending.end());
                break;
            }
        }

        // 2. 批量上报：响应 accepted/duplicated/rejected 的条目删除，
        //    网络类失败保留队列等下次触发（§4.3.1）
        while (NetworkReady()) {
            std::vector<ReadingSessionSegment> all = LoadQueueFile();
            if (all.empty())
                break;
            size_t n = std::min(all.size(), kBatchMax);

            std::string body = "{\"sessions\":[";
            for (size_t i = 0; i < n; i++) {
                if (i > 0)
                    body += ",";
                // 上报契约时间为真 UTC epoch 毫秒；设备墙钟（UTC+8）转真 UTC
                ReadingSessionSegment seg = all[i];
                seg.started_at_ms -= kWallClockOffsetMs;
                seg.ended_at_ms -= kWallClockOffsetMs;
                body += SerializeSegment(seg);
            }
            body += "]}";

            std::string resp;
            HttpResult r = PostReadingSync(body, resp);
            if (r != HttpResult::Ok) {
                ESP_LOGW(TAG, "reading sync failed: %d (keep %u)", (int)r, (unsigned)all.size());
                break;
            }
            std::vector<std::string> done_uuids;
            if (!ParseSyncResponse(resp, done_uuids)) {
                ESP_LOGW(TAG, "reading sync bad response (keep %u)", (unsigned)all.size());
                break;
            }
            std::vector<ReadingSessionSegment> remain;
            for (auto& s : all) {
                bool confirmed =
                    std::find(done_uuids.begin(), done_uuids.end(), s.uuid) != done_uuids.end();
                if (!confirmed)
                    remain.push_back(std::move(s));
            }
            if (remain.size() == all.size())
                break;  // 服务端未确认任何条目：防死循环
            ESP_LOGI(TAG, "reading sync: %u confirmed, %u remain",
                     (unsigned)(all.size() - remain.size()), (unsigned)remain.size());
            if (!SaveQueueFile(std::move(remain)))
                break;
        }
    } while (false);
    ESP_LOGD(TAG, "reading sync stack HWM: %u", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    s_flush_running.store(false);
    vTaskDelete(nullptr);
}

}  // namespace

void Begin(const std::string& book_path, const std::string& title, long book_id) {
    if (NowMs() < kMinEpochMs)
        return;  // 时钟未同步：时间戳无意义，本次开机不计
    EnsureTimer();
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_active.active) {
        if (s_active.key == book_path)
            return;                                // 同书重开/字号重排：延续会话
        CloseActiveLocked(s_active.last_turn_ms);  // 防御：换书未先退出
    }
    s_active.active = true;
    s_active.key = book_path;
    s_active.uuid = GenUuidV4();
    s_active.book_id = book_id;
    s_active.title = title.empty() ? DeriveTitleFromPath(book_path) : title;
    s_active.start_ms = 0;
    s_active.last_turn_ms = 0;
    s_active.turned = false;
    s_active.finished = false;
}

void PageTurn() {
    long long now = NowMs();
    if (now < kMinEpochMs)
        return;
    std::lock_guard<std::mutex> lock(s_mutex);
    if (!s_active.active)
        return;
    if (!s_active.turned) {
        // 首次翻页为段起点：打开书停留不算阅读时长
        s_active.turned = true;
        s_active.start_ms = now;
        s_active.last_turn_ms = now;
        return;
    }
    if (now - s_active.start_ms >= kHardCutMs) {
        RotateActiveLocked(now);
        return;
    }
    s_active.last_turn_ms = now;
}

void MarkFinished() {
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_active.active)
        s_active.finished = true;
}

void End() {
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_active.active)
            CloseActiveLocked(s_active.last_turn_ms);
    }
    Flush();
}

void Flush() {
    bool expected = false;
    if (!s_flush_running.compare_exchange_strong(expected, true))
        return;
    if (xTaskCreatePinnedToCore(FlushTaskEntry, "dphk_rdsy", 8192, nullptr, 2, nullptr, 1) !=
        pdPASS) {
        s_flush_running.store(false);
        ESP_LOGE(TAG, "create reading sync task failed");
    }
}

}  // namespace reading_session
}  // namespace dolphink
