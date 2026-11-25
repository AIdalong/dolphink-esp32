#pragma once
// ============================================================================
// Dolphink 云端同步模块（设备端接口，见 docs/设备端接口文档.md；
// 域名备案期间接口临时走 IP 直连，备案通过后恢复域名）
//
// 设备以 MAC 鉴权（Authorization: Bearer AA:BB:CC:DD:EE:FF），无需 JWT。
// 本模块为纯逻辑层（无 LVGL 依赖），UI 由 CustomEpdDisplay 经回调呈现；
// 回调统一经 Application::Schedule 投递到主任务执行（与微信读书同模式）。
//
// 同步策略（双向“最大进度获胜”水位合并）：
//  1. 绑定态：本地 NVS("dolphink"/"bound") 缓存。联网时以服务端 /status 为准
//     （未绑定/401 → 本地清除）；无网络时用本地缓存放行（离线可继续使用）。
//  2. 进 App：绑定检查 → 先显示书架 → 后台同步：
//     GET /books 拉服务端书单（云端为唯一事实源，本地完全镜像）：
//       - 服务端有、本地无            → 下载 GET /books/:id 存为
//                                       /sdcard/云端书籍/<id>_<书名>.md
//       - updatedAt 变化（内容更新）  → 重新下载覆盖（书名变化时删旧文件）
//       - 服务端 progress 高于本地水位 → 更新本地水位（下次打开生效）
//       - 服务端已删除的书            → 删除本地文件（连同 .idx 页表缓存）与 manifest 记录
//       - 同 id 旧版本残留文件        → 当前版本落盘后删除（历史版本不残留）
//  3. 阅读进度：本地 NVS("reader") 逐页保存不变；退出阅读器时若本地折算
//     进度高于水位 → 更新水位 + 置脏（manifest），后台 PUT /books/:id/progress。
//     上传失败保留脏标记，下次进应用/退出阅读器再试。
//  4. 打开云端书时：本地页码折算进度 与 水位 取大者定位（网页端/设备端互通）。
//  5. 全部网络操作在独立后台任务执行，UI 永不等待网络（书架先行，完成后刷新）。
// ============================================================================

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <stdint.h>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace dolphink {

// 设备 API base（域名备案期间曾临时走 IP 直连，备案通过后恢复域名）
extern const char* kApiBase;

extern const char kBookDir[];       // "/sdcard/云端书籍"
extern const char kManifestPath[];  // "/sdcard/云端书籍/manifest.dat"（.dat 不进书架扫描）
extern const char kFanqieDir[];     // "/sdcard/番茄书籍"（番茄书独立目录，避免主书架对账删除）

enum class HttpResult { Ok, NetworkError, Unauthorized, ServerError };

// 服务端书籍元数据（GET /books）
struct BookMeta {
    long id = 0;
    std::string title;
    std::string updatedAt;
    float progress = 0.0f;  // 0~1
};

// manifest 中的一条云端书（本地落盘 + 进度水位）
struct LocalBook {
    long id = 0;
    std::string title;      // 书名（服务端 title；离线时用于书架展示）
    std::string file;       // 相对 source 所属目录 的文件名（fanqie → kFanqieDir，其余 → kBookDir）
    std::string updatedAt;  // 内容版本（服务端 updatedAt）
    float progress = 0.0f;  // 双向合并水位（设备/网页已知最大进度）
    bool dirty = false;     // progress 待上传
    long lastRead = 0;      // 最近一次阅读保存进度的 unix 秒（书架排序用；旧 manifest 缺省 0）
    std::string source;     // 书籍来源："upload"（缺省，旧记录无此字段）/ "fanqie"
};

// 书架条目状态（书架只展示云端书籍）
enum class BookState {
    kPending,      // 服务端有、本地尚未落盘（等待下载）
    kDownloading,  // 正在下载（percent 有效）
    kReady,        // 已下载完成（书架标题加下划线）
};

// 书架条目快照（供 UI 渲染；由同步任务维护）
struct ShelfItem {
    long id = 0;
    std::string title;
    std::string file;  // 相对 kBookDir 的文件名（kReady 时可打开）
    BookState state = BookState::kPending;
    int percent = 0;    // 下载进度 0~100（kDownloading 有效）；-1 表示总长未知
    long lastRead = 0;  // 最近阅读时间（书架按此倒序；0 = 未读过，垫底按 id 升序）
};

// ---- 本地绑定态（NVS "dolphink"/"bound"）----
bool LoadBoundFlag();
void SaveBoundFlag(bool bound);

// 设备 MAC，大写冒号格式 AA:BB:CC:DD:EE:FF（服务端会再归一化）
std::string GetDeviceMac();

// ---- manifest 读写（内部互斥，可跨任务调用）----
std::vector<LocalBook> LoadManifest();
bool FindBookByPath(const std::string& fullPath, LocalBook& out);
// 进度水位合并：fraction 高于当前水位才更新并置 dirty，随后触发后台上传
void MarkLocalProgress(const std::string& fullPath, float fraction);

// 独立进度补传（番茄离线阅读场景）：用户只进番茄 App 阅读、不进云端书架时，
// Sync 任务不运行，退出阅读后的脏水位无人上传。本入口起一次性后台任务等待
// 联网（上限 10 分钟）后逐条 PUT 脏进度；期间 Sync 任务被拉起则自动退出
// （其 RunUpload 已覆盖）。幂等防重入：已有 flush 任务存活时 no-op（任务
// 结束后下次 MarkLocalProgress / 进番茄 App 会重新触发）。
void StartProgressFlush();

// ---- 书架快照（线程安全，UI 主任务调用）----
// 由 manifest 本地重建书架（无网络操作，进入应用时先展示已下载的书）
void RefreshLocalShelf();
// 取当前书架快照（UI 渲染用）
std::vector<ShelfItem> SnapshotShelf();
// 是否已成功拉取过一次云端书单（UI 区分"正在同步"与"云端暂无书籍"）
bool HasSyncedOnce();

// 联网判定：默认 netif 已获取 IP
bool NetworkReady();

// ---- HTTP 设备端接口（阻塞，仅限后台同步任务调用）----
HttpResult FetchBindingStatus(bool& bound);              // GET /status
HttpResult FetchBookList(std::vector<BookMeta>& books);  // GET /books
// GET /books/:id → 流式写文件；on_progress 回报 0~100（总长未知时传 -1）。
// should_abort 每读到一段数据后检查，返回 true 立即中止（清理 .part，返回
// NetworkError）；大文件（≥256KB）内置进度停滞看门狗（120s 未涨 1% 强制中止）。
// 防 slow-loris 式慢流下载永久占住同步任务——曾致退出后任务永久 draining，
// 后续会话全部 skipped、书架丢新书
HttpResult FetchBookContent(long id, const std::string& destPath,
                            const std::function<void(int percent)>& on_progress = nullptr,
                            const std::function<bool()>& should_abort = nullptr);
HttpResult PushProgress(long id, float progress);  // PUT /books/:id/progress

// 番茄整书下载并登记（见 docs/番茄小说接入方案设计-v2.md）：
// 下载 GET /books/:id 到 kFanqieDir/<id>_<title>.md 并登记 manifest
// （source='fanqie'，排除在主书架展示与对账删除之外）。文件已在盘时跳过
// 下载直接登记返回。阻塞，仅限后台任务调用；on_progress 0~100（未知 -1）。
HttpResult DownloadFanqieBook(long id, const std::string& title, std::string& dest_path,
                              const std::function<void(int percent)>& on_progress = nullptr,
                              const std::function<bool()>& should_abort = nullptr);

// 会议转写上传（POST /meetings，接口文档第 7 节）：AI 录音结束时整篇上传一次，
// 独立一次性后台任务执行（转录期间 Sync 任务已停止，互不影响）。
// recorded_at_utc 为录音开始时间（ISO 8601 UTC，时钟未同步时传空则不携带该字段）；
// duration_sec 为会议时长秒数（未知传 -1 则不携带）。超长转写按服务端上限截断。
// 上传失败仅记日志（转写文件保留在 SD 卡）；结果经回调在主任务通知，回调可为空。
void StartMeetingUpload(const std::string& transcript_path, const std::string& recorded_at_utc,
                        int duration_sec, const std::function<void(bool ok)>& on_done);

// 首页仪表盘数据（GET /dashboard：属地天气 + 农历 + 黄历，见 docs/设备端接口文档.md 第 6 节）
struct DashboardInfo {
    std::string city;        // 属地城市（内网且服务端未配置兜底时为空）
    std::string weather;     // 天气现象（晴/多云…；服务端天气异常时为空）
    int temp = 0;            // 当前气温 ℃
    int humidity = -1;       // 相对湿度 %（服务端未下发/异常为 -1，渲染端隐藏湿度）
    std::string lunar_text;  // 拼装好的农历行（"农历八月廿八 · 丙午年"）
    std::string yi;          // 黄历宜（空格分隔，最多 3 项）
    std::string ji;          // 黄历忌（空格分隔，最多 3 项）
};

HttpResult FetchDashboard(DashboardInfo& out);  // GET /dashboard

// 屏保 dashboard 缓存（NVS "dolphink"/"ss_dash"，deep sleep 待机跨重启读取，
// §3.3）：正常运行时主页 dashboard 拉取成功即保存；待机快速唤醒读取后经
// SetScreensaverDashboard 注入屏保页，天气/农历不因重启变占位文案
void SaveDashboardCache(const DashboardInfo& info);
bool LoadDashboardCache(DashboardInfo& out);

// 魔法书签（POST /bookmarks，接口文档第 10 节）：把当前阅读页正文上传服务端，
// 服务端每日汇总生成「书签日记」。阻塞，仅后台任务调用；
// 60 秒内同一本书重复上传相同内容返回 409，按成功处理（防连按）。
HttpResult UploadBookmark(long book_id, const std::string& content, float progress);

// 魔法书签上传入口：独立一次性后台任务执行，结果经 Application::Schedule
// 在主任务回调 on_done（Ok = 200/201/409）。
void StartBookmarkUpload(long book_id, const std::string& content, float progress,
                         const std::function<void(HttpResult result)>& on_done);

// 自定义屏保（GET /screensaver + GET /dashboard，接口文档第 6/11 节）。
// BMP 落盘路径与版本校验文件（CRC32）：
extern const char kScreensaverBmpPath[];   // "/sdcard/screensaver/screensaver.bmp"
extern const char kScreensaverMetaPath[];  // "/sdcard/screensaver/screensaver.meta"

// 进入屏保页触发一次：后台任务下载/校验更新屏保 BMP（分块下载，on_status 上报
// 检查/下载进度/结果文本，空串保留给调用方自行隐藏；每次经 Application::Schedule
// 在主任务回调），并拉取默认页信息（城市天气/农历/黄历，离线为空）；
// 结果经 Application::Schedule 在主任务回调：
//   has_image：结束后 TF 卡上存在屏保 BMP；updated：本次是否重新下载了新图
void StartScreensaverSync(
    const std::function<void(bool has_image, bool updated, const DashboardInfo& info)>& on_ready,
    const std::function<void(const std::string& status)>& on_status);

// 屏保同步同步版（关机切屏保专用，终帧一次成型）：在调用方任务内联执行一次
// 图片/仪表盘同步。离线（NetworkReady=false）直接返回 false，沿用 SD 缓存渲染；
// timeout_ms 限 HTTP 单次操作超时。终态写入 *updated/*info，返回 = TF 卡上是否
// 存在可用屏保图（与异步 on_ready 回调参数语义一致）
bool ScreensaverSyncOnce(bool* updated, DashboardInfo* info, int timeout_ms);

// 待办事项（GET /todos，接口文档第 8 节）：未完成待办 + 今日已完成数。
// 服务端只读（勾选/删除只能在网页端或经语音 MCP 完成），设备端仅展示。
struct TodoEntry {
    long id = 0;
    std::string content;
};

HttpResult FetchTodos(std::vector<TodoEntry>& todos, int& done_today);  // GET /todos（阻塞）
// 上次成功同步的待办本地缓存（NVS "dolphink"/"todo_cache"），离线进入待办页展示；
// 无缓存返回 false
bool LoadTodoCache(std::vector<TodoEntry>& todos);

// 进入待办页时触发一次云端待办拉取：独立一次性后台任务执行 GET /todos，
// 结果经 Application::Schedule 在主任务回调 on_done(result, todos, done_today)。
void StartTodoFetch(const std::function<void(HttpResult result, std::vector<TodoEntry> todos,
                                             int done_today)>& on_done);

// 设备端上报待办状态（PATCH /todos/:id/status，接口文档 8.1）：
// done=true 标记完成 / false 恢复未完成。阻塞，仅后台任务调用。
HttpResult UpdateTodoStatus(long id, bool done);

// 待办状态离线队列：修改先落本地（NVS "dolphink"/"todo_dirty"，同 id 后写覆盖前写），
// 联网后后台逐条 PATCH，成功即从队列移除；失败保留待下次重试。
// QueueTodoStatus 追加/合并队列并自动触发一次上传尝试（内部幂等防重入）。
void QueueTodoStatus(long id, bool done);
// 网络恢复/进入待办页时触发一次队列 flush（离线时静默保留队列）
void StartTodoStatusSync();
// 该待办是否在离线状态队列中尚未上报（用于过滤刷新结果，避免已勾选条目被旧数据带回）
bool IsTodoStatusPending(long id);

// 首页信息联网更新（成功后本开机周期内不再重复）：后台任务等待联网 →
// GET /dashboard → 经 Application::Schedule 在主任务回调 on_update(天气行,
// 农历黄历文本, 原始数据)。原始 DashboardInfo 供屏保默认页预填（进入屏保
// 立即有城市/天气/农历/黄历）。未绑定（401）/网络不可达时静默放弃并允许
// 重试，UI 保持默认占位文案。阻塞仅发生在本任务内。
void StartHomeDashboardUpdate(
    const std::function<void(const std::string& weather_line, const std::string& almanac_text,
                             const DashboardInfo& info)>& on_update);

// 首页信息拉取失败后重试（典型场景：开机进入配网，等联网超时后任务放弃，
// 配网成功时由板级调用补拉）。复用首次 StartHomeDashboardUpdate 注册的回调；
// 未注册过回调或上次任务已在等待/成功时为 no-op。
void RetryHomeDashboardUpdate();

// 设备配置云同步（每次开机联网后一次）：POST /config/sync 双向同步音量、
// 晃动翻页开关与关机时长。请求携带本机当前值 + 上次同步的服务端版本
// base_version，响应携带最终生效值与新版本号；冲突由服务端裁决（详见实现处
// 注释）。差异项落 NVS，音量经 AudioCodec::Start() 在音频启动时生效，
// 关机时长冷生效（下次开机）。
// 独立一次性后台任务，失败静默（下个开机周期重试）。
void StartDeviceConfigSync();

// 关机时长（秒）：日常无人操作自动关机与配网模式超时关机共用。
// NVS "dolphink"/"shutdown_sec"，云端可个性化配置，默认 600。开机初始化时读取。
int GetShutdownSec();

// 屏保模式（1~4：图片/时间/温湿度/阅读记录）：NVS "dolphink"/"ss_mode"，
// 云端 config sync 下发，冷生效，默认 1。越界值按 1 处理。开机初始化时读取。
int GetScreensaverMode();

// 屏保恢复上下文：自动关机跳屏保前记录"进入屏保前的页面"，开机/退出待机后
// 按此一次性回跳（详见 board OnShutdownRequest 与 OnAssetsApplied 的 §恢复 注释）。
// NVS "dolphink"/"ss_resume_*"，跨 deep sleep 与真关机均有效。
enum class SsResumePage : uint8_t {
    None = 0,        // 无记录
    Book = 1,        // 本地文本书（云端书架/番茄书）：path + book_id，进度走水位链路
    Epub = 2,        // EPUB（微信读书移交书）：path，OpenEpubBook 内建章/页恢复
    FanqieShelf = 3  // 番茄书架/详情/登录页：重启番茄应用回到其书架入口
};
bool SaveSsResumeCtx(SsResumePage page, long long book_id, const std::string& path);
bool LoadSsResumeCtx(SsResumePage& page, long long& book_id, std::string& path);
void ClearSsResumeCtx();

// 屏保模式四阅读记录（GET /reading/stats，docs/289需求文档.md §4.3.2）。
// 服务端只给秒数，"X小时Y分钟"等文本由渲染端格式化
struct ReadingStats {
    int today_sec = 0;              // 今日阅读秒数
    int streak_current = 0;         // 连续阅读天数
    int total_sec = 0;              // 累计阅读秒数
    std::string recent_title;       // 最近在读书名（空 = 暂无阅读记录）
    double recent_progress = -1.0;  // 最近在读进度 0~1（<0 = 无进度，隐藏进度条）
    // ---- 屏保模式四底图页新增字段（2.8.10 增量，见 docs/289需求文档.md §4.3.3；
    //      服务端缺省时保持安全默认，渲染端显示 0/隐藏）----
    int total_days = 0;               // 累计有阅读的天数
    int finished_books = 0;           // 读完的书本数
    int month_sec = 0;                // 本月阅读秒数
    int month_delta_pct = INT32_MIN;  // 本月环比上月百分比（正=多 负=少，INT32_MIN=服务端
                                      // null/未提供 → 渲染端隐藏该行）
    int today_rank = 0;               // 今日阅读时长排名（1 起，0 = 未上榜/未提供）
    std::string today_top_title;      // 今日阅读时长最长的书名（空 = 无；2026-11-09
                                      // 起固件不再渲染，保留解析兼容）
    int today_top_sec = 0;            // 今日阅读时长最长的书的秒数（同上，不渲染）
};

HttpResult FetchReadingStats(ReadingStats& out);  // GET /reading/stats

// 阅读记录同步拉取（关机切屏保模式四专用）：离线返回 false（调用方回退缓存
// 数据）。HTTP 超时 10s（内部 FetchReadingStats 同款）
bool GetReadingStatsSync(ReadingStats* out);

// 屏保模式四数据刷新：一次性后台任务拉 GET /reading/stats，结果经主任务回调
// （on_done 在 Application::Schedule 上下文执行）。失败静默（渲染端用缓存兜底）；
// 已有同任务在飞时跳过本次触发
void StartReadingStatsFetch(const std::function<void(const ReadingStats&)>& on_done);

// 阅读会话批量上报（POST /reading/sync，docs/289需求文档.md §4.3.1）。
// 请求体由 reading_session 模块拼装；响应体（accepted/duplicated/rejected）
// 原样返回给调用方解析。阻塞，仅后台任务调用。
HttpResult PostReadingSync(const std::string& json_body, std::string& response_body);

// ---------------------------------------------------------------------------
// 阅读页语音跳转（GET /reading/voice-jump，接口文档 §13 / 方案文档 §7）：
// 一次调用双重职责——上报当前阅读上下文（bookId/updatedAt/总页数/当前页，
// 服务端据此换算页码意图）+ 轮询拉取跳转指令。设备 PTT 开始即以 1s 间隔调用。
// 指令消费即作废（服务端内存槽原子取走），传输失败不重试，用户重说一次。
// ---------------------------------------------------------------------------

// 响应 status 字段语义（§7 注意事项 3）
enum class VoiceJumpStatus {
    kJump,             // 本次有指令
    kWaiting,          // 语音链路处理中（服务端轮次 processing）
    kNoJump,           // 本轮语音已处理但未产生指令（下一次轮询返回一次即清除；
                       // 设备端防御：窗口启动 3s 内到达视为上轮残留，忽略不收窗）
    kVersionMismatch,  // 指令因书籍版本不一致被拦截（防御性，理论上不出现）
    kSpeechTimeout,    // 语音链路超时未到，设备可轻提示后提前结束窗口
};

// 跳转指令（status=kJump 时有效）。坐标与分页无关（§6.1）：
// 优先 offset（md 文件 utf8 字节偏移），percent（全书 utf8 字节百分比 0~1）兜底
struct VoiceJumpCommand {
    long book_id = 0;
    std::string book_updated_at;
    std::string pos_type;   // "offset" | "percent"
    long pos_value = 0;     // offset 字节偏移（type=offset 有效）
    double percent = -1.0;  // 兜底坐标 0~1（type=percent 或 offset 缺失时使用）
    std::string snippet;    // 命中上下文片段（仅日志观测用）
};

// 阻塞单次轮询。total_pages 页表未就绪时传 0（服务端对页码意图回「稍后再试」，
// chapter/plot 不受影响）；current_page 传 1 起的人类页码。未知 status 值按
// kWaiting 处理（窗口继续，到期自然收尾）。
HttpResult FetchVoiceJump(long book_id, const std::string& updated_at, int total_pages,
                          int current_page, VoiceJumpStatus& status, VoiceJumpCommand& cmd);

// ---- 同步任务编排 ----
class Sync {
public:
    struct Callbacks {
        std::function<void()> onBound;  // 绑定确认（本地缓存或服务端确认）→ 显示书架
        std::function<void(bool networkOk)> onUnbound;  // 未绑定/解绑 → 显示绑定页
        std::function<void(int added, int updated, int removed)>
            onBooksSynced;                     // 书籍同步完成（含删除对账）→ 通知+刷新书架
        std::function<void()> onShelfChanged;  // 书架状态变化（下载中/进度/完成）→ 重绘书架
    };
    static Sync& GetInstance();

    // 幂等：任务未运行则创建并触发进 App 同步；已运行则更新回调并再触发一次
    void Start(const Callbacks& cbs);
    // 退出应用：置停止位（不阻塞等待网络请求收尾）；此后 UI 回调经代数守卫自动丢弃
    void StopAsync();
    void RequestRetry();   // 绑定页拨轮按下：立即重查绑定
    void RequestUpload();  // 退出阅读器：后台上传脏进度
    // 同步任务是否存活（StartProgressFlush 用它避免与 RunUpload 双写）；
    // task_ 跨线程无锁读与 RequestUpload 同款，属良性竞态
    bool TaskRunning() const { return task_ != nullptr && !stopping_.load(); }

private:
    Sync() = default;
    void TaskLoop();
    void DoBindingCheck();  // /status → 绑定页或书架（+书籍同步）
    void RunFullSync();     // 书单同步 + 脏进度上传
    void RunBookSync();     // 拉书单、增量下载、进度水位合并
    void RunUpload();       // 上传全部脏进度
    static void TaskEntry(void* arg);

    // UI 回调投递（经 Application::Schedule 到主任务，代数守卫丢弃过期回调）
    void Emit(std::function<void()> ui);
    void EmitBound();
    void EmitUnbound(bool networkOk);
    void EmitBooksSynced(int added, int updated, int removed);
    void EmitShelfChanged();  // 书架状态变化 → 重绘（无通知）
    // 绑定被解除/换绑的统一收尾：清本地绑定态 + 发 onUnbound
    void HandleUnbound();

    enum class Phase { kCheck, kBindWait, kRunning };
    EventGroupHandle_t evt_ = nullptr;
    TaskHandle_t task_ = nullptr;
    std::atomic<bool> stopping_{false};  // StopAsync 已发出、任务收尾中
    std::atomic<uint32_t> gen_{0};       // Start/StopAsync 递增；过期 UI 回调丢弃
    Phase phase_ = Phase::kCheck;
    bool pending_full_sync_ = false;  // 离线进入（本地已绑定）→ 联网后补一次完整同步
    Callbacks cbs_;
    std::mutex cbs_mutex_;
};

}  // namespace dolphink
