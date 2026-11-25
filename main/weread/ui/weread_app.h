#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "../compat/HalStorage.h"
#include "../core/WeReadBrowse.h"
#include "../core/WeReadClient.h"
#include "../core/WeReadStore.h"
#include "weread_cover_image.h"

class Display;

namespace weread {

class QrImage;

// 微信读书应用：CrossMux WeReadActivity 状态机的 LVGL 移植版。
//
// 线程模型（无触屏，输入只有拨轮 上/下/按 + BOOT 返回）：
// - 协议与网络运行在独立 worker 任务（16KB 栈、低优先级），通过原子变量
//   与 UI 交换命令（op_cmd_）、事件（op_event_）与进度快照；
// - 所有 LVGL 绘制与状态机推进都在 lv_timer（LVGL 主任务）里执行，
//   按键回调只置输入标志，绝不触碰 LVGL。

class WeReadApp {
public:
    static WeReadApp& GetInstance();

    void Start(Display* display);              // 从应用选择器进入
    void StartInBackground(Display* display);  // 主页保留的启动：书架准备分步执行，图标边框显示进度
    void Stop();                               // 退出应用，回应用选择器
    bool IsRunning() const { return running_; }
    bool IsReadingSession() const { return reading_session_; }  // 托管中：移交阅读器，输入归阅读器
    bool IsLaunchPending() const { return launch_step_ != LaunchStep::kNone; }  // 启动序列进行中

    // 启动序列回调（仅 StartInBackground 路径触发）：
    // - progress：书架准备进度（-1=已接收启动，0-100=扫描/渲染进度）
    // - ready：书架就绪，板级应 HideAppSelector（应用自行取消 root 隐藏）
    void SetLaunchProgressCallback(void (*callback)(void* arg, int percent), void* arg) {
        launch_progress_cb_ = callback;
        launch_progress_arg_ = arg;
    }
    void SetLaunchReadyCallback(void (*callback)(void* arg), void* arg) {
        launch_ready_cb_ = callback;
        launch_ready_arg_ = arg;
    }

    // 阅读会话托管：移交阅读器后 weread 隐藏待命（worker 处理进度同步）
    // - 打开书后自动拉云端进度跳转（ApplyRemote 静默）
    // - 退出阅读时上传本地进度（UploadLocal 静默），完成后经 done 回调恢复书架
    void ExitReadingWithSync(const char* bookId, float fraction,
                             uint32_t tocIndex);  // 板级退出阅读时调用
    void ResumeForShelf();  // 同步完成/失败后恢复 UI 并重建书架（板级主任务调用）
    void SetReadingSessionDoneCallback(void (*callback)(void* arg), void* arg) {
        reading_session_done_cb_ = callback;
        reading_session_done_arg_ = arg;
    }

    // 板级按键路由：只置标志，不做任何 LVGL 操作
    void InputNavUp() { input_flags_.fetch_or(kInputUp); }
    void InputNavDown() { input_flags_.fetch_or(kInputDown); }
    void InputPress() { input_flags_.fetch_or(kInputPress); }
    void InputBack() { input_flags_.fetch_or(kInputBack); }

    // 双击 BOOT：书架 <-> 设置页切换。非线程安全，板级需经 Application::Schedule
    // 在主任务调用（内部含 RebuildScreen 重 LVGL 操作）。
    void ToggleSettingsPage();

    // 语音开书钩子（MCP self.book.open 命中微信读书）：登记 bookId，书架就绪
    // （State::Home 且 shelf_open_）后在 UiTick 消费，走与手动点击一致的开书链路：
    // 已缓存整书 → OpenEpubInReader 移交；未缓存 → 联网整书下载完成后移交。
    // 非线程安全：内部持 lvgl_port 递归锁，板级需在主任务调用；须与
    // Start/StartInBackground 配对使用（应用未运行时登记，启动后自动生效）。
    // 书架中找不到该书（未同步/超大书架）时静默放弃，停留在书架由用户手动操作。
    void RequestAutoOpenBook(const char* bookId);

    // 退出回调：板级用它在 Stop 后恢复省电定时器
    void SetStopCallback(void (*callback)(void*), void* arg) {
        stop_cb_ = callback;
        stop_cb_arg_ = arg;
    }

    // 忙闲变化回调：状态机进入/离开作业态（连接/扫码/同步/下载/清理等，见
    // IsBusy）时通知板级。板级据此开/关省电定时器：作业期间不休眠，回到
    // 书架/详情等静止页恢复计时——停在静止页空闲到时照常自动关机。
    // 回调在 LVGL 任务内触发，板级只做轻量的定时器开关
    void SetBusyChangedCallback(void (*callback)(void* arg, bool busy), void* arg) {
        busy_cb_ = callback;
        busy_cb_arg_ = arg;
    }

    // EPUB 打开回调：详情页"阅读"/缓存完成后移交系统阅读器。
    // 在 LVGL 任务内调用，随后应用以非选择器模式退出（输入路由交还阅读器）。
    void SetOpenBookCallback(void (*callback)(void* arg, const char* path), void* arg) {
        open_book_cb_ = callback;
        open_book_cb_arg_ = arg;
    }

    // 进度同步面板入口（板级在阅读器中按下时调用）：
    // 本地进度由板级从 EPUB 当前章/页算出，应用只负责协议与面板交互。
    void StartProgressSync(Display* display, const char* bookId, float fraction, uint32_t tocIndex);

    // 应用远端进度回调：板级负责写回页码并刷新阅读页。
    void SetApplyProgressCallback(void (*callback)(void* arg, const char* bookId, uint32_t tocIndex,
                                                   float chapterFraction),
                                  void* arg) {
        apply_progress_cb_ = callback;
        apply_progress_cb_arg_ = arg;
    }

private:
    WeReadApp() = default;

    enum class State : uint8_t {
        Disclaimer,      // 首次使用免责声明
        Home,            // 书架 / 管理页
        Connecting,      // 建立会话（登录/同步前置）
        Qr,              // 扫码登录
        LoginConfirmed,  // 登录成功过渡
        Syncing,         // 书架同步中
        DetailLoading,   // 书籍详情加载中
        DetailCoverLoading,
        Detail,        // 书籍详情
        Introduction,  // 书籍简介分页
        Downloading,   // 整书缓存中
        Cancelling,    // 取消中
        OpenBook,      // 打开书籍（EPUB 已生成）
        Error,         // 操作失败
        LogoutError,
        ClearingCache,
        CacheCleared,
        CacheClearError,
        ProgressSync,   // 进度同步执行中（网络）
        SyncChoice,     // 进度不一致：选择下载远端 / 上传本地
        SyncNotice,     // 进度同步结果提示
        BrowseLoading,  // 划线/书评缓存中（网络）
        Browse,         // 划线/书评列表
        BrowseText,     // 划线/书评正文
    };
    enum class Job : uint8_t { Sync, Detail, Download, ProgressSync, Browse, ShelfCover };
    enum class DetailAction : uint8_t { Introduction, Read, Cache };
    enum class HomeTab : uint8_t { Shelf, Settings };
    enum class SyncNoticeKind : uint8_t { UpToDate, Applied, Uploaded, RemoteUnavailable };

    static constexpr int kShelfColumns = 3;
    static constexpr int kShelfRows = 3;
    static constexpr int kShelfPerPage = kShelfColumns * kShelfRows;
    static constexpr int kDetailActionCount = 3;
    static constexpr int kManageEntryCount = 3;
    static constexpr int kIntroBytesMax = 64 * 1024;
    static constexpr int kSyncChoiceCount = 2;
    static constexpr int kBrowseVisibleRows = 6;         // 列表可见行数（每行 96px）
    static constexpr int kBrowsePreviewBytes = 66;       // 列表预览截断字节数（约 22 个中文字符）
    static constexpr int kBrowseTextCharsPerPage = 220;  // 正文每页字符数（约 17 行 × 13 字）
    static constexpr int kBrowseTabRefresh = 3;          // 第 4 个标签：重新缓存
    static constexpr int kBrowseTabCount = 4;

    static constexpr uint8_t kInputUp = 1 << 0;
    static constexpr uint8_t kInputDown = 1 << 1;
    static constexpr uint8_t kInputPress = 1 << 2;
    static constexpr uint8_t kInputBack = 1 << 3;

    static constexpr uint8_t kOpCmdNone = 0;
    static constexpr uint8_t kOpCmdBegin = 1;

    // ---- 任务与主循环 ----
    void StartWorker();
    static void WorkerEntry(void* arg);
    void WorkerLoop();
    static void UiTimerEntry(lv_timer_t* timer);
    void UiTick();

    // ---- 状态机（LVGL 任务内调用）----
    void SetState(State state);
    void EnterApp();
    void OpenShelf(bool autoSyncWhenEmpty = true);
    void StartSync();
    void StartJob(Job job);
    void RequestCancel();
    void PollInput();
    void PollOperationEvent();
    void PollProgress();
    void PollAutoOpenBookRequest();  // 消费语音开书请求（书架就绪后一次性生效）
    void AdvanceJob(WeReadClient::Operation::Event event);
    void ActivateHome();
    void OpenDetailFlow();
    void EnterReadingSession();
    void ShowShelfAfterReading();
    // 主页保留的后台启动序列（StartInBackground）：把 OpenShelf 的同步重活
    // （openShelf + 逐本存在性检查）拆到 UiTick 分步执行，期间主页不冻结，
    // 进度经 launch_progress_cb_ 画到图标边框上，就绪后经 launch_ready_cb_ 切换。
    enum class LaunchStep : uint8_t { kNone, kOpenShelf, kScanShelf, kDrawHome };
    void AdvanceLaunch();
    void TakeOverScreen();  // 结束启动序列：取消 root 隐藏并通知板级收起主页
    void NotifyLaunchProgress(int percent);
    LaunchStep launch_step_ = LaunchStep::kNone;
    uint32_t launch_scan_pos_ = 0;  // kScanShelf 分批扫描进度（书架文件行号）
    std::vector<uint32_t> launch_cached_;
    std::vector<uint32_t> launch_uncached_;
    void (*launch_progress_cb_)(void* arg, int percent) = nullptr;
    void* launch_progress_arg_ = nullptr;
    void (*launch_ready_cb_)(void* arg) = nullptr;
    void* launch_ready_arg_ = nullptr;
    void LoadDetailFromCache();
    void BuildShelfDisplayOrder();  // 已缓存整书的书排前（OpenShelf 时重建）
    uint32_t ShelfRowForDisplay(uint32_t displayIndex) const;
    bool ShelfRowCached(uint32_t fileRow) const;
    void ActivateDetailAction();
    void PerformClearCache();
    void TickClearingCache();  // 清理进度 1s 刷新 + 完成检测（UiTick 调用）
    void PerformLogout();
    void RetryJob();
    // 书架封面渐次补拉（crossmux advanceShelfCovers 的移植）：
    // 在 Home 屏空闲时对缺本地图封面的书逐本跑 Kind::ShelfCover 作业
    // （封面专用：优先用书架记录的 coverUrl 直下封面，不拉 /web/book/info）。
    void AdvanceShelfCovers();
    void HandleCoverJobEvent(WeReadClient::Operation::Event event);
    void OpenEpubInReader();        // 移交 EPUB 给系统阅读器后退出
    void Stop(bool toAppSelector);  // toAppSelector=false：移交阅读器，不回选择器
    void EnterSyncPanel();          // 面板模式启动：直接发起 Compare
    void HandleProgressSyncComplete();
    void ApplyRemoteProgress();  // 把远端进度映射回章/页并交给板级
    const char* ErrorMessage() const;

    // ---- 划线/书评（协议与存储见 core/WeReadBrowse.h）----
    void OpenBrowseTab(int tab);         // tab: 0..2 三个列表，kBrowseTabRefresh 表示重新缓存
    void StartBrowseCache();             // 联网缓存整本划线/书评
    bool LoadBrowseCache();              // 读取当前账号的缓存清单
    bool LoadBrowsePage(uint32_t page);  // 打开某页的索引/正文文件
    void EnterBrowseList();              // 用当前缓存清单进入列表页（可为空列表）
    void LoadBrowseNextPage();           // 载入下一页索引，失败进错误屏
    void ScrollBrowseWindow();           // 让 browse_top_ 跟随选中行
    void CloseBrowsePage();
    int BrowseItemCount() const;  // 记录数（还有下一页时 +1）
    const char* BrowseTabTitle() const;
    // 取列表行内容；index == 记录数表示"下一页"占位行
    bool ReadBrowseRow(int index, char* preview, size_t previewSize, char* meta, size_t metaSize);
    void OpenBrowseDetail();                                 // 载入选中条目全文并进正文页
    size_t BrowseTextOffsetForChar(size_t charIndex) const;  // 第 N 个字符的字节偏移
    std::string BrowseTextPageText(int page) const;
    void ClampBrowseTextPages();
    static State StateForJob(Job job);
    static bool IsBusy(State state);
    static bool IsTransient(State state);  // 无输入、自动流转

    // ---- 绘制（weread_screens.cc）----
    void RebuildScreen();
    void ReleasePageCovers();
    void DrawBusy(lv_obj_t* parent, const char* title, const char* hint, bool cancellable);
    void DrawClearingCache(lv_obj_t* parent);
    void DrawDisclaimer(lv_obj_t* parent);
    void DrawHome(lv_obj_t* parent);
    void DrawManageList(lv_obj_t* parent);
    void DrawQr(lv_obj_t* parent);
    void DrawDetail(lv_obj_t* parent);
    void DrawIntroduction(lv_obj_t* parent);
    void DrawDownloading(lv_obj_t* parent);
    void DrawError(lv_obj_t* parent);
    void DrawNotice(lv_obj_t* parent, const char* title, const char* subtitle);
    void DrawSyncChoice(lv_obj_t* parent);
    void DrawSyncNotice(lv_obj_t* parent);
    void DrawBrowse(lv_obj_t* parent);
    void DrawBrowseText(lv_obj_t* parent);
    void RefreshProgress();

    // ---- UI 对象与状态（仅 LVGL 任务访问）----
    Display* display_ = nullptr;
    lv_obj_t* root_ = nullptr;  // 应用根容器（Start 懒创建）
    lv_obj_t* body_ = nullptr;  // 当前屏内容容器（每次状态切换重建）
    lv_obj_t* progress_stage_ = nullptr;
    lv_obj_t* progress_count_ = nullptr;
    lv_obj_t* progress_bar_ = nullptr;
    // 进度屏已显示值（-1=未初始化）：lv_label_set_text 无相同文本短路，
    // 每 tick 无条件 set 会持续整屏失效重绘，饿死 IDLE/音频任务（task_wdt + AFE 缓冲满）
    int progress_shown_stage_ = -1;
    uint32_t progress_shown_completed_ = 0;
    uint32_t progress_shown_total_ = 0;
    lv_timer_t* ui_timer_ = nullptr;
    CoverImage page_covers_[kShelfPerPage];
    CoverImage detail_cover_;
    int covers_page_ = -1;  // 已加载封面的书架页码，-1=无效
    // 书架封面渐次补拉状态（仅 LVGL 任务访问）
    bool cover_job_ = false;           // 后台封面作业进行中（State 仍是 Home）
    bool cover_stopped_ = false;       // 本会话封面补拉已中止（失败/取消/登出）
    int cover_page_ = -1;              // 正在补封面的页首索引，-1=未开始
    int cover_cursor_ = 0;             // 本轮补拉逻辑游标：0 = 当前页首，扫到书架末尾再回绕补齐前段
    char detail_cover_book_[64] = {};  // 已加载详情封面的 bookId
    QrImage* qr_image_ = nullptr;
    void (*stop_cb_)(void*) = nullptr;
    void* stop_cb_arg_ = nullptr;
    void (*busy_cb_)(void*, bool) = nullptr;
    void* busy_cb_arg_ = nullptr;
    bool busy_reported_ = false;  // 上次上报的忙闲（Start 置 true，迫使会话内首次 SetState 必上报）
    void (*open_book_cb_)(void*, const char*) = nullptr;
    void* open_book_cb_arg_ = nullptr;
    // 阅读会话托管
    bool reading_session_ = false;
    bool reading_sync_exit_ =
        false;  // false=打开时同步（完成后留阅读器） true=退出时上传（书架先行，上传后台静默）
    bool exit_sync_background_ = false;  // 退出上传已转后台：作业事件一律静默吞掉，不得路由任何 UI
    void (*reading_session_done_cb_)(void*) = nullptr;
    void* reading_session_done_arg_ = nullptr;
    void (*apply_progress_cb_)(void*, const char*, uint32_t, float) = nullptr;
    void* apply_progress_cb_arg_ = nullptr;
    bool open_after_download_ = false;  // 详情页"阅读"触发的整书下载 → 完成后自动移交阅读器

    // 进度同步面板（从阅读器进入；退出时回阅读器而非应用选择器）
    bool sync_panel_ = false;    // 面板模式：Stop 走 Stop(false)
    bool sync_pending_ = false;  // StartProgressSync 置位，Start 据此走面板流程
    WeReadClient::ProgressSyncMode sync_mode_ = WeReadClient::ProgressSyncMode::Compare;
    int sync_selected_ = 0;
    SyncNoticeKind sync_notice_kind_ = SyncNoticeKind::UpToDate;
    char sync_book_id_[64] = {};
    float sync_local_fraction_ = 0.0f;
    uint32_t sync_local_toc_index_ = 0;

    State state_ = State::Disclaimer;
    Job retry_job_ = Job::Sync;
    HomeTab home_tab_ = HomeTab::Shelf;
    int disclaimer_selected_ = 0;  // 0=取消 1=确认
    int shelf_selected_ = 0;
    int manage_selected_ = 0;
    int detail_selected_ = 0;
    int intro_page_ = 0;
    int intro_page_count_ = 1;
    uint32_t shelf_count_ = 0;
    WeReadStore::ShelfRecord pending_book_{};
    // 语音开书请求（RequestAutoOpenBook 登记，UiTick 消费；lvgl 锁内读写）
    char auto_open_book_id_[64] = {};
    WeReadClient::Error error_ = WeReadClient::Error::Ok;
    WeReadStore::BookDetailHeader detail_{};
    std::string detail_intro_;
    bool detail_loaded_ = false;
    // 清空缓存进度（临时清理任务写原子量，UiTick 1s 读刷新）
    std::atomic<uint32_t> clear_done_{0};
    std::atomic<uint32_t> clear_total_{0};
    std::atomic<bool> clear_finished_{false};
    std::atomic<bool> clear_result_{false};
    uint8_t clear_tick_ = 0;  // 1s 节流计数（UiTick 200ms 周期）
    lv_obj_t* clearing_label_ =
        nullptr;  // 进度 label（RebuildScreen 重建，仅 ClearingCache 态有效）
    bool shelf_open_ = false;
    HalFile shelf_file_;
    // 显示行号 → 书架文件行号（已缓存整书的书排前，稳定分区）；
    // 空向量 = 与文件原顺序一致。每次 OpenShelf 重建。
    std::vector<uint32_t> shelf_order_;
    // 按文件行标记是否已缓存整书（书名下划线用）；空向量 = 未知（视为未缓存）
    std::vector<bool> shelf_cached_;

    // 划线/书评（State::Browse / State::BrowseText）
    WeReadBrowse::CacheManifest browse_manifest_{};
    int browse_tab_ = 0;  // 0..2 列表标签，kBrowseTabRefresh 表示重新缓存
    WeReadBrowse::PageHeader browse_header_{};
    WeReadBrowse::Record browse_record_{};  // 正文页对应的条目
    HalFile browse_index_;
    HalFile browse_text_;
    uint32_t browse_page_ = 0;
    int browse_selected_ = 0;
    int browse_top_ = 0;  // 可见窗口首行
    bool browse_has_more_ = false;
    std::string browse_detail_text_;
    int browse_text_page_ = 0;
    int browse_text_pages_ = 1;
    bool browse_text_truncated_ = false;

    // ---- worker <-> UI（原子协议）----
    WeReadClient::Operation operation_;
    std::atomic<bool> running_{false};
    std::atomic<uint8_t> input_flags_{0};
    std::atomic<bool> cancel_requested_{false};
    std::atomic<uint8_t> op_cmd_{kOpCmdNone};
    std::atomic<uint8_t> op_job_{0};    // Job 值
    std::atomic<uint8_t> op_event_{0};  // WeReadClient::Operation::Event 值
    std::atomic<uint8_t> op_error_{0};  // WeReadClient::Error 值
    std::atomic<uint8_t> op_stage_{0};  // ProgressStage 值
    std::atomic<uint32_t> op_completed_{0};
    std::atomic<uint32_t> op_total_{0};
    std::atomic<bool> op_active_{false};
    // 外部步进看门狗：worker 每次 step() 返回时更新；UI 任务若发现长时间无
    // 更新，说明 worker 阻塞在 step() 内部（内部 120s 看门狗此时无法触发）。
    std::atomic<unsigned long> op_step_last_ms_{0};
    std::atomic<bool> op_stall_reported_{false};
    // 进度同步结果（worker 在置 op_event_ 之前写入，UI 在取到事件后读取）
    std::atomic<uint8_t> op_sync_outcome_{0};           // ProgressSyncOutcome 值
    std::atomic<uint32_t> op_sync_remote_permille_{0};  // 远端进度 ×1000
    std::atomic<uint32_t> op_sync_remote_offset_{0};
    std::atomic<bool> op_sync_has_chapter_offset_{false};
    char sync_remote_chapter_uid_[64] = {};
    char qr_url_[512] = {};  // worker 写一次（QrReady 时），UI 只读
    std::atomic<bool> qr_ready_{false};
};

}  // namespace weread
