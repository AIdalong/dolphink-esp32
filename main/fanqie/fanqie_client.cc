#include "fanqie_client.h"

#include <esp_log.h>
#include <esp_netif.h>
#include <cJSON.h>
#include <cctype>
#include <functional>
#include <memory>
#include <mutex>
#include "board.h"
#include "system_info.h"

#define TAG "Fanqie"

namespace fanqie {

// 设备 MAC（大写冒号格式），与服务端 dolphink_sync 上报口径一致
static std::string GetDeviceMac() {
    std::string mac = SystemInfo::GetMacAddress();
    for (auto& c : mac)
        c = toupper((unsigned char)c);
    return mac;
}

// 接口基线与 dolphink 云同步一致（域名备案期间曾走 IP 直连，现恢复域名）
static const char* kApiBase = "https://www.dolphink.fun/dolphink/api/device/fanqie";

bool NetworkReady() {
    esp_netif_t* netif = esp_netif_get_default_netif();
    if (netif == nullptr)
        return false;
    esp_netif_ip_info_t info = {};
    return esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0;
}

// 统一请求模板（移植 dolphink_sync.cc DoRequest）：MAC Bearer 鉴权 + 共享
// keep-alive HttpClient（组件销毁竞态规避 + 省 TCP 建连），互斥串行化。
// POST/PUT 一律经 SetContent 声明 Content-Length（有 body=N，无 body=0）：
// 底层 HttpClient 对未 SetContent 的 POST 走 Transfer-Encoding: chunked，
// 但终止块（Write(0)）无人发送，服务端按语义等 body 结束导致请求挂起超时；
// 带 body 的 config/sync POST 正常、无 body 的 cache POST 卡死即此差异。
static HttpResult DoRequest(const char* method, const std::string& url,
                            const std::function<void(Http*)>& setup, int timeout_ms, int& status,
                            std::string* body_out, std::string body = "") {
    status = -1;
    if (!NetworkReady())
        return HttpResult::NetworkError;
    static std::mutex s_http_mutex;
    static std::unique_ptr<Http> s_http;  // Http 为 NetworkInterface 抽象返回的实现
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
    if (strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0) {
        http->SetContent(std::move(body));
    }
    if (!http->Open(method, url)) {
        ESP_LOGE(TAG, "%s %s open failed", method, url.c_str());
        return HttpResult::NetworkError;
    }
    status = http->GetStatusCode();
    if (body_out != nullptr)
        *body_out = http->ReadAll();
    ESP_LOGI(TAG, "%s %s -> %d", method, url.c_str(), status);
    if (status >= 200 && status < 300)
        return HttpResult::Ok;
    if (status == 401)
        return HttpResult::LoginRequired;  // 设备未绑定：按过期引导重扫
    if (status == 404)
        return HttpResult::NotFound;
    if (status == 429)
        return HttpResult::QueueBusy;
    return HttpResult::ServerError;
}

// 解析 login_required 语义（§2.4/§11.4：登录过期与风控统一此口径）。
// 仅 2xx 响应携带该字段；返回 true 表示调用方应切回登录二维码页。
static bool IsLoginRequired(const std::string& body) {
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr)
        return false;
    cJSON* v = cJSON_GetObjectItem(root, "login_required");
    const bool required = cJSON_IsBool(v) && cJSON_IsTrue(v);
    cJSON_Delete(root);
    return required;
}

// cached 字段字符串 → 枚举值（未知值按 none 处理）
static int ParseCached(const cJSON* item) {
    cJSON* v = cJSON_GetObjectItem(item, "cached");
    if (!cJSON_IsString(v) || v->valuestring == nullptr)
        return 0;
    const std::string s = v->valuestring;
    if (s == "converting")
        return 1;
    if (s == "ready")
        return 2;
    if (s == "failed")
        return 3;
    return 0;
}

static void CopyString(const cJSON* item, const char* key, std::string& out) {
    cJSON* v = cJSON_GetObjectItem(item, key);
    if (cJSON_IsString(v) && v->valuestring != nullptr)
        out = v->valuestring;
}

HttpResult GetLoginStatus(bool& login, std::string& nickname) {
    login = false;
    nickname.clear();
    int status = -1;
    std::string body;
    HttpResult r =
        DoRequest("GET", std::string(kApiBase) + "/status", nullptr, 10000, status, &body);
    if (r != HttpResult::Ok)
        return r;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr)
        return HttpResult::ServerError;
    cJSON* v = cJSON_GetObjectItem(root, "login");
    login = cJSON_IsBool(v) && cJSON_IsTrue(v);
    if (login)
        CopyString(root, "nickname", nickname);
    cJSON_Delete(root);
    return HttpResult::Ok;
}

HttpResult GetLoginQr(std::string& qr_content) {
    qr_content.clear();
    int status = -1;
    std::string body;
    HttpResult r =
        DoRequest("GET", std::string(kApiBase) + "/login/qr", nullptr, 10000, status, &body);
    if (r != HttpResult::Ok)
        return r;
    if (IsLoginRequired(body))
        return HttpResult::LoginRequired;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr)
        return HttpResult::ServerError;
    CopyString(root, "qr_content", qr_content);
    cJSON_Delete(root);
    return qr_content.empty() ? HttpResult::ServerError : HttpResult::Ok;
}

HttpResult GetLoginState(std::string& state, std::string& nickname) {
    state.clear();
    nickname.clear();
    int status = -1;
    std::string body;
    HttpResult r =
        DoRequest("GET", std::string(kApiBase) + "/login/state", nullptr, 10000, status, &body);
    if (r != HttpResult::Ok)
        return r;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr)
        return HttpResult::ServerError;
    CopyString(root, "state", state);
    CopyString(root, "nickname", nickname);
    cJSON_Delete(root);
    return state.empty() ? HttpResult::ServerError : HttpResult::Ok;
}

HttpResult GetShelf(int page, int page_size, std::vector<ShelfBook>& books, int& total,
                    bool& has_more) {
    books.clear();
    total = 0;
    has_more = false;
    int status = -1;
    std::string body;
    char path[128];
    snprintf(path, sizeof(path), "%s/shelf?page=%d&page_size=%d", kApiBase, page, page_size);
    HttpResult r = DoRequest("GET", path, nullptr, 15000, status, &body);
    if (r != HttpResult::Ok)
        return r;
    if (IsLoginRequired(body))
        return HttpResult::LoginRequired;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr)
        return HttpResult::ServerError;
    // 分页字段：旧服务端不下发 total/has_more。total 缺失置 0；has_more 缺失
    // 时按 total 推导（page*page_size<total），两者都缺失按 false（末页语义）
    cJSON* v = cJSON_GetObjectItem(root, "total");
    if (cJSON_IsNumber(v))
        total = (int)v->valuedouble;
    v = cJSON_GetObjectItem(root, "has_more");
    if (cJSON_IsBool(v)) {
        has_more = cJSON_IsTrue(v);
    } else if (total > 0) {
        has_more = page * page_size < total;
    }
    cJSON* arr = cJSON_GetObjectItem(root, "books");
    if (cJSON_IsArray(arr)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach (item, arr) {
            ShelfBook b;
            CopyString(item, "book_id", b.book_id);
            CopyString(item, "title", b.title);
            CopyString(item, "author", b.author);
            b.cached = ParseCached(item);
            if (!b.book_id.empty())
                books.push_back(std::move(b));
        }
    }
    cJSON_Delete(root);
    return HttpResult::Ok;
}

HttpResult GetCover(const std::string& book_id, std::string& bmp) {
    bmp.clear();
    int status = -1;
    std::string body;
    HttpResult r = DoRequest("GET", std::string(kApiBase) + "/cover/" + book_id, nullptr, 15000,
                             status, &body);
    if (r != HttpResult::Ok)
        return r;
    // 服务端 404 = 封面缺失（设备显示占位框，§6.5）
    bmp = std::move(body);
    return HttpResult::Ok;
}

HttpResult GetBookDetail(const std::string& book_id, BookDetail& detail) {
    detail = BookDetail{};
    detail.book_id = book_id;
    int status = -1;
    std::string body;
    HttpResult r =
        DoRequest("GET", std::string(kApiBase) + "/book/" + book_id, nullptr, 15000, status, &body);
    if (r != HttpResult::Ok)
        return r;
    if (IsLoginRequired(body))
        return HttpResult::LoginRequired;
    cJSON* root = cJSON_Parse(body.c_str());
    if (root == nullptr)
        return HttpResult::ServerError;
    CopyString(root, "title", detail.title);
    CopyString(root, "author", detail.author);
    CopyString(root, "intro", detail.intro);
    CopyString(root, "last_error", detail.last_error);
    cJSON* v = cJSON_GetObjectItem(root, "chapter_count");
    if (cJSON_IsNumber(v))
        detail.chapter_count = (long)v->valuedouble;
    v = cJSON_GetObjectItem(root, "word_count");
    if (cJSON_IsNumber(v))
        detail.word_count = (long)v->valuedouble;
    // books_id 是 64 位数字 ID，服务端可能下发布 number 或 string（防 JSON 精度丢失），都接受
    v = cJSON_GetObjectItem(root, "books_id");
    if (cJSON_IsNumber(v)) {
        detail.books_id = (long)v->valuedouble;
    } else if (cJSON_IsString(v) && v->valuestring != nullptr && v->valuestring[0] != '\0') {
        detail.books_id = atol(v->valuestring);
    }
    v = cJSON_GetObjectItem(root, "progress");
    if (cJSON_IsNumber(v))
        detail.progress = (float)v->valuedouble;
    // 缓存进度（cached=converting 时下发；设计文档 §11 待定项，缺失则 UI 回退省略提示）
    v = cJSON_GetObjectItem(root, "chapter_done");
    if (cJSON_IsNumber(v))
        detail.chapter_done = (int)v->valuedouble;
    v = cJSON_GetObjectItem(root, "chapter_total");
    if (cJSON_IsNumber(v))
        detail.chapter_total = (int)v->valuedouble;
    detail.cached = ParseCached(root);
    cJSON_Delete(root);
    return HttpResult::Ok;
}

HttpResult TriggerCache(const std::string& book_id) {
    int status = -1;
    std::string body;
    HttpResult r = DoRequest(
        "POST", std::string(kApiBase) + "/book/" + book_id + "/cache",
        [](Http* h) { h->SetHeader("Content-Type", "application/json"); }, 15000, status, &body);
    if (r != HttpResult::Ok)
        return r;
    if (IsLoginRequired(body))
        return HttpResult::LoginRequired;
    return HttpResult::Ok;
}

HttpResult Logout() {
    int status = -1;
    std::string body;
    HttpResult r = DoRequest(
        "POST", std::string(kApiBase) + "/logout",
        [](Http* h) { h->SetHeader("Content-Type", "application/json"); }, 10000, status, &body);
    if (r != HttpResult::Ok && r != HttpResult::ServerError)
        return r;
    return HttpResult::Ok;  // 登出尽力而为：失败下次进入再试
}

}  // namespace fanqie
