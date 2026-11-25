#pragma once
// ============================================================================
// 番茄小说应用（见 docs/番茄小说接入方案设计-v2.md §10 固件清单）
//
// 交互模型与微信读书 App（main/weread）一致（无触屏，输入只有拨轮
// 上/下/按 + BOOT 返回）：
// - 网络操作运行在独立 worker 任务（低优先级），通过原子变量与 UI 交换
//   命令（op_cmd_）、事件（op_event_）与进度快照；
// - 所有 LVGL 绘制与状态机推进都在 lv_timer（LVGL 主任务）里执行，
//   按键回调只置输入标志，绝不触碰 LVGL。
//
// 页面流：连接检查 → （未登录）扫码登录 → 书架 → 详情（缓存/阅读）；
// 任一接口 login_required → 回二维码页重新登录（§2.4 统一过期语义）。
// ============================================================================

#include <lvgl.h>
#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "fanqie_client.h"

class Display;

namespace weread {
class QrImage;  // 复用微信读书本地二维码渲染（vendor/qrcode）
}  // namespace weread

namespace fanqie {

class FanqieApp {
public:
    static FanqieApp& GetInstance();

    void Start(Display* display);  // 从应用选择器进入
    void Stop();                   // 退出应用，回应用选择器
    bool IsRunning() const { return running_; }

    // 板级按键路由：只置标志，不做任何 LVGL 操作
    void InputNavUp() { input_flags_.fetch_or(kInputUp); }
    void InputNavDown() { input_flags_.fetch_or(kInputDown); }
    void InputPress() { input_flags_.fetch_or(kInputPress); }
    void InputBack() { input_flags_.fetch_or(kInputBack); }
    // 书架页 BOOT 双击：进/出设置页（板级双击路由）
    void InputSettings() { input_flags_.fetch_or(kInputSettings); }

    // 忙闲变化回调：进入/离开作业态（连接/扫码/下载等）时通知板级开/关
    // 省电定时器。回调在 LVGL 任务内触发，板级只做轻量的定时器开关。
    void SetBusyChangedCallback(void (*callback)(void* arg, bool busy), void* arg) {
        busy_cb_ = callback;
        busy_cb_arg_ = arg;
    }

    // 退出回调：板级用它在 Stop 后恢复省电定时器并回到应用选择器
    void SetStopCallback(void (*callback)(void*), void* arg) {
        stop_cb_ = callback;
        stop_cb_arg_ = arg;
    }

    // 移交阅读回调：cached=ready 且按下"开始阅读"时在 LVGL 任务内调用，
    // 携云端 books 表 id（书可能尚未落盘，板级负责下载+打开系统阅读器）。
    // 回调内应用自行 Stop（隐藏 UI，输入路由交还板级/阅读器）。
    void SetOpenBookCallback(void (*callback)(void* arg, long books_id, const char* title),
                             void* arg) {
        open_book_cb_ = callback;
        open_book_cb_arg_ = arg;
    }

    // 离线书架数据源（板级注入）：Status/书架拉取网络失败时，从本地已落盘的
    // 番茄书构造离线书架（cached=ready，已下载的书离线可读、按下直接移交阅读）。
    // 返回空向量 = 无离线可读书籍（保持原 Error 屏）。LVGL 任务内调用，
    // 实现须线程安全且无网络操作（manifest 读取内部互斥，可跨任务调用）。
    using ShelfProvider = std::vector<ShelfBook> (*)();
    void SetOfflineShelfProvider(ShelfProvider provider) { offline_shelf_provider_ = provider; }

private:
    FanqieApp() = default;

    void Stop(bool to_selector);  // to_selector=false：移交阅读器，不回选择器

    enum class State : uint8_t {
        Checking,       // 登录状态检查（进入 App）
        Qr,             // 扫码登录（二维码 + 2s 轮询）
        LoginOk,        // 登录成功过渡（1.5s 自动进书架）
        ShelfLoading,   // 书架拉取中
        Shelf,          // 书架宫格（设置入口：BOOT 双击）
        Settings,       // 设置页（刷新书架 / 退出登录）
        DetailLoading,  // 书籍详情拉取中
        Detail,         // 详情（缓存全书 / 缓存中轮询 / 开始阅读 / 失败重试）
        Error,          // 操作失败
    };
    enum class Job : uint8_t { Status, Qr, LoginPoll, Shelf, Cover, Detail, Cache, Logout };
    enum class Event : uint8_t {
        None = 0,
        LoginKnown,      // Status 完成（logged_in_ 有效）
        QrReady,         // 二维码内容就绪（qr_content_ 有效）
        LoginWaiting,    // 轮询：等待扫码
        LoginConfirmed,  // 轮询：扫码确认（nickname_ 有效）
        LoginExpired,    // 二维码过期，需重拉
        ShelfReady,      // 书架就绪（shelf_ 有效）
        CoverReady,      // 封面就绪（cover_result_ 有效）
        CoverMissing,    // 封面缺失（404，显示占位框）
        DetailReady,     // 详情就绪（detail_ 有效）
        CacheQueued,     // 缓存已入队/已就绪
        LogoutDone,      // 退出登录完成
        Failed,          // 当前作业失败（op_err_ 有效）
    };
    // 作业失败归因（UI 提示文案 + 重试语义）
    enum class Err : uint8_t { Ok, Network, Server, LoginRequired, NotFound, QueueBusy };

    static constexpr int kShelfCols = 3;  // 宫格列数（3×3 每页 9 格，与电子书书架同款）
    static constexpr int kShelfRows = 3;
    static constexpr int kShelfPageSize = kShelfCols * kShelfRows;
    static constexpr int kShelfServerPageSize = 50;  // 服务端分页大小（每请求拉 50 本）
    static constexpr int kDetailCoverW = 140;  // 详情页封面
    static constexpr int kDetailCoverH = 192;
    static constexpr int kLoginPollMs = 2000;    // §10.5：登录轮询 2s
    static constexpr int kConvertPollMs = 3000;  // §10.5：缓存轮询 3s
    static constexpr int kLoginOkMs = 1500;      // 登录成功过渡时长

    static constexpr uint8_t kInputUp = 1 << 0;
    static constexpr uint8_t kInputDown = 1 << 1;
    static constexpr uint8_t kInputPress = 1 << 2;
    static constexpr uint8_t kInputBack = 1 << 3;
    static constexpr uint8_t kInputSettings = 1 << 4;  // BOOT 双击：设置页切换

    static constexpr uint8_t kOpCmdNone = 0;  // 作业命令编号见 fanqie_app.cc 匿名命名空间

    // ---- 任务与主循环 ----
    void StartWorker();
    static void WorkerEntry(void* arg);
    void WorkerLoop();
    static void UiTimerEntry(lv_timer_t* timer);
    void UiTick();

    // ---- 状态机（LVGL 任务内调用）----
    void SetState(State state);
    void StartJob(Job job);
    void StartLoginFlow();       // 拉二维码 → 展示 → 轮询（首次/过期共用）
    void HandleLoginRequired();  // 统一过期语义：清登录态回二维码页
    void OpenShelf();            // 拉书架并进书架页
    void MaybeLoadMoreShelf();   // 书架页惰性预取：接近已加载尾部时后台追加下一服务端页
    void OpenDetail(const std::string& book_id);
    void TriggerCacheForDetail();  // 缓存全书 / 失败重试
    void StartReading();           // 开始阅读：经板级回调移交阅读器
    void StartReadingId(long books_id, const std::string& title);  // 指定书移交（离线书架直读）
    void EnterOfflineShelf();  // 网络失败兜底：进离线书架（板级数据源可读书，可为空态）
    void PollInput();
    void PollOperationEvent();
    void PollTimers();  // 登录轮询 / 缓存轮询 / 登录成功过渡
    static bool IsBusy(State state);
    const char* ErrorMessage() const;

    // ---- 绘制（LVGL 任务内）----
    void RebuildScreen();
    void DrawBusy(lv_obj_t* parent, const char* title, const char* hint = nullptr);
    void DrawQr(lv_obj_t* parent);
    void DrawShelf(lv_obj_t* parent);
    void DrawSettings(lv_obj_t* parent);  // 设置页：刷新书架 / 退出登录
    void DrawDetail(lv_obj_t* parent);
    void DrawError(lv_obj_t* parent);
    // 封面懒加载：当前可见行缺封面且 worker 空闲时逐本拉取（§10.3 可见才拉）
    void AdvanceShelfCovers();

    // ---- 内存封面（HTTP BMP → RGB565 缩放解码）----
    class CoverImage {
    public:
        CoverImage() = default;
        ~CoverImage();
        CoverImage(const CoverImage&) = delete;
        CoverImage& operator=(const CoverImage&) = delete;
        bool Load(const std::string& bmp, int max_w, int max_h);
        void Release();
        const lv_image_dsc_t* dsc() const { return loaded_ ? &dsc_ : nullptr; }

    private:
        lv_image_dsc_t dsc_ = {};
        uint8_t* data_ = nullptr;
        bool loaded_ = false;
    };

    void ReleaseShelfCovers();
    void ReleaseDetailCover();
    void ReleaseCovers();
    lv_obj_t* root_ = nullptr;
    lv_obj_t* body_ = nullptr;
    lv_timer_t* ui_timer_ = nullptr;
    Display* display_ = nullptr;

    std::atomic<bool> running_{false};
    std::atomic<uint8_t> input_flags_{0};
    std::atomic<bool> cancel_requested_{false};

    // worker 命令/事件通道（与 weread 同款原子协议）
    std::atomic<uint8_t> op_cmd_{kOpCmdNone};
    std::atomic<uint8_t> op_job_{0};
    std::atomic<bool> op_active_{false};
    std::atomic<uint8_t> op_event_{0};
    std::atomic<uint8_t> op_err_{0};
    std::atomic<int> op_cover_w_{0};  // 封面作业目标尺寸（worker 解码缩放用）
    std::atomic<int> op_cover_h_{0};

    // worker 写、UI 读的数据（单写者：作业期间 UI 不读未完成字段）
    std::vector<ShelfBook> shelf_;
    int shelf_pages_loaded_ = 0;   // worker 已拉取的服务端页数（首屏=1）
    int shelf_total_ = 0;          // 服务端下发全量书数（旧服务端缺失时=已加载数）
    bool shelf_has_more_ = false;  // 服务端还有下一页（旧服务端缺失时恒 false）
    std::string qr_content_;
    std::string nickname_;
    std::string pending_cover_book_;  // 在途封面作业的书 id
    std::string detail_book_id_;      // 当前详情页的书 id
    BookDetail detail_;
    // 封面结果槽位：worker 解码完成后交付，UI 在事件里收养（单线程持有）
    CoverImage* cover_result_ = nullptr;
    bool cover_for_detail_ = false;  // 在途封面作业的目标（详情页/书架缩略图）
    CoverImage* detail_cover_ = nullptr;
    std::string detail_cover_book_;  // detail_cover_ 对应的书 id（空=未加载）
    std::string busy_title_;         // ShelfLoading 屏文案（拉取书架/退出登录）
    Job retry_job_ = Job::Status;    // 错误屏"按下重试"的目标作业
    ShelfProvider offline_shelf_provider_ = nullptr;  // 板级注入的离线书架数据源（可为空）
    bool offline_shelf_ = false;     // 当前书架为离线模式（本地已落盘书，无网络操作）

    // UI 状态
    State state_ = State::Checking;
    Err error_ = Err::Ok;
    bool login_known_ = false;                   // Status 已完成
    bool logged_in_ = false;                     // 当前登录态
    bool qr_expired_hint_ = false;               // 二维码页顶部提示（过期重扫/登录过期）
    int shelf_selected_ = 0;                     // 书架宫格线性索引；页码 = /9
    bool shelf_load_more_ = false;               // 下一书架作业为追加页（UI 置位，worker 读）
    bool shelf_more_hint_ = false;               // 追加页失败提示（footer 显示，下翻重试）
    int settings_selected_ = 0;                  // 设置页选中项（0=刷新书架 1=退出登录）
    uint64_t last_poll_ms_ = 0;                  // 上次登录/缓存轮询时刻
    int login_ok_remaining_ticks_ = 0;           // LoginOk 过渡倒计时（UiTick 200ms 步进）
    std::map<std::string, CoverImage*> covers_;  // 书架页封面缓存（按 book_id；nullptr=已知缺失）

    weread::QrImage* qr_image_ = nullptr;

    void (*busy_cb_)(void* arg, bool busy) = nullptr;
    void* busy_cb_arg_ = nullptr;
    void (*stop_cb_)(void*) = nullptr;
    void* stop_cb_arg_ = nullptr;
    void (*open_book_cb_)(void* arg, long books_id, const char* title) = nullptr;
    void* open_book_cb_arg_ = nullptr;
    bool busy_reported_ = false;
    // 墨水屏全刷节流：Start() 置 true，RebuildScreen 消费一次（进入后第一帧全刷清残影）
    bool full_refresh_pending_ = true;
};

}  // namespace fanqie
