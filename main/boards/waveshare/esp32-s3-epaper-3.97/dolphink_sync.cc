#include "dolphink_sync.h"
#include <esp_log.h>
#include <esp_netif.h>
#include <cJSON.h>
#include <dirent.h>
#include <sys/stat.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <utility>
#include "application.h"
#include "board.h"
#include "esp_rom_crc.h"
#include "settings.h"
#include "system_info.h"
#include "tilt_page_turn.h"

#define TAG "Dolphink"

namespace dolphink {

const char kBookDir[] = "/sdcard/云端书籍";
const char kManifestPath[] = "/sdcard/云端书籍/manifest.dat";
const char kFanqieDir[] = "/sdcard/番茄书籍";

const char* kApiBase = "https://www.dolphink.fun/dolphink/api/device";

// 同步任务事件位
static constexpr uint32_t kBitStop = 1 << 0;
static constexpr uint32_t kBitEntry = 1 << 1;
static constexpr uint32_t kBitUpload = 1 << 2;
static constexpr uint32_t kBitsAny = kBitStop | kBitEntry | kBitUpload;

// ============================================================================
// 本地绑定态（NVS "dolphink"/"bound"）
// ============================================================================

bool LoadBoundFlag() {
    Settings settings("dolphink", false);
    return settings.GetBool("bound", false);
}

void SaveBoundFlag(bool bound) {
    // 未变化不写 NVS：flash 擦写会长时间挂起调度，恰好叠在 HTTP 连接断开
    // 窗口上时，接收任务在断开回调里抢锁自旋会触发中断看门狗（复现过两次）。
    // 同时减少 NVS 磨损（DoBindingCheck 每个同步周期都会走到这里）
    static std::atomic<bool> s_valid{false};
    static std::atomic<bool> s_cached{false};
    if (s_valid.load() && s_cached.load() == bound) {
        return;
    }
    Settings settings("dolphink", true);
    settings.SetBool("bound", bound);
    s_cached.store(bound);
    s_valid.store(true);
    ESP_LOGI(TAG, "bound flag -> %d", (int)bound);
}

std::string GetDeviceMac() {
    // SystemInfo 返回小写冒号格式，统一转大写（服务端也会归一化，仅求展示一致）
    std::string mac = SystemInfo::GetMacAddress();
    for (auto& c : mac)
        c = toupper((unsigned char)c);
    return mac;
}

// ============================================================================
// manifest 读写（JSON，.tmp+rename 原子替换）
// 结构：{"v":1,"books":[{"id":1,"file":"1_xxx.md","updatedAt":"...","progress":0.42,"dirty":true}]}
// 线程模型：s_manifest_mutex 串行化"读-改-写"事务（同步任务与主任务都会调用）。
// ============================================================================

static std::mutex s_manifest_mutex;

// manifest 记录所属目录：番茄书独立目录（source='fanqie'），其余在主目录
static const char* BookDirFor(const LocalBook& b) {
    return b.source == "fanqie" ? kFanqieDir : kBookDir;
}

static std::vector<LocalBook> LoadManifestLocked() {
    std::vector<LocalBook> books;
    FILE* f = fopen(kManifestPath, "rb");
    if (f == nullptr)
        return books;
    std::string body;
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
        body.append(buf, n);
    fclose(f);

    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr) {
        ESP_LOGW(TAG, "manifest parse failed (size=%d)", (int)body.size());
        return books;
    }
    cJSON* arr = cJSON_GetObjectItem(root, "books");
    if (cJSON_IsArray(arr)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach (item, arr) {
            LocalBook b;
            cJSON* v = cJSON_GetObjectItem(item, "id");
            if (cJSON_IsNumber(v))
                b.id = (long)v->valuedouble;
            v = cJSON_GetObjectItem(item, "title");
            if (cJSON_IsString(v) && v->valuestring != nullptr)
                b.title = v->valuestring;
            v = cJSON_GetObjectItem(item, "file");
            if (cJSON_IsString(v) && v->valuestring != nullptr)
                b.file = v->valuestring;
            v = cJSON_GetObjectItem(item, "updatedAt");
            if (cJSON_IsString(v) && v->valuestring != nullptr)
                b.updatedAt = v->valuestring;
            v = cJSON_GetObjectItem(item, "progress");
            if (cJSON_IsNumber(v))
                b.progress = (float)v->valuedouble;
            v = cJSON_GetObjectItem(item, "lastRead");
            if (cJSON_IsNumber(v))
                b.lastRead = (long)v->valuedouble;
            v = cJSON_GetObjectItem(item, "dirty");
            b.dirty = cJSON_IsBool(v) && cJSON_IsTrue(v);
            v = cJSON_GetObjectItem(item, "source");
            if (cJSON_IsString(v) && v->valuestring != nullptr)
                b.source = v->valuestring;
            if (b.id > 0 && !b.file.empty())
                books.push_back(std::move(b));
        }
    }
    cJSON_Delete(root);
    return books;
}

static bool SaveManifestLocked(const std::vector<LocalBook>& books) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "v", 1);
    cJSON* arr = cJSON_AddArrayToObject(root, "books");
    for (const auto& b : books) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", (double)b.id);
        cJSON_AddStringToObject(item, "title", b.title.c_str());
        cJSON_AddStringToObject(item, "file", b.file.c_str());
        cJSON_AddStringToObject(item, "updatedAt", b.updatedAt.c_str());
        cJSON_AddNumberToObject(item, "progress", b.progress);
        cJSON_AddNumberToObject(item, "lastRead", (double)b.lastRead);
        if (b.dirty)
            cJSON_AddTrueToObject(item, "dirty");
        if (!b.source.empty())
            cJSON_AddStringToObject(item, "source", b.source.c_str());
        cJSON_AddItemToArray(arr, item);
    }
    char* text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (text == nullptr)
        return false;

    std::string tmp = std::string(kManifestPath) + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (f == nullptr) {
        cJSON_free(text);
        ESP_LOGE(TAG, "SaveManifest: open %s failed (errno=%d)", tmp.c_str(), errno);
        return false;
    }
    size_t len = strlen(text);
    size_t written = fwrite(text, 1, len, f);
    bool io_err = ferror(f) != 0;
    fclose(f);
    cJSON_free(text);
    if (written != len || io_err) {
        ESP_LOGE(TAG, "SaveManifest: write failed %u/%u (errno=%d)", (unsigned)written,
                 (unsigned)len, errno);
        remove(tmp.c_str());
        return false;
    }
    remove(kManifestPath);  // FatFs rename 不覆盖已存在目标：先删后改名
    if (rename(tmp.c_str(), kManifestPath) != 0) {
        ESP_LOGE(TAG, "SaveManifest: rename failed");
        remove(tmp.c_str());
        return false;
    }
    return true;
}

std::vector<LocalBook> LoadManifest() {
    std::lock_guard<std::mutex> lock(s_manifest_mutex);
    return LoadManifestLocked();
}

bool FindBookByPath(const std::string& fullPath, LocalBook& out) {
    std::lock_guard<std::mutex> lock(s_manifest_mutex);
    std::vector<LocalBook> books = LoadManifestLocked();
    for (const auto& b : books) {
        if (fullPath == std::string(BookDirFor(b)) + "/" + b.file) {
            out = b;
            return true;
        }
    }
    return false;
}

void MarkLocalProgress(const std::string& fullPath, float fraction) {
    if (fraction < 0.0f)
        fraction = 0.0f;
    if (fraction > 1.0f)
        fraction = 1.0f;
    std::lock_guard<std::mutex> lock(s_manifest_mutex);
    std::vector<LocalBook> books = LoadManifestLocked();
    bool changed = false;
    for (auto& b : books) {
        if (fullPath == std::string(BookDirFor(b)) + "/" + b.file) {
            if (fraction > b.progress + 0.0005f) {
                b.progress = fraction;
                b.dirty = true;
                changed = true;
                ESP_LOGI(TAG, "progress watermark: id=%ld -> %.3f (dirty)", b.id, fraction);
            }
            // 最近阅读时间：每次保存进度都刷新（同页重读也算"在读"），
            // 落盘节流：距上次落盘不足 60s 不额外写 flash；SNTP 未同步时
            // time() 是开机相对时间（1970 附近），不能落盘污染真实时间戳
            long now = (long)time(nullptr);
            if (now > 1577836800 && now > b.lastRead + 60) {
                b.lastRead = now;
                changed = true;
            }
            break;
        }
    }
    if (changed) {
        SaveManifestLocked(books);
        Sync::GetInstance().RequestUpload();  // Sync 任务在跑：立即后台上传
        StartProgressFlush();  // Sync 任务未跑（如仅番茄 App 阅读场景）：等待联网补传
    }
}

// ============================================================================
// 书架快照（书架只展示云端书籍；同步任务写入，UI 主任务读取）
// ============================================================================

static std::mutex s_shelf_mutex;
static std::vector<ShelfItem> s_shelf;
static std::atomic<bool> s_synced_once{false};  // 已成功拉取过一次云端书单

// 从文件名 `<id>_<书名>.md` 反推书名（旧 manifest 缺 title 时兜底）
static std::string DeriveTitleFromFile(const std::string& file) {
    std::string name = file;
    size_t dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0)
        name = name.substr(0, dot);
    size_t us = name.find('_');
    if (us != std::string::npos && us > 0 && us + 1 < name.size()) {
        bool digits = true;
        for (size_t i = 0; i < us; i++) {
            if (!isdigit((unsigned char)name[i])) {
                digits = false;
                break;
            }
        }
        if (digits)
            name = name.substr(us + 1);
    }
    return name;
}

static void PublishShelf(std::vector<ShelfItem>&& items) {
    std::lock_guard<std::mutex> lock(s_shelf_mutex);
    s_shelf = std::move(items);
}

// 更新某条书架状态；返回是否有变化（用于节流 UI 重绘）
static bool UpdateShelfItemState(long id, BookState state, int percent) {
    std::lock_guard<std::mutex> lock(s_shelf_mutex);
    for (auto& it : s_shelf) {
        if (it.id == id) {
            if (it.state == state && it.percent == percent)
                return false;
            it.state = state;
            it.percent = percent;
            return true;
        }
    }
    return false;
}

std::vector<ShelfItem> SnapshotShelf() {
    std::lock_guard<std::mutex> lock(s_shelf_mutex);
    return s_shelf;
}

// 书架稳定排序：最近阅读在前，未读/未下载垫底按 id 升序。书架顺序一律在
// 设备端确定，不依赖服务端书单返回顺序——否则后台同步整表替换 s_shelf 时
// （含用户正浏览书架期间），顺序随服务端波动导致书架条目异常跳动
// pending_first=true：未就绪的书（待下载/下载中）排最前，组内仍按原规则。
// 用于进电子书首次发布书架——刚添加的书立即出现在书架顶部；下载完成后由
// RefreshLocalShelf 按原规则（最近阅读优先）恢复常规排序
static void SortShelfItems(std::vector<ShelfItem>& items, bool pending_first = false) {
    std::sort(items.begin(), items.end(), [pending_first](const ShelfItem& a, const ShelfItem& b) {
        if (pending_first && (a.state != BookState::kReady) != (b.state != BookState::kReady)) {
            return (a.state != BookState::kReady) > (b.state != BookState::kReady);
        }
        if (a.lastRead != b.lastRead)
            return a.lastRead > b.lastRead;
        return a.id < b.id;
    });
}

// 判断云端书文件是否已在 SD 卡上（文件完整落盘后才会由 .part 改名而来，
// 因此"在盘上"即可视为下载完成——manifest 仅作进度/版本缓存，丢失可自愈）
static bool BookFileExists(const std::string& file) {
    if (file.empty())
        return false;
    struct stat st;
    std::string p = std::string(kBookDir) + "/" + file;
    return stat(p.c_str(), &st) == 0 && !S_ISDIR(st.st_mode);
}

// 扫描云端书籍目录，返回盘上已有的 <id, 文件名>（文件名格式 `<id>_<书名>.md`）
static std::vector<std::pair<long, std::string>> ScanBookFiles() {
    std::vector<std::pair<long, std::string>> out;
    DIR* dir = opendir(kBookDir);
    if (dir == nullptr) {
        ESP_LOGW(TAG, "scan %s failed (errno=%d)", kBookDir, errno);
        return out;
    }
    struct dirent* e;
    while ((e = readdir(dir)) != nullptr) {
        std::string name(e->d_name);
        if (name.length() < 4)
            continue;
        if (name.compare(name.length() - 3, 3, ".md") != 0)
            continue;  // 排除 .part/.dat 等
        size_t us = name.find('_');
        if (us == std::string::npos || us == 0)
            continue;
        // 手动解析前缀 id（ESP-IDF 默认禁用 C++ 异常，禁用 std::stol）
        long id = 0;
        bool digits_ok = true;
        for (size_t i = 0; i < us; i++) {
            char c = name[i];
            if (c < '0' || c > '9') {
                digits_ok = false;
                break;
            }
            id = id * 10 + (c - '0');
        }
        if (!digits_ok || id <= 0)
            continue;
        out.emplace_back(id, name);
    }
    closedir(dir);
    return out;
}

void RefreshLocalShelf() {
    // manifest ∪ 目录扫描：即使 manifest 持久化失败，盘上有文件的书也照常展示
    std::vector<LocalBook> manifest = LoadManifest();
    std::vector<ShelfItem> items;
    for (const auto& b : manifest) {
        if (b.source == "fanqie")
            continue;  // 番茄书只在番茄 App 内展示（§11.1）
        if (!BookFileExists(b.file))
            continue;  // manifest 有记录但文件丢失：不展示
        ShelfItem it;
        it.id = b.id;
        it.title = b.title.empty() ? DeriveTitleFromFile(b.file) : b.title;
        it.file = b.file;
        it.state = BookState::kReady;
        it.lastRead = b.lastRead;
        items.push_back(std::move(it));
    }
    for (const auto& [id, file] : ScanBookFiles()) {
        bool known = false;
        for (const auto& it : items) {
            if (it.id == id || it.file == file) {
                known = true;
                break;
            }
        }
        if (known)
            continue;
        ShelfItem it;
        it.id = id;
        it.title = DeriveTitleFromFile(file);
        it.file = file;
        it.state = BookState::kReady;
        items.push_back(std::move(it));
    }
    SortShelfItems(items);
    PublishShelf(std::move(items));
}

bool HasSyncedOnce() { return s_synced_once.load(); }

// ============================================================================
// 联网判定
// ============================================================================

bool NetworkReady() {
    esp_netif_t* netif = esp_netif_get_default_netif();
    if (netif == nullptr)
        return false;
    esp_netif_ip_info_t info = {};
    return esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0;
}

// ============================================================================
// HTTP 设备端接口
// ============================================================================

// 统一请求模板：携带 MAC 鉴权头；status 出参分类响应码。
// log_info=false 降为 DEBUG 级日志：语音跳转轮询 1s 一次，INFO 级会刷屏
static HttpResult DoRequest(const char* method, const std::string& url,
                            const std::function<void(Http*)>& setup, int timeout_ms, int& status,
                            std::string* body_out, bool log_info = true) {
    status = -1;
    if (!NetworkReady())
        return HttpResult::NetworkError;
    // 全进程共享一个长生命周期 HttpClient 并以 keep-alive 复用连接。组件里
    // EspTcp 接收任务与 HttpClient 生命周期存在销毁竞态：连接断开回调可能在
    // 对象析构后触发（锁已销毁 → xQueueSemaphoreTake assert / INT WDT，已
    // 复现两起）。高频接口不再反复建毁 HttpClient 即可绕开该窗口，同时省掉
    // 每请求的 TCP 建连开销。互斥串行化所有 DoRequest 流量。
    // 屏保下载（独立长下载）与书内容流式下载仍用各自独立的 HttpClient。
    static std::mutex s_http_mutex;
    static std::unique_ptr<Http> s_http;
    std::lock_guard<std::mutex> lock(s_http_mutex);
    if (s_http == nullptr) {
        s_http.reset(Board::GetInstance().GetNetwork()->CreateHttp(0).release());
        s_http->SetKeepAlive(true);
    }
    Http* http = s_http.get();
    http->SetTimeout(timeout_ms);
    http->SetHeader("Authorization", "Bearer " + GetDeviceMac());
    if (setup)
        setup(http);
    if (!http->Open(method, url)) {
        ESP_LOGE(TAG, "%s %s open failed", method, url.c_str());
        return HttpResult::NetworkError;
    }
    status = http->GetStatusCode();
    if (body_out != nullptr)
        *body_out = http->ReadAll();
    if (log_info) {
        ESP_LOGI(TAG, "%s %s -> %d", method, url.c_str(), status);
    } else {
        ESP_LOGD(TAG, "%s %s -> %d", method, url.c_str(), status);
    }
    if (status >= 200 && status < 300)
        return HttpResult::Ok;  // 含会议上传的 201
    if (status == 401)
        return HttpResult::Unauthorized;
    return HttpResult::ServerError;
}

HttpResult FetchBindingStatus(bool& bound) {
    bound = false;
    int status = -1;
    std::string body;
    HttpResult r =
        DoRequest("GET", std::string(kApiBase) + "/status", nullptr, 10000, status, &body);
    if (r != HttpResult::Ok)
        return r;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr)
        return HttpResult::ServerError;
    cJSON* v = cJSON_GetObjectItem(root, "bound");
    bound = cJSON_IsBool(v) && cJSON_IsTrue(v);
    cJSON_Delete(root);
    return HttpResult::Ok;
}

HttpResult FetchBookList(std::vector<BookMeta>& books) {
    books.clear();
    // 分页拉取（契约见 docs/dolphink-api 分页说明）：无参=全量为旧固件兼容；
    // 新固件带 page/page_size 循环拉。112 本全量一次解析会把 ~100KB 瞬时压力
    // 压进内部 RAM（CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=2048：cJSON 节点、
    // HTTP 接收 chunk、小字符串等 ≤2KB 分配不走 PSRAM），曾致书架同步阶段
    // OOM 重启死循环（21 分钟零下载，见服务端日志分析）。分页后单页峰值
    // 回到 ~20KB 量级。
    constexpr int kPageSize = 20;
    constexpr int kMaxPages = 100;  // 兜底上限（2000 本），正常靠短页/重复检测退出
    long prev_first_id = 0;         // 上一页首条 id：服务端忽略分页参数时每页同全量
    for (int page = 1; page <= kMaxPages; ++page) {
        char url[160];
        snprintf(url, sizeof(url), "%s/books?page=%d&page_size=%d", kApiBase, page, kPageSize);
        int status = -1;
        std::string body;
        HttpResult r = DoRequest("GET", url, nullptr, 15000, status, &body);
        if (r != HttpResult::Ok)
            return r;
        cJSON* root = cJSON_Parse(body.c_str());
        if (root == nullptr)
            return HttpResult::ServerError;
        long total = -1;  // total 可选：服务端返回时用于提前判末页
        cJSON* v = cJSON_GetObjectItem(root, "total");
        if (cJSON_IsNumber(v))
            total = (long)v->valuedouble;
        int page_count = 0;
        long first_id = 0;
        cJSON* arr = cJSON_GetObjectItem(root, "books");
        if (cJSON_IsArray(arr)) {
            cJSON* item = nullptr;
            cJSON_ArrayForEach (item, arr) {
                BookMeta b;
                cJSON* v = cJSON_GetObjectItem(item, "id");
                if (cJSON_IsNumber(v))
                    b.id = (long)v->valuedouble;
                v = cJSON_GetObjectItem(item, "title");
                if (cJSON_IsString(v) && v->valuestring != nullptr)
                    b.title = v->valuestring;
                v = cJSON_GetObjectItem(item, "updatedAt");
                if (cJSON_IsString(v) && v->valuestring != nullptr)
                    b.updatedAt = v->valuestring;
                v = cJSON_GetObjectItem(item, "progress");
                if (cJSON_IsNumber(v))
                    b.progress = (float)v->valuedouble;
                if (b.id > 0) {
                    if (page_count == 0)
                        first_id = b.id;
                    // 防御：服务端忽略分页参数时每页返回同一份全量 → 按 id 去重；
                    // 翻页间隙书单变动产生的少量重复/缺失由整表对账自愈
                    bool dup = false;
                    for (const auto& existing : books) {
                        if (existing.id == b.id) {
                            dup = true;
                            break;
                        }
                    }
                    if (!dup)
                        books.push_back(std::move(b));
                }
                page_count++;
            }
        }
        cJSON_Delete(root);
        // 退出条件：短页（< page_size）即末页；total 已取满；或发现服务端
        // 不支持分页（page>1 首条 id 与上一页相同 → 每页都是同一份全量）
        if (page_count < kPageSize)
            break;
        if (total >= 0 && (long)books.size() >= total)
            break;
        if (page > 1 && first_id != 0 && first_id == prev_first_id)
            break;
        prev_first_id = first_id;
    }
    return HttpResult::Ok;
}

HttpResult PushProgress(long id, float progress) {
    int status = -1;
    char url[128];
    snprintf(url, sizeof(url), "%s/books/%ld/progress", kApiBase, id);
    char body[64];
    snprintf(body, sizeof(body), "{\"progress\":%.4f}", (double)progress);
    return DoRequest(
        "PUT", url,
        [&body](Http* h) {
            h->SetHeader("Content-Type", "application/json");
            h->SetContent(std::string(body));
        },
        10000, status, nullptr);
}

HttpResult FetchDashboard(DashboardInfo& out) {
    int status = -1;
    std::string body;
    HttpResult r =
        DoRequest("GET", std::string(kApiBase) + "/dashboard", nullptr, 10000, status, &body);
    if (r != HttpResult::Ok)
        return r;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr)
        return HttpResult::ServerError;

    auto get_str = [](cJSON* obj, const char* key) -> const char* {
        cJSON* v = obj ? cJSON_GetObjectItem(obj, key) : nullptr;
        return (cJSON_IsString(v) && v->valuestring != nullptr) ? v->valuestring : nullptr;
    };
    auto join_array = [](cJSON* arr, int max_items) -> std::string {
        std::string out;
        if (!cJSON_IsArray(arr))
            return out;
        cJSON* it = nullptr;
        int n = 0;
        cJSON_ArrayForEach (it, arr) {
            if (!cJSON_IsString(it) || it->valuestring == nullptr || it->valuestring[0] == '\0')
                continue;
            if (n > 0)
                out += " ";
            out += it->valuestring;
            if (++n >= max_items)
                break;
        }
        return out;
    };

    if (const char* c = get_str(root, "city"))
        out.city = c;
    else
        out.city.clear();
    cJSON* weather = cJSON_GetObjectItem(root, "weather");
    if (const char* t = get_str(weather, "text"))
        out.weather = t;
    else
        out.weather.clear();
    cJSON* v = cJSON_GetObjectItem(weather, "temp");
    out.temp = cJSON_IsNumber(v) ? (int)v->valuedouble : 0;
    cJSON* h = cJSON_GetObjectItem(weather, "humidity");
    out.humidity = cJSON_IsNumber(h) ? (int)h->valuedouble : -1;
    if (out.humidity < 0 || out.humidity > 100)
        out.humidity = -1;  // 越界按缺失处理（渲染端隐藏湿度）

    // 农历行："农历八月廿八 · 丙午年"（节气不入行，保证信息区两行版式不超宽）
    out.lunar_text.clear();
    cJSON* lunar = cJSON_GetObjectItem(root, "lunar");
    if (const char* md = get_str(lunar, "monthDay")) {
        out.lunar_text = std::string("农历") + md;
        if (const char* gz = get_str(lunar, "yearGanZhi")) {
            out.lunar_text += std::string(" · ") + gz + "年";
        }
    }
    out.yi = join_array(cJSON_GetObjectItem(root, "almanac") == nullptr
                            ? nullptr
                            : cJSON_GetObjectItem(cJSON_GetObjectItem(root, "almanac"), "yi"),
                        3);
    out.ji = join_array(cJSON_GetObjectItem(root, "almanac") == nullptr
                            ? nullptr
                            : cJSON_GetObjectItem(cJSON_GetObjectItem(root, "almanac"), "ji"),
                        3);
    cJSON_Delete(root);
    return HttpResult::Ok;
}

// 屏保 dashboard 缓存（NVS，deep sleep 待机快速路径跨重启读取，§3.3）。
// 阻塞调用（NVS 写一条 string），正常运行在 dashboard 后台任务、待机路径在
// 主任务调用，频率低（联网成功/每小时校准各一次），NVS 磨损可忽略
void SaveDashboardCache(const DashboardInfo& info) {
    cJSON* root = cJSON_CreateObject();
    if (root == nullptr)
        return;
    cJSON_AddStringToObject(root, "city", info.city.c_str());
    cJSON_AddStringToObject(root, "weather", info.weather.c_str());
    cJSON_AddNumberToObject(root, "temp", info.temp);
    cJSON_AddNumberToObject(root, "humidity", info.humidity);
    cJSON_AddStringToObject(root, "lunar", info.lunar_text.c_str());
    cJSON_AddStringToObject(root, "yi", info.yi.c_str());
    cJSON_AddStringToObject(root, "ji", info.ji.c_str());
    char* body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (body == nullptr)
        return;
    {
        Settings settings("dolphink", true);
        settings.SetString("ss_dash", body);
    }
    cJSON_free(body);
}

bool LoadDashboardCache(DashboardInfo& out) {
    Settings settings("dolphink", false);
    std::string body = settings.GetString("ss_dash", "");
    if (body.empty())
        return false;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr)
        return false;
    auto get_str = [&root](const char* key) {
        cJSON* v = cJSON_GetObjectItem(root, key);
        return (cJSON_IsString(v) && v->valuestring != nullptr) ? v->valuestring : "";
    };
    auto get_int = [&root](const char* key, int def) {
        cJSON* v = cJSON_GetObjectItem(root, key);
        return cJSON_IsNumber(v) ? (int)v->valuedouble : def;
    };
    out.city = get_str("city");
    out.weather = get_str("weather");
    out.temp = get_int("temp", 0);
    out.humidity = get_int("humidity", -1);
    out.lunar_text = get_str("lunar");
    out.yi = get_str("yi");
    out.ji = get_str("ji");
    cJSON_Delete(root);
    return true;
}

// ---------------------------------------------------------------------------
// 屏保恢复上下文（自动关机跳屏保前的页面快照；board OnShutdownRequest 写入，
// OnAssetsApplied 一次性消费）
// ---------------------------------------------------------------------------

bool SaveSsResumeCtx(SsResumePage page, long long book_id, const std::string& path) {
    Settings settings("dolphink", true);
    settings.SetInt("ss_resume_pg", (int)page);
    settings.SetString("ss_resume_id", std::to_string(book_id));
    settings.SetString("ss_resume_path", path);
    return true;
}

bool LoadSsResumeCtx(SsResumePage& page, long long& book_id, std::string& path) {
    Settings settings("dolphink", false);
    int pg = settings.GetInt("ss_resume_pg", 0);
    if (pg <= (int)SsResumePage::None || pg > (int)SsResumePage::FanqieShelf)
        return false;
    page = (SsResumePage)pg;
    book_id = atoll(settings.GetString("ss_resume_id", "0").c_str());
    path = settings.GetString("ss_resume_path", "");
    // Book/Epub 页必须有路径，FanqieShelf 无需
    if ((page == SsResumePage::Book || page == SsResumePage::Epub) && path.empty())
        return false;
    return true;
}

void ClearSsResumeCtx() {
    Settings settings("dolphink", true);
    settings.EraseKey("ss_resume_pg");
    settings.EraseKey("ss_resume_id");
    settings.EraseKey("ss_resume_path");
}

// ---------------------------------------------------------------------------
// 屏保模式四阅读记录（GET /reading/stats，docs/289需求文档.md §4.3.2）
// ---------------------------------------------------------------------------

HttpResult FetchReadingStats(ReadingStats& out) {
    int status = -1;
    std::string body;
    HttpResult r =
        DoRequest("GET", std::string(kApiBase) + "/reading/stats", nullptr, 10000, status, &body);
    if (r != HttpResult::Ok)
        return r;
    cJSON* root = cJSON_ParseWithLength(body.c_str(), body.size());
    if (root == nullptr)
        return HttpResult::ServerError;

    auto get_sec = [](cJSON* obj) -> int {
        cJSON* v = obj ? cJSON_GetObjectItem(obj, "sec") : nullptr;
        int sec = cJSON_IsNumber(v) ? v->valueint : 0;
        return sec > 0 ? sec : 0;  // 负数按 0 兜底
    };

    out.today_sec = get_sec(cJSON_GetObjectItem(root, "today"));
    cJSON* streak = cJSON_GetObjectItem(root, "streak");
    cJSON* cur = streak ? cJSON_GetObjectItem(streak, "current") : nullptr;
    out.streak_current = cJSON_IsNumber(cur) && cur->valueint > 0 ? cur->valueint : 0;
    out.total_sec = get_sec(cJSON_GetObjectItem(root, "total"));

    out.recent_title.clear();
    out.recent_progress = -1.0;
    cJSON* recent = cJSON_GetObjectItem(root, "recent");
    if (cJSON_IsObject(recent)) {
        cJSON* title = cJSON_GetObjectItem(recent, "title");
        if (cJSON_IsString(title) && title->valuestring != nullptr) {
            out.recent_title = title->valuestring;
        }
        cJSON* prog = cJSON_GetObjectItem(recent, "progress");
        if (cJSON_IsNumber(prog) && prog->valuedouble >= 0.0 && prog->valuedouble <= 1.0) {
            out.recent_progress = prog->valuedouble;
        }
    }

    // ---- 模式四底图页扩展字段（2.8.10 增量，§4.3.3；缺省安全默认：
    //      老服务端不返回时渲染端显示 0/隐藏）----
    auto get_child_int = [](cJSON* obj, const char* key) -> int {
        cJSON* v = obj ? cJSON_GetObjectItem(obj, key) : nullptr;
        return cJSON_IsNumber(v) && v->valueint > 0 ? v->valueint : 0;
    };
    cJSON* total = cJSON_GetObjectItem(root, "total");
    out.total_days = get_child_int(total, "days");
    out.finished_books = get_child_int(total, "finishedBooks");
    cJSON* month = cJSON_GetObjectItem(root, "month");
    if (cJSON_IsObject(month)) {
        cJSON* msec = cJSON_GetObjectItem(month, "sec");
        if (cJSON_IsNumber(msec) && msec->valueint > 0)
            out.month_sec = msec->valueint;
        cJSON* d = cJSON_GetObjectItem(month, "deltaPct");
        if (cJSON_IsNumber(d))
            out.month_delta_pct = d->valueint;
    }
    out.today_rank = get_child_int(root, "todayRank");
    cJSON* top = cJSON_GetObjectItem(root, "todayTop");
    if (cJSON_IsObject(top)) {
        cJSON* title = cJSON_GetObjectItem(top, "title");
        if (cJSON_IsString(title) && title->valuestring != nullptr) {
            out.today_top_title = title->valuestring;
        }
        out.today_top_sec = get_child_int(top, "sec");
    }
    cJSON_Delete(root);
    return HttpResult::Ok;
}

static std::atomic<bool> s_reading_stats_started{false};

static void ReadingStatsTaskEntry(void* arg) {
    std::unique_ptr<std::function<void(const ReadingStats&)>> cb(
        static_cast<std::function<void(const ReadingStats&)>*>(arg));
    bool ok = false;
    do {
        for (int i = 0; i < 15 && !NetworkReady(); i++) {
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        if (!NetworkReady())
            break;
        ReadingStats stats;
        HttpResult r = FetchReadingStats(stats);
        if (r != HttpResult::Ok) {
            ESP_LOGW(TAG, "reading stats fetch failed: %d", (int)r);  // 未绑定 401 等静默
            break;
        }
        ReadingStats copy = stats;
        Application::GetInstance().Schedule([cb = *cb, copy]() {
            if (cb)
                cb(copy);
        });
        ok = true;
    } while (false);
    if (!ok)
        s_reading_stats_started.store(false);  // 失败允许下次触发重试
    ESP_LOGD(TAG, "reading stats stack HWM: %u", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    vTaskDelete(nullptr);
}

void StartReadingStatsFetch(const std::function<void(const ReadingStats&)>& on_done) {
    if (s_reading_stats_started.exchange(true))
        return;  // 已有任务在飞
    auto* cb = new std::function<void(const ReadingStats&)>(on_done);
    if (xTaskCreatePinnedToCore(ReadingStatsTaskEntry, "dphk_rdst", 8192, cb, 2, nullptr, 1) !=
        pdPASS) {
        ESP_LOGE(TAG, "create reading stats task failed");
        delete cb;
        s_reading_stats_started.store(false);
    }
}

HttpResult PostReadingSync(const std::string& json_body, std::string& response_body) {
    int status = -1;
    return DoRequest(
        "POST", std::string(kApiBase) + "/reading/sync",
        [&json_body](Http* h) {
            h->SetHeader("Content-Type", "application/json");
            h->SetContent(std::string(json_body));  // SetContent 收右值，拷贝一份
        },
        20000, status, &response_body);
}

// ---------------------------------------------------------------------------
// 阅读页语音跳转轮询（GET /reading/voice-jump，接口文档 §13）：阻塞单次请求，
// 由板级轮询任务以 1s 间隔调用（全进程共享 keep-alive HttpClient，互斥串行）。
// ---------------------------------------------------------------------------

// query 值 URL 编码（updatedAt 含 ':' 等保留字符；RFC 3986 unreserved 之外全转义）
static std::string UrlEncodeQuery(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() + 8);
    for (char c : in) {
        const uint8_t u = static_cast<uint8_t>(c);
        if ((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') ||
            u == '-' || u == '_' || u == '.' || u == '~') {
            out += c;
        } else {
            out += '%';
            out += hex[u >> 4];
            out += hex[u & 0x0F];
        }
    }
    return out;
}

HttpResult FetchVoiceJump(long book_id, const std::string& updated_at, int total_pages,
                          int current_page, VoiceJumpStatus& status, VoiceJumpCommand& cmd) {
    status = VoiceJumpStatus::kWaiting;
    cmd = VoiceJumpCommand{};
    char url[256];
    snprintf(url, sizeof(url),
             "%s/reading/voice-jump?bookId=%ld&updatedAt=%s&totalPages=%d&currentPage=%d", kApiBase,
             book_id, UrlEncodeQuery(updated_at).c_str(), total_pages, current_page);
    int http_status = -1;
    std::string body;
    // 15s：实测服务端在指令生成期间可能阻塞状态查询（8s 会出现 headers 超时），
    // 拉长超时让慢响应等到答案，而不是超时重试再浪费一轮 8s
    HttpResult r = DoRequest("GET", url, nullptr, 15000, http_status, &body, false);
    if (r != HttpResult::Ok)
        return r;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr)
        return HttpResult::ServerError;
    // status 映射：未知值按 kWaiting 处理（窗口继续，由设备侧窗口期限收尾）
    const char* kStatusNames[] = {"jump", "waiting", "no_jump", "version_mismatch",
                                  "speech_timeout"};
    const VoiceJumpStatus kStatusValues[] = {
        VoiceJumpStatus::kJump, VoiceJumpStatus::kWaiting, VoiceJumpStatus::kNoJump,
        VoiceJumpStatus::kVersionMismatch, VoiceJumpStatus::kSpeechTimeout};
    status = VoiceJumpStatus::kWaiting;
    cJSON* v = cJSON_GetObjectItem(root, "status");
    if (cJSON_IsString(v) && v->valuestring != nullptr) {
        for (size_t i = 0; i < 5; ++i) {
            if (strcmp(v->valuestring, kStatusNames[i]) == 0) {
                status = kStatusValues[i];
                break;
            }
        }
        // waiting 是轮询常态不打日志；终态/指令只记一次（窗口随即收尾）
        if (status != VoiceJumpStatus::kWaiting) {
            ESP_LOGI(TAG, "voice-jump book %ld status: %s", book_id, v->valuestring);
        }
    }
    if (status == VoiceJumpStatus::kJump) {
        cJSON* jump = cJSON_GetObjectItem(root, "jump");
        cJSON* pos = (jump != nullptr) ? cJSON_GetObjectItem(jump, "position") : nullptr;
        if (cJSON_IsObject(jump) && cJSON_IsObject(pos)) {
            v = cJSON_GetObjectItem(jump, "bookId");
            if (cJSON_IsNumber(v))
                cmd.book_id = (long)v->valuedouble;
            v = cJSON_GetObjectItem(jump, "bookUpdatedAt");
            if (cJSON_IsString(v) && v->valuestring != nullptr)
                cmd.book_updated_at = v->valuestring;
            v = cJSON_GetObjectItem(jump, "snippet");
            if (cJSON_IsString(v) && v->valuestring != nullptr)
                cmd.snippet = v->valuestring;
            v = cJSON_GetObjectItem(pos, "type");
            if (cJSON_IsString(v) && v->valuestring != nullptr)
                cmd.pos_type = v->valuestring;
            v = cJSON_GetObjectItem(pos, "value");
            if (cJSON_IsNumber(v))
                cmd.pos_value = (long)v->valuedouble;
            v = cJSON_GetObjectItem(pos, "percent");
            if (cJSON_IsNumber(v))
                cmd.percent = v->valuedouble;
        } else {
            // 契约防御：status=jump 但指令体缺失，按服务端错误处理（本窗口放弃）
            ESP_LOGW(TAG, "voice-jump status=jump but command body missing");
            status = VoiceJumpStatus::kNoJump;
        }
    }
    cJSON_Delete(root);
    return HttpResult::Ok;
}

// ---------------------------------------------------------------------------
// 待办事项拉取（GET /todos，接口文档第 8 节）：进入待办页时整单拉取一次，
// 独立一次性后台任务执行；结果经 Application::Schedule 在主任务回调注入待办页。
// 成功结果同时写 NVS 本地缓存，离线进入待办页时展示上次数据。
// ---------------------------------------------------------------------------

// 前置声明（实现在会议转写上传段落，供本地缓存 JSON 拼接复用）
static std::string JsonEscape(const std::string& in);

// NVS 字符串值上限约 4000 字节，超出预算即停止追加（丢弃尾部条目）
static constexpr size_t kTodoCacheMaxBytes = 3800;

static void SaveTodoCache(const std::vector<TodoEntry>& todos) {
    std::string json = "[";
    for (size_t i = 0; i < todos.size(); ++i) {
        std::string item = "{\"id\":" + std::to_string(todos[i].id) + ",\"content\":\"" +
                           JsonEscape(todos[i].content) + "\"}";
        if (json.size() + item.size() + 3 > kTodoCacheMaxBytes)
            break;
        if (i > 0)
            json += ",";
        json += item;
    }
    json += "]";
    Settings settings("dolphink", true);
    settings.SetString("todo_cache", json);
}

HttpResult FetchTodos(std::vector<TodoEntry>& todos, int& done_today) {
    todos.clear();
    done_today = 0;
    int status = -1;
    std::string body;
    HttpResult r =
        DoRequest("GET", std::string(kApiBase) + "/todos", nullptr, 10000, status, &body);
    if (r != HttpResult::Ok)
        return r;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr)
        return HttpResult::ServerError;
    cJSON* v = cJSON_GetObjectItem(root, "doneToday");
    done_today = cJSON_IsNumber(v) ? (int)v->valuedouble : 0;
    cJSON* arr = cJSON_GetObjectItem(root, "todos");
    if (cJSON_IsArray(arr)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach (item, arr) {
            // 防御：服务端契约只返回未完成，非 pending 一律跳过
            cJSON* st = cJSON_GetObjectItem(item, "status");
            if (cJSON_IsString(st) && st->valuestring != nullptr &&
                strcmp(st->valuestring, "pending") != 0) {
                continue;
            }
            TodoEntry t;
            cJSON* id = cJSON_GetObjectItem(item, "id");
            cJSON* content = cJSON_GetObjectItem(item, "content");
            if (cJSON_IsNumber(id))
                t.id = (long)id->valuedouble;
            if (cJSON_IsString(content) && content->valuestring != nullptr) {
                t.content = content->valuestring;
            }
            if (t.id > 0 && !t.content.empty())
                todos.push_back(std::move(t));
        }
    }
    cJSON_Delete(root);
    SaveTodoCache(todos);
    return HttpResult::Ok;
}

bool LoadTodoCache(std::vector<TodoEntry>& todos) {
    todos.clear();
    Settings settings("dolphink");
    std::string json = settings.GetString("todo_cache");
    if (json.empty())
        return false;
    cJSON* root = cJSON_Parse(json.c_str());
    if (root == nullptr)
        return false;
    cJSON* item = nullptr;
    cJSON_ArrayForEach (item, root) {
        TodoEntry t;
        cJSON* v = cJSON_GetObjectItem(item, "id");
        if (cJSON_IsNumber(v))
            t.id = (long)v->valuedouble;
        v = cJSON_GetObjectItem(item, "content");
        if (cJSON_IsString(v) && v->valuestring != nullptr)
            t.content = v->valuestring;
        if (t.id > 0 && !t.content.empty())
            todos.push_back(std::move(t));
    }
    cJSON_Delete(root);
    return true;
}

struct TodoFetchCtx {
    std::function<void(HttpResult, std::vector<TodoEntry>, int)> on_done;
};

static void TodoFetchTaskEntry(void* arg) {
    std::unique_ptr<TodoFetchCtx> ctx(static_cast<TodoFetchCtx*>(arg));
    std::vector<TodoEntry> todos;
    int done_today = 0;
    HttpResult r = FetchTodos(todos, done_today);
    if (r != HttpResult::Ok) {
        ESP_LOGW(TAG, "todo fetch failed: %d", (int)r);
    }
    if (ctx->on_done) {
        Application::GetInstance().Schedule(
            [cb = ctx->on_done, r, todos = std::move(todos), done_today]() mutable {
                cb(r, std::move(todos), done_today);
            });
    }
    ESP_LOGI(TAG, "todo fetch stack HWM: %u", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    vTaskDelete(nullptr);
}

void StartTodoFetch(const std::function<void(HttpResult, std::vector<TodoEntry>, int)>& on_done) {
    auto* ctx = new TodoFetchCtx{on_done};
    if (xTaskCreatePinnedToCore(TodoFetchTaskEntry, "dphk_todo", 8192, ctx, 2, nullptr, 1) !=
        pdPASS) {
        ESP_LOGE(TAG, "create todo fetch task failed");
        delete ctx;
    }
}

// ---------------------------------------------------------------------------
// 待办状态上报（PATCH /todos/:id/status，接口文档 8.1）+ 离线队列：
// 拨轮按下标记完成先落 NVS 队列（离线可用），联网后后台逐条 PATCH，
// 成功即从队列移除；失败保留待下次（进入待办页/网络恢复时触发）。
// ---------------------------------------------------------------------------

HttpResult UpdateTodoStatus(long id, bool done) {
    int status = -1;
    char url[128];
    snprintf(url, sizeof(url), "%s/todos/%ld/status", kApiBase, id);
    const char* body = done ? "{\"done\":true}" : "{\"done\":false}";
    return DoRequest(
        "PATCH", url,
        [body](Http* h) {
            h->SetHeader("Content-Type", "application/json");
            h->SetContent(std::string(body));
        },
        10000, status, nullptr);
}

static std::mutex s_todo_queue_mutex;
static std::atomic<bool> s_todo_sync_running{false};

// NVS 队列格式：[{"id":6,"done":true},...]（同 id 后写覆盖前写，字段无文本不需转义）
static std::vector<std::pair<long, bool>> LoadTodoQueue() {
    std::vector<std::pair<long, bool>> q;
    Settings settings("dolphink");
    std::string json = settings.GetString("todo_dirty");
    if (json.empty())
        return q;
    cJSON* root = cJSON_Parse(json.c_str());
    if (root == nullptr)
        return q;
    cJSON* item = nullptr;
    cJSON_ArrayForEach (item, root) {
        cJSON* v = cJSON_GetObjectItem(item, "id");
        cJSON* d = cJSON_GetObjectItem(item, "done");
        if (cJSON_IsNumber(v) && cJSON_IsBool(d)) {
            q.push_back({(long)v->valuedouble, cJSON_IsTrue(d)});
        }
    }
    cJSON_Delete(root);
    return q;
}

static void SaveTodoQueue(const std::vector<std::pair<long, bool>>& q) {
    std::string json = "[";
    for (size_t i = 0; i < q.size(); ++i) {
        if (i > 0)
            json += ",";
        json += "{\"id\":" + std::to_string(q[i].first) +
                ",\"done\":" + (q[i].second ? "true" : "false") + "}";
    }
    json += "]";
    Settings settings("dolphink", true);
    settings.SetString("todo_dirty", json);
}

void QueueTodoStatus(long id, bool done) {
    {
        std::lock_guard<std::mutex> lock(s_todo_queue_mutex);
        auto q = LoadTodoQueue();
        bool replaced = false;
        for (auto& e : q) {
            if (e.first == id) {  // 同 id 合并，只保留最新意图
                e.second = done;
                replaced = true;
                break;
            }
        }
        if (!replaced)
            q.push_back({id, done});
        SaveTodoQueue(q);
    }
    StartTodoStatusSync();  // 联网则立即尝试上报，离线静默保留队列
}

static void TodoStatusSyncTaskEntry(void* arg) {
    do {
        if (!NetworkReady())
            break;
        while (true) {
            std::pair<long, bool> item{};
            {
                std::lock_guard<std::mutex> lock(s_todo_queue_mutex);
                auto q = LoadTodoQueue();
                if (q.empty())
                    break;
                item = q.front();
            }
            HttpResult r = UpdateTodoStatus(item.first, item.second);
            if (r != HttpResult::Ok) {
                ESP_LOGW(TAG, "todo status upload failed: id=%ld done=%d -> %d", item.first,
                         (int)item.second, (int)r);
                break;  // 失败保留队列，等下次触发
            }
            std::lock_guard<std::mutex> lock(s_todo_queue_mutex);
            auto q = LoadTodoQueue();
            q.erase(std::remove_if(
                        q.begin(), q.end(),
                        [&item](const std::pair<long, bool>& e) { return e.first == item.first; }),
                    q.end());
            SaveTodoQueue(q);
            if (q.empty())
                break;
        }
    } while (false);
    s_todo_sync_running.store(false);
    ESP_LOGI(TAG, "todo sync stack HWM: %u", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    vTaskDelete(nullptr);
}

bool IsTodoStatusPending(long id) {
    std::lock_guard<std::mutex> lock(s_todo_queue_mutex);
    auto q = LoadTodoQueue();
    for (auto& e : q) {
        if (e.first == id)
            return true;
    }
    return false;
}

void StartTodoStatusSync() {
    bool expected = false;
    if (!s_todo_sync_running.compare_exchange_strong(expected, true))
        return;
    if (xTaskCreatePinnedToCore(TodoStatusSyncTaskEntry, "dphk_todos", 6144, nullptr, 2, nullptr,
                                1) != pdPASS) {
        s_todo_sync_running.store(false);
    }
}

// ---------------------------------------------------------------------------
// 会议转写上传（POST /meetings，接口文档第 7 节）：AI 录音结束时整篇上传一次
// （不做实时逐句上传）。独立一次性后台任务执行——转录期间 Sync 任务已停止，
// 与书籍同步互不影响。服务端异步生成标题/摘要，设备端无需轮询结果。
// ---------------------------------------------------------------------------

// 服务端 transcript 上限 100000 字符；按字节保守截断（UTF-8 字节数 ≥ 字符数）
static constexpr size_t kMeetingTranscriptMaxBytes = 100000;

// 最小 JSON 字符串转义。cJSON 组装大文本会有约 2~3 倍峰值内存，手动拼接更省
static std::string JsonEscape(const std::string& in) {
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

struct MeetingUploadCtx {
    std::string path;         // 转写文件绝对路径（上传后文件保留在 SD 卡）
    std::string recorded_at;  // ISO 8601 UTC（"2026-10-09T02:30:00Z"），时钟未同步时为空
    int duration_sec = -1;    // 会议时长（秒），未知时为 -1（不携带该字段）
    std::function<void(bool ok)> on_done;  // 结果通知（主任务执行），可为空
};

static void MeetingUploadTaskEntry(void* arg) {
    std::unique_ptr<MeetingUploadCtx> ctx(static_cast<MeetingUploadCtx*>(arg));
    // 任务函数绝不允许 return 遗漏 vTaskDelete（同 DashboardTaskEntry）
    bool ok = false;
    bool has_text = false;
    do {
        FILE* f = fopen(ctx->path.c_str(), "rb");
        if (f == nullptr) {
            ESP_LOGE(TAG, "meeting upload: open %s failed (errno=%d)", ctx->path.c_str(), errno);
            break;
        }
        std::string text;
        char buf[2048];
        while (text.size() < kMeetingTranscriptMaxBytes) {
            size_t want = sizeof(buf);
            if (text.size() + want > kMeetingTranscriptMaxBytes) {
                want = kMeetingTranscriptMaxBytes - text.size();
            }
            size_t n = fread(buf, 1, want, f);
            if (n == 0)
                break;
            text.append(buf, n);
        }
        fclose(f);
        if (text.empty())
            break;  // 空转写：无需上传（板级入口已过滤，防御）
        has_text = true;
        // 截断回退到 UTF-8 字符边界，避免切开多字节字符
        while (!text.empty() && (text.back() & 0xC0) == 0x80)
            text.pop_back();
        if (!text.empty() && (text.back() & 0x80) != 0)
            text.pop_back();

        std::string esc = JsonEscape(text);
        std::string().swap(text);  // 及时释放原文，控制峰值内存
        std::string body = "{\"transcript\":\"" + esc + "\"";
        std::string().swap(esc);
        if (!ctx->recorded_at.empty())
            body += ",\"recordedAt\":\"" + ctx->recorded_at + "\"";
        if (ctx->duration_sec >= 0) {
            body += ",\"durationSec\":" + std::to_string(ctx->duration_sec);
        }
        body += "}";

        int status = -1;
        const size_t sent = body.size();
        HttpResult r = DoRequest(
            "POST", std::string(kApiBase) + "/meetings",
            [&body](Http* h) {
                h->SetHeader("Content-Type", "application/json");
                h->SetContent(std::move(body));
            },
            60000, status, nullptr);
        if (r == HttpResult::Ok) {
            ok = true;
            ESP_LOGI(TAG, "meeting uploaded: %s (transcript %u bytes -> status %d)",
                     ctx->path.c_str(), (unsigned)sent, status);
        } else {
            ESP_LOGW(TAG, "meeting upload failed: %d (status=%d), file kept: %s", (int)r, status,
                     ctx->path.c_str());
        }
    } while (false);
    if (has_text && ctx->on_done) {
        Application::GetInstance().Schedule([cb = ctx->on_done, ok]() { cb(ok); });
    }
    ESP_LOGI(TAG, "meeting upload stack HWM: %u", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    vTaskDelete(nullptr);
}

void StartMeetingUpload(const std::string& transcript_path, const std::string& recorded_at_utc,
                        int duration_sec, const std::function<void(bool ok)>& on_done) {
    auto* ctx = new MeetingUploadCtx{transcript_path, recorded_at_utc, duration_sec, on_done};
    if (xTaskCreatePinnedToCore(MeetingUploadTaskEntry, "dphk_mtg", 8192, ctx, 2, nullptr, 1) !=
        pdPASS) {
        ESP_LOGE(TAG, "create meeting upload task failed");
        delete ctx;
    }
}

// ---------------------------------------------------------------------------
// 首页信息联网更新：独立一次性后台任务（与电子书同步任务互不影响）
// ---------------------------------------------------------------------------

static std::atomic<bool> s_dashboard_started{false};
using HomeUpdateCb =
    std::function<void(const std::string&, const std::string&, const DashboardInfo&)>;
static HomeUpdateCb s_dashboard_cb;  // 首次注册的回调（配网成功后重试时复用）

static void DashboardTaskEntry(void* arg) {
    std::unique_ptr<HomeUpdateCb> cb(static_cast<HomeUpdateCb*>(arg));
    // 任务函数绝不允许 return（返回会跳到非法地址触发 IllegalInstruction），
    // 所有退出路径统一落到末尾的 vTaskDelete(nullptr)
    bool ok = false;
    do {
        // 等待联网（开机 Wi-Fi 连接 + 获取 IP，最长等 2 分钟）
        for (int i = 0; i < 60 && !NetworkReady(); i++) {
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        if (!NetworkReady()) {
            ESP_LOGW(TAG, "dashboard: network not ready, skip home info update");
            break;
        }
        DashboardInfo info;
        HttpResult r = FetchDashboard(info);
        if (r != HttpResult::Ok) {
            ESP_LOGW(TAG, "dashboard fetch failed: %d", (int)r);  // 未绑定 401 同样静默放弃
            break;
        }

        // 组装首页文本：天气行 + 黄历区（农历一行 / 宜一行 / 忌一行，
        // 宜忌各占一行避免超宽换行挤压下方宫格）
        std::string weather_line;
        if (!info.weather.empty()) {
            if (!info.city.empty())
                weather_line = info.city + " · ";
            weather_line += info.weather + " " + std::to_string(info.temp) + "°C";
        }
        std::string almanac_text;
        if (!info.yi.empty() || !info.ji.empty()) {
            std::string yi = info.yi.empty() ? "无" : info.yi;
            std::string ji = info.ji.empty() ? "无" : info.ji;
            almanac_text = "宜：" + yi + "\n忌：" + ji;
        }
        if (!info.lunar_text.empty()) {
            almanac_text =
                almanac_text.empty() ? info.lunar_text : info.lunar_text + "\n" + almanac_text;
        }
        if (weather_line.empty() && almanac_text.empty())
            break;

        Application::GetInstance().Schedule([cb = *cb, weather_line, almanac_text, info]() {
            if (cb)
                cb(weather_line, almanac_text, info);
        });
        ok = true;
    } while (false);
    // 失败（含等联网超时）时允许重试：复位触发标记，供配网成功等场景补拉。
    // 复位后本任务不再触碰该标记，与后续重试启动无竞争
    if (!ok)
        s_dashboard_started.store(false);
    ESP_LOGI(TAG, "dashboard stack HWM: %u", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    vTaskDelete(nullptr);
}

void StartHomeDashboardUpdate(const HomeUpdateCb& on_update) {
    if (s_dashboard_started.exchange(true))
        return;                  // 已有任务在等待/已成功
    s_dashboard_cb = on_update;  // 保存回调，失败重试时复用
    auto* cb = new HomeUpdateCb(s_dashboard_cb);
    if (xTaskCreatePinnedToCore(DashboardTaskEntry, "dphk_dash", 8192, cb, 2, nullptr, 1) !=
        pdPASS) {
        ESP_LOGE(TAG, "create dashboard task failed");
        delete cb;
        s_dashboard_started.store(false);
    }
}

void RetryHomeDashboardUpdate() {
    if (s_dashboard_cb)
        StartHomeDashboardUpdate(s_dashboard_cb);
}

// ---------------------------------------------------------------------------
// 设备配置云同步（POST /config/sync）：开机联网后双向同步音量与晃动翻页开关。
// 协议：请求携带本机当前值 + 上次同步生效的服务端配置版本 base_version；
// 冲突由服务端裁决——base_version 等于服务端当前版本（期间云端无人改过）时采纳
// 设备上报值（本机修改上传），否则服务端值为准（云端修改下发）。响应携带最终
// 生效值与新版本号，设备仅对与本地不同的项落 NVS（防磨损），version 变化才更新
// cfg_ver。失败静默放弃，下个开机周期自然重试。
// ---------------------------------------------------------------------------

// 关机时长（秒）：无人操作自动关机与配网超时关机共用，云端可个性化配置
int GetShutdownSec() {
    Settings cfg("dolphink", false);
    return cfg.GetInt("shutdown_sec", 600);
}

// 屏保模式（1~4，缺省 1）：云端 config sync 下发，冷生效；越界按 1 兜底
int GetScreensaverMode() {
    Settings cfg("dolphink", false);
    const int mode = cfg.GetInt("ss_mode", 1);
    return (mode >= 1 && mode <= 4) ? mode : 1;
}

void StartDeviceConfigSync() {
    static std::atomic<bool> s_started{false};
    if (s_started.exchange(true))
        return;
    auto entry = [](void* arg) {
        (void)arg;
        do {
            // 等待联网（开机 Wi-Fi 连接 + 获取 IP，最长等 2 分钟）
            for (int i = 0; i < 60 && !NetworkReady(); i++) {
                vTaskDelay(pdMS_TO_TICKS(2000));
            }
            if (!NetworkReady()) {
                ESP_LOGW(TAG, "config sync: network not ready, skip");
                break;
            }
            // 本机当前值：音量读 audio NVS（codec 未必已创建），其余读 dolphink NVS
            Settings audio_settings("audio", false);
            const int local_volume = audio_settings.GetInt("output_volume", 70);
            const bool local_tilt = tilt::IsTiltTurnEnabled();
            Settings cfg_read("dolphink", false);
            const int base_version = cfg_read.GetInt("cfg_ver", 0);
            const int local_shutdown = cfg_read.GetInt("shutdown_sec", 600);
            const int local_ss_mode = cfg_read.GetInt("ss_mode", 1);

            cJSON* req = cJSON_CreateObject();
            if (req == nullptr)
                break;
            cJSON_AddNumberToObject(req, "base_version", base_version);
            cJSON_AddNumberToObject(req, "volume", local_volume);
            cJSON_AddBoolToObject(req, "tilt_turn", local_tilt);
            cJSON_AddNumberToObject(req, "shutdown_sec", local_shutdown);
            cJSON_AddNumberToObject(req, "screensaver_mode", local_ss_mode);
            char* body_str = cJSON_PrintUnformatted(req);
            cJSON_Delete(req);
            if (body_str == nullptr)
                break;

            std::string body(body_str);
            cJSON_free(body_str);
            int status = -1;
            std::string resp;
            HttpResult r = DoRequest(
                "POST", std::string(kApiBase) + "/config/sync",
                [&body](Http* h) {
                    h->SetHeader("Content-Type", "application/json");
                    h->SetContent(std::move(body));
                },
                10000, status, &resp);
            if (r != HttpResult::Ok) {
                ESP_LOGW(TAG, "config sync failed: %d (status=%d)", (int)r, status);
                break;
            }
            cJSON* root = cJSON_ParseWithLength(resp.c_str(), resp.size());
            if (root == nullptr) {
                ESP_LOGW(TAG, "config sync: invalid response body");
                break;
            }
            cJSON* j_ver = cJSON_GetObjectItem(root, "version");
            cJSON* j_vol = cJSON_GetObjectItem(root, "volume");
            cJSON* j_tilt = cJSON_GetObjectItem(root, "tilt_turn");
            cJSON* j_shutdown = cJSON_GetObjectItem(root, "shutdown_sec");
            cJSON* j_ss_mode = cJSON_GetObjectItem(root, "screensaver_mode");
            if (!cJSON_IsNumber(j_ver) || !cJSON_IsNumber(j_vol) || !cJSON_IsBool(j_tilt)) {
                cJSON_Delete(root);
                ESP_LOGW(TAG, "config sync: response missing fields");
                break;
            }
            const int version = j_ver->valueint;
            int volume = j_vol->valueint;
            const bool tilt_turn = cJSON_IsTrue(j_tilt);
            // shutdown_sec 为扩展字段：旧版服务端不下发，缺失时保持本机值不动
            int shutdown_sec = cJSON_IsNumber(j_shutdown) ? j_shutdown->valueint : local_shutdown;
            // screensaver_mode 为扩展字段：同上，缺失保持本机值；越界回默认模式一
            int ss_mode = cJSON_IsNumber(j_ss_mode) ? j_ss_mode->valueint : local_ss_mode;
            cJSON_Delete(root);
            if (volume < 0)
                volume = 0;
            if (volume > 100)
                volume = 100;
            // 关机时长设备侧兜底范围 60s~24h，越界回默认（服务端也应做范围校验）
            if (shutdown_sec < 60 || shutdown_sec > 86400)
                shutdown_sec = 600;
            if (ss_mode < 1 || ss_mode > 4)
                ss_mode = 1;

            // 仅差异项落 NVS（NVS 擦写代价高，见 SaveBoundFlag 惯例）。
            // 音量只写 NVS：AudioCodec::Start() 启动时读取生效；同步完成时
            // 音频通道通常尚未打开，无需热更 codec。
            if (volume != local_volume) {
                Settings audio_write("audio", true);
                audio_write.SetInt("output_volume", volume);
                ESP_LOGI(TAG, "config sync: volume %d -> %d", local_volume, volume);
            }
            if (tilt_turn != local_tilt) {
                tilt::SetTiltTurnEnabled(tilt_turn);  // 内部同值跳过写 NVS
                ESP_LOGI(TAG, "config sync: tilt_turn -> %d", (int)tilt_turn);
            }
            if (shutdown_sec != local_shutdown) {
                Settings cfg_write("dolphink", true);
                cfg_write.SetInt("shutdown_sec", shutdown_sec);
                ESP_LOGI(TAG, "config sync: shutdown_sec %d -> %d (next boot)", local_shutdown,
                         shutdown_sec);
            }
            if (ss_mode != local_ss_mode) {
                Settings cfg_write("dolphink", true);
                cfg_write.SetInt("ss_mode", ss_mode);
                ESP_LOGI(TAG, "config sync: ss_mode %d -> %d (next boot)", local_ss_mode, ss_mode);
            }
            if (version != base_version) {
                Settings cfg_write("dolphink", true);
                cfg_write.SetInt("cfg_ver", version);
            }
            ESP_LOGI(TAG,
                     "config sync done (version %d, volume %d, tilt %d, shutdown %ds, ss_mode %d)",
                     version, volume, (int)tilt_turn, shutdown_sec, ss_mode);
        } while (false);
        // 任务函数绝不允许 return（非法指令 panic），统一末尾自删
        ESP_LOGI(TAG, "config sync stack HWM: %u", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
        vTaskDelete(nullptr);
    };
    if (xTaskCreatePinnedToCore(entry, "dphk_cfg", 6144, nullptr, 2, nullptr, 1) != pdPASS) {
        ESP_LOGE(TAG, "create config sync task failed");
        s_started.store(false);
    }
}

// ---------------------------------------------------------------------------
// 魔法书签上传（POST /bookmarks，接口文档第 10 节）：阅读页整页正文一次上传，
// 独立一次性后台任务执行（与会议转写上传同模式）。content 超长由服务端截断。
// ---------------------------------------------------------------------------

HttpResult UploadBookmark(long book_id, const std::string& content, float progress) {
    std::string body =
        "{\"bookId\":" + std::to_string(book_id) + ",\"content\":\"" + JsonEscape(content) + "\"";
    char pbuf[32];
    snprintf(pbuf, sizeof(pbuf), ",\"progress\":%.4f}", (double)progress);
    body += pbuf;
    int status = -1;
    HttpResult r = DoRequest(
        "POST", std::string(kApiBase) + "/bookmarks",
        [&body](Http* h) {
            h->SetHeader("Content-Type", "application/json");
            h->SetContent(std::move(body));
        },
        15000, status, nullptr);
    if (status == 409) {
        ESP_LOGI(TAG, "bookmark duplicate within 60s (book %ld), treat as ok", book_id);
        r = HttpResult::Ok;  // 60s 内重复相同内容：按成功处理（防连按）
    }
    return r;
}

namespace {
struct BookmarkUploadCtx {
    long book_id = 0;
    float progress = 0.0f;
    std::string content;
    std::function<void(HttpResult)> on_done;
};

void BookmarkUploadTaskEntry(void* arg) {
    std::unique_ptr<BookmarkUploadCtx> ctx(static_cast<BookmarkUploadCtx*>(arg));
    // 任务函数绝不允许 return 遗漏 vTaskDelete（同 MeetingUploadTaskEntry）
    HttpResult r = UploadBookmark(ctx->book_id, ctx->content, ctx->progress);
    if (r != HttpResult::Ok) {
        ESP_LOGW(TAG, "bookmark upload failed: %d (book %ld)", (int)r, ctx->book_id);
    }
    if (ctx->on_done) {
        HttpResult res = r;
        Application::GetInstance().Schedule([cb = ctx->on_done, res]() { cb(res); });
    }
    ESP_LOGI(TAG, "bookmark upload stack HWM: %u", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    vTaskDelete(nullptr);
}
}  // namespace

void StartBookmarkUpload(long book_id, const std::string& content, float progress,
                         const std::function<void(HttpResult result)>& on_done) {
    auto* ctx = new BookmarkUploadCtx{book_id, progress, content, on_done};
    if (xTaskCreatePinnedToCore(BookmarkUploadTaskEntry, "dphk_bm", 8192, ctx, 2, nullptr, 1) !=
        pdPASS) {
        ESP_LOGE(TAG, "create bookmark upload task failed");
        delete ctx;
    }
}

// ---------------------------------------------------------------------------
// 自定义屏保（GET /screensaver + GET /dashboard，接口文档第 6/11 节）：
// 进入屏保页触发一次。BMP 落盘 /sdcard/screensaver/screensaver.bmp，版本校验用
// meta 文件存 CRC32 + Last-Modified（GET 携带 If-Modified-Since 增量校验，
// 304 时无需下载；服务端忽略条件请求时回退整包下载后比对 CRC，内容未变不落盘不重绘）。
// dashboard 供默认页展示。
// ---------------------------------------------------------------------------

const char kScreensaverBmpPath[] = "/sdcard/screensaver/screensaver.bmp";
const char kScreensaverMetaPath[] = "/sdcard/screensaver/screensaver.meta";
static const char* kScreensaverDir = "/sdcard/screensaver";

namespace {
struct ScreensaverSyncCtx {
    std::function<void(bool has_image, bool updated, const DashboardInfo&)> on_ready;
    std::function<void(const std::string&)> on_status;  // 检查/下载进度/结果文本
};

// 同步主体（从 ScreensaverSyncTaskEntry 提取）：可运行于任意任务上下文。
// notify 允许为空（同步版不上报状态行）；timeout_ms 限 HTTP 单次操作超时。
// 返回 = SD 上是否存在可用屏保图；*updated/*info 为终态
bool ScreensaverSyncExec(const std::function<void(const std::string&)>& notify, bool* updated,
                         DashboardInfo* info, int timeout_ms) {
    *updated = false;
    do {
        mkdir(kScreensaverDir, 0777);  // 已存在则忽略（SD 已由 UI 层在进入前挂载）
        if (!NetworkReady())
            break;
        // 0) 默认页信息先拉取：即使屏保下载失败，回调里也有最新城市天气/农历/黄历
        FetchDashboard(*info);
        // 1) 屏保 BMP：携带 If-Modified-Since 条件请求（304=无更新，秒回不下载）；
        //    有更新时分块下载 + 进度上报，CRC 兜底比对，变化才落盘重绘
        notify("正在检查屏保更新…");
        // meta：第 1 行 CRC32 hex，第 2 行 Last-Modified（旧版本只有 1 行，兼容）
        char cur[16] = {};
        std::string last_modified;
        if (FILE* mf = fopen(kScreensaverMetaPath, "r")) {
            if (fgets(cur, sizeof(cur), mf) == nullptr)
                cur[0] = '\0';
            for (char* p = cur; *p; p++) {
                if (*p == '\r' || *p == '\n') {
                    *p = '\0';
                    break;
                }
            }
            char lmb[128];
            if (fgets(lmb, sizeof(lmb), mf) != nullptr) {
                for (char* p = lmb; *p; p++) {
                    if (*p == '\r' || *p == '\n') {
                        *p = '\0';
                        break;
                    }
                }
                last_modified = lmb;
            }
            fclose(mf);
        }
        const std::string url = std::string(kApiBase) + "/screensaver";
        auto network = Board::GetInstance().GetNetwork();
        auto http = network->CreateHttp(0);
        http->SetTimeout(timeout_ms);
        http->SetHeader("Authorization", "Bearer " + GetDeviceMac());
        if (!last_modified.empty()) {
            // 增量校验：服务端未更新时直接回 304，不下载（全程秒回，无进度条）
            http->SetHeader("If-Modified-Since", last_modified);
        }
        if (!http->Open("GET", url)) {
            ESP_LOGE(TAG, "GET %s open failed", url.c_str());
            notify("屏保下载失败");
            break;
        }
        const int status = http->GetStatusCode();
        if (status == 304) {
            ESP_LOGD(TAG, "screensaver not modified (Last-Modified match)");
            notify("屏保无更新");
            break;
        }
        if (status == 404) {
            ESP_LOGI(TAG, "screensaver: not set on server, keep cache/default");
            notify("服务端未设置屏保");
            break;
        }
        if (status != 200) {
            ESP_LOGW(TAG, "GET %s -> %d", url.c_str(), status);
            notify(status == 401 ? "设备未绑定" : "屏保下载失败");
            break;
        }
        std::string resp_lm = http->GetResponseHeader("Last-Modified");
        const size_t total = http->GetBodyLength();
        if (total <= 1078) {  // 头+调色板 1078 字节起步，太小必异常
            ESP_LOGW(TAG, "screensaver: unexpected body size %u", (unsigned)total);
            notify("屏保下载失败");
            break;
        }
        const std::string tmp = std::string(kScreensaverBmpPath) + ".part";
        FILE* f = fopen(tmp.c_str(), "wb");
        if (f == nullptr) {
            ESP_LOGE(TAG, "open %s failed (errno=%d)", tmp.c_str(), errno);
            notify("屏保下载失败");
            break;
        }
        uint32_t crc = 0;
        size_t received = 0;
        int last_decile = -1;
        bool dl_ok = true;
        char buf[4096];
        // 写入停滞兜底：SD 卡异常时 fwrite 可能报错/短写/极慢，60s 无落盘进展
        // 即中止并走失败清理（remove .part + notify），避免任务与 UI 永久停留。
        // （事故现场：屏保下载挂在 SD 写入上，用户只能强制重启，重启落在 FATFS
        // 写中间态导致卷损坏变 RAW；fwrite 检查 + 停滞兜底用于打断这一连锁）
        int64_t last_write_us = esp_timer_get_time();
        while (true) {
            int got = http->Read(buf, sizeof(buf));
            if (got > 0) {
                crc = esp_rom_crc32_le(crc, reinterpret_cast<const uint8_t*>(buf), (size_t)got);
                received += (size_t)got;
                if (fwrite(buf, 1, (size_t)got, f) != (size_t)got) {
                    ESP_LOGE(TAG, "write %s failed at %u/%u (errno=%d)", tmp.c_str(),
                             (unsigned)received, (unsigned)total, errno);
                    dl_ok = false;
                    break;
                }
                last_write_us = esp_timer_get_time();
                const int decile = (int)((received * 10) / total);  // 0..9
                if (decile != last_decile) {
                    last_decile = decile;
                    char pbuf[32];
                    snprintf(pbuf, sizeof(pbuf), "屏保下载中 %d%%", decile * 10);
                    notify(pbuf);
                }
            } else if (got == 0) {
                break;  // EOF
            } else {
                ESP_LOGE(TAG, "GET %s read error", url.c_str());
                dl_ok = false;
                break;
            }
            if (esp_timer_get_time() - last_write_us >= 60 * 1000000LL) {
                ESP_LOGE(TAG, "GET %s stalled: no write progress in 60s at %u/%u bytes",
                         url.c_str(), (unsigned)received, (unsigned)total);
                dl_ok = false;
                break;
            }
        }
        fclose(f);
        if (!dl_ok) {
            remove(tmp.c_str());
            notify("屏保下载失败");
            break;
        }
        // CRC 兜底比对（服务端可能忽略 If-Modified-Since）：变化才替换正式文件。
        // 本地 BMP 缺失（如被手动删除但 meta 还在）时即使 CRC 未变也要恢复文件
        struct stat bst;
        const bool bmp_exists = stat(kScreensaverBmpPath, &bst) == 0 && bst.st_size > 1078;
        char want[16];
        snprintf(want, sizeof(want), "%08x", (unsigned)crc);
        if (bmp_exists && strcmp(cur, want) == 0) {
            remove(tmp.c_str());
            notify("屏保无更新");
            ESP_LOGD(TAG, "screensaver unchanged (crc %s)", want);
        } else if (remove(kScreensaverBmpPath) == 0 || errno == ENOENT) {
            if (rename(tmp.c_str(), kScreensaverBmpPath) == 0) {
                if (FILE* mf = fopen(kScreensaverMetaPath, "w")) {
                    fputs(want, mf);
                    if (!resp_lm.empty()) {
                        fputs("\n", mf);
                        fputs(resp_lm.c_str(), mf);
                    }
                    fclose(mf);
                }
                *updated = true;
                // 落盘校验：确认正式文件确实是刚下载的内容（排查"旧屏保未替换"）
                struct stat vst;
                const bool vok = stat(kScreensaverBmpPath, &vst) == 0;
                if (vok && (size_t)vst.st_size == received) {
                    ESP_LOGI(TAG, "screensaver updated: %u bytes (crc %s)", (unsigned)received,
                             want);
                } else {
                    ESP_LOGE(TAG, "screensaver size mismatch after rename: got %ld want %u",
                             vok ? (long)vst.st_size : -1L, (unsigned)received);
                }
            } else {
                ESP_LOGE(TAG, "rename %s failed (errno=%d)", tmp.c_str(), errno);
                remove(tmp.c_str());
                notify("屏保保存失败");
            }
        } else {
            ESP_LOGE(TAG, "remove %s failed (errno=%d)", kScreensaverBmpPath, errno);
            remove(tmp.c_str());
            notify("屏保保存失败");
        }
    } while (false);
    struct stat st;
    return stat(kScreensaverBmpPath, &st) == 0 && st.st_size > 1078;
}

void ScreensaverSyncTaskEntry(void* arg) {
    std::unique_ptr<ScreensaverSyncCtx> ctx(static_cast<ScreensaverSyncCtx*>(arg));
    // 任务函数绝不允许 return 遗漏 vTaskDelete（同 DashboardTaskEntry）
    bool updated = false;
    DashboardInfo info;
    auto notify = [&ctx](const std::string& s) {
        Application::GetInstance().Schedule([cb = ctx->on_status, s]() {
            if (cb)
                cb(s);
        });
    };
    const bool has_image = ScreensaverSyncExec(notify, &updated, &info, 30000);
    Application::GetInstance().Schedule([cb = ctx->on_ready, has_image, updated, info]() {
        if (cb)
            cb(has_image, updated, info);
    });
    ESP_LOGI(TAG, "screensaver sync stack HWM: %u", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    vTaskDelete(nullptr);
}
}  // namespace

void StartScreensaverSync(
    const std::function<void(bool has_image, bool updated, const DashboardInfo& info)>& on_ready,
    const std::function<void(const std::string& status)>& on_status) {
    auto* ctx = new ScreensaverSyncCtx{on_ready, on_status};
    if (xTaskCreatePinnedToCore(ScreensaverSyncTaskEntry, "dphk_ssv", 8192, ctx, 2, nullptr, 1) !=
        pdPASS) {
        ESP_LOGE(TAG, "create screensaver sync task failed");
        delete ctx;
    }
}

// 屏保同步同步版（关机切屏保专用，终帧一次成型）：在调用方任务内联执行一次
// 图片/仪表盘同步。离线（NetworkReady=false）直接返回，沿用 SD 缓存渲染；
// timeout_ms 限 HTTP 单次操作超时。终态写入 *updated/*info，返回 = SD 上是否
// 存在可用屏保图（与异步 on_ready 回调参数语义一致）
bool ScreensaverSyncOnce(bool* updated, DashboardInfo* info, int timeout_ms) {
    const auto noop = [](const std::string&) {};
    return ScreensaverSyncExec(noop, updated, info, timeout_ms);
}

// 阅读记录同步拉取（关机切屏保模式四专用）：离线直接失败（调用方回退缓存
// 数据）。HTTP 超时 10s（FetchReadingStats 内置）
bool GetReadingStatsSync(ReadingStats* out) {
    if (out == nullptr || !NetworkReady())
        return false;
    return FetchReadingStats(*out) == HttpResult::Ok;
}

// ---------------------------------------------------------------------------
// 流式 JSON 字符串字段提取：从响应流中定位 `"md"` 字段，边解转义边写入文件。
// 数 MB 正文整体 cJSON_Parse 会带来 2~3 倍内存峰值；这里逐块处理，
// 仅用固定小缓冲（HTTP 客户端内部 8KB 背压缓冲，SD 写入 512B 攒批）。
// ---------------------------------------------------------------------------

class JsonStringExtractor {
public:
    explicit JsonStringExtractor(const char* key) : key_len_(strlen(key)) {
        // 匹配模式 = "key"（引号也是模式的一部分；值内出现 "md" 字样必然带转义反斜杠，
        // 不会误匹配；即便其它键的值恰为 "md"，后续冒号校验也会回退继续扫描）
        pattern_[0] = '"';
        memcpy(pattern_ + 1, key, key_len_);
        pattern_len_ = key_len_ + 2;
        // 闭合引号必须落在 pattern_len_-1。此前误写到 pattern_len_，而该位置被
        // strncpy 追加的 '\0' 占据（匹配位恰好比较到它），模式变成 "md\0，
        // 在 JSON 文本中永远无法匹配 → 每本书下载都报 "md field not captured"
        pattern_[pattern_len_ - 1] = '"';
        pattern_[pattern_len_] = '\0';
    }

    // 喂入数据块；返回 true 表示目标字符串已完整捕获（结束引号已消费）
    bool Feed(const char* data, size_t len, FILE* out) {
        for (size_t i = 0; i < len && !done_ && !failed_; ++i) {
            Consume(data[i], out);
        }
        Flush(out);
        return done_;
    }
    bool Done() const { return done_; }
    bool Failed() const { return failed_; }

private:
    enum class State { kScanKey, kExpectColon, kExpectQuote, kInString, kEscape, kUnicode, kDone };

    void Consume(char ch, FILE* out) {
        switch (state_) {
            case State::kScanKey: {
                if (match_pos_ > 0 || ch == '"') {
                    if (ch == pattern_[match_pos_]) {
                        if (++match_pos_ == pattern_len_) {
                            state_ = State::kExpectColon;
                            match_pos_ = 0;
                        }
                    } else {
                        match_pos_ = (ch == '"') ? 1 : 0;  // 失配：引号可作为新模式起点
                    }
                }
                break;
            }
            case State::kExpectColon:
                if (ch == ':') {
                    state_ = State::kExpectQuote;
                } else if (!isspace((unsigned char)ch)) {
                    state_ = State::kScanKey;  // 非目标键（如值恰为 "md"）：回退继续扫
                    match_pos_ = (ch == '"') ? 1 : 0;
                }
                break;
            case State::kExpectQuote:
                if (ch == '"') {
                    state_ = State::kInString;
                } else if (!isspace((unsigned char)ch)) {
                    state_ = State::kScanKey;  // "md":null 等非字符串值：容忍并继续扫
                    match_pos_ = (ch == '"') ? 1 : 0;
                }
                break;
            case State::kInString:
                if (ch == '"') {
                    state_ = State::kDone;
                    done_ = true;
                } else if (ch == '\\') {
                    state_ = State::kEscape;
                } else {
                    Write(ch, out);
                }
                break;
            case State::kEscape:
                switch (ch) {
                    case '"':
                        Write('"', out);
                        state_ = State::kInString;
                        break;
                    case '\\':
                        Write('\\', out);
                        state_ = State::kInString;
                        break;
                    case '/':
                        Write('/', out);
                        state_ = State::kInString;
                        break;
                    case 'b':
                        Write('\b', out);
                        state_ = State::kInString;
                        break;
                    case 'f':
                        Write('\f', out);
                        state_ = State::kInString;
                        break;
                    case 'n':
                        Write('\n', out);
                        state_ = State::kInString;
                        break;
                    case 'r':
                        Write('\r', out);
                        state_ = State::kInString;
                        break;
                    case 't':
                        Write('\t', out);
                        state_ = State::kInString;
                        break;
                    case 'u':
                        uni_len_ = 0;
                        state_ = State::kUnicode;
                        break;
                    default:
                        Write(ch, out);  // 宽容处理非法转义
                        state_ = State::kInString;
                        break;
                }
                break;
            case State::kUnicode: {
                int v = HexVal(ch);
                if (v < 0) {
                    failed_ = true;
                    break;
                }
                uni_buf_[uni_len_++] = (char)ch;
                if (uni_len_ < 4)
                    break;
                uint32_t cp = 0;
                for (int k = 0; k < 4; k++)
                    cp = (cp << 4) | (uint32_t)HexVal(uni_buf_[k]);
                uni_len_ = 0;
                if (pending_high_ != 0) {
                    if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        cp = 0x10000 + ((pending_high_ - 0xD800) << 10) +
                             (cp - 0xDC00);  // 代理对合并
                        pending_high_ = 0;
                        WriteCodepoint(cp, out);
                    } else {
                        WriteCodepoint(0xFFFD, out);  // 孤立高代理
                        pending_high_ = 0;
                        if (cp < 0xD800 || cp > 0xDFFF)
                            WriteCodepoint(cp, out);
                        else if (cp >= 0xD800 && cp <= 0xDBFF)
                            pending_high_ = cp;
                        else
                            WriteCodepoint(0xFFFD, out);
                    }
                } else if (cp >= 0xD800 && cp <= 0xDBFF) {
                    pending_high_ = cp;  // 高代理：等待低代理
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    WriteCodepoint(0xFFFD, out);  // 孤立低代理
                } else {
                    if (cp != 0)
                        WriteCodepoint(cp, out);  // NUL 不写入（文本读取按 \0 保护）
                }
                state_ = State::kInString;
                break;
            }
            default:
                break;
        }
    }

    void WriteCodepoint(uint32_t cp, FILE* out) {
        if (cp < 0x80) {
            Write((char)cp, out);
        } else if (cp < 0x800) {
            Write((char)(0xC0 | (cp >> 6)), out);
            Write((char)(0x80 | (cp & 0x3F)), out);
        } else if (cp < 0x10000) {
            Write((char)(0xE0 | (cp >> 12)), out);
            Write((char)(0x80 | ((cp >> 6) & 0x3F)), out);
            Write((char)(0x80 | (cp & 0x3F)), out);
        } else {
            Write((char)(0xF0 | (cp >> 18)), out);
            Write((char)(0x80 | ((cp >> 12) & 0x3F)), out);
            Write((char)(0x80 | ((cp >> 6) & 0x3F)), out);
            Write((char)(0x80 | (cp & 0x3F)), out);
        }
    }

    void Write(char ch, FILE* out) {
        out_buf_[out_len_++] = ch;
        if (out_len_ == out_buf_.size())
            Flush(out);
    }

    void Flush(FILE* out) {
        // SD 写失败（卡满/写错误）必须向上传递：否则下载"假完成"，
        // 落盘的是空文件/残缺文件还被当作可读
        if (out_len_ > 0 && out != nullptr &&
            fwrite(out_buf_.data(), 1, out_len_, out) != out_len_) {
            failed_ = true;
        }
        out_len_ = 0;
    }

    static int HexVal(char c) {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    }

    char pattern_[32] = {};
    size_t pattern_len_ = 0;
    size_t key_len_ = 0;
    State state_ = State::kScanKey;
    size_t match_pos_ = 0;
    char uni_buf_[4] = {};
    int uni_len_ = 0;
    uint32_t pending_high_ = 0;
    // 落盘缓冲放堆上（任务栈仅 8KB）：8KB 连续写让 FatFS 按多扇区连续落盘，
    // 写调用次数比 512B 缓冲少 16 倍，SD SPI 低时钟时差距尤其明显
    std::vector<char> out_buf_ = std::vector<char>(8192);
    size_t out_len_ = 0;
    bool done_ = false;
    bool failed_ = false;
};

HttpResult FetchBookContent(long id, const std::string& destPath,
                            const std::function<void(int percent)>& on_progress,
                            const std::function<bool()>& should_abort) {
    if (!NetworkReady())
        return HttpResult::NetworkError;
    char url[128];
    snprintf(url, sizeof(url), "%s/books/%ld", kApiBase, id);

    auto network = Board::GetInstance().GetNetwork();
    auto http = network->CreateHttp(0);
    http->SetTimeout(30000);
    http->SetHeader("Authorization", "Bearer " + GetDeviceMac());
    if (!http->Open("GET", url)) {
        ESP_LOGE(TAG, "GET %s open failed", url);
        return HttpResult::NetworkError;
    }
    int status = http->GetStatusCode();
    if (status != 200) {
        ESP_LOGE(TAG, "GET %s -> %d", url, status);
        return status == 401 ? HttpResult::Unauthorized : HttpResult::ServerError;
    }

    // 响应体总长（含 JSON 包裹）：用于折算下载进度；未知时回传 -1
    const size_t total_len = http->GetBodyLength();
    size_t received = 0;
    int last_percent = -2;

    std::string tmp = destPath + ".part";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (f == nullptr) {
        // errno 定位：2=ENOENT(目录缺失/名字非法) 13=EACCES(写保护) 28=ENOSPC(卡满) 5=EIO(卡 IO)
        // 16=ENFILE(句柄耗尽)
        ESP_LOGE(TAG, "open %s failed (errno=%d)", tmp.c_str(), errno);
        return HttpResult::ServerError;
    }
    if (on_progress)
        on_progress(total_len > 0 ? 0 : -1);

    JsonStringExtractor extractor("md");
    // 网络读缓冲放堆上（任务栈仅 8KB）：8KB 减半 TLS 读取系统调用次数
    std::vector<char> read_buf(8192);
    char* buf = read_buf.data();
    bool ok = false;
    // 看门狗：大文件（≥256KB）进度停滞 120s 强制中止。防服务端慢流/卡顿下载
    // 永久占住同步任务（外层 Read 已有 30s 无数据超时，此兜底覆盖「30s 内恰好
    // 滴进一点数据」的病态慢流）。每收到 32KB 打一行速率日志，定位下载慢的量级
    const int64_t start_us = esp_timer_get_time();
    int64_t last_percent_us = start_us;
    size_t last_diag = 0;
    const bool percent_watchdog_armed = total_len >= 256 * 1024;
    while (true) {
        int got = http->Read(buf, read_buf.size());
        if (got > 0) {
            received += (size_t)got;
            const int64_t now_us = esp_timer_get_time();
            if (received - last_diag >= 32 * 1024) {
                last_diag = received;
                ESP_LOGI(TAG, "book %ld downloading: %u/%u bytes, %lld s", id, (unsigned)received,
                         (unsigned)total_len, (long long)((now_us - start_us) / 1000000LL));
            }
            if (on_progress && total_len > 0) {
                int percent = (int)((received * 100) / total_len);
                if (percent > 99)
                    percent = 99;  // 100 留给最终落盘成功
                if (percent != last_percent) {
                    last_percent = percent;
                    last_percent_us = now_us;
                    on_progress(percent);
                }
            }
            if (percent_watchdog_armed && now_us - last_percent_us >= 120 * 1000000LL) {
                ESP_LOGE(TAG, "GET %s stalled: no progress in 120s at %u bytes", url,
                         (unsigned)received);
                fclose(f);
                remove(tmp.c_str());
                return HttpResult::NetworkError;
            }
            ok = extractor.Feed(buf, (size_t)got, f);
            if (ok)
                break;
            if (should_abort && should_abort()) {
                // 退出阅读/新一轮同步请求中止：放弃本次下载，任务尽快回到主循环退出
                ESP_LOGW(TAG, "book %ld download aborted by stop at %u bytes", id,
                         (unsigned)received);
                fclose(f);
                remove(tmp.c_str());
                return HttpResult::NetworkError;
            }
        } else if (got == 0) {
            break;  // EOF
        } else {
            ESP_LOGE(TAG, "GET %s read error", url);
            fclose(f);
            remove(tmp.c_str());
            return HttpResult::NetworkError;
        }
    }
    fclose(f);
    if (!ok || extractor.Failed()) {
        ESP_LOGE(TAG, "md field not captured from %s", url);
        remove(tmp.c_str());
        return HttpResult::ServerError;
    }
    remove(destPath.c_str());
    if (rename(tmp.c_str(), destPath.c_str()) != 0) {
        ESP_LOGE(TAG, "rename %s failed (errno=%d)", tmp.c_str(), errno);
        remove(tmp.c_str());
        return HttpResult::ServerError;
    }
    struct stat st;
    size_t saved = (stat(destPath.c_str(), &st) == 0) ? (size_t)st.st_size : 0;
    ESP_LOGI(TAG, "book %ld content saved: %s (%u bytes)", id, destPath.c_str(), (unsigned)saved);
    return HttpResult::Ok;
}

// ============================================================================
// 文件名
// ============================================================================

static std::string SanitizeFileName(const std::string& title) {
    std::string out;
    out.reserve(title.size());
    for (char c : title) {
        unsigned char uc = (unsigned char)c;
        if (uc < 0x20 || uc == 0x7F)
            continue;  // 控制字符
        if (strchr("\\/:*?\"<>|", c) != nullptr) {
            out.push_back('_');
            continue;
        }
        out.push_back(c);
        if (out.size() >= 96)
            break;  // 控制总长度（FatFs 长名上限 255 字节）
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
        out.pop_back();
    return out;
}

static std::string MakeBookFileName(const BookMeta& b) {
    std::string name = std::to_string(b.id) + "_";
    std::string title = SanitizeFileName(b.title);
    if (title.empty())
        title = "book";
    name += title;
    name += ".md";
    return name;
}

// ============================================================================
// 番茄整书下载登记（番茄 App 移交阅读器前调用，见 docs/番茄小说接入方案设计-v2.md）
// ============================================================================

HttpResult DownloadFanqieBook(long id, const std::string& title, std::string& dest_path,
                              const std::function<void(int percent)>& on_progress,
                              const std::function<bool()>& should_abort) {
    dest_path.clear();
    // 独立目录：主书架对账（删除/目录扫描兜底）只作用于 kBookDir，不会波及
    std::string file_name = std::to_string(id) + "_";
    std::string safe_title = SanitizeFileName(title);
    if (safe_title.empty())
        safe_title = "book";
    file_name += safe_title;
    file_name += ".md";

    // 建目录（已存在时 mkdir 返回 EEXIST，忽略）
    mkdir(kFanqieDir, 0777);

    dest_path = std::string(kFanqieDir) + "/" + file_name;
    struct stat st;
    if (stat(dest_path.c_str(), &st) != 0 || st.st_size == 0) {
        // 未落盘（或空文件）：走云内容下发链路下载（与主书架同一接口，仅限书单外，
        // 服务端按 books 表 id 直接下发；番茄书已从 GET /books 过滤但 :id 可访问）
        HttpResult r = FetchBookContent(id, dest_path, on_progress, should_abort);
        if (r != HttpResult::Ok) {
            dest_path.clear();
            return r;
        }
    }

    // 登记 manifest（source='fanqie'）：进度上报/打开定位走既有水位链路；
    // 已有记录（幂等重下/改名）则仅更新 title/file
    std::lock_guard<std::mutex> lock(s_manifest_mutex);
    std::vector<LocalBook> books = LoadManifestLocked();
    LocalBook* lb = nullptr;
    for (auto& cand : books) {
        if (cand.source == "fanqie" && cand.id == id) {
            lb = &cand;
            break;
        }
    }
    if (lb == nullptr) {
        LocalBook nb;
        nb.id = id;
        nb.title = title;
        nb.file = file_name;
        nb.source = "fanqie";
        books.push_back(std::move(nb));
    } else {
        lb->title = title;
        lb->file = file_name;
    }
    if (!SaveManifestLocked(books)) {
        ESP_LOGW(TAG, "fanqie manifest save failed (errno=%d) — file stays on SD", errno);
    }
    return HttpResult::Ok;
}

// ============================================================================
// 同步任务编排
// ============================================================================

Sync& Sync::GetInstance() {
    static Sync instance;
    return instance;
}

void Sync::Emit(std::function<void()> ui) {
    uint32_t g = gen_.load();
    Application::GetInstance().Schedule([this, g, ui]() {
        if (g != gen_.load())
            return;  // StopAsync/重启后：过期回调丢弃
        ui();
    });
}

void Sync::Start(const Callbacks& cbs) {
    gen_.store(gen_.load() + 1);  // 新会话：旧会话在途 UI 回调全部失效
    {
        std::lock_guard<std::mutex> lock(cbs_mutex_);
        cbs_ = cbs;
    }
    if (task_ != nullptr && !stopping_.load()) {
        // 任务健康存活（理论上仅在未 StopAsync 的重复 Start 出现）：复用并重触发
        pending_full_sync_ = false;
        xEventGroupSetBits(evt_, kBitEntry);
        return;
    }
    if (task_ != nullptr) {
        // 上一会话正在收尾：等待其退出（最长 10s）。StopAsync 已置 stopping_，
        // 在途下载读到数据后即中止（FetchBookContent should_abort），通常 <1s
        // 退出；超过 10s 仍未退出说明阻塞处不可中断（如 SD 卡写挂死），放弃本次
        // 同步（下轮触发补同步）
        for (int i = 0; i < 1000 && task_ != nullptr; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (task_ != nullptr) {
            ESP_LOGW(TAG, "previous sync task still draining, skip this session");
            return;
        }
    }
    stopping_.store(false);
    phase_ = Phase::kCheck;
    pending_full_sync_ = false;
    evt_ = xEventGroupCreate();
    if (xTaskCreatePinnedToCore(TaskEntry, "dolphink", 8192, this, 2, &task_, 1) != pdPASS) {
        ESP_LOGE(TAG, "create dolphink task failed");
        task_ = nullptr;
        vEventGroupDelete(evt_);
        evt_ = nullptr;
        return;
    }
    // 关键：新建任务后必须触发首轮同步（绑定检查 → 拉书单 → 发布书架 → 增量下载）。
    // 此前只在"复用已存活任务"分支设置 kBitEntry，新建分支漏发导致任务在
    // kCheck 阶段永久空转，书架永远停留在本地 manifest（首装表现为"暂无云端书籍"）。
    xEventGroupSetBits(evt_, kBitEntry);
}

void Sync::StopAsync() {
    gen_.store(gen_.load() + 1);  // 在途 UI 回调失效
    stopping_.store(true);
    if (task_ != nullptr) {
        xEventGroupSetBits(evt_, kBitStop);
        // 不等待：任务可能阻塞在最长 30s 的 HTTP 上，主任务（退出应用路径）不可被拖住
    }
    {
        std::lock_guard<std::mutex> lock(cbs_mutex_);
        cbs_ = Callbacks{};
    }
}

void Sync::RequestRetry() {
    if (task_ != nullptr && !stopping_.load())
        xEventGroupSetBits(evt_, kBitEntry);
}

void Sync::RequestUpload() {
    if (task_ != nullptr && !stopping_.load())
        xEventGroupSetBits(evt_, kBitUpload);
}

void Sync::TaskEntry(void* arg) { static_cast<Sync*>(arg)->TaskLoop(); }

void Sync::TaskLoop() {
    ESP_LOGI(TAG, "sync task started");
    while (true) {
        uint32_t bits = xEventGroupWaitBits(evt_, kBitsAny, pdTRUE, pdFALSE, pdMS_TO_TICKS(10000));
        if (bits & kBitStop)
            break;
        bool entry = (bits & kBitEntry) != 0;
        bool upload = (bits & kBitUpload) != 0;
        if (!entry && !upload) {
            // 超时唤醒：绑定页周期重查；离线进入后等待联网补同步
            if (phase_ == Phase::kBindWait) {
                entry = true;
            } else if (phase_ == Phase::kRunning && pending_full_sync_ && NetworkReady()) {
                entry = true;
            }
        }
        if (entry) {
            if (phase_ == Phase::kCheck || phase_ == Phase::kBindWait) {
                DoBindingCheck();
            } else {
                RunFullSync();
            }
        } else if (upload && phase_ == Phase::kRunning) {
            RunUpload();
        }
        // 栈水位监控（空闲水位越小越接近栈溢出）：后台任务栈溢出会破坏相邻堆块
        // 元数据，表现为之后任意任务 malloc 时 Guru Meditation StoreProhibited，
        // 且元数据指针落在 0xa5a5a5a5 任务栈填充区——本日志用于锁定溢出任务
        ESP_LOGI(TAG, "sync stack HWM: %u", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    }
    ESP_LOGI(TAG, "sync task exit");
    {
        std::lock_guard<std::mutex> lock(cbs_mutex_);
        cbs_ = Callbacks{};
    }
    stopping_.store(false);
    // 先清 evt_ 再清 task_：Start 的收尾自旋以 task_ == nullptr 为信号，
    // 之后才会创建新会话的事件组，顺序颠倒会导致新事件组被误删
    if (evt_ != nullptr) {
        vEventGroupDelete(evt_);
        evt_ = nullptr;
    }
    task_ = nullptr;
    vTaskDelete(nullptr);
}

void Sync::EmitBound() {
    Emit([this]() {
        std::lock_guard<std::mutex> lock(cbs_mutex_);
        if (cbs_.onBound)
            cbs_.onBound();
    });
}

void Sync::EmitUnbound(bool networkOk) {
    Emit([this, networkOk]() {
        std::lock_guard<std::mutex> lock(cbs_mutex_);
        if (cbs_.onUnbound)
            cbs_.onUnbound(networkOk);
    });
}

void Sync::EmitBooksSynced(int added, int updated, int removed) {
    Emit([this, added, updated, removed]() {
        std::lock_guard<std::mutex> lock(cbs_mutex_);
        if (cbs_.onBooksSynced)
            cbs_.onBooksSynced(added, updated, removed);
    });
}

void Sync::EmitShelfChanged() {
    Emit([this]() {
        std::lock_guard<std::mutex> lock(cbs_mutex_);
        if (cbs_.onShelfChanged)
            cbs_.onShelfChanged();
    });
}

void Sync::HandleUnbound() {
    SaveBoundFlag(false);
    EmitUnbound(true);
}

void Sync::DoBindingCheck() {
    bool bound = false;
    if (NetworkReady()) {
        HttpResult r = FetchBindingStatus(bound);
        if (r == HttpResult::Ok) {
            SaveBoundFlag(bound);
        } else if (r == HttpResult::Unauthorized) {
            bound = false;  // /status 本就无需绑定，401 仅在 MAC 缺失/非法时出现：防御处理
            SaveBoundFlag(false);
        } else {
            // 网络/服务器异常：以本地缓存放行（离线可用），联网后补同步
            if (LoadBoundFlag()) {
                phase_ = Phase::kRunning;
                pending_full_sync_ = true;
                EmitBound();
            } else {
                phase_ = Phase::kBindWait;
                EmitUnbound(true);
            }
            return;
        }
    } else {
        if (LoadBoundFlag()) {
            phase_ = Phase::kRunning;
            pending_full_sync_ = true;
            EmitBound();
        } else {
            phase_ = Phase::kBindWait;
            EmitUnbound(false);
        }
        return;
    }

    if (bound) {
        phase_ = Phase::kRunning;
        EmitBound();
        RunFullSync();
    } else {
        phase_ = Phase::kBindWait;
        EmitUnbound(true);
    }
}

void Sync::RunFullSync() {
    // pending_full_sync_ 由 RunBookSync 管理：成功清零，失败置位 →
    // TaskLoop 的 10s 超时唤醒自动重试，直到成功或退出应用
    RunBookSync();
    RunUpload();
}

void Sync::RunBookSync() {
    if (!NetworkReady() || phase_ != Phase::kRunning)
        return;
    pending_full_sync_ = false;  // 本轮开始：失败路径重新置位，由 10s 周期重试
    std::vector<BookMeta> server_books;
    HttpResult r = FetchBookList(server_books);
    if (r == HttpResult::Unauthorized) {
        // 绑定被解除/换绑：回绑定页（接口文档第 2 节）
        phase_ = Phase::kBindWait;
        HandleUnbound();
        return;
    }
    if (r != HttpResult::Ok) {
        pending_full_sync_ = true;  // 网络/服务器异常：联网后自动重试
        return;
    }
    s_synced_once.store(true);  // 书单拉取成功（供 UI 区分"同步中"与"云端无书"）

    // 确保云端书籍目录存在（绝对路径 mkdir，EEXIST 视为成功）
    if (mkdir(kBookDir, 0775) != 0 && errno != EEXIST) {
        ESP_LOGE(TAG, "mkdir %s failed (errno=%d) — 后续下载必然失败", kBookDir, errno);
    }

    // 线程约束：manifest 互斥锁绝不在网络 IO 期间持有（主任务退出阅读器时会在
    // MarkLocalProgress 中短暂取锁，持锁下载会把主任务卡在网络超时上）。
    // 流程：锁内快照 → 锁外下载 → 锁内合并回写（重新加载，保留并发写入的水位）。

    // 1) 先按服务端书单 + 本地落盘情况发布书架：已下载=下划线，未下载=待下载。
    //    "已下载"以文件在盘为准（manifest 可能丢失），manifest 版本一致也视为就绪。
    std::vector<LocalBook> local = LoadManifest();
    {
        std::vector<ShelfItem> items;
        for (const auto& sb : server_books) {
            ShelfItem it;
            it.id = sb.id;
            it.file = MakeBookFileName(sb);
            it.title = sb.title.empty() ? DeriveTitleFromFile(it.file) : sb.title;
            const LocalBook* lb = nullptr;
            for (const auto& cand : local) {
                if (cand.id == sb.id) {
                    lb = &cand;
                    break;
                }
            }
            const bool manifest_current = (lb != nullptr && lb->updatedAt == sb.updatedAt);
            const bool file_ok =
                BookFileExists(it.file) && (lb == nullptr || lb->updatedAt == sb.updatedAt);
            it.state = (manifest_current || file_ok) ? BookState::kReady : BookState::kPending;
            it.lastRead = (lb != nullptr) ? lb->lastRead : 0;
            items.push_back(std::move(it));
        }
        // 书架完全镜像云端书单：服务端已删除的书不展示（文件由下方删除对账清理）。
        // 顺序在设备端稳定排序，不镜像服务端返回顺序（避免同步周期间书架跳动）。
        // 首发布 pending 优先：待下载的新书置顶立即可见，下载完成后由
        // RefreshLocalShelf 恢复「最近阅读优先」常规排序
        SortShelfItems(items, true);
        PublishShelf(std::move(items));
        EmitShelfChanged();
    }

    // 2) 增量下载：逐本刷新「下载中 / 进度 / 完成」。
    // 每本书开始前检查停止标志：退出阅读/新一轮同步会作废本轮会话，剩余书
    // 不再启动下载，任务尽快退出（曾因下载循环不检查停止位导致任务永久
    // draining，后续会话全部 skipped、书架丢新书）
    int added = 0, updated = 0;
    bool unbound = false;
    bool download_failed = false;
    std::vector<long> ok_ids;  // 本轮确认已落盘的 id
    for (const auto& sb : server_books) {
        if (stopping_.load()) {
            download_failed = true;
            break;
        }
        const LocalBook* lb = nullptr;
        for (const auto& cand : local) {
            if (cand.id == sb.id) {
                lb = &cand;
                break;
            }
        }
        const std::string new_file = MakeBookFileName(sb);
        const std::string new_path = std::string(kBookDir) + "/" + new_file;
        // 跳过条件：manifest 版本一致，或文件已在盘上且非过期版本
        // （manifest 丢失时凭盘上文件跳过，避免重复下载）
        const bool manifest_current = (lb != nullptr && lb->updatedAt == sb.updatedAt);
        const bool file_ok =
            BookFileExists(new_file) && (lb == nullptr || lb->updatedAt == sb.updatedAt);
        if (manifest_current || file_ok) {
            ok_ids.push_back(sb.id);  // 已就绪，无需下载
            continue;
        }

        // 下载中：先置 0%，随后按 10% 跳变刷新（e-paper 重绘昂贵，做粒度节流）
        UpdateShelfItemState(sb.id, BookState::kDownloading, 0);
        EmitShelfChanged();
        int last_bucket = 0;
        HttpResult cr = FetchBookContent(
            sb.id, new_path,
            [&](int percent) {
                if (percent < 0) {
                    // 服务端未给 Content-Length：只显示“下载中”，不显示百分比
                    if (UpdateShelfItemState(sb.id, BookState::kDownloading, -1))
                        EmitShelfChanged();
                    return;
                }
                int bucket = (percent / 10) * 10;
                if (bucket == last_bucket)
                    return;
                last_bucket = bucket;
                UpdateShelfItemState(sb.id, BookState::kDownloading, bucket);
                EmitShelfChanged();
            },
            [this]() { return stopping_.load(); });
        if (cr == HttpResult::Unauthorized) {
            unbound = true;
            break;
        }
        if (cr != HttpResult::Ok) {
            // 单本失败不阻塞其它书：回到待下载，不登记 manifest（下轮重试）
            download_failed = true;
            UpdateShelfItemState(sb.id, BookState::kPending, 0);
            EmitShelfChanged();
            continue;
        }
        if (lb != nullptr && lb->file != new_file) {
            remove((std::string(kBookDir) + "/" + lb->file).c_str());  // 书名变化删旧文件
        }
        ok_ids.push_back(sb.id);
        UpdateShelfItemState(sb.id, BookState::kReady, 0);
        EmitShelfChanged();
        if (lb == nullptr)
            added++;
        else
            updated++;
    }
    if (unbound) {
        phase_ = Phase::kBindWait;
        HandleUnbound();
        return;
    }

    // 3) 删除对账：本地完全镜像云端——
    //    a) 服务端已删除的书：删本地文件（连同 .idx 页表缓存）与 manifest 记录；
    //    b) 同 id 的旧版本残留（如书名变更前的旧文件）：当前版本已在盘上时删除，
    //       当前版本尚未下载成功时暂留旧版（保证可读），待下载完成后下轮清理。
    //    manifest 丢失的孤儿文件由目录扫描兜底。
    int removed = 0;
    {
        auto on_server = [&](long id) {
            for (const auto& sb : server_books) {
                if (sb.id == id)
                    return true;
            }
            return false;
        };
        // a) manifest 记录中不在服务端书单的 → 删文件
        //    番茄书（source='fanqie'）不在 GET /books 书单里，跳过对账
        std::vector<LocalBook> local = LoadManifest();
        for (const auto& lb : local) {
            if (lb.source == "fanqie")
                continue;
            if (on_server(lb.id))
                continue;
            const std::string path = std::string(kBookDir) + "/" + lb.file;
            if (remove(path.c_str()) == 0 || errno == ENOENT) {
                remove((path + ".idx").c_str());  // 页表缓存一并清理
                removed++;
                ESP_LOGI(TAG, "book deleted on server: id=%ld file=%s removed", lb.id,
                         lb.file.c_str());
            } else {
                ESP_LOGW(TAG, "remove %s failed (errno=%d) — keep for next sync", path.c_str(),
                         errno);
            }
        }
        // b) 目录扫描兜底：孤儿文件清理 + 同 id 旧版本残留清理
        for (const auto& [id, file] : ScanBookFiles()) {
            const std::string path = std::string(kBookDir) + "/" + file;
            if (!on_server(id)) {
                if (remove(path.c_str()) == 0) {
                    remove((path + ".idx").c_str());
                    ESP_LOGI(TAG, "orphan book file removed: id=%ld file=%s", id, file.c_str());
                }
                continue;
            }
            // 服务端在售书：文件名与当前书名派生名不一致 → 旧版本残留
            const BookMeta* sb = nullptr;
            for (const auto& cand : server_books) {
                if (cand.id == id) {
                    sb = &cand;
                    break;
                }
            }
            const std::string expected = MakeBookFileName(*sb);
            if (file == expected)
                continue;  // 当前版本，保留
            if (!BookFileExists(expected))
                continue;  // 当前版本未就绪：暂留旧版保证可读
            if (remove(path.c_str()) == 0) {
                remove((path + ".idx").c_str());
                removed++;
                ESP_LOGI(TAG, "stale version removed: id=%ld file=%s (current=%s)", id,
                         file.c_str(), expected.c_str());
            } else {
                ESP_LOGW(TAG, "remove stale %s failed (errno=%d)", path.c_str(), errno);
            }
        }
    }

    // 4) 合并回写 manifest：本轮下载成功或文件已在盘上的书都登记
    //    （保留阅读期间更新的水位/脏标记）；服务端已删除且文件已不在盘上的记录移除
    {
        std::lock_guard<std::mutex> lock(s_manifest_mutex);
        std::vector<LocalBook> merged = LoadManifestLocked();
        bool changed = false;
        for (const auto& sb : server_books) {
            bool downloaded = false;
            for (long id : ok_ids) {
                if (id == sb.id) {
                    downloaded = true;
                    break;
                }
            }
            const std::string file = MakeBookFileName(sb);
            LocalBook* lb = nullptr;
            for (auto& cand : merged) {
                if (cand.id == sb.id) {
                    lb = &cand;
                    break;
                }
            }
            if (lb == nullptr) {
                // 无登记：本轮下载成功、或文件已在盘上（manifest 持久化失败自愈）才登记
                if (!downloaded && !BookFileExists(file))
                    continue;
                LocalBook nb;
                nb.id = sb.id;
                nb.title = sb.title;
                nb.file = file;
                nb.updatedAt = sb.updatedAt;
                nb.progress = sb.progress;  // 初次落库：服务端进度即水位（打开时定位）
                nb.dirty = false;
                merged.push_back(std::move(nb));
                changed = true;
            } else {
                // 仅在确认重新落盘时更新 title/file（文件名由 title 派生，
                // 下载失败时二者必须保持旧值一致）
                if (downloaded) {
                    lb->updatedAt = sb.updatedAt;
                    lb->file = file;
                    lb->title = sb.title;
                    changed = true;
                }
                if (sb.progress > lb->progress + 0.0005f) {
                    lb->progress = sb.progress;
                    changed = true;
                }
            }
        }
        // 删除对账：移除服务端已删除且文件已不在盘上的 manifest 记录
        // （文件删除失败仍在盘上的保留，下次同步重试删除）
        const size_t before = merged.size();
        merged.erase(std::remove_if(merged.begin(), merged.end(),
                                    [&](const LocalBook& b) {
                                        // 番茄书不在服务端书单：只要文件还在盘上就保留记录
                                        if (b.source == "fanqie")
                                            return false;
                                        for (const auto& sb : server_books) {
                                            if (sb.id == b.id)
                                                return false;
                                        }
                                        return !BookFileExists(b.file);
                                    }),
                     merged.end());
        if (merged.size() != before)
            changed = true;
        if (changed && !SaveManifestLocked(merged)) {
            ESP_LOGE(TAG,
                     "manifest save FAILED (errno=%d) — books stay on SD, "
                     "shelf self-heals from dir scan",
                     errno);
        }
    }
    if (download_failed)
        pending_full_sync_ = true;  // 有书未下载成功：10s 后自动重试
    // 书架最终态 = manifest ∪ 盘上文件（RefreshLocalShelf 自愈），
    // 单本下载失败且无旧文件的书不会展示，下轮重试。
    // onBooksSynced 回调固定刷新书架，仅在有增删/更新时弹通知。
    RefreshLocalShelf();
    EmitBooksSynced(added, updated, removed);
}

void Sync::RunUpload() {
    if (!NetworkReady() || phase_ != Phase::kRunning)
        return;
    // 逐条上传：锁内取快照 → 锁外 PUT → 锁内核对清除（绝不在网络 IO 期间持锁，
    // 避免阻塞主任务的 MarkLocalProgress）
    while (true) {
        long id = 0;
        float progress = 0.0f;
        {
            std::lock_guard<std::mutex> lock(s_manifest_mutex);
            std::vector<LocalBook> local = LoadManifestLocked();
            bool found = false;
            for (const auto& b : local) {
                if (b.dirty) {
                    id = b.id;
                    progress = b.progress;
                    found = true;
                    break;
                }
            }
            if (!found)
                return;
        }

        HttpResult r = PushProgress(id, progress);
        if (r == HttpResult::Unauthorized) {
            phase_ = Phase::kBindWait;
            HandleUnbound();
            return;
        }
        if (r != HttpResult::Ok)
            return;  // 网络/服务器错误：保留脏标记下次再传

        ESP_LOGI(TAG, "progress uploaded: id=%ld progress=%.3f", id, progress);
        std::lock_guard<std::mutex> lock(s_manifest_mutex);
        std::vector<LocalBook> local = LoadManifestLocked();
        for (auto& b : local) {
            if (b.id == id) {
                // 上传期间水位又被抬高（继续阅读）：保留脏标记，下一轮传新值
                if (b.progress <= progress + 0.0005f)
                    b.dirty = false;
                break;
            }
        }
        SaveManifestLocked(local);
    }
}

// ============================================================================
// 独立进度补传（番茄离线阅读场景，见 dolphink_sync.h StartProgressFlush 声明）
// ============================================================================

static std::atomic<bool> s_progress_flush_active{false};

static void ProgressFlushTaskEntry(void*) {
    // 等待联网（上限 10 分钟，1s 步进）：离线阅读结束后回网即自动补传。
    // 期间 Sync 任务被拉起（进云端书架）则退出，由其 RunUpload 接管
    for (int i = 0; i < 600 && !NetworkReady(); ++i) {
        if (Sync::GetInstance().TaskRunning())
            break;
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    while (NetworkReady() && !Sync::GetInstance().TaskRunning()) {
        // 锁内取快照 → 锁外 PUT → 锁内核对清除（与 RunUpload 同款：
        // 绝不在网络 IO 期间持 manifest 锁，避免阻塞主任务的 MarkLocalProgress）
        long id = 0;
        float progress = 0.0f;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(s_manifest_mutex);
            std::vector<LocalBook> local = LoadManifestLocked();
            for (const auto& b : local) {
                if (b.dirty) {
                    id = b.id;
                    progress = b.progress;
                    found = true;
                    break;
                }
            }
        }
        if (!found)
            break;
        if (PushProgress(id, progress) != HttpResult::Ok)
            break;  // 网络/服务器错误：保留脏标记，下次进度保存/进应用再试
        ESP_LOGI(TAG, "progress flushed (standalone): id=%ld progress=%.3f", id, progress);
        std::lock_guard<std::mutex> lock(s_manifest_mutex);
        std::vector<LocalBook> local = LoadManifestLocked();
        for (auto& b : local) {
            if (b.id == id) {
                // 上传期间水位又被抬高（继续阅读）：保留脏标记，下一轮传新值
                if (b.progress <= progress + 0.0005f)
                    b.dirty = false;
                break;
            }
        }
        SaveManifestLocked(local);
    }
    s_progress_flush_active.store(false);
    // 任务函数绝不 return 遗漏 vTaskDelete（dolphink_sync.cc 惯例）
    vTaskDelete(nullptr);
}

void StartProgressFlush() {
    if (Sync::GetInstance().TaskRunning())
        return;  // Sync 任务在跑：其 RunUpload 已覆盖（含联网后补传）
    if (s_progress_flush_active.exchange(true))
        return;  // 已有 flush 在等待联网/上传中，本次 no-op
    if (xTaskCreatePinnedToCore(ProgressFlushTaskEntry, "dphk_pflush", 6144, nullptr, 2, nullptr,
                                1) != pdPASS) {
        s_progress_flush_active.store(false);
        ESP_LOGW(TAG, "progress flush task create failed");
    }
}

}  // namespace dolphink
