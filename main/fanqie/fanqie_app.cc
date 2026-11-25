// FanqieApp 实现：状态机 + worker 作业 + LVGL 绘制，全部单实例。
// 线程模型与微信读书 App 一致：网络/解码在 worker 任务，LVGL 操作仅在
// ui_timer_（LVGL 主任务）回调里执行，按键回调只置输入标志。

#include "fanqie_app.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lvgl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "../weread/ui/weread_qr.h"
#include "display.h"  // RequestFullRefresh（墨水屏防残影，weread 同款）

#define TAG "FanqieApp"

namespace fanqie {

namespace {

constexpr int kTopBarHeight = 46;  // 与宿主 top_bar_ 高度一致（weread 同款）
constexpr int kSidePad = 12;
constexpr int kUiTickMs = 200;
constexpr int kWorkerStack = 12288;  // cJSON 解析 + BMP 解码（大块走 PSRAM）

constexpr uint8_t kOpCmdBegin = 1;  // 与 header kOpCmdNone 配套：命令编号从 1 开始
constexpr uint8_t kCmdStatus = kOpCmdBegin + 0;
constexpr uint8_t kCmdQr = kOpCmdBegin + 1;
constexpr uint8_t kCmdLoginPoll = kOpCmdBegin + 2;
constexpr uint8_t kCmdShelf = kOpCmdBegin + 3;
constexpr uint8_t kCmdCover = kOpCmdBegin + 4;
constexpr uint8_t kCmdDetail = kOpCmdBegin + 5;
constexpr uint8_t kCmdCache = kOpCmdBegin + 6;
constexpr uint8_t kCmdLogout = kOpCmdBegin + 7;

uint64_t NowMs() { return (uint64_t)(esp_timer_get_time() / 1000); }

// 字数展示：≥10000 折算万字
std::string FormatWordCount(long count) {
    char buf[32];
    if (count >= 10000) {
        snprintf(buf, sizeof(buf), "%ld.%ld万字", count / 10000, (count % 10000) / 1000);
    } else {
        snprintf(buf, sizeof(buf), "%ld字", count);
    }
    return buf;
}

// UTF-8 字符数
int Utf8Len(const std::string& s) {
    int n = 0;
    for (size_t i = 0; i < s.size();) {
        ++n;
        ++i;
        while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80)
            ++i;
    }
    return n;
}

// 书名展示规则（与电子书书架同款）：每行 4 个字；不超过 12 个字完整显示，
// 超过 12 个字显示前三行（12 字），第四行显示省略号
std::string FormatBookTitle(const std::string& s) {
    int n = Utf8Len(s);
    int limit = (n <= 12) ? n : 12;
    std::string out;
    size_t i = 0;
    for (int c = 0; c < limit && i < s.size(); c++) {
        out += s[i];
        ++i;
        while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) {
            out += s[i++];
        }
        if ((c + 1) % 4 == 0 && c + 1 < limit)
            out += '\n';
    }
    if (n > 12)
        out += "\n…";
    return out;
}

const char* CachedBadge(int cached) {
    switch (cached) {
        case 1:
            return "缓存中";
        case 2:
            return "已缓存";
        case 3:
            return "缓存失败";
        default:
            return "未缓存";
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

FanqieApp& FanqieApp::GetInstance() {
    static FanqieApp instance;
    return instance;
}

void FanqieApp::Start(Display* display) {
    if (running_.exchange(true))
        return;
    display_ = display;
    cancel_requested_.store(false);
    login_known_ = false;
    logged_in_ = false;
    qr_expired_hint_ = false;
    shelf_.clear();
    shelf_selected_ = 0;
    shelf_pages_loaded_ = 0;
    shelf_total_ = 0;
    shelf_has_more_ = false;
    shelf_load_more_ = false;
    shelf_more_hint_ = false;
    offline_shelf_ = false;  // 每次进入先走在线检查，失败后才退化为离线书架
    qr_content_.clear();
    error_ = Err::Ok;
    ReleaseCovers();
    qr_image_ = nullptr;
    busy_reported_ = true;  // 板级启动时已禁用省电定时；置"已报忙"迫使首个静止态必上报恢复计时
    full_refresh_pending_ = true;  // 每次进入第一帧全刷清残影，之后局刷

    // 本函数经 Application::Schedule 在主任务调用；LVGL 非线程安全，必须持
    // lvgl_port 递归锁再触碰控件（UiTick 在 LVGL 任务锁内运行，递归加锁安全）
    lvgl_port_lock(0);
    lv_obj_t* screen = lv_screen_active();
    root_ = lv_obj_create(screen);
    lv_obj_set_style_bg_color(root_, lv_obj_get_style_bg_color(screen, LV_PART_MAIN), 0);
    lv_obj_set_style_bg_opa(root_, LV_OPA_COVER, 0);
    lv_obj_set_size(root_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_pos(root_, 0, 0);
    lv_obj_set_style_radius(root_, 0, 0);
    lv_obj_set_style_border_width(root_, 0, 0);
    lv_obj_set_style_pad_all(root_, 0, 0);
    lv_obj_set_style_layout(root_, LV_LAYOUT_NONE, 0);
    lv_obj_set_scrollbar_mode(root_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(root_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(root_);

    ui_timer_ = lv_timer_create(UiTimerEntry, kUiTickMs, this);
    lvgl_port_unlock();

    op_event_.store(0);  // 清理上一次会话残留事件（worker 可能还在收尾）
    StartWorker();
    StartJob(Job::Status);
    SetState(State::Checking);
}

void FanqieApp::Stop() { Stop(true); }

void FanqieApp::Stop(bool to_selector) {
    if (!running_.exchange(false))
        return;
    cancel_requested_.store(true);
    lvgl_port_lock(0);
    if (ui_timer_ != nullptr) {
        lv_timer_del(ui_timer_);
        ui_timer_ = nullptr;
    }
    ReleaseCovers();
    if (qr_image_ != nullptr) {
        delete qr_image_;
        qr_image_ = nullptr;
    }
    if (root_ != nullptr) {
        lv_obj_delete(root_);
        root_ = nullptr;
        body_ = nullptr;
    }
    lvgl_port_unlock();
    if (to_selector && stop_cb_ != nullptr) {
        stop_cb_(stop_cb_arg_);
    }
}

void FanqieApp::SetState(State state) {
    if (state_ == state)
        return;
    state_ = state;
    RebuildScreen();
    // 省电联动：作业态（连接/扫码/过渡）不休眠，静止页恢复计时
    const bool busy = IsBusy(state);
    if (busy != busy_reported_ && busy_cb_ != nullptr) {
        busy_reported_ = busy;
        busy_cb_(busy_cb_arg_, busy);
    }
}

bool FanqieApp::IsBusy(State state) {
    switch (state) {
        case State::Checking:
        case State::Qr:
        case State::LoginOk:
            return true;
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// Worker（网络/解码任务）
// ---------------------------------------------------------------------------

void FanqieApp::StartWorker() {
    xTaskCreate(WorkerEntry, "fanqie_http", kWorkerStack, this, 4, nullptr);
}

void FanqieApp::WorkerEntry(void* arg) {
    static_cast<FanqieApp*>(arg)->WorkerLoop();
    vTaskDelete(nullptr);
}

void FanqieApp::WorkerLoop() {
    while (running_.load()) {
        const uint8_t cmd = op_cmd_.exchange(kOpCmdNone);
        if (cmd == kOpCmdNone) {
            if (cancel_requested_.load())
                break;
            vTaskDelay(pdMS_TO_TICKS(30));
            continue;
        }
        Event event = Event::None;
        Err err = Err::Ok;
        op_active_.store(true);

        switch (cmd) {
            case kCmdStatus: {
                bool login = false;
                std::string nick;
                HttpResult r = GetLoginStatus(login, nick);
                if (r == HttpResult::Ok) {
                    logged_in_ = login;
                    nickname_ = std::move(nick);
                    event = Event::LoginKnown;
                } else {
                    err = Err::Network;
                    event = Event::Failed;
                }
                break;
            }
            case kCmdQr: {
                HttpResult r = GetLoginQr(qr_content_);
                if (r == HttpResult::Ok) {
                    event = Event::QrReady;
                } else if (r == HttpResult::LoginRequired) {
                    err = Err::LoginRequired;
                    event = Event::Failed;
                } else if (r == HttpResult::NetworkError) {
                    err = Err::Network;
                    event = Event::Failed;
                } else {
                    err = Err::Server;
                    event = Event::Failed;
                }
                break;
            }
            case kCmdLoginPoll: {
                std::string state, nick;
                HttpResult r = GetLoginState(state, nick);
                if (r != HttpResult::Ok) {
                    // 轮询失败静默重试（网络抖动不应踢出二维码页）
                    event = Event::LoginWaiting;
                    break;
                }
                if (state == "confirmed") {
                    logged_in_ = true;
                    nickname_ = std::move(nick);
                    event = Event::LoginConfirmed;
                } else if (state == "expired") {
                    event = Event::LoginExpired;
                } else {
                    event = Event::LoginWaiting;
                }
                break;
            }
            case kCmdShelf: {
                // 分页拉取：shelf_load_more_ 为真时追加下一服务端页，否则整架
                // 替换。追加按 book_id 去重（防服务端跨页排序漂移产生重复项）。
                const bool append = shelf_load_more_;
                const int page = append ? shelf_pages_loaded_ + 1 : 1;
                std::vector<ShelfBook> books;
                int total = 0;
                bool has_more = false;
                HttpResult r = GetShelf(page, kShelfServerPageSize, books, total, has_more);
                if (r == HttpResult::Ok) {
                    if (!append)
                        shelf_.clear();
                    for (auto& b : books) {
                        bool dup = false;
                        for (const auto& e : shelf_) {
                            if (e.book_id == b.book_id) {
                                dup = true;
                                break;
                            }
                        }
                        if (!dup)
                            shelf_.push_back(std::move(b));
                    }
                    shelf_pages_loaded_ = page;
                    // 空页视为已到末尾，防 has_more 异常导致反复空拉
                    shelf_total_ = total > 0 ? total : (int)shelf_.size();
                    shelf_has_more_ = has_more && !books.empty();
                    event = Event::ShelfReady;
                } else if (r == HttpResult::LoginRequired) {
                    err = Err::LoginRequired;
                    event = Event::Failed;
                } else if (r == HttpResult::NetworkError) {
                    err = Err::Network;
                    event = Event::Failed;
                } else {
                    err = Err::Server;
                    event = Event::Failed;
                }
                break;
            }
            case kCmdCover: {
                const std::string book_id = pending_cover_book_;
                const int max_w = op_cover_w_.load();
                const int max_h = op_cover_h_.load();
                std::string bmp;
                HttpResult r = GetCover(book_id, bmp);
                if (r == HttpResult::Ok) {
                    auto* cover = new CoverImage();
                    if (cover->Load(bmp, max_w, max_h)) {
                        cover_result_ = cover;
                        event = Event::CoverReady;
                    } else {
                        delete cover;
                        cover_result_ = nullptr;
                        event = Event::CoverMissing;
                    }
                } else if (r == HttpResult::NotFound) {
                    cover_result_ = nullptr;
                    event = Event::CoverMissing;
                } else {
                    cover_result_ = nullptr;
                    event = Event::CoverMissing;  // 封面失败按缺失占位，不打断页面
                }
                break;
            }
            case kCmdDetail: {
                BookDetail d;
                HttpResult r = GetBookDetail(detail_book_id_, d);
                if (r == HttpResult::Ok) {
                    detail_ = std::move(d);
                    event = Event::DetailReady;
                } else if (r == HttpResult::LoginRequired) {
                    err = Err::LoginRequired;
                    event = Event::Failed;
                } else if (r == HttpResult::NetworkError) {
                    err = Err::Network;
                    event = Event::Failed;
                } else {
                    err = Err::Server;
                    event = Event::Failed;
                }
                break;
            }
            case kCmdCache: {
                HttpResult r = TriggerCache(detail_book_id_);
                if (r == HttpResult::Ok || r == HttpResult::QueueBusy) {
                    // 429（队列忙）同样回到缓存中轮询态，3s 后轮询详情自然衔接
                    event = Event::CacheQueued;
                } else if (r == HttpResult::LoginRequired) {
                    err = Err::LoginRequired;
                    event = Event::Failed;
                } else if (r == HttpResult::NetworkError) {
                    err = Err::Network;
                    event = Event::Failed;
                } else {
                    err = Err::Server;
                    event = Event::Failed;
                }
                break;
            }
            case kCmdLogout: {
                Logout();
                event = Event::LogoutDone;  // 尽力而为，失败也回登录页
                break;
            }
            default:
                break;
        }

        op_err_.store(static_cast<uint8_t>(err));
        op_event_.store(static_cast<uint8_t>(event));
        op_active_.store(false);
    }
}

// ---------------------------------------------------------------------------
// 作业发起（LVGL 任务）
// ---------------------------------------------------------------------------

void FanqieApp::StartJob(Job job) {
    uint8_t cmd;
    switch (job) {
        case Job::Status:
            cmd = kCmdStatus;
            break;
        case Job::Qr:
            cmd = kCmdQr;
            break;
        case Job::LoginPoll:
            cmd = kCmdLoginPoll;
            break;
        case Job::Shelf:
            cmd = kCmdShelf;
            break;
        case Job::Cover:
            cmd = kCmdCover;
            break;
        case Job::Detail:
            cmd = kCmdDetail;
            break;
        case Job::Cache:
            cmd = kCmdCache;
            break;
        case Job::Logout:
            cmd = kCmdLogout;
            break;
        default:
            return;
    }
    op_job_.store(static_cast<uint8_t>(job));
    op_event_.store(0);
    op_cmd_.store(cmd);
}

// ---------------------------------------------------------------------------
// 状态流转（LVGL 任务）
// ---------------------------------------------------------------------------

void FanqieApp::StartLoginFlow() {
    logged_in_ = false;
    qr_expired_hint_ = false;
    SetState(State::Qr);
    if (qr_image_ != nullptr) {
        delete qr_image_;
        qr_image_ = nullptr;
    }
    RebuildScreen();
    StartJob(Job::Qr);
}

void FanqieApp::HandleLoginRequired() {
    qr_expired_hint_ = true;  // 顶部提示"登录已过期"
    ReleaseDetailCover();
    detail_book_id_.clear();
    StartLoginFlow();
}

void FanqieApp::OpenShelf() {
    busy_title_ = "正在拉取番茄书架…";
    shelf_selected_ = 0;
    shelf_load_more_ = false;  // 全量刷新语义（进入书架/设置页"刷新书架"/详情返回共用）
    shelf_more_hint_ = false;
    offline_shelf_ = false;  // 明确的在线拉取：先清离线标记，失败再退化回离线书架
    SetState(State::ShelfLoading);
    StartJob(Job::Shelf);
}

// 书架页导航时惰性预取：选中项进入已加载尾部一屏且 worker 空闲时，后台追加
// 下一服务端页。追加失败留在书架页（footer 提示），再次下翻即可重试。
void FanqieApp::MaybeLoadMoreShelf() {
    if (state_ != State::Shelf || !shelf_has_more_ || op_active_.load())
        return;
    if (shelf_selected_ + kShelfPageSize < (int)shelf_.size())
        return;
    shelf_load_more_ = true;
    StartJob(Job::Shelf);
}

void FanqieApp::OpenDetail(const std::string& book_id) {
    detail_book_id_ = book_id;
    ReleaseDetailCover();
    SetState(State::DetailLoading);
    StartJob(Job::Detail);
}

void FanqieApp::TriggerCacheForDetail() {
    if (detail_book_id_.empty())
        return;
    SetState(State::DetailLoading);
    StartJob(Job::Cache);
}

void FanqieApp::StartReading() {
    if (open_book_cb_ == nullptr || detail_.books_id <= 0) {
        // books_id 缺失（服务端详情接口未下发或解析失败）会导致开书无效，打出便于定位
        ESP_LOGE(TAG, "StartReading blocked: cb=%d books_id=%ld cached=%d",
                 open_book_cb_ != nullptr ? 1 : 0, detail_.books_id, detail_.cached);
        return;
    }
    StartReadingId(detail_.books_id, detail_.title.empty() ? "番茄书籍" : detail_.title);
}

// 指定书移交阅读器：详情页"开始阅读"与离线书架直读共用。
// books_id 为云端 books 表 id；离线书架条目由 manifest 派生，id 必然合法。
void FanqieApp::StartReadingId(long books_id, const std::string& title) {
    if (open_book_cb_ == nullptr || books_id <= 0) {
        ESP_LOGE(TAG, "StartReadingId blocked: cb=%d books_id=%ld",
                 open_book_cb_ != nullptr ? 1 : 0, books_id);
        return;
    }
    // 应用退出（不回选择器：板级接管显示阅读器加载层），随后板级下载+打开
    Stop(false);
    open_book_cb_(open_book_cb_arg_, books_id, title.c_str());
}

// 网络失败兜底：用板级注入的数据源（本地已落盘番茄书）构造离线书架并进入。
// 无可读书（或未注入数据源）时也进入——空态页给出明确提示，离线时绝不进
// 错误屏（错误屏的"按下重试/返回"在持续离线时会形成循环）。
void FanqieApp::EnterOfflineShelf() {
    if (offline_shelf_provider_ != nullptr)
        shelf_ = offline_shelf_provider_();
    else
        shelf_.clear();
    ESP_LOGI(TAG, "offline shelf: %u book(s)", (unsigned)shelf_.size());
    // 最近阅读优先，未读垫底按 id 升序（与云端书架排序语义一致）
    std::sort(shelf_.begin(), shelf_.end(), [](const ShelfBook& a, const ShelfBook& b) {
        if (a.last_read != b.last_read)
            return a.last_read > b.last_read;
        return a.book_id < b.book_id;
    });
    offline_shelf_ = true;
    shelf_selected_ = 0;
    shelf_pages_loaded_ = 1;
    shelf_total_ = (int)shelf_.size();
    shelf_has_more_ = false;   // 离线书架无分页追加
    shelf_load_more_ = false;
    shelf_more_hint_ = false;
}

// ---------------------------------------------------------------------------
// 定时器与输入（LVGL 任务）
// ---------------------------------------------------------------------------

void FanqieApp::UiTimerEntry(lv_timer_t* timer) {
    static_cast<FanqieApp*>(lv_timer_get_user_data(timer))->UiTick();
}

void FanqieApp::UiTick() {
    if (!running_.load() || root_ == nullptr)
        return;
    PollInput();
    PollOperationEvent();
    PollTimers();
    AdvanceShelfCovers();
}

void FanqieApp::PollTimers() {
    const uint64_t now = NowMs();
    // 登录成功过渡：1.5s 后进书架
    if (state_ == State::LoginOk) {
        if (--login_ok_remaining_ticks_ <= 0) {
            OpenShelf();
        }
        return;
    }
    // 二维码页：等待 QrReady 后每 2s 轮询登录状态
    if (state_ == State::Qr && qr_image_ != nullptr && !op_active_.load()) {
        if (now - last_poll_ms_ >= kLoginPollMs) {
            last_poll_ms_ = now;
            StartJob(Job::LoginPoll);
        }
        return;
    }
    // 详情页缓存中：每 3s 轮询详情直到终态
    if (state_ == State::Detail && detail_.cached == 1 && !op_active_.load()) {
        if (now - last_poll_ms_ >= kConvertPollMs) {
            last_poll_ms_ = now;
            StartJob(Job::Detail);
        }
    }
}

void FanqieApp::PollInput() {
    const uint8_t flags = input_flags_.exchange(0);
    if (flags == 0)
        return;
    const bool up = flags & kInputUp;
    const bool down = flags & kInputDown;
    const bool press = flags & kInputPress;
    const bool back = flags & kInputBack;
    const bool settings = flags & kInputSettings;

    const int shelf_cells = (int)shelf_.size();

    switch (state_) {
        case State::Checking:
        case State::ShelfLoading:
        case State::DetailLoading:
            if (back)
                Stop();
            break;
        case State::LoginOk:
            break;
        case State::Qr:
            if (back)
                Stop();  // §10.2：返回键退出轮询并退出应用
            break;
        case State::Shelf: {
            if (back) {
                Stop();
                break;
            }
            // BOOT 双击：进设置页
            if (settings) {
                settings_selected_ = 0;
                SetState(State::Settings);
                break;
            }
            // 追加页作业中：worker 正在写 shelf_，UI 暂不读不绘（完成事件后统一重绘）
            if (op_active_.load())
                break;
            // 宫格线性导航（与电子书书架同款）：选中索引 ±1，页码由 DrawShelf 推导
            if (shelf_cells > 0) {
                if (up && shelf_selected_ > 0) {
                    shelf_selected_--;
                    RebuildScreen();
                } else if (down && shelf_selected_ < shelf_cells - 1) {
                    shelf_selected_++;
                    RebuildScreen();
                }
            }
            if (press) {
                if (shelf_selected_ < (int)shelf_.size()) {
                    if (offline_shelf_) {
                        // 离线书架：无详情页（详情走网络），按下直接移交阅读器。
                        // 已落盘的书 OpenFanqieBook 本地快路径直开，无需下载。
                        const ShelfBook& b = shelf_[shelf_selected_];
                        StartReadingId(strtoll(b.book_id.c_str(), nullptr, 10),
                                       b.title.empty() ? "番茄书籍" : b.title);
                    } else {
                        OpenDetail(shelf_[shelf_selected_].book_id);
                    }
                }
            }
            // 接近已加载尾部时后台追加下一服务端页（含尾部失败后的下翻重试）
            MaybeLoadMoreShelf();
            break;
        }
        case State::Settings: {
            // BOOT 单击：返回书架页
            if (back) {
                SetState(State::Shelf);
                break;
            }
            if (up && settings_selected_ > 0) {
                settings_selected_--;
                RebuildScreen();
            } else if (down && settings_selected_ < 1) {
                settings_selected_++;
                RebuildScreen();
            }
            if (press) {
                if (settings_selected_ == 0) {
                    // 刷新书架：重拉书架并回书架页（OpenShelf 即刷新语义）
                    OpenShelf();
                } else {
                    // 退出登录：LogoutDone → StartLoginFlow 回登录页
                    busy_title_ = "正在退出登录…";
                    SetState(State::ShelfLoading);
                    StartJob(Job::Logout);
                }
            }
            break;
        }
        case State::Detail: {
            if (back) {
                OpenShelf();
                break;
            }
            if (!press)
                break;
            switch (detail_.cached) {
                case 0:
                case 3:
                    TriggerCacheForDetail();
                    break;
                case 1:
                    break;  // 缓存中：自动轮询，无按键动作
                case 2:
                    StartReading();
                    break;
                default:
                    break;
            }
            break;
        }
        case State::Error: {
            if (press) {
                SetState(State::ShelfLoading);
                StartJob(retry_job_);
            } else if (back) {
                if (logged_in_) {
                    OpenShelf();
                } else {
                    StartLoginFlow();
                }
            }
            break;
        }
    }
}

void FanqieApp::PollOperationEvent() {
    const uint8_t raw = op_event_.exchange(0);
    if (raw == 0)
        return;
    const Event event = static_cast<Event>(raw);
    const Job job = static_cast<Job>(op_job_.load());
    const Err err = static_cast<Err>(op_err_.load());

    switch (event) {
        case Event::LoginKnown:
            if (logged_in_) {
                OpenShelf();
            } else {
                StartLoginFlow();
            }
            break;
        case Event::QrReady:
            if (state_ != State::Qr)
                break;
            // 排查扫码问题：打印服务端下发的二维码内容串（登录 token，勿外传）
            ESP_LOGI(TAG, "QR content %u bytes: %s", (unsigned)qr_content_.size(),
                     qr_content_.c_str());
            if (qr_image_ != nullptr)
                delete qr_image_;
            qr_image_ = new weread::QrImage();
            if (!qr_image_->Render(qr_content_.c_str())) {
                delete qr_image_;
                qr_image_ = nullptr;
                error_ = Err::Server;
                retry_job_ = Job::Qr;
                SetState(State::Error);
                break;
            }
            last_poll_ms_ = NowMs();
            RebuildScreen();
            break;
        case Event::LoginWaiting:
            if (state_ == State::Qr)
                last_poll_ms_ = NowMs();
            break;
        case Event::LoginConfirmed:
            login_ok_remaining_ticks_ = kLoginOkMs / kUiTickMs + 1;
            SetState(State::LoginOk);
            break;
        case Event::LoginExpired:
            if (state_ != State::Qr)
                break;
            qr_expired_hint_ = true;
            if (qr_image_ != nullptr) {
                delete qr_image_;
                qr_image_ = nullptr;
            }
            RebuildScreen();  // 显示"二维码已过期，正在刷新"占位
            StartJob(Job::Qr);
            break;
        case Event::ShelfReady:
            if (shelf_load_more_) {
                // 追加页就绪：不回加载屏、不清封面缓存（按 book_id 对应不串号），
                // 原地重绘扩页；用户若已切走（设置页等）数据已并入，等其返回自然可见
                shelf_load_more_ = false;
                shelf_more_hint_ = false;
                if (state_ == State::Shelf)
                    RebuildScreen();
                break;
            }
            ReleaseShelfCovers();  // 缓存按书架重置（换号/重登场景防串号）
            SetState(State::Shelf);
            break;
        case Event::CoverReady: {
            auto* cover = cover_result_;
            cover_result_ = nullptr;
            if (cover_for_detail_) {
                if (state_ == State::Detail) {
                    ReleaseDetailCover();
                    detail_cover_ = cover;
                    detail_cover_book_ = detail_book_id_;
                    RebuildScreen();
                } else {
                    delete cover;
                }
            } else if (state_ == State::Shelf) {
                covers_[pending_cover_book_] = cover;  // 缩略图收养
                RebuildScreen();
            } else {
                delete cover;
            }
            pending_cover_book_.clear();
            break;
        }
        case Event::CoverMissing:
            if (cover_for_detail_) {
                ReleaseDetailCover();
                detail_cover_book_ = detail_book_id_;  // nullptr 语义：已知缺失
                if (state_ == State::Detail)
                    RebuildScreen();
            } else if (state_ == State::Shelf) {
                covers_[pending_cover_book_] = nullptr;
                RebuildScreen();
            }
            pending_cover_book_.clear();
            break;
        case Event::DetailReady:
            // 缓存轮询翻转（缓存中→ready）发生在 Detail 页内：state_ 已是
            // Detail，SetState 同态早退不重绘（曾致界面永久卡在"缓存中"），
            // 需显式重建让按钮进度/已缓存标记立即更新
            if (state_ == State::Detail) {
                RebuildScreen();
            } else {
                SetState(State::Detail);
            }
            break;
        case Event::CacheQueued:
            if (state_ == State::DetailLoading) {
                detail_.cached = 1;  // 入队成功，进入 3s 轮询
                SetState(State::Detail);
            }
            break;
        case Event::LogoutDone:
            StartLoginFlow();
            break;
        case Event::Failed: {
            if (err == Err::LoginRequired) {
                HandleLoginRequired();
                break;
            }
            if (job == Job::Cover) {  // 封面失败不进错误屏
                pending_cover_book_.clear();
                break;
            }
            if (job == Job::LoginPoll)
                break;  // 轮询失败已在 worker 静默
            if (job == Job::Shelf && shelf_load_more_) {
                // 追加页失败：留在书架页，footer 提示，再次下翻即可重试
                shelf_load_more_ = false;
                shelf_more_hint_ = true;
                if (state_ == State::Shelf)
                    RebuildScreen();
                break;
            }
            // 网络失败兜底（已下载的书离线可读）：连接检查/书架/二维码作业失败
            // 一律退化离线书架（空态页有明确提示），离线绝不进错误屏循环
            const bool net_fail =
                (err == Err::Network) &&
                (job == Job::Status || job == Job::Shelf || job == Job::Qr);
            if (net_fail) {
                EnterOfflineShelf();
                if (state_ == State::Shelf)
                    RebuildScreen();  // 同态 SetState 早退不重绘，离线书架需显式重建
                else
                    SetState(State::Shelf);
                break;
            }
            error_ = err;
            retry_job_ = job;
            SetState(State::Error);
            break;
        }
        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// 封面懒加载
// ---------------------------------------------------------------------------

void FanqieApp::AdvanceShelfCovers() {
    // 封面下载整体停用：封面响应 body 偶发超时会触发底层 EspSsl 接收任务竞态
    // （Disconnect 等待超时后销毁对象，僵尸任务访问已删 event_group 致 LoadProhibited 重启）。
    // 过渡方案：书架与详情页不再请求封面，直接以书名占位显示。
    // 底层 HttpClient 生命周期问题修复后可恢复此函数。
}

// ---------------------------------------------------------------------------
// 封面解码（HTTP BMP → RGB565 内存图）
// ---------------------------------------------------------------------------

FanqieApp::CoverImage::~CoverImage() { Release(); }

void FanqieApp::CoverImage::Release() {
    if (data_ != nullptr) {
        heap_caps_free(data_);
        data_ = nullptr;
    }
    loaded_ = false;
}

// 解析 8bpp BI_RGB BMP，按比例最近邻缩放到 ≤max_w×max_h，输出 RGB565。
// 服务端封面与屏保同一套编码（§6.5/§11.7），4 阶灰度调色板。
bool FanqieApp::CoverImage::Load(const std::string& bmp, int max_w, int max_h) {
    Release();
    if (bmp.size() < 54 || bmp[0] != 'B' || bmp[1] != 'M')
        return false;
    const auto rd16 = [&](int off) {
        uint16_t v;
        memcpy(&v, bmp.data() + off, 2);
        return v;
    };
    const auto rd32 = [&](int off) {
        uint32_t v;
        memcpy(&v, bmp.data() + off, 4);
        return (int32_t)v;
    };
    const uint32_t data_offset = (uint32_t)rd32(10);
    const int32_t width = rd32(18);
    const int32_t height = rd32(22);
    const uint16_t bpp = rd16(28);
    const uint32_t compression = (uint32_t)rd32(30);
    if (width <= 0 || height == 0 || bpp != 8 || compression != 0)
        return false;
    const bool bottom_up = height > 0;
    const int src_h = height > 0 ? height : -height;
    if (data_offset >= bmp.size())
        return false;
    const size_t stride = ((size_t)width + 3) & ~3u;
    if (data_offset + stride * src_h > bmp.size())
        return false;

    // 4 阶灰度调色板（offset 54 起 4 项 BGRA）→ 灰度值
    uint8_t palette[4] = {0, 85, 170, 255};
    const bool has_palette = bmp.size() >= 70;
    if (has_palette) {
        for (int i = 0; i < 4; ++i)
            palette[i] = bmp[54 + i * 4 + 2];
    }

    // 缩放目标：保持比例，最近邻
    int dst_w = max_w;
    int dst_h = max_h;
    if (width * dst_h > dst_w * src_h) {
        dst_h = dst_w * src_h / width;
    } else {
        dst_w = dst_h * width / src_h;
    }
    if (dst_w < 1)
        dst_w = 1;
    if (dst_h < 1)
        dst_h = 1;

    const size_t out_bytes = (size_t)dst_w * dst_h * 2;
    data_ = (uint8_t*)heap_caps_malloc(out_bytes, MALLOC_CAP_SPIRAM);
    if (data_ == nullptr)
        data_ = (uint8_t*)heap_caps_malloc(out_bytes, MALLOC_CAP_8BIT);
    if (data_ == nullptr)
        return false;

    for (int y = 0; y < dst_h; ++y) {
        int sy = (int)((int64_t)y * src_h / dst_h);
        if (bottom_up)
            sy = src_h - 1 - sy;
        const uint8_t* src_row = (const uint8_t*)bmp.data() + data_offset + (size_t)sy * stride;
        uint16_t* dst_row = (uint16_t*)(data_ + (size_t)y * dst_w * 2);
        for (int x = 0; x < dst_w; ++x) {
            int sx = (int)((int64_t)x * width / dst_w);
            // 兼容两种编码：调色板索引（0..3 → 查表）与直接灰度值（>3 直用）
            const uint8_t px = src_row[sx];
            const uint8_t g = (px <= 3 && has_palette) ? palette[px] : px;
            const uint8_t r5 = g >> 3;
            const uint8_t g6 = g >> 2;
            const uint8_t b5 = g >> 3;
            dst_row[x] = (r5 << 11) | (g6 << 5) | b5;
        }
    }

    dsc_ = {};
    dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    dsc_.header.w = dst_w;
    dsc_.header.h = dst_h;
    dsc_.header.stride = dst_w * 2;
    dsc_.data = data_;
    dsc_.data_size = out_bytes;
    loaded_ = true;
    return true;
}

void FanqieApp::ReleaseShelfCovers() {
    for (auto& kv : covers_) {
        delete kv.second;
    }
    covers_.clear();
    pending_cover_book_.clear();
}

void FanqieApp::ReleaseDetailCover() {
    if (detail_cover_ != nullptr) {
        delete detail_cover_;
        detail_cover_ = nullptr;
    }
    detail_cover_book_.clear();
}

void FanqieApp::ReleaseCovers() {
    ReleaseShelfCovers();
    ReleaseDetailCover();
    if (cover_result_ != nullptr) {
        delete cover_result_;
        cover_result_ = nullptr;
    }
}

// ---------------------------------------------------------------------------
// 绘制
// ---------------------------------------------------------------------------

void FanqieApp::RebuildScreen() {
    if (root_ == nullptr)
        return;
    if (body_ != nullptr) {
        lv_obj_delete(body_);
        body_ = nullptr;
    }
    body_ = lv_obj_create(root_);
    lv_obj_set_size(body_, LV_HOR_RES, LV_VER_RES - kTopBarHeight);
    lv_obj_align(body_, LV_ALIGN_TOP_LEFT, 0, kTopBarHeight);
    lv_obj_set_style_radius(body_, 0, 0);
    lv_obj_set_style_pad_all(body_, 0, 0);
    lv_obj_set_style_border_width(body_, 0, 0);
    lv_obj_set_style_bg_opa(body_, LV_OPA_TRANSP, 0);
    lv_obj_set_scrollbar_mode(body_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(body_, LV_LAYOUT_NONE, 0);
    lv_obj_clear_flag(body_, LV_OBJ_FLAG_SCROLLABLE);

    switch (state_) {
        case State::Checking:
            DrawBusy(body_, "正在连接番茄小说…");
            break;
        case State::Qr:
            DrawQr(body_);
            break;
        case State::LoginOk:
            DrawBusy(body_, (std::string("登录成功：") + nickname_).c_str());
            break;
        case State::ShelfLoading:
            DrawBusy(body_, busy_title_.c_str());
            break;
        case State::Shelf:
            DrawShelf(body_);
            break;
        case State::Settings:
            DrawSettings(body_);
            break;
        case State::DetailLoading:
            DrawBusy(body_, "正在加载详情…");
            break;
        case State::Detail:
            DrawDetail(body_);
            break;
        case State::Error:
            DrawError(body_);
            break;
    }
    // 墨水屏全刷节流：仅进入应用后的第一帧全刷（清理上一应用的残影），其余页面
    // 切换/滚动一律局刷——全刷约 3 秒且闪屏明显，书架翻行等高频操作不可全刷。
    // 开书后的全刷由板级阅读器接管，不在本应用范围。
    if (display_ != nullptr && full_refresh_pending_) {
        full_refresh_pending_ = false;
        display_->RequestFullRefresh();
    }
}

void FanqieApp::DrawBusy(lv_obj_t* parent, const char* title, const char* hint) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, title);
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(label, LV_ALIGN_CENTER, 0, hint == nullptr ? 0 : -20);
    if (hint != nullptr) {
        lv_obj_t* sub = lv_label_create(parent);
        lv_label_set_text(sub, hint);
        lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(sub, LV_ALIGN_CENTER, 0, 20);
    }
}

void FanqieApp::DrawQr(lv_obj_t* parent) {
    if (qr_image_ != nullptr && qr_image_->dsc() != nullptr) {
        // 二维码屏中央约 1/2 幅面（§10.2）
        lv_obj_t* qr = lv_image_create(parent);
        lv_image_set_src(qr, qr_image_->dsc());
        lv_obj_align(qr, LV_ALIGN_CENTER, 0, -10);
        lv_obj_t* hint = lv_label_create(parent);
        lv_label_set_text(hint, "打开番茄小说App\n扫码登录");
        lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(hint, LV_ALIGN_CENTER, 0, 190);
    } else {
        DrawBusy(parent, qr_expired_hint_ ? "二维码已过期，正在刷新…" : "正在获取登录二维码…");
    }
    if (qr_expired_hint_) {
        lv_obj_t* notice = lv_label_create(parent);
        lv_label_set_text(notice, "上一张已过期，本张是刷新后的新码");
        lv_obj_set_style_text_align(notice, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(notice, LV_ALIGN_TOP_MID, 0, 8);
    }
    lv_obj_t* footer = lv_label_create(parent);
    lv_label_set_text(footer, "二维码过期自动刷新 · 按返回键退出");
    lv_obj_set_style_text_align(footer, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(footer, LV_ALIGN_BOTTOM_MID, 0, -6);
}

void FanqieApp::DrawShelf(lv_obj_t* parent) {
    lv_obj_t* title = lv_label_create(parent);
    lv_label_set_text(title, offline_shelf_ ? "番茄书架 · 离线" : "番茄书架");
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 4);

    if (shelf_.empty()) {
        lv_obj_t* empty = lv_label_create(parent);
        lv_label_set_text(empty, offline_shelf_ ? "网络未连接\n本地无已缓存书籍\n联网后打开书籍即可离线阅读"
                                                : "番茄书架空空如也\n快去 App 添加书籍吧");
        lv_obj_set_style_text_align(empty, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(empty, LV_ALIGN_CENTER, 0, 0);
        return;
    }

    // 3×3 宫格分页，页码由选中索引推导（电子书书架同款）；设置入口在
    // BOOT 双击的设置页，不再占用宫格末格
    const int total = (int)shelf_.size();
    const int page = (shelf_selected_ < total) ? shelf_selected_ / kShelfPageSize : 0;
    // 总页数按服务端全量书数推导（旧服务端/缺失时退化为已加载数）
    const int known = (shelf_total_ > total) ? shelf_total_ : total;
    const int total_pages = (known + kShelfPageSize - 1) / kShelfPageSize;

    // 宫格几何：标题下方到底部区域，3 行 × 3 列
    const int grid_top = 40;
    const int margin = 8;
    const int gap = 8;
    const int cell_w = (LV_HOR_RES - 2 * margin - (kShelfCols - 1) * gap) / kShelfCols;
    const int avail_h = LV_VER_RES - grid_top - margin;
    const int cell_h = (avail_h - (kShelfRows - 1) * gap) / kShelfRows;

    for (int i = 0; i < kShelfPageSize; ++i) {
        const int gidx = page * kShelfPageSize + i;
        if (gidx >= total)
            break;  // 末页空格不画
        const int row = i / kShelfCols;
        const int col = i % kShelfCols;
        const bool selected = (gidx == shelf_selected_);

        lv_obj_t* cell = lv_obj_create(parent);
        lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(cell, cell_w, cell_h);
        lv_obj_set_pos(cell, margin + col * (cell_w + gap), grid_top + row * (cell_h + gap));
        // 书脊状大圆角（与电子书书架/应用选择器一致的观感）
        lv_obj_set_style_radius(cell, 12, 0);
        lv_obj_set_style_pad_all(cell, 6, 0);
        lv_obj_set_scrollbar_mode(cell, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_layout(cell, LV_LAYOUT_NONE, 0);
        // 填充格：边框 2px；选中格：纯黑底白字（1-bit 屏对比最强）
        lv_obj_set_style_bg_opa(cell, selected ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        if (selected)
            lv_obj_set_style_bg_color(cell, lv_color_black(), 0);
        lv_obj_set_style_border_width(cell, 2, 0);
        lv_obj_set_style_border_color(cell, lv_color_black(), 0);
        lv_obj_set_style_border_opa(cell, LV_OPA_COVER, 0);

        const ShelfBook& b = shelf_[gidx];
        const bool cached_ok = (b.cached == 2);

        // 封面即格子本身：书名 4 字/行展示（≤12 字完整，超出第 4 行省略号）
        lv_obj_t* name = lv_label_create(cell);
        std::string display_name = FormatBookTitle(b.title);
        lv_label_set_text(name, display_name.c_str());
        lv_obj_set_style_text_color(name, selected ? lv_color_white() : lv_color_black(), 0);
        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(name, lv_pct(100));
        lv_label_set_long_mode(name, LV_LABEL_LONG_WRAP);
        // 已缓存：标题加下划线（与电子书书架"已就绪加下划线"同款语义）
        if (cached_ok)
            lv_obj_set_style_text_decor(name, LV_TEXT_DECOR_UNDERLINE, 0);
        lv_obj_align(name, LV_ALIGN_CENTER, 0, 0);

        // 缓存状态角标（格底部）
        lv_obj_t* badge = lv_label_create(cell);
        lv_label_set_text(badge, CachedBadge(b.cached));
        lv_obj_set_style_text_color(badge, selected ? lv_color_white() : lv_color_black(), 0);
        lv_obj_set_style_text_align(badge, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(badge, lv_pct(100));
        lv_obj_align(badge, LV_ALIGN_BOTTOM_MID, 0, 0);
    }

    // 多页、追加失败或离线模式时底部显示页码/重试/离线提示
    if (total_pages > 1 || shelf_more_hint_ || offline_shelf_) {
        char hint[96];  // 中文 UTF-8 每字 3 字节，重试提示最坏 ~58 字节，48 会触发截断警告
        if (offline_shelf_)
            snprintf(hint, sizeof(hint), "离线模式 · 按下阅读 · 返回键退出");
        else if (shelf_more_hint_)
            snprintf(hint, sizeof(hint), "第 %d/%d 页 · 加载失败 下翻重试", page + 1,
                     total_pages);
        else
            snprintf(hint, sizeof(hint), "第 %d/%d 页 · 返回键退出", page + 1, total_pages);
        lv_obj_t* foot = lv_label_create(parent);
        lv_label_set_text(foot, hint);
        lv_obj_set_style_text_align(foot, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(foot, LV_ALIGN_BOTTOM_MID, 0, -4);
    }
}

// 设置页：刷新书架 / 退出登录 两个按钮行；BOOT 单击返回书架页，BOOT 双击无动作
void FanqieApp::DrawSettings(lv_obj_t* parent) {
    lv_obj_t* title = lv_label_create(parent);
    lv_label_set_text(title, "番茄设置");
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 4);

    const char* items[2] = {"刷新书架", "退出登录"};
    for (int i = 0; i < 2; ++i) {
        const bool selected = (settings_selected_ == i);
        lv_obj_t* row = lv_obj_create(parent);
        lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(row, LV_HOR_RES - kSidePad * 4, 56);
        lv_obj_set_pos(row, kSidePad * 2, 60 + i * 72);
        lv_obj_set_style_radius(row, 8, 0);
        lv_obj_set_style_pad_all(row, 4, 0);
        lv_obj_set_scrollbar_mode(row, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_layout(row, LV_LAYOUT_NONE, 0);
        // 选中：纯黑底白字；未选中：透明底 2px 边框（与书架宫格同款语义）
        lv_obj_set_style_bg_opa(row, selected ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        if (selected)
            lv_obj_set_style_bg_color(row, lv_color_black(), 0);
        lv_obj_set_style_border_width(row, 2, 0);
        lv_obj_set_style_border_color(row, lv_color_black(), 0);
        lv_obj_set_style_border_opa(row, LV_OPA_COVER, 0);
        lv_obj_t* text = lv_label_create(row);
        lv_label_set_text(text, items[i]);
        lv_obj_set_style_text_color(text, selected ? lv_color_white() : lv_color_black(), 0);
        lv_obj_set_style_text_align(text, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(text, lv_pct(100));
        lv_obj_center(text);
    }

    lv_obj_t* footer = lv_label_create(parent);
    lv_label_set_text(footer, "按下确认 · 返回键回书架");
    lv_obj_set_style_text_align(footer, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(footer, LV_ALIGN_BOTTOM_MID, 0, -6);
}

void FanqieApp::DrawDetail(lv_obj_t* parent) {
    // 布局几何：文字列锚点固定在 262（原封面右缘 +12 的节奏）；封面在封面区
    // （屏幕左缘 ~ 文字列左缘）内水平居中 → 左缘 61，整体重心不再偏右
    const int text_x = (LV_HOR_RES - kDetailCoverW) / 2 - 60 + kDetailCoverW + 12;
    const int cover_left = (text_x - kDetailCoverW) / 2;
    const int text_w = LV_HOR_RES - text_x - kSidePad;

    // 封面位：不下载封面，直接以书名占位显示——样式与书架宫格封面格完全同款：
    // 2px 不透明黑框线 + 书脊状圆角 + 书名 4 字/行居中（≤12 字完整，超出省略）
    lv_obj_t* cover = lv_obj_create(parent);
    lv_obj_remove_flag(cover, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(cover, kDetailCoverW, kDetailCoverH);
    lv_obj_set_style_radius(cover, 12, 0);
    lv_obj_set_style_pad_all(cover, 6, 0);
    lv_obj_set_style_layout(cover, LV_LAYOUT_NONE, 0);
    lv_obj_set_style_bg_opa(cover, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(cover, 2, 0);
    lv_obj_set_style_border_color(cover, lv_color_black(), 0);
    lv_obj_set_style_border_opa(cover, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(cover, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(cover, LV_ALIGN_TOP_LEFT, cover_left, 10);
    lv_obj_t* cover_text = lv_label_create(cover);
    std::string cover_name = FormatBookTitle(detail_.title);
    lv_label_set_text(cover_text, cover_name.c_str());
    lv_obj_set_style_text_color(cover_text, lv_color_black(), 0);
    lv_obj_set_style_text_align(cover_text, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(cover_text, lv_pct(100));
    lv_label_set_long_mode(cover_text, LV_LABEL_LONG_WRAP);
    lv_obj_center(cover_text);

    lv_obj_t* title = lv_label_create(parent);
    lv_label_set_text(title, detail_.title.c_str());
    lv_obj_set_width(title, text_w);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, text_x, 14);

    lv_obj_t* author = lv_label_create(parent);
    char line[96];
    snprintf(line, sizeof(line), "%s · %s · %s", detail_.author.c_str(),
             FormatWordCount(detail_.word_count).c_str(),
             (std::to_string(detail_.chapter_count) + "章").c_str());
    lv_label_set_text(author, line);
    lv_obj_set_width(author, text_w);
    lv_label_set_long_mode(author, LV_LABEL_LONG_DOT);
    lv_obj_align(author, LV_ALIGN_TOP_LEFT, text_x, 110);

    lv_obj_t* intro = lv_label_create(parent);
    lv_label_set_text(intro, detail_.intro.c_str());
    lv_obj_set_width(intro, LV_HOR_RES - kSidePad * 2);
    lv_obj_set_height(intro, 300);
    lv_label_set_long_mode(intro, LV_LABEL_LONG_DOT);
    lv_obj_align(intro, LV_ALIGN_TOP_MID, 0, 220);

    // 操作按钮（单一动作，按下触发；详情页无光标概念）。
    // 缓存中：服务端下发 chapter_done/chapter_total 时显示缓存进度
    // （百分比封顶 99%，终态以 cached==2 轮询翻转为准）；未下发则回退省略提示
    const char* action = nullptr;
    char action_buf[64];
    if (detail_.cached == 1 && detail_.chapter_total > 0 && detail_.chapter_done >= 0) {
        int pct = detail_.chapter_done * 100 / detail_.chapter_total;
        if (pct > 99)
            pct = 99;
        snprintf(action_buf, sizeof(action_buf), "缓存中 %d/%d 章（%d%%）", detail_.chapter_done,
                 detail_.chapter_total, pct);
        action = action_buf;
    }
    if (action == nullptr) {
        switch (detail_.cached) {
            case 0:
                action = "缓存全书";
                break;
            case 1:
                action = "缓存中…（自动刷新）";
                break;
            case 2:
                action = detail_.progress >= 0.0f ? "继续阅读" : "开始阅读";
                break;
            case 3:
                action = "重试缓存";
                break;
            default:
                break;
        }
    }
    if (action != nullptr) {
        lv_obj_t* btn = lv_obj_create(parent);
        lv_obj_set_size(btn, LV_HOR_RES - kSidePad * 8, 56);
        lv_obj_align(btn, LV_ALIGN_BOTTOM_MID, 0, -96);
        lv_obj_set_style_radius(btn, 8, 0);
        lv_obj_set_style_pad_all(btn, 4, 0);
        lv_obj_set_scrollbar_mode(btn, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_layout(btn, LV_LAYOUT_NONE, 0);
        lv_obj_set_style_bg_opa(btn, LV_OPA_20, 0);
        lv_obj_set_style_bg_color(btn, lv_color_black(), 0);
        lv_obj_set_style_border_width(btn, 2, 0);
        lv_obj_set_style_border_color(btn, lv_color_black(), 0);
        lv_obj_t* text = lv_label_create(btn);
        lv_label_set_text(text, action);
        lv_obj_center(text);
    }
    // 已缓存标记（按钮上方）：仅缓存完成后显示；缓存中的进度只在按钮上展示，
    // 未缓存/失败分别由"缓存全书/重试缓存"按钮和底部失败原因行表达
    if (detail_.cached == 2) {
        lv_obj_t* st = lv_label_create(parent);
        lv_label_set_text(st, "已缓存");
        lv_obj_set_style_text_align(st, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(st, LV_HOR_RES - kSidePad * 2);
        lv_obj_align(st, LV_ALIGN_BOTTOM_MID, 0, -160);
    }
    if (detail_.cached == 3 && !detail_.last_error.empty()) {
        lv_obj_t* err = lv_label_create(parent);
        char buf[128];
        snprintf(buf, sizeof(buf), "失败原因：%.90s", detail_.last_error.c_str());
        lv_label_set_text(err, buf);
        lv_obj_set_width(err, LV_HOR_RES - kSidePad * 2);
        lv_label_set_long_mode(err, LV_LABEL_LONG_WRAP);
        lv_obj_align(err, LV_ALIGN_BOTTOM_MID, 0, -56);
    }
    lv_obj_t* footer = lv_label_create(parent);
    lv_label_set_text(footer, "按返回键回到书架");
    lv_obj_set_style_text_align(footer, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(footer, LV_ALIGN_BOTTOM_MID, 0, -6);
}

void FanqieApp::DrawError(lv_obj_t* parent) {
    lv_obj_t* title = lv_label_create(parent);
    lv_label_set_text(title, ErrorMessage());
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -30);
    lv_obj_t* hint = lv_label_create(parent);
    lv_label_set_text(hint, "按下重试 · 返回键继续");
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 30);
}

const char* FanqieApp::ErrorMessage() const {
    switch (error_) {
        case Err::Network:
            return "网络连接失败，请检查 Wi-Fi";
        case Err::NotFound:
            return "资源不存在";
        case Err::QueueBusy:
            return "缓存队列已满，请稍后重试";
        case Err::Server:
            return "服务开小差了，请稍后重试";
        default:
            return "操作失败，请重试";
    }
}

}  // namespace fanqie
