#include "weread_app.h"

#include <esp_lvgl_port.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>
#include <cstdio>
#include <cstring>

#include "display.h"

#include "../../compat/Arduino.h"
#include "../../compat/Logging.h"
#include "weread_qr.h"

namespace weread {

using WeReadClient::Error;
using WeReadClient::Operation;

WeReadApp& WeReadApp::GetInstance() {
    static WeReadApp instance;
    return instance;
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

void WeReadApp::Start(Display* display) {
    if (running_.load())
        return;
    display_ = display;

    // 本函数会被按键回调（esp_timer 任务）等外部上下文直接调用；LVGL 非线程安全，
    // 必须持 lvgl_port 递归锁再触碰任何控件。UiTick 在 LVGL 任务锁内运行，递归加锁安全。
    lvgl_port_lock(0);

    // 根容器懒创建：不透明背景盖住下层对话区
    if (root_ == nullptr) {
        root_ = lv_obj_create(lv_screen_active());
        lv_obj_set_size(root_, LV_HOR_RES, LV_VER_RES);
        lv_obj_align(root_, LV_ALIGN_TOP_LEFT, 0, 0);
        lv_obj_set_style_radius(root_, 0, 0);
        lv_obj_set_style_pad_all(root_, 0, 0);
        lv_obj_set_style_border_width(root_, 0, 0);
        lv_obj_set_style_bg_color(root_,
                                  lv_obj_get_style_bg_color(lv_screen_active(), LV_PART_MAIN), 0);
        lv_obj_set_scrollbar_mode(root_, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_layout(root_, LV_LAYOUT_NONE, 0);
        // LVGL 对象创建默认可见：后台启动（StartInBackground）时必须在此显式隐藏，
        // 否则空的根容器全程盖住主页，图标边框进度条也被压在下面不可见
        if (launch_step_ != LaunchStep::kNone) {
            lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    // 后台启动（StartInBackground）：root 保持隐藏，主页与图标边框进度先行，
    // 书架就绪后经 TakeOverScreen 取消隐藏（避免先闪一屏连接/同步文字）
    const bool background = launch_step_ != LaunchStep::kNone;
    if (!background) {
        lv_obj_clear_flag(root_, LV_OBJ_FLAG_HIDDEN);
        // 面板可能被阅读容器（后创建）压住，进入时必须提到最前
        lv_obj_move_foreground(root_);
    }

    running_.store(true);
    cancel_requested_.store(false);
    input_flags_.store(0);
    op_event_.store(0);
    op_cmd_.store(kOpCmdNone);
    op_active_.store(false);
    busy_reported_ = true;  // 板级在启动时禁用省电定时；置"已报忙"迫使首个静止态必上报，恢复计时

    if (ui_timer_ == nullptr) {
        ui_timer_ = lv_timer_create(UiTimerEntry, 200, this);
    }

    if (sync_pending_) {
        TakeOverScreen();  // 进度同步面板：接管屏幕（后台启动标记复位）
        sync_pending_ = false;
        sync_panel_ = true;
        EnterSyncPanel();
    } else if (!WeReadStore::hasAcceptedDisclaimer()) {
        TakeOverScreen();  // 首次使用声明：接管屏幕
        SetState(State::Disclaimer);
    } else {
        EnterApp();
    }
    LOG_INF("APP", "started (build 20260923a: cover v4 140x194 + shelf-cover-only prefetch)");
    lvgl_port_unlock();
}

// 主页保留的启动：与 Start() 相同的初始化，但 root 保持隐藏，书架准备
// （openShelf + 逐本缓存标记）由 AdvanceLaunch 在 UiTick 分步执行，
// 进度经 launch_progress_cb_ 画到主页微信读书图标的边框上。
void WeReadApp::StartInBackground(Display* display) {
    launch_step_ = LaunchStep::kOpenShelf;  // EnterApp 的已登录分支据此进入分步序列
    Start(display);
}

void WeReadApp::StartProgressSync(Display* display, const char* bookId, float fraction,
                                  uint32_t tocIndex) {
    if (running_.load() || bookId == nullptr || bookId[0] == '\0')
        return;
    strncpy(sync_book_id_, bookId, sizeof(sync_book_id_) - 1);
    sync_book_id_[sizeof(sync_book_id_) - 1] = '\0';
    sync_local_fraction_ = fraction;
    sync_local_toc_index_ = tocIndex;
    sync_mode_ = WeReadClient::ProgressSyncMode::Compare;
    sync_selected_ = 0;
    sync_pending_ = true;
    Start(display);
}

// 语音开书钩子：登记 bookId，书架就绪后由 PollAutoOpenBookRequest 消费。
// 板级主任务调用，与 UiTick（LVGL 任务）并发访问登记槽，须持锁。
void WeReadApp::RequestAutoOpenBook(const char* bookId) {
    if (bookId == nullptr || bookId[0] == '\0')
        return;
    lvgl_port_lock(0);
    strncpy(auto_open_book_id_, bookId, sizeof(auto_open_book_id_) - 1);
    auto_open_book_id_[sizeof(auto_open_book_id_) - 1] = '\0';
    lvgl_port_unlock();
}

// 面板模式：不进入书架流程，直接发起一次位置比较
void WeReadApp::EnterSyncPanel() {
    StartWorker();
    StartJob(Job::ProgressSync);
}

void WeReadApp::Stop() { Stop(true); }

void WeReadApp::Stop(bool toAppSelector) {
    if (!running_.exchange(false))
        return;
    reading_session_ = false;          // 防御：托管中异常退出时清标志
    launch_step_ = LaunchStep::kNone;  // 防御：启动序列中异常退出时清标志
    // 与 Start() 同理：可能从非 LVGL 上下文调用；递归锁，UiTick 内已持锁时安全
    lvgl_port_lock(0);
    cancel_requested_.store(true);
    operation_.cancel();
    if (ui_timer_ != nullptr) {
        lv_timer_del(ui_timer_);
        ui_timer_ = nullptr;
    }
    ReleasePageCovers();
    cover_job_ = false;
    if (qr_image_ != nullptr) {
        delete qr_image_;
        qr_image_ = nullptr;
    }
    if (root_ != nullptr)
        lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
    if (shelf_open_) {
        shelf_file_.close();
        shelf_open_ = false;
    }
    CloseBrowsePage();
    browse_detail_text_.clear();
    auto_open_book_id_[0] = '\0';  // 语音开书请求随应用退出作废
    sync_panel_ = false;
    state_ = State::Disclaimer;
    // 移交给下层视图（阅读器/应用选择器）后需要重绘整屏，否则残留面板像素
    lv_obj_invalidate(lv_screen_active());
    if (toAppSelector && stop_cb_ != nullptr)
        stop_cb_(stop_cb_arg_);
    LOG_INF("APP", "stopped");
    lvgl_port_unlock();
}

// ---------------------------------------------------------------------------
// Worker 任务：协议步进
// ---------------------------------------------------------------------------

void WeReadApp::StartWorker() {
    // 由 Start() 调用：每次进入应用创建一个 worker，Stop 后由 worker 自删。
    // 绑核 1：缓存/同步作业含长纯 CPU 段（分片解码、图片转换），绑核 0 会
    // 饿死 IDLE0（任务看门狗）并挤压音频编码任务（AFE FEED 缓冲堆满）；
    // 核 0 留给 LVGL/音频任务。
    if (xTaskCreatePinnedToCore(WorkerEntry, "weread_wk", CONFIG_WEREAD_TASK_STACK_SIZE, this, 2,
                                nullptr, 1) != pdPASS) {
        LOG_ERR("APP", "worker task create failed");
        error_ = Error::OutOfMemory;
        SetState(State::Error);
    }
}

void WeReadApp::WorkerEntry(void* arg) { static_cast<WeReadApp*>(arg)->WorkerLoop(); }

void WeReadApp::WorkerLoop() {
    for (;;) {
        // 只在空闲时取命令：忙碌期间的 begin 命令留在原子变量里，
        // 当前作业结束后下一轮循环取走（旧实现会在忙碌时把命令静默丢弃）。
        if (!op_active_.load() && op_cmd_.exchange(kOpCmdNone) == kOpCmdBegin) {
            const auto job = static_cast<Job>(op_job_.load());
            Operation::Kind kind = Operation::Kind::Sync;
            switch (job) {
                case Job::Sync:
                    kind = Operation::Kind::Sync;
                    break;
                case Job::Detail:
                    kind = Operation::Kind::Detail;
                    break;
                case Job::ShelfCover:
                    kind = Operation::Kind::ShelfCover;
                    break;
                case Job::Download:
                    kind = Operation::Kind::Download;
                    break;
                case Job::Browse:
                case Job::ProgressSync:
                    break;  // 走各自的 begin* 入口，不用 Kind
            }
            WeReadClient::DownloadOptions options;
            // 阅读器不支持正文图片，且逐图串行下载拖慢整书下载，改为只下文字
            options.imagePolicy = WeReadStore::ImagePolicy::Exclude;
            op_active_.store(true);
            op_step_last_ms_.store(millis());
            op_stall_reported_.store(false);
            op_event_.store((uint8_t)Operation::Event::None);
            op_stage_.store((uint8_t)Operation::ProgressStage::Chapters);
            op_completed_.store(0);
            op_total_.store(0);
            bool ok;
            if (job == Job::ProgressSync) {
                // 本地进度基准取 fraction（板级按章均匀折算）；章内偏移不参与，
                // 避免与本机 EPUB 的剥标签文本口径不一致而引入虚假精度。
                const WeReadClient::ProgressSyncInput input{sync_local_fraction_,
                                                            sync_local_toc_index_, 0,
                                                            WeReadClient::LocalOffsetBasis::None};
                ok = operation_.beginProgressSync(sync_book_id_, input, sync_mode_);
            } else if (job == Job::Browse) {
                ok = operation_.beginBrowseCache(WeReadStore::bookRecord(pending_book_));
            } else {
                ok = operation_.begin(kind, job == Job::Sync ? nullptr : &pending_book_, options);
            }
            if (ok) {
                // 章节下载看门狗：ProgressStage::Chapters 下单章耗时为秒级，120s
                // 无任何进度变化 = 状态机卡死（如卡在 399/2327）。此时打点
                // debugState()（phase/重试计数/内存水位）并取消作业，把「无限
                // 死等」转为可诊断的 Cancelled。打包/图片阶段耗时天然不均匀，
                // 暂不纳入看门狗。
                constexpr unsigned long kChapterStallTimeoutMs = 120000;
                uint8_t stall_stage = 0xff;
                uint32_t stall_completed = 0, stall_total = 0;
                unsigned long stall_since = 0;
                for (;;) {
                    if (cancel_requested_.load())
                        operation_.cancel();
                    const Operation::Event ev = operation_.step();
                    op_step_last_ms_.store(millis());
                    op_stage_.store((uint8_t)operation_.progressStage());
                    op_completed_.store(operation_.progressCompleted());
                    op_total_.store(operation_.progressTotal());
                    const uint8_t stage_now = op_stage_.load();
                    const uint32_t completed_now = op_completed_.load();
                    const uint32_t total_now = op_total_.load();
                    if (stage_now != stall_stage || completed_now != stall_completed ||
                        total_now != stall_total) {
                        stall_stage = stage_now;
                        stall_completed = completed_now;
                        stall_total = total_now;
                        stall_since = millis();
                    } else if (job == Job::Download &&
                               stage_now == (uint8_t)Operation::ProgressStage::Chapters &&
                               millis() - stall_since > kChapterStallTimeoutMs) {
                        LOG_ERR("APP", "download stalled: %u/%u state=%s", (unsigned)completed_now,
                                (unsigned)total_now, operation_.debugState());
                        operation_.cancel();
                        stall_since = millis();  // 取消生效前只报一次
                    }
                    if (ev == Operation::Event::QrReady) {
                        strncpy(qr_url_, operation_.qrUrl(), sizeof(qr_url_) - 1);
                        qr_url_[sizeof(qr_url_) - 1] = '\0';
                        qr_ready_.store(true);
                    }
                    if (ev == Operation::Event::Complete && job == Job::ProgressSync) {
                        const auto& result = operation_.progressSyncResult();
                        op_sync_outcome_.store((uint8_t)result.outcome);
                        op_sync_remote_permille_.store(
                            (uint32_t)(result.remote.percent * 10.0f + 0.5f));
                        op_sync_remote_offset_.store(result.remote.chapterOffset);
                        op_sync_has_chapter_offset_.store(result.remote.hasChapterOffset);
                        strncpy(sync_remote_chapter_uid_, result.remote.chapterUid,
                                sizeof(sync_remote_chapter_uid_) - 1);
                        sync_remote_chapter_uid_[sizeof(sync_remote_chapter_uid_) - 1] = '\0';
                    }
                    if (ev != Operation::Event::None) {
                        op_error_.store((uint8_t)operation_.error());
                        op_event_.store((uint8_t)ev);
                    }
                    if (ev == Operation::Event::Complete || ev == Operation::Event::Failed ||
                        ev == Operation::Event::Cancelled) {
                        break;
                    }
                    // 让出 CPU，避免忙等饿死 LVGL 任务
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            } else {
                op_error_.store((uint8_t)operation_.error());
                op_event_.store((uint8_t)Operation::Event::Failed);
            }
            op_active_.store(false);
        }
        if (!running_.load())
            break;  // Stop() 请求退出且无进行中操作
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    LOG_INF("APP", "worker exit");
    vTaskDelete(nullptr);
}

// ---------------------------------------------------------------------------
// 状态机推进（LVGL 定时器上下文）
// ---------------------------------------------------------------------------

void WeReadApp::UiTimerEntry(lv_timer_t* timer) {
    static_cast<WeReadApp*>(lv_timer_get_user_data(timer))->UiTick();
}

void WeReadApp::UiTick() {
    if (!running_.load())
        return;
    if (launch_step_ != LaunchStep::kNone) {
        AdvanceLaunch();  // 后台启动序列独占：期间不处理输入/封面补拉等常规逻辑
        return;
    }
    PollAutoOpenBookRequest();  // 语音开书请求就绪即消费，优先于积压按键
    PollInput();
    PollOperationEvent();
    PollProgress();
    TickClearingCache();
    // 书架页空闲时渐次补拉当前页缺的封面
    if (state_ == State::Home && home_tab_ == HomeTab::Shelf && !op_active_.load() &&
        op_cmd_.load() == kOpCmdNone && !cancel_requested_.load()) {
        AdvanceShelfCovers();
    }
}

WeReadApp::State WeReadApp::StateForJob(Job job) {
    switch (job) {
        case Job::Sync:
            return State::Connecting;
        case Job::Detail:
            return State::DetailLoading;
        case Job::Download:
            return State::Downloading;
        case Job::ProgressSync:
            return State::ProgressSync;
        case Job::Browse:
            return State::BrowseLoading;
        case Job::ShelfCover:
            break;  // 后台封面作业不切换屏幕，不经 StartJob 启动
    }
    return State::Connecting;
}

bool WeReadApp::IsBusy(State state) {
    return state == State::Connecting || state == State::Qr || state == State::LoginConfirmed ||
           state == State::Syncing || state == State::DetailLoading ||
           state == State::DetailCoverLoading || state == State::Downloading ||
           state == State::Cancelling || state == State::ClearingCache ||
           state == State::ProgressSync || state == State::BrowseLoading;
}

bool WeReadApp::IsTransient(State state) {
    return state == State::LoginConfirmed || state == State::ClearingCache ||
           state == State::Cancelling;
}

void WeReadApp::SetState(State state) {
    // 离开书架/详情屏时释放位图缓存（封面/二维码占用的 PSRAM）
    if (state_ == State::Home && state != State::Home)
        ReleasePageCovers();
    if (state_ == State::Detail && state != State::Detail && detail_cover_book_[0] != '\0') {
        detail_cover_.Release();
        detail_cover_book_[0] = '\0';
    }
    // 离开划线/书评（列表↔正文之间保留页文件）时释放页文件与正文缓冲
    if ((state_ == State::Browse || state_ == State::BrowseText) && state != State::Browse &&
        state != State::BrowseText) {
        CloseBrowsePage();
        browse_detail_text_.clear();
    }
    if (state == State::Qr) {
        // 每次进入扫码屏都按最新 qr_url_ 重渲染：登录 uid 失效重发 QrReady 时，
        // 旧实现因 state_ 已是 Qr 而跳过渲染，屏幕会一直停留在过期二维码。
        if (qr_image_ != nullptr) {
            delete qr_image_;
            qr_image_ = nullptr;
        }
        qr_image_ = new QrImage();
        if (!qr_image_->Render(qr_url_)) {
            delete qr_image_;
            qr_image_ = nullptr;
            error_ = Error::Protocol;
            state = State::Error;
        }
    }
    if (state_ == State::Qr && state != State::Qr && qr_image_ != nullptr) {
        delete qr_image_;
        qr_image_ = nullptr;
    }
    state_ = state;
    RebuildScreen();
    // 忙闲边沿上报（回调运行在 LVGL 任务，板级只做省电定时器开关）
    const bool busy = IsBusy(state_);
    if (busy != busy_reported_) {
        busy_reported_ = busy;
        if (busy_cb_ != nullptr)
            busy_cb_(busy_cb_arg_, busy);
    }
}

void WeReadApp::EnterApp() {
    WeReadStore::Session session;
    const bool loggedIn = WeReadStore::loadSession(session);
    session.clear();
    StartWorker();  // worker 常驻本次会话
    if (loggedIn) {
        if (launch_step_ != LaunchStep::kNone) {
            // 后台启动序列：先画"已接收"细框，书架准备交由 AdvanceLaunch 分步执行
            NotifyLaunchProgress(-1);
            return;
        }
        OpenShelf(true);
    } else {
        if (launch_step_ != LaunchStep::kNone) {
            TakeOverScreen();  // 未登录：走登录/同步流程，接管屏幕（回退到老流程）
        }
        StartSync();
    }
}

void WeReadApp::OpenShelf(bool autoSyncWhenEmpty) {
    // 封面补拉随书架重开重新开始
    cover_job_ = false;
    cover_stopped_ = false;
    cover_page_ = -1;
    cover_cursor_ = 0;
    if (shelf_open_) {
        shelf_file_.close();
        shelf_open_ = false;
    }
    if (WeReadStore::openShelf(shelf_file_, shelf_count_)) {
        shelf_open_ = true;
        shelf_selected_ = 0;
        home_tab_ = HomeTab::Shelf;
        BuildShelfDisplayOrder();
        if (shelf_count_ == 0 && autoSyncWhenEmpty) {
            StartSync();
            return;
        }
        if (display_ != nullptr)
            display_->RequestFullRefresh();  // 进入书架全刷清残影
        SetState(State::Home);
    } else if (autoSyncWhenEmpty) {
        StartSync();
    } else {
        // 不再无条件重开同步：否则登录失败/取消后 shelf.bin 仍不存在，
        // 会立刻重启登录流程，表现为“扫码后一直卡在登录页”。
        if (error_ == Error::Ok)
            error_ = Error::SdCard;
        SetState(State::Error);
    }
}

void WeReadApp::BuildShelfDisplayOrder() {
    shelf_order_.clear();
    shelf_cached_.clear();
    if (!shelf_open_ || shelf_count_ == 0)
        return;
    if (shelf_count_ > WeReadStore::kLargeShelfThreshold) {
        // 超大书架：每行一次记录读取 + 存在性检查太慢，保持原顺序、不做标记
        return;
    }
    // 稳定分区：已缓存整书的书排前，其余保持原相对顺序（每行 1 次记录读取 + 1 次 exists）
    std::vector<uint32_t> cached;
    std::vector<uint32_t> uncached;
    shelf_cached_.resize(shelf_count_);
    for (uint32_t row = 0; row < shelf_count_; ++row) {
        WeReadStore::ShelfRecord rec;
        const bool ok = WeReadStore::readShelfRecord(shelf_file_, row, rec) &&
                        WeReadStore::bookCached(WeReadStore::bookRecord(rec));
        shelf_cached_[row] = ok;
        (ok ? cached : uncached).push_back(row);
    }
    if (cached.empty() || uncached.empty())
        return;  // 全缓存/全未缓存 = 原顺序
    shelf_order_.reserve(shelf_count_);
    shelf_order_.insert(shelf_order_.end(), cached.begin(), cached.end());
    shelf_order_.insert(shelf_order_.end(), uncached.begin(), uncached.end());
}

uint32_t WeReadApp::ShelfRowForDisplay(uint32_t displayIndex) const {
    if (shelf_order_.empty() || displayIndex >= shelf_order_.size())
        return displayIndex;
    return shelf_order_[displayIndex];
}

bool WeReadApp::ShelfRowCached(uint32_t fileRow) const {
    return fileRow < shelf_cached_.size() && shelf_cached_[fileRow];
}

void WeReadApp::StartSync() {
    if (shelf_open_) {
        shelf_file_.close();  // 同步会重写 shelf.bin
        shelf_open_ = false;
    }
    StartJob(Job::Sync);
}

void WeReadApp::StartJob(Job job) {
    if (cover_job_) {
        // 用户操作打断后台封面补拉：必须立即退出封面吞噬模式，否则新作业的事件
        // 会被 HandleCoverJobEvent 吞掉（worker 启动新作业时会重置事件槽，
        // 旧作业的 Cancelled 通常来不及送达），UI 将永久卡在忙碌屏。
        cover_job_ = false;
        covers_page_ = -1;  // 回到书架时强制重载封面
        operation_.cancel();
    }
    exit_sync_background_ = false;  // 新作业启动：后台退出上传窗口关闭（其事件可能被重置的槽丢弃）
    retry_job_ = job;
    error_ = Error::Ok;
    cancel_requested_.store(false);
    op_job_.store((uint8_t)job);
    op_cmd_.store(kOpCmdBegin);
    SetState(StateForJob(job));
}

void WeReadApp::RequestCancel() {
    cancel_requested_.store(true);
    SetState(State::Cancelling);
}

void WeReadApp::RetryJob() {
    if (retry_job_ == Job::ProgressSync)
        sync_mode_ = WeReadClient::ProgressSyncMode::Compare;
    StartJob(retry_job_);
}

// 书架封面渐次补拉：对缺本地图封面的书逐本启动 Kind::ShelfCover 作业
// （作业事件经 AdvanceJob → HandleCoverJobEvent 处理，不切换屏幕状态）。
// 顺序：当前页起扫到书架末尾，再回绕补齐前段（crossmux 全书架扫描、当前页优先）；
// 翻页即重启本轮游标，已缓存的封面在 exists 检查时秒过。
void WeReadApp::AdvanceShelfCovers() {
    if (cover_stopped_ || cover_job_ || shelf_count_ == 0 || !shelf_open_)
        return;
    if (!WeReadHttpClient::networkReady())
        return;  // 离线时静默跳过，不进错误屏

    const int pageStart = shelf_selected_ / kShelfPerPage * kShelfPerPage;
    if (pageStart != cover_page_) {
        cover_page_ = pageStart;
        cover_cursor_ = 0;
    }
    const int total = (int)shelf_count_;
    const int tail = total - pageStart;  // 当前页到书架末尾的数量
    while (cover_cursor_ < total) {
        const int index = cover_cursor_ < tail ? pageStart + cover_cursor_ : cover_cursor_ - tail;
        WeReadStore::ShelfRecord book;
        if (!WeReadStore::readShelfRecord(shelf_file_, (uint32_t)index, book)) {
            cover_stopped_ = true;
            return;
        }
        const std::string cover = WeReadStore::coverPath(WeReadStore::bookDirectory(book.bookId));
        if (book.bookId[0] != '\0' && !Storage.exists(cover.c_str())) {
            pending_book_ = book;
            cover_job_ = true;
            op_job_.store((uint8_t)Job::ShelfCover);
            op_cmd_.store(kOpCmdBegin);
            LOG_INF("APP", "shelf cover prefetch: index=%d id='%.31s'", index, book.bookId);
            return;
        }
        ++cover_cursor_;
    }
}

void WeReadApp::HandleCoverJobEvent(Operation::Event event) {
    switch (event) {
        case Operation::Event::None:
        case Operation::Event::DetailReady:  // 中间事件：详情就绪，等封面转换完成后 Complete
        case Operation::Event::ChapterRangeReady:
        case Operation::Event::ChapterComplete:
            return;
        case Operation::Event::Complete:
            cover_job_ = false;
            ++cover_cursor_;  // 完成即前进（crossmux 同款）：Detail 成功但服务器无封面图的书
                              // 若靠 exists 判定会无限重拉，必须主动跳过
            covers_page_ = -1;
            RebuildScreen();  // 让 DrawHome 重载当前页封面
            return;
        case Operation::Event::QrReady:
        case Operation::Event::Authenticated:
            // 登录墙：与 crossmux 一致，停止本次会话的后台补拉，不打扰用户
            cover_job_ = false;
            cover_stopped_ = true;
            return;
        case Operation::Event::Failed: {
            cover_job_ = false;
            if (static_cast<Error>(op_error_.load()) == Error::SessionExpired) {
                cover_stopped_ = true;  // 登录失效：停止会话
                return;
            }
            // 单本书失败（如 CB_ 开头的公众号/有声条目服务器不提供详情）：
            // 跳过继续补下一本，否则第一本坏书会让整页封面永远拉不到
            ++cover_cursor_;
            return;
        }
        case Operation::Event::Cancelled:
            // 打断路径（StartJob）已清 cover_job_，此处兜底；不标记会话停止
            cover_job_ = false;
            return;
    }
}

void WeReadApp::PollOperationEvent() {
    const uint8_t raw = op_event_.exchange(0);
    if (raw != 0)
        AdvanceJob(static_cast<Operation::Event>(raw));

    // 登录成功提示屏自动回落到作业对应状态
    if (state_ == State::LoginConfirmed && op_active_.load()) {
        SetState(StateForJob(retry_job_));
    }
}

void WeReadApp::AdvanceJob(Operation::Event event) {
    if (cover_job_) {
        HandleCoverJobEvent(event);  // 后台封面作业：事件不驱动状态机
        return;
    }
    if (exit_sync_background_) {
        // 退出上传已转后台（书架已先行显示）：完成/失败/被打断一律静默，
        // 否则会误触 Stop(false)/SyncNotice/Error 屏破坏书架状态
        exit_sync_background_ = false;
        return;
    }
    switch (event) {
        case Operation::Event::None:
        case Operation::Event::ChapterRangeReady:
        case Operation::Event::ChapterComplete:
            return;
        case Operation::Event::QrReady:
            SetState(State::Qr);
            return;
        case Operation::Event::Authenticated:
            SetState(State::LoginConfirmed);
            return;
        case Operation::Event::DetailReady:
            LoadDetailFromCache();
            SetState(State::DetailCoverLoading);
            return;
        case Operation::Event::Complete:
            cancel_requested_.store(false);
            switch (retry_job_) {
                case Job::Sync:
                    OpenShelf(false);
                    return;
                case Job::Detail:
                    // 全缓存快速路径（detail.bin+封面都在）不发 DetailReady，
                    // 而 OpenDetailFlow 已把 detail_loaded_ 置 false，必须在这里重载，
                    // 否则详情屏永远停留在"详情数据不可用"。
                    LoadDetailFromCache();
                    SetState(State::Detail);
                    return;
                case Job::Download:
                    if (open_after_download_) {
                        open_after_download_ = false;
                        OpenEpubInReader();  // "阅读"触发的整书缓存 → 完成即移交阅读器
                    } else {
                        SetState(State::OpenBook);
                    }
                    return;
                case Job::ProgressSync:
                    HandleProgressSyncComplete();
                    return;
                case Job::Browse:
                    if (!LoadBrowseCache()) {
                        error_ = Error::SdCard;
                        SetState(State::Error);
                        return;
                    }
                    if (browse_tab_ >= kBrowseTabRefresh)
                        browse_tab_ = 0;  // 重新缓存后回到首个列表
                    EnterBrowseList();
                    return;
                case Job::ShelfCover:
                    return;  // 封面作业事件由 HandleCoverJobEvent 处理，不会走到这里
            }
            return;
        case Operation::Event::Cancelled:
            cancel_requested_.store(false);
            if (reading_session_) {
                if (!reading_sync_exit_)
                    return;               // 打开同步被取消：留在阅读器
                ShowShelfAfterReading();  // 退出上传被取消：回书架
                return;
            }
            if (retry_job_ == Job::ProgressSync) {
                Stop(false);  // 面板取消：回阅读器
                return;
            }
            if (retry_job_ == Job::Browse) {
                SetState(State::Detail);  // 取消缓存：回详情页
                return;
            }
            OpenShelf(false);
            return;
        case Operation::Event::Failed:
            if (reading_session_) {
                if (!reading_sync_exit_)
                    return;               // 打开同步失败：保持本地位置继续阅读
                ShowShelfAfterReading();  // 退出上传失败：放弃本次同步，回书架
                return;
            }
            if (retry_job_ == Job::ProgressSync || retry_job_ == Job::Browse) {
                error_ = static_cast<Error>(op_error_.load());
                SetState(State::Error);
                return;
            }
            if (retry_job_ == Job::Detail && detail_loaded_) {
                SetState(State::Detail);  // 封面补拉失败仍展示详情
                return;
            }
            error_ = static_cast<Error>(op_error_.load());
            OpenShelf(false);  // 刷新书架缓存后进入错误屏
            SetState(State::Error);
            return;
    }
}

void WeReadApp::PollProgress() {
    // 外部步进看门狗：worker 阻塞在 step() 内部时（如限流后半开连接上的
    // esp_http_client_read 自旋），worker 侧 120s 看门狗永不触发，这里从
    // UI 任务侧检测 step 返回停滞并打点。只记录不取消：跨任务杀 TLS 会
    // 泄漏连接状态；debugState 跨任务读取非原子字段，仅作诊断用途。
    constexpr unsigned long kStepStallReportMs = 90000;
    if (op_active_.load() && op_step_last_ms_.load() != 0) {
        const unsigned long idleMs = millis() - op_step_last_ms_.load();
        if (idleMs > kStepStallReportMs) {
            if (!op_stall_reported_.exchange(true)) {
                LOG_ERR("APP", "step blocked %lus heap=%u state=%s", (unsigned long)(idleMs / 1000),
                        (unsigned)ESP.getFreeHeap(), operation_.debugState());
            }
        } else {
            op_stall_reported_.store(false);
        }
    }
    if (state_ == State::Connecting && op_active_.load()) {
        const uint32_t total = op_total_.load();
        if (total > 0 && retry_job_ == Job::Sync) {
            state_ = State::Syncing;
            RebuildScreen();  // Connecting → Syncing 换屏
        }
    }
    if (state_ == State::Syncing || state_ == State::Downloading ||
        state_ == State::DetailLoading || state_ == State::DetailCoverLoading) {
        RefreshProgress();
    }
}

// 进度同步完成：按比较结果决定下一步（提示 / 选择方向 / 应用远端）
void WeReadApp::HandleProgressSyncComplete() {
    if (reading_session_) {
        // 阅读会话托管的静默同步：无 UI
        const auto outcome =
            static_cast<WeReadClient::ProgressSyncOutcome>(op_sync_outcome_.load());
        if (!reading_sync_exit_) {
            // 打开书籍时的同步：跳到云端进度对应位置，保持在阅读器
            if (outcome == WeReadClient::ProgressSyncOutcome::ApplyRemote) {
                ApplyRemoteProgress();
            }
            return;  // AlreadySynced/其他：云端与本地一致，原地阅读
        }
        ShowShelfAfterReading();  // 退出时的上传：完成即回书架
        return;
    }
    switch (static_cast<WeReadClient::ProgressSyncOutcome>(op_sync_outcome_.load())) {
        case WeReadClient::ProgressSyncOutcome::AlreadySynced:
            sync_notice_kind_ = SyncNoticeKind::UpToDate;
            SetState(State::SyncNotice);
            return;
        case WeReadClient::ProgressSyncOutcome::SelectionRequired:
            sync_selected_ = 0;
            SetState(State::SyncChoice);
            return;
        case WeReadClient::ProgressSyncOutcome::ApplyRemote:
            ApplyRemoteProgress();
            return;
        case WeReadClient::ProgressSyncOutcome::LocalUploaded:
            sync_notice_kind_ = SyncNoticeKind::Uploaded;
            SetState(State::SyncNotice);
            return;
        case WeReadClient::ProgressSyncOutcome::Pending:
            break;
    }
    error_ = Error::Protocol;
    SetState(State::Error);
}

// 远端进度 → toc 序号 + 章内比例，交给板级写回页码；映射失败保持原位置
void WeReadApp::ApplyRemoteProgress() {
    const std::string tocPath = WeReadStore::tocPath(sync_book_id_);
    uint32_t tocIndex = 0;
    float chapterFraction = 0.0f;
    float bookFraction = 0.0f;
    bool mapped = op_sync_has_chapter_offset_.load() &&
                  WeReadStore::mapChapterToPosition(tocPath, sync_remote_chapter_uid_,
                                                    op_sync_remote_offset_.load(), tocIndex,
                                                    chapterFraction, bookFraction);
    if (!mapped) {
        WeReadStore::TocRecord chapter;
        uint32_t chapterOffset = 0;
        const float remoteFraction = op_sync_remote_permille_.load() / 1000.0f;
        if (WeReadStore::mapFractionToChapter(tocPath, remoteFraction, chapter, chapterOffset) &&
            chapter.wordCount > 0) {
            tocIndex = chapter.chapterIdx;
            chapterFraction = (float)chapterOffset / (float)chapter.wordCount;
            mapped = true;
        }
    }
    if (!mapped) {
        sync_notice_kind_ = SyncNoticeKind::RemoteUnavailable;
        SetState(State::SyncNotice);
        return;
    }
    if (apply_progress_cb_ != nullptr) {
        apply_progress_cb_(apply_progress_cb_arg_, sync_book_id_, tocIndex, chapterFraction);
    }
    sync_notice_kind_ = SyncNoticeKind::Applied;
    SetState(State::SyncNotice);
}

void WeReadApp::LoadDetailFromCache() {
    detail_loaded_ = false;
    detail_intro_.clear();
    detail_ = {};
    const std::string bookDir = WeReadStore::bookDirectory(pending_book_.bookId);
    FILE* f = fopen(WeReadStore::detailPath(bookDir).c_str(), "rb");
    if (f == nullptr)
        return;
    if (fread(&detail_, sizeof(detail_), 1, f) == 1 &&
        detail_.magic == WeReadStore::kBookDetailMagic) {
        uint32_t introLen = detail_.introLength;
        if (introLen > kIntroBytesMax)
            introLen = kIntroBytesMax;
        detail_intro_.resize(introLen);
        if (introLen > 0 && fread(detail_intro_.data(), 1, introLen, f) != introLen) {
            detail_intro_.clear();
        }
        detail_loaded_ = true;
        // 简介分页参数（30px 字号：每行约 15 字、每页约 19 行）
        intro_page_ = 0;
        intro_page_count_ = 1;
        if (!detail_intro_.empty()) {
            constexpr int kCharsPerPage = 280;
            intro_page_count_ = (int)((detail_intro_.size() + kCharsPerPage - 1) / kCharsPerPage);
            if (intro_page_count_ < 1)
                intro_page_count_ = 1;
        }
    }
    fclose(f);
}

// ---------------------------------------------------------------------------
// 输入分发（LVGL 定时器上下文）
// ---------------------------------------------------------------------------

void WeReadApp::PollInput() {
    const uint8_t flags = input_flags_.exchange(0);
    if (flags == 0)
        return;
    const bool up = flags & kInputUp;
    const bool down = flags & kInputDown;
    const bool press = flags & kInputPress;
    const bool back = flags & kInputBack;

    switch (state_) {
        case State::Disclaimer: {
            if (up || down) {
                disclaimer_selected_ = disclaimer_selected_ == 0 ? 1 : 0;
                RebuildScreen();
            }
            if (press) {
                if (disclaimer_selected_ == 0) {
                    Stop();
                } else {
                    WeReadStore::acceptDisclaimer();
                    EnterApp();
                }
            }
            // 声明屏 Back 无操作（防止误退）
            return;
        }
        case State::Home: {
            if (home_tab_ == HomeTab::Shelf) {
                if (up) {
                    if (shelf_selected_ > 0)
                        shelf_selected_--;
                    RebuildScreen();
                }
                if (down && (uint32_t)shelf_selected_ + 1 < shelf_count_) {
                    shelf_selected_++;
                    RebuildScreen();
                }
                if (press)
                    OpenDetailFlow();
                if (back)
                    Stop();  // 书架屏 Back = 退出应用
                return;
            }
            // 设置页：上/下选 3 项，按下执行；BOOT 单击/双击均回书架
            if (up && manage_selected_ > 0) {
                manage_selected_--;
                RebuildScreen();
            }
            if (down && manage_selected_ < kManageEntryCount - 1) {
                manage_selected_++;
                RebuildScreen();
            }
            if (press) {
                switch (manage_selected_) {
                    case 0:
                        StartSync();
                        return;
                    case 1:
                        PerformClearCache();
                        return;
                    case 2:
                        PerformLogout();
                        return;
                }
            }
            if (back) {
                home_tab_ = HomeTab::Shelf;
                RebuildScreen();
            }
            return;
        }
        case State::Qr:
            // 登录页 BOOT = 直接退出应用回首页（未登录无书架数据，
            // 取消后停在空书架没有意义；Stop 内部会取消进行中的同步作业）
            if (back)
                Stop();
            return;
        case State::Connecting:
        case State::Syncing:
        case State::DetailLoading:
        case State::DetailCoverLoading:
        case State::Downloading:
        case State::LoginConfirmed:
        case State::BrowseLoading:
            if (back)
                RequestCancel();
            return;
        case State::Detail: {
            if (up && detail_selected_ > 0) {
                detail_selected_--;
                RebuildScreen();
            }
            if (down && detail_selected_ < kDetailActionCount - 1) {
                detail_selected_++;
                RebuildScreen();
            }
            if (press)
                ActivateDetailAction();
            if (back) {
                detail_selected_ = 0;
                SetState(State::Home);
            }
            return;
        }
        case State::Introduction: {
            if (up && intro_page_ > 0) {
                intro_page_--;
                RebuildScreen();
            }
            if (down && intro_page_ < intro_page_count_ - 1) {
                intro_page_++;
                RebuildScreen();
            }
            if (back)
                SetState(State::Detail);
            return;
        }
        case State::Error:
            if (press)
                RetryJob();
            if (back) {
                if (sync_panel_)
                    Stop(false);  // 面板出错回阅读器
                else if (retry_job_ == Job::Browse)
                    SetState(State::Detail);  // 划线/书评出错回详情
                else
                    SetState(State::Home);
            }
            return;
        case State::LogoutError:
            if (press || back)
                SetState(State::Home);
            return;
        case State::CacheCleared:
            if (press || back)
                SetState(State::Home);
            return;
        case State::CacheClearError:
            if (press)
                PerformClearCache();
            if (back)
                SetState(State::Home);
            return;
        case State::OpenBook:
            // 缓存完成：按下移交 EPUB 阅读器，BOOT 回书架
            if (press)
                OpenEpubInReader();
            if (back)
                OpenShelf(false);
            return;
        case State::Cancelling:
        case State::ClearingCache:
            return;  // 等待自动流转
        case State::ProgressSync:
            // 同步进行中：BOOT 直接放弃并回阅读器
            if (back)
                Stop(false);
            return;
        case State::SyncChoice:
            if (up || down) {
                sync_selected_ = sync_selected_ == 0 ? 1 : 0;
                RebuildScreen();
            }
            if (press) {
                // 0 = 下载远端（应用远端位置），1 = 上传本地（同时上报本次阅读时长）
                sync_mode_ = sync_selected_ == 0 ? WeReadClient::ProgressSyncMode::ApplyRemote
                                                 : WeReadClient::ProgressSyncMode::UploadLocal;
                StartJob(Job::ProgressSync);
            }
            if (back)
                Stop(false);
            return;
        case State::SyncNotice:
            if (press || back)
                Stop(false);
            return;
        case State::Browse: {
            if (up) {
                if (browse_selected_ > 0) {
                    browse_selected_--;
                    ScrollBrowseWindow();
                    RebuildScreen();
                } else {
                    // 顶格再上：切上一个标签（循环）
                    OpenBrowseTab(browse_tab_ == 0 ? kBrowseTabCount - 1 : browse_tab_ - 1);
                }
                return;
            }
            if (down) {
                if (browse_selected_ + 1 < BrowseItemCount()) {
                    browse_selected_++;
                    ScrollBrowseWindow();
                    RebuildScreen();
                } else if (browse_has_more_) {
                    LoadBrowseNextPage();
                } else {
                    // 末行再下：切下一个标签（循环）
                    OpenBrowseTab(browse_tab_ + 1 >= kBrowseTabCount ? 0 : browse_tab_ + 1);
                }
                return;
            }
            if (press) {
                if (browse_selected_ >= (int)browse_header_.count) {
                    LoadBrowseNextPage();  // "下一页"占位行
                    return;
                }
                OpenBrowseDetail();
                return;
            }
            if (back)
                SetState(State::Detail);
            return;
        }
        case State::BrowseText:
            if (up && browse_text_page_ > 0) {
                browse_text_page_--;
                RebuildScreen();
            }
            if (down && browse_text_page_ + 1 < browse_text_pages_) {
                browse_text_page_++;
                RebuildScreen();
            }
            if (press || back)
                SetState(State::Browse);
            return;
    }
}

// ---------------------------------------------------------------------------
// 划线/书评：列表与正文（协议见 core/WeReadBrowse.h，这里只做取数与分页）
// ---------------------------------------------------------------------------

namespace {

// 列表标签 → 协议 Kind（仅 tab < kBrowseTabRefresh 有效）
WeReadBrowse::Kind browseKindForTab(int tab) {
    switch (tab) {
        case 0:
            return WeReadBrowse::Kind::PopularHighlights;
        case 1:
            return WeReadBrowse::Kind::MyHighlights;
        default:
            return WeReadBrowse::Kind::PopularReviews;
    }
}

// UTF-8 序列字节数（按首字节判断；非法首字节按 1 字节处理）
size_t utf8SequenceLength(unsigned char lead) {
    if ((lead & 0xE0) == 0xC0)
        return 2;
    if ((lead & 0xF0) == 0xE0)
        return 3;
    if ((lead & 0xF8) == 0xF0)
        return 4;
    return 1;
}

}  // namespace

void WeReadApp::OpenBrowseTab(int tab) {
    browse_tab_ = (tab < 0 || tab >= kBrowseTabCount) ? 0 : tab;
    // 无缓存清单（首次进入）或选了"重新缓存"：联网缓存整本
    if (browse_tab_ >= kBrowseTabRefresh || !LoadBrowseCache()) {
        StartBrowseCache();
        return;
    }
    EnterBrowseList();
}

void WeReadApp::StartBrowseCache() {
    if (!WeReadHttpClient::networkReady()) {
        error_ = Error::Network;
        retry_job_ = Job::Browse;
        SetState(State::Error);
        return;
    }
    StartJob(Job::Browse);
}

bool WeReadApp::LoadBrowseCache() {
    WeReadStore::Session session;
    if (!WeReadStore::loadSession(session))
        return false;
    return WeReadBrowse::loadCache(pending_book_.bookId, session.vid, browse_manifest_);
}

// 用当前缓存清单进入列表页：该标签没有缓存页时保持空列表（可用上/下拨切换标签）
void WeReadApp::EnterBrowseList() {
    if (browse_tab_ >= kBrowseTabRefresh)
        browse_tab_ = 0;
    LoadBrowsePage(0);
    browse_selected_ = 0;
    browse_top_ = 0;
    SetState(State::Browse);
}

bool WeReadApp::LoadBrowsePage(uint32_t page) {
    CloseBrowsePage();
    if (browse_tab_ >= kBrowseTabRefresh)
        return false;
    const WeReadBrowse::Kind kind = browseKindForTab(browse_tab_);
    const size_t idx = WeReadBrowse::kindIndex(kind);
    if (browse_manifest_.pageCounts[idx] == 0)
        return false;
    if (!WeReadBrowse::openPage(pending_book_.bookId, browse_manifest_, kind, page, browse_header_,
                                browse_index_, browse_text_)) {
        return false;
    }
    browse_page_ = page;
    browse_has_more_ = page + 1 < browse_manifest_.pageCounts[idx];
    return true;
}

void WeReadApp::LoadBrowseNextPage() {
    if (!LoadBrowsePage(browse_page_ + 1)) {
        error_ = Error::SdCard;
        SetState(State::Error);
        return;
    }
    browse_selected_ = 0;
    browse_top_ = 0;
    RebuildScreen();
}

void WeReadApp::CloseBrowsePage() {
    if (browse_index_.isOpen())
        browse_index_.close();
    if (browse_text_.isOpen())
        browse_text_.close();
    browse_header_ = {};
    browse_page_ = 0;
    browse_has_more_ = false;
}

void WeReadApp::ScrollBrowseWindow() {
    if (browse_selected_ < browse_top_)
        browse_top_ = browse_selected_;
    if (browse_selected_ >= browse_top_ + kBrowseVisibleRows) {
        browse_top_ = browse_selected_ - kBrowseVisibleRows + 1;
    }
}

int WeReadApp::BrowseItemCount() const {
    return (int)browse_header_.count + (browse_has_more_ ? 1 : 0);
}

const char* WeReadApp::BrowseTabTitle() const {
    switch (browse_tab_) {
        case 0:
            return "热门划线";
        case 1:
            return "我的划线";
        case 2:
            return "热门书评";
        case kBrowseTabRefresh:
            return "重新缓存";
    }
    return "划线书评";
}

// 取列表行：第 browse_header_.count 行是"下一页"占位行
bool WeReadApp::ReadBrowseRow(int index, char* preview, size_t previewSize, char* meta,
                              size_t metaSize) {
    if (preview == nullptr || previewSize < 8 || index < 0)
        return false;
    preview[0] = '\0';
    if (meta != nullptr && metaSize > 1)
        meta[0] = '\0';

    if (index >= (int)browse_header_.count) {
        if (!browse_has_more_)
            return false;
        snprintf(preview, previewSize, "下一页…");
        return true;
    }

    WeReadBrowse::Record record;
    if (!WeReadBrowse::readRecord(browse_index_, browse_header_, (uint32_t)index, record))
        return false;

    // 预览：读到首个换行为止，或截到 previewSize（预留省略号位置）
    size_t used = 0;
    uint32_t consumed = 0;
    if (browse_text_.seek(record.textOffset)) {
        while (consumed < record.textLength && used + 7 < previewSize) {
            char lead = 0;
            if (browse_text_.read(&lead, 1) != 1)
                break;
            const size_t seq = utf8SequenceLength((unsigned char)lead);
            if (record.textLength - consumed < seq)
                break;
            if (lead == '\n' || lead == '\r')
                break;
            if (seq > 1 && browse_text_.read(preview + used + 1, seq - 1) != (int)(seq - 1))
                break;
            preview[used] = lead;
            used += seq;
            consumed += (uint32_t)seq;
        }
    }
    if (used == 0) {
        snprintf(preview, previewSize, "（本机缓存无正文）");
        return true;
    }
    if (consumed < record.textLength) {
        memcpy(preview + used, "…", 3);
        used += 3;
    }
    preview[used] = '\0';

    if (meta != nullptr && metaSize > 1) {
        size_t filled = 0;
        const auto append = [&](const char* text) {
            if (text == nullptr || text[0] == '\0' || filled + 2 >= metaSize)
                return;
            const int n =
                snprintf(meta + filled, metaSize - filled, "%s%s", filled == 0 ? "" : " · ", text);
            if (n <= 0)
                return;
            filled += (size_t)n;
            if (filled >= metaSize)
                filled = metaSize - 1;
            meta[filled] = '\0';
        };
        append(record.chapter);
        append(record.author);
        char extra[48];
        if (record.heat > 0) {
            snprintf(extra, sizeof(extra), "热度 %lu", (unsigned long)record.heat);
            append(extra);
        }
        if (record.rating > 0) {
            snprintf(extra, sizeof(extra), "评分 %.1f",
                     record.rating > 5 ? record.rating / 10.0f : (float)record.rating);
            append(extra);
        }
    }
    return true;
}

// 把选中条目全文读进内存（单条上限 64KB），按字符数分页
void WeReadApp::OpenBrowseDetail() {
    if (browse_selected_ < 0 || browse_selected_ >= (int)browse_header_.count)
        return;
    if (!WeReadBrowse::readRecord(browse_index_, browse_header_, (uint32_t)browse_selected_,
                                  browse_record_)) {
        error_ = Error::SdCard;
        SetState(State::Error);
        return;
    }

    browse_detail_text_.clear();
    uint32_t length = browse_record_.textLength;
    if (length > WeReadBrowse::kMaxItemTextBytes)
        length = WeReadBrowse::kMaxItemTextBytes;
    if (length > 0 && browse_text_.seek(browse_record_.textOffset)) {
        browse_detail_text_.resize(length);
        const int got = browse_text_.read(browse_detail_text_.data(), length);
        if (got <= 0) {
            browse_detail_text_.clear();
            error_ = Error::SdCard;
            SetState(State::Error);
            return;
        }
        browse_detail_text_.resize((size_t)got);
    }

    browse_text_truncated_ = (browse_record_.flags & WeReadBrowse::kRecordTextTruncated) != 0;
    browse_text_page_ = 0;
    ClampBrowseTextPages();
    SetState(State::BrowseText);
}

void WeReadApp::ClampBrowseTextPages() {
    size_t chars = 0;
    const size_t size = browse_detail_text_.size();
    for (size_t i = 0; i < size;) {
        i += utf8SequenceLength((unsigned char)browse_detail_text_[i]);
        ++chars;
    }
    browse_text_pages_ =
        chars == 0 ? 1 : (int)((chars + kBrowseTextCharsPerPage - 1) / kBrowseTextCharsPerPage);
    if (browse_text_page_ >= browse_text_pages_)
        browse_text_page_ = browse_text_pages_ - 1;
    if (browse_text_page_ < 0)
        browse_text_page_ = 0;
}

size_t WeReadApp::BrowseTextOffsetForChar(size_t charIndex) const {
    const size_t size = browse_detail_text_.size();
    size_t offset = 0;
    size_t chars = 0;
    while (offset < size && chars < charIndex) {
        offset += utf8SequenceLength((unsigned char)browse_detail_text_[offset]);
        ++chars;
    }
    return offset;
}

std::string WeReadApp::BrowseTextPageText(int page) const {
    const size_t begin = BrowseTextOffsetForChar((size_t)page * kBrowseTextCharsPerPage);
    const size_t end = BrowseTextOffsetForChar((size_t)(page + 1) * kBrowseTextCharsPerPage);
    if (begin >= end)
        return {};
    return std::string(browse_detail_text_, begin, end - begin);
}

void WeReadApp::ActivateHome() {}

// 双击 BOOT：书架 <-> 设置页切换（仅书架/设置页响应）。
// 板级经 Application::Schedule 在主任务调用——主任务不持 LVGL 锁，
// 必须像 Start/Stop 一样显式拿 lvgl_port 递归锁，否则与 LVGL 任务
// 渲染/UiTick 并发操作对象树（现象：lv_obj_delete 卡死、IDLE0 看门狗超时）。
void WeReadApp::ToggleSettingsPage() {
    if (state_ != State::Home)
        return;
    lvgl_port_lock(0);
    home_tab_ = home_tab_ == HomeTab::Shelf ? HomeTab::Settings : HomeTab::Shelf;
    manage_selected_ = 0;  // 进入设置页默认选中"刷新书架"
    RebuildScreen();
    lvgl_port_unlock();
}

void WeReadApp::OpenDetailFlow() {
    if (shelf_open_ &&
        !WeReadStore::readShelfRecord(shelf_file_, ShelfRowForDisplay((uint32_t)shelf_selected_),
                                      pending_book_)) {
        LOG_ERR("APP", "read shelf record %d failed", shelf_selected_);
        return;
    }
    if (pending_book_.bookId[0] == '\0') {
        LOG_ERR("APP", "shelf record %d has empty bookId", shelf_selected_);
        return;
    }
    if (!WeReadHttpClient::networkReady()) {
        // 离线：已缓存整书的书直接移交阅读器（详情/划线书评等均需联网，
        // 离线唯一有意义的动作就是阅读），阅读进度保持本地上次位置；
        // 未缓存的书只能联网获取，维持网络错误提示
        if (WeReadStore::bookCached(pending_book_)) {
            OpenEpubInReader();
        } else {
            error_ = Error::Network;
            SetState(State::Error);
        }
        return;
    }
    detail_selected_ = 0;
    detail_loaded_ = false;
    StartJob(Job::Detail);
}

void WeReadApp::ActivateDetailAction() {
    switch (static_cast<DetailAction>(detail_selected_)) {
        case DetailAction::Introduction:
            intro_page_ = 0;
            SetState(State::Introduction);
            return;
        case DetailAction::Read: {
            const std::string path = WeReadStore::finalBookPath(pending_book_);
            if (Storage.exists(path.c_str())) {
                OpenEpubInReader();  // EPUB 已生成 → 直接移交阅读器
            } else if (!WeReadHttpClient::networkReady()) {
                error_ = Error::Network;
                SetState(State::Error);
            } else {
                open_after_download_ = true;  // 下载完成后自动移交
                StartJob(Job::Download);
            }
            return;
        }
        case DetailAction::Cache:
            open_after_download_ = false;  // 仅缓存，完成后停留"书籍已就绪"
            if (!WeReadHttpClient::networkReady()) {
                error_ = Error::Network;
                SetState(State::Error);
            } else {
                StartJob(Job::Download);
            }
            return;
    }
}

void WeReadApp::PerformClearCache() {
    if (shelf_open_) {
        shelf_file_.close();
        shelf_open_ = false;
    }
    clear_done_.store(0);
    clear_total_.store(0);
    clear_finished_.store(false);
    clear_result_.store(false);
    clear_tick_ = 0;
    SetState(State::ClearingCache);  // 画进度屏（label 指针在 RebuildScreen 里建立）
    // 清理放临时后台任务：递归删除目录耗时数秒，同步做会卡死 LVGL 任务；
    // 完成后置标志，UiTick 检测并流转到 CacheCleared/CacheClearError
    constexpr void (*taskBody)(void*) = [](void* arg) {
        auto* self = static_cast<WeReadApp*>(arg);
        WeReadStore::ClearProgressFn cb = [](void* ctx, uint32_t done, uint32_t total) {
            auto* app = static_cast<WeReadApp*>(ctx);
            app->clear_done_.store(done);
            app->clear_total_.store(total);
        };
        const bool ok = WeReadStore::clearCache(cb, self) && WeReadStore::clearShelf();
        self->clear_result_.store(ok);
        self->clear_finished_.store(true);
        vTaskDelete(nullptr);
    };
    if (xTaskCreate(taskBody, "wr_clear", 4096, this, 2, nullptr) != pdPASS) {
        // 创建失败退化为同步清理
        const bool ok = WeReadStore::clearCache() && WeReadStore::clearShelf();
        SetState(ok ? State::CacheCleared : State::CacheClearError);
    }
}

// UiTick 每 200ms 调用：进度文本按 1s 节流刷新；完成立即流转
void WeReadApp::TickClearingCache() {
    if (state_ != State::ClearingCache)
        return;
    if (clear_finished_.load()) {
        SetState(clear_result_.load() ? State::CacheCleared : State::CacheClearError);
        return;
    }
    if (++clear_tick_ < 5)
        return;  // 5 × 200ms = 1s
    clear_tick_ = 0;
    if (clearing_label_ != nullptr) {
        lv_label_set_text_fmt(clearing_label_, "正在清理缓存… %lu/%lu",
                              static_cast<unsigned long>(clear_done_.load()),
                              static_cast<unsigned long>(clear_total_.load()));
    }
}

void WeReadApp::PerformLogout() {
    // 先清空 TF 卡微信读书全部缓存（书籍/封面/划线书评/书架索引），再删除登录凭据。
    // 必须先关书架句柄——FatFs 对打开中的文件删除会失败。
    if (shelf_open_) {
        shelf_file_.close();
        shelf_open_ = false;
    }
    if (!WeReadStore::clearCache() || !WeReadStore::clearShelf()) {
        SetState(State::LogoutError);
        return;
    }
    if (!WeReadStore::clearSession()) {
        SetState(State::LogoutError);
        return;
    }
    shelf_count_ = 0;
    StartSync();  // 缓存与凭据已清，直接进入登录/同步流程
}

void WeReadApp::OpenEpubInReader() {
    const std::string path = WeReadStore::finalBookPath(pending_book_);
    LOG_INF("APP", "handoff to epub reader: %s", path.c_str());
    if (open_book_cb_ != nullptr)
        open_book_cb_(open_book_cb_arg_, path.c_str());
    // 进入阅读会话托管：weread 隐藏待命（不 Stop），移交后自动拉云端进度，
    // 云端有进度则跳转（需求：打开即同步云端位置）
    EnterReadingSession();
    if (WeReadHttpClient::networkReady()) {
        strncpy(sync_book_id_, pending_book_.bookId, sizeof(sync_book_id_) - 1);
        sync_book_id_[sizeof(sync_book_id_) - 1] = '\0';
        sync_local_fraction_ = 0.0f;  // 本地基准未折算：ApplyRemote 模式以云端位置为准
        sync_local_toc_index_ = 0;
        sync_mode_ = WeReadClient::ProgressSyncMode::ApplyRemote;
        StartJob(Job::ProgressSync);
    }
    // 无网络：保持本地（NVS）上次阅读位置，不做云端同步
}

// 移交阅读器后的托管：weread 界面隐藏但保持运行（worker 处理进度同步）
void WeReadApp::EnterReadingSession() {
    lvgl_port_lock(0);
    reading_session_ = true;
    reading_sync_exit_ = false;  // 打开时先做"应用云端"方向的同步
    if (root_ != nullptr)
        lv_obj_add_flag(root_, LV_OBJ_FLAG_HIDDEN);
    state_ = State::OpenBook;  // 无输入处理、无进度刷新，仅占位防书架逻辑误触发
    lv_obj_invalidate(lv_screen_active());
    lvgl_port_unlock();
}

// 阅读器退出：上传本地进度后回微信读书书架（板级在主任务调用）
// 主任务不持 LVGL 锁——StartJob→SetState→RebuildScreen 必须在递归锁内，
// 否则与 LVGL 任务并发操作对象树（现象：lv_obj_delete 卡死、屏幕空白）。
void WeReadApp::ExitReadingWithSync(const char* bookId, float fraction, uint32_t tocIndex) {
    if (!running_.load() || !reading_session_ || bookId == nullptr || bookId[0] == '\0') {
        ResumeForShelf();  // 无有效会话：直接恢复书架
        return;
    }
    if (!WeReadHttpClient::networkReady()) {
        ResumeForShelf();  // 无网络：跳过上传，保持本地进度
        return;
    }
    lvgl_port_lock(0);
    strncpy(sync_book_id_, bookId, sizeof(sync_book_id_) - 1);
    sync_book_id_[sizeof(sync_book_id_) - 1] = '\0';
    sync_local_fraction_ = fraction;
    sync_local_toc_index_ = tocIndex;
    sync_mode_ = WeReadClient::ProgressSyncMode::UploadLocal;
    reading_sync_exit_ = true;  // 退出方向：上传转后台，结果静默
    StartJob(Job::ProgressSync);
    exit_sync_background_ = true;  // StartJob 会清标志，须在其后置位
    ShowShelfAfterReading();       // 不等上传完成：立即恢复书架（后台失败本就静默放弃）
    lvgl_port_unlock();
}

// 同步完成/失败后恢复微信读书书架（板级主任务调用，需持 LVGL 锁）
void WeReadApp::ResumeForShelf() {
    lvgl_port_lock(0);
    reading_session_ = false;
    launch_step_ = LaunchStep::kNone;  // 防御：书架已同步重建，终止未完的后台启动序列
    if (root_ != nullptr) {
        lv_obj_clear_flag(root_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(root_);
    }
    lv_obj_invalidate(lv_screen_active());
    OpenShelf(false);  // 重建书架（reading_session_ 已清，进入正常书架流程）
    lvgl_port_unlock();
}

// ---------------------------------------------------------------------------
// 主页保留的后台启动序列（StartInBackground → UiTick/AdvanceLaunch 驱动）
// ---------------------------------------------------------------------------

// 结束启动序列：取消 root 隐藏并通知板级收起主页（两者同一把递归锁内，
// LVGL 合并为一次渲染，主页与书架之间不会出现中间帧）。
void WeReadApp::TakeOverScreen() {
    const bool launching = launch_step_ != LaunchStep::kNone;
    launch_step_ = LaunchStep::kNone;
    input_flags_.store(0);  // 丢弃启动期间积压的按键，避免切屏后立刻触发残留动作
    lvgl_port_lock(0);      // 调用方多已持锁（UiTick/Start），递归加锁安全
    if (root_ != nullptr) {
        lv_obj_clear_flag(root_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(root_);
    }
    lv_obj_invalidate(lv_screen_active());
    lvgl_port_unlock();
    if (launching && launch_ready_cb_ != nullptr)
        launch_ready_cb_(launch_ready_arg_);
}

void WeReadApp::NotifyLaunchProgress(int percent) {
    if (launch_progress_cb_ != nullptr)
        launch_progress_cb_(launch_progress_arg_, percent);
}

void WeReadApp::AdvanceLaunch() {
    switch (launch_step_) {
        case LaunchStep::kOpenShelf: {
            // 封面补拉状态复位（与 OpenShelf 一致）
            cover_job_ = false;
            cover_stopped_ = false;
            cover_page_ = -1;
            cover_cursor_ = 0;
            if (WeReadStore::openShelf(shelf_file_, shelf_count_)) {
                shelf_open_ = true;
                launch_scan_pos_ = 0;
                if (shelf_count_ == 0 || shelf_count_ > WeReadStore::kLargeShelfThreshold) {
                    // 空书架/超大书架：不做逐本标记扫描（与 BuildShelfDisplayOrder 行为一致）
                    launch_step_ = LaunchStep::kDrawHome;
                } else {
                    launch_cached_.clear();
                    launch_uncached_.clear();
                    launch_cached_.reserve(shelf_count_);
                    launch_uncached_.reserve(shelf_count_);
                    shelf_cached_.assign(shelf_count_, false);
                    launch_step_ = LaunchStep::kScanShelf;
                    NotifyLaunchProgress(0);
                }
            } else {
                // shelf.bin 缺失/损坏：与 OpenShelf(autoSync=true) 一致转同步流程
                LOG_INF("APP", "launch: shelf.bin unavailable, fallback to sync");
                shelf_open_ = false;
                TakeOverScreen();
                StartSync();
            }
            return;
        }
        case LaunchStep::kScanShelf: {
            // 每 tick 扫一批：readShelfRecord + exists 整书缓存检查。
            // 逐本 SD 随机 stat 是启动冻结十几秒的大头，拆批后主页保持响应，
            // 边框进度按已扫描本数实时填充。
            constexpr uint32_t kBatch = 12;
            const uint32_t end = (launch_scan_pos_ + kBatch < shelf_count_)
                                     ? launch_scan_pos_ + kBatch
                                     : shelf_count_;
            for (; launch_scan_pos_ < end; ++launch_scan_pos_) {
                WeReadStore::ShelfRecord rec;
                const bool ok = WeReadStore::readShelfRecord(shelf_file_, launch_scan_pos_, rec) &&
                                WeReadStore::bookCached(WeReadStore::bookRecord(rec));
                shelf_cached_[launch_scan_pos_] = ok;
                (ok ? launch_cached_ : launch_uncached_).push_back(launch_scan_pos_);
            }
            NotifyLaunchProgress((int)((uint64_t)launch_scan_pos_ * 90 / shelf_count_));
            if (launch_scan_pos_ >= shelf_count_) {
                // 稳定分区（与 BuildShelfDisplayOrder 相同）：已缓存整书的书排前
                LOG_INF("APP", "launch: shelf scan done, %u books (%u cached)",
                        (unsigned)shelf_count_, (unsigned)launch_cached_.size());
                if (launch_cached_.empty() || launch_uncached_.empty()) {
                    shelf_order_.clear();  // 全缓存/全未缓存 = 原顺序
                } else {
                    shelf_order_ = launch_cached_;
                    shelf_order_.insert(shelf_order_.end(), launch_uncached_.begin(),
                                        launch_uncached_.end());
                }
                launch_cached_.clear();
                launch_uncached_.clear();
                launch_step_ = LaunchStep::kDrawHome;
            }
            return;
        }
        case LaunchStep::kDrawHome:
            shelf_selected_ = 0;
            home_tab_ = HomeTab::Shelf;
            if (display_ != nullptr)
                display_->RequestFullRefresh();  // 进入书架全刷清残影
            SetState(State::Home);               // 重建书架（root 仍隐藏，仅渲染进 framebuffer）
            NotifyLaunchProgress(100);
            TakeOverScreen();  // 取消隐藏 + 板级 HideAppSelector（同锁合并渲染）
            return;
        case LaunchStep::kNone:
            return;
    }
}

void WeReadApp::ShowShelfAfterReading() {
    if (reading_session_done_cb_ != nullptr) {
        reading_session_done_cb_(reading_session_done_arg_);  // 板级：显示书架
        return;
    }
    ResumeForShelf();  // 无板级回调兜底
}

// 消费语音开书请求：书架就绪后按 bookId 定位书架行，走与手动点击一致的开书
// 链路——已缓存整书直接 OpenEpubInReader 移交（详情页"阅读"已缓存分支）；
// 未缓存则联网整书下载完成后移交（详情页"阅读"未缓存分支）。书架里找不到时
// 静默放弃（书架为空保留请求，待同步完成后书架再就绪时消费；行数>0 未命中
// 则作废）。超大书架（>kLargeShelfThreshold）与逐行扫描既有策略一致，放弃
// 自动开避免 LVGL 任务长时间阻塞。离线且未缓存时无可用动作，停留书架。
void WeReadApp::PollAutoOpenBookRequest() {
    if (auto_open_book_id_[0] == '\0')
        return;
    if (state_ != State::Home || home_tab_ != HomeTab::Shelf || !shelf_open_)
        return;
    // 一次性取出：避免 Home 停留期间重复触发
    char bookId[64];
    strncpy(bookId, auto_open_book_id_, sizeof(bookId) - 1);
    bookId[sizeof(bookId) - 1] = '\0';
    if (shelf_count_ > 0)
        auto_open_book_id_[0] = '\0';
    if (shelf_count_ == 0 || shelf_count_ > WeReadStore::kLargeShelfThreshold)
        return;
    for (uint32_t row = 0; row < shelf_count_; ++row) {
        WeReadStore::ShelfRecord rec;
        if (!WeReadStore::readShelfRecord(shelf_file_, row, rec))
            return;
        if (strcmp(rec.bookId, bookId) != 0)
            continue;
        pending_book_ = rec;
        if (WeReadStore::bookCached(pending_book_)) {
            OpenEpubInReader();
        } else if (WeReadHttpClient::networkReady()) {
            open_after_download_ = true;
            StartJob(Job::Download);
        }
        return;
    }
}

const char* WeReadApp::ErrorMessage() const {
    switch (error_) {
        case Error::Network:
            return "网络连接失败，请检查 Wi-Fi";
        case Error::SessionExpired:
            return "登录已过期，请重新同步";
        case Error::LoginFailed:
            return "登录失败，请重试";
        case Error::Protocol:
            return "服务端数据解析失败";
        case Error::SdCard:
            return "存储卡读写失败";
        case Error::Integrity:
            return "数据校验失败，请重试";
        case Error::Unavailable:
            return "服务暂时不可用";
        case Error::Clock:
            return "系统时间未同步";
        case Error::OutOfMemory:
            return "内存不足";
        case Error::WholeBookOnly:
            return "该书仅支持整书缓存";
        case Error::Cancelled:
            return "操作已取消";
        case Error::Ok:
            break;
    }
    return "发生未知错误";
}

}  // namespace weread
