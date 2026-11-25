#pragma once
// ============================================================================
// 番茄小说设备端客户端（接口规格见 docs/番茄小说接入方案设计-v2.md §6）
//
// 鉴权与 dolphink 云同步模块一致：Authorization: Bearer <MAC>（服务端
// requireDeviceAuth 按 MAC → user 关联番茄账号，设备不持有番茄 session）。
//
// 线程约束：所有函数阻塞（含网络 IO 与 JSON 解析），仅限番茄 App 的
// worker 任务调用，禁止在 LVGL 任务 / 主任务 / 按键回调中调用。
// ============================================================================

#include <string>
#include <vector>

namespace fanqie {

enum class HttpResult {
    Ok,             // 2xx
    NetworkError,   // 无网络 / 连接失败
    ServerError,    // 5xx 或响应解析失败
    LoginRequired,  // 服务端下发 login_required: true（番茄登录态过期/风控）
    NotFound,       // 404（封面缺失等）
    QueueBusy,      // 429 队列已满（触发缓存接口专用）
};

// 书架条目（GET /fanqie/shelf）
struct ShelfBook {
    std::string book_id;  // 番茄书 id（数值可能超 int64，按字符串处理）
    std::string title;
    std::string author;
    int cached = 0;     // 0=none 1=converting 2=ready
    long last_read = 0;  // 最近阅读 unix 秒（离线书架排序用；服务端书架恒 0）
};

// 书籍详情（GET /fanqie/book/:bookId）
struct BookDetail {
    std::string book_id;
    std::string title;
    std::string author;
    std::string intro;
    long chapter_count = 0;
    long word_count = 0;
    int cached = 0;          // 0=none 1=converting 2=ready 3=failed
    int chapter_done = -1;   // cached=converting 时缓存进度（已转换章数；未下发为 -1）
    int chapter_total = -1;  // cached=converting 时缓存进度（总章数；未下发为 -1）
    long books_id = 0;       // cached=ready 时下发：云端 books 表 id，用它进阅读器
    float progress = -1.0f;  // cached=ready 时下发（0~1，缺失为 -1）
    std::string last_error;  // cached=failed 时下发
};

// §6.1 登录状态查询（进入 App 时调用一次，避免已登录用户白等二维码页）
HttpResult GetLoginStatus(bool& login, std::string& nickname);

// §6.2 获取登录二维码内容串（设备本地渲染，非 BMP 图片）
HttpResult GetLoginQr(std::string& qr_content);

// §6.3 轮询登录状态（state: "waiting" | "confirmed" | "expired"）
HttpResult GetLoginState(std::string& state, std::string& nickname);

// §6.4 书架（服务端已过滤主书架番茄书，本接口返回番茄书清单）。
// 分页拉取：page 从 1 起；服务端未支持参数时忽略（返回全量/限量首份），
// 未下发 total/has_more 时 total 置 0、has_more 置 false（末页语义，兼容旧服务端）。
HttpResult GetShelf(int page, int page_size, std::vector<ShelfBook>& books, int& total,
                    bool& has_more);

// §6.5 封面 BMP（≤320x440 竖版 8bpp 4 阶灰度，编码与屏保同一套）
HttpResult GetCover(const std::string& book_id, std::string& bmp);

// §6.6 书籍详情
HttpResult GetBookDetail(const std::string& book_id, BookDetail& detail);

// §6.7 触发缓存全书（202=入队 200=已就绪 429=队列忙）
HttpResult TriggerCache(const std::string& book_id);

// §6.8 退出登录（删除服务端 fanqie_accounts 记录；番茄侧不主动注销）
HttpResult Logout();

// 联网判定（默认 netif 已获取 IP）；worker 每轮取命令前检查，离线快速失败
bool NetworkReady();

}  // namespace fanqie
