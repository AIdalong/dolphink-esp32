#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <driver/rtc_io.h>
#include <driver/spi_common.h>
#include <esp_flash.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_psram.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_vfs_fat.h>
#include <ctype.h>
#include <dirent.h>
#include <nvs.h>
#include <ssid_manager.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <atomic>
#include "application.h"
#include "assets.h"
#include "assets/lang_config.h"
#include "button.h"
#include "codecs/es8311_audio_codec.h"
#include "config.h"
#include "custom_font.h"
#include "custom_lcd_display.h"
#include "dolphink_sync.h"
#include "emoji_sync.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "mcp_server.h"
#include "reading_session.h"
#include "standby.h"
#include "wifi_board.h"
#include "wifi_manager.h"
#if CONFIG_WEREAD_ENABLE
#include "fanqie/fanqie_app.h"  // 番茄小说（复用 weread 的本地二维码渲染与输入模型）
#include "weread/ui/weread_app.h"
#endif

#include "axp2101.h"
#include "codecs/box_audio_codec.h"
#include "i2c_device.h"
#include "power_save_timer.h"
#include "qmi8658.h"
#include "shake_refresh.h"
#include "shtc3.h"
#include "tilt_page_turn.h"

#define TAG "waveshare_epaper_3_97"

class Pmic : public Axp2101 {
public:
    Pmic(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : Axp2101(i2c_bus, addr) {
        WriteReg(0x22, 0b110);  // PWRON > OFFLEVEL as POWEROFF Source enable
        // PWRON 长按 OFFLEVEL 延长到 8s（REG27 bits[3:2]：00=4s/01=6s/10=8s/11=10s）。
        // 正常关机走固件两段式（长按 1.5s 显示 OFF → 松手断电），
        // 8s 硬件断电仅作固件卡死时的兜底，不干扰正常流程。
        // 同时固定 ONLEVEL 开机判定时长（REG27 bits[1:0]：00=128ms/01=512ms/
        // 10=1s/11=2s）为 1s：该值 PMIC 掉电复位后回默认 00（128ms），曾导致
        // "长按开机"跳变为"短按开机"；每次开机显式写入，行为不再随掉电漂移。
        {
            uint8_t on_off_level = ReadReg(0x27);
            on_off_level = (on_off_level & ~0x0C) | 0x08;  // bits[3:2] = 10 → 8s
            on_off_level = (on_off_level & ~0x03) | 0x02;  // bits[1:0] = 10 → 开机按住 1s
            WriteReg(0x27, on_off_level);
        }

        // Disable All DCs but DC1
        WriteReg(0x80, 0x01);
        // Disable All LDOs
        WriteReg(0x90, 0x00);
        WriteReg(0x91, 0x00);

        // Set DC1 to 3.3V
        WriteReg(0x82, (3300 - 1500) / 100);

        // Set ALDO1 to 3.3V
        WriteReg(0x92, (3300 - 500) / 100);
        // Set ALDO2 to 3.3V
        WriteReg(0x93, (3300 - 500) / 100);
        // Set ALDO3 to 3.3V
        WriteReg(0x94, (3300 - 500) / 100);

        // Enable ALDO1、ALDO2、ALDO2
        WriteReg(0x90, 0x07);

        WriteReg(0x64, 0x03);  // CV charger voltage setting to 4.2V

        WriteReg(0x61, 0x02);  // set Main battery precharge current to 50mA
        WriteReg(0x62, 0x08);  // set Main battery charger current to 400mA ( 0x08-200mA,
                               // 0x09-300mA, 0x0A-400mA )
        WriteReg(0x63, 0x01);  // set Main battery term charge current to 25mA
    }

    // 调试诊断：打印 PWRON 按键相关寄存器（开机方式跳变排查）。
    // 0x20/0x21 STATUS1/2（含 PWRON 实时电平与过 1s/过 OFFLEVEL 标志位）、
    // 0x27 PRC ONLEVEL（OFFLEVEL 长按关机时长配置，固件初始化写 8s），
    // 0x44~0x49 IRQ 状态 1~6（PWRON 按下/松开/过 OFFLEVEL 中断标志）。
    // 注意：AXP2101 IRQ 状态寄存器读即清标志，本函数仅调试期使用
    void DumpPwrOnRegs() {
        static constexpr uint8_t kRegs[] = {0x20, 0x21, 0x27, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49};
        for (uint8_t reg : kRegs) {
            ESP_LOGI(TAG, "PWRON reg 0x%02X = 0x%02X", reg, ReadReg(reg));
        }
    }
};

class WaveshareEsp32s3ePaper3inch97 : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    Pmic* pmic_ = nullptr;
    Shtc3* shtc3_ = nullptr;  // 板载温湿度传感器（屏保模式三用，I2C0 地址 0x70）
    // deep sleep 待机快速唤醒（§3.3）：构造时只保留显示/PMIC/温湿度最小链路
    bool standby_wake_ = false;
    Button boot_button_;
    Button pwr_button_;
    Button toggle_up_;
    Button toggle_down_;
    Button toggle_press_;

    // BOOT + 拨轮按下同按 2 秒 → 进入 Wi-Fi 配网模式。
    // 回调均运行在 esp_timer 任务，无需加锁。
    esp_timer_handle_t wifi_combo_timer_ = nullptr;
    bool boot_pressed_ = false;
    bool wheel_pressed_ = false;
    bool combo_triggered_ = false;

    // 配网页显示中 BOOT+拨轮同按 3 秒 → 硬件自检（结果页盖在配网页上，
    // 单击 BOOT 返回）。回调均运行在 esp_timer 任务，无需加锁。
    esp_timer_handle_t selftest_combo_timer_ = nullptr;
    std::atomic<bool> selftest_running_{false};  // 自检任务存活期间忽略再触发

    // 配网模式超时自动关机（进入配网 10 分钟仍未完成则关机，防止忘关耗电）
    esp_timer_handle_t wifi_config_shutdown_timer_ = nullptr;

    // 长按 PWR 已进入关机流程，等待松手后断电（PWR 关机两段式：长按显示 → 松手断电）
    bool power_off_pending_ = false;
    // 长按关机前已切屏保帧（§3.1）：松手等待放宽到 20s（模式一含 TF 卡挂载+解码）
    bool power_off_via_screensaver_ = false;
    // 空闲超时关机已排程（OnShutdownRequest 周期触发去重，仅 esp_timer 任务访问）
    bool shutdown_scheduled_ = false;

    // Starting 状态卡死看门狗：Wi-Fi 未连接时设备长期停留在 Starting（退避扫描，
    // 状态栏显示"WiFi扫描中"），而 CanEnterSleepMode 要求 Idle → PowerSaveCheck
    // 每秒清零 ticks_，空闲超时关机永不触发（busy 看门狗只兜 SetEnabled(false)
    // 的定时器禁用场景，管不了这种"定时器在跑但 ticks 不累计"）。本看门狗独立
    // 累计 Starting 持续时长，达到与空闲超时同源的 shutdown_sec 后走主页屏保
    // 分流关机。联网/进配网/用户使用本地应用都会离开 Starting 或被排除，自动清零
    esp_timer_handle_t starting_watchdog_timer_ = nullptr;
    int starting_watchdog_ticks_ = 0;  // 仅 esp_timer 任务访问
    bool starting_shutdown_triggered_ = false;
    int starting_shutdown_sec_ = 600;  // 创建时缓存 dolphink::GetShutdownSec()

    // 待办页按住 BOOT 说话（PTT）：按下立即开始聆听，松开立即结束。
    // 停止统一经 Schedule 排入主任务（排在 ContinueOpenAudioChannel 之后执行）：
    // 通道未开时按下 → Connecting，此时松开的 STOP 事件会被事件处理丢弃（状态
    // 不是 Listening），排队的停止任务在通道打开后必能看到 Listening 并正确停止。
    // 代次号 todo_ptt_seq_ 防止“松开→立刻再按”时误停新一轮。
    // 单击不再承担返回职责（每次按下都是 PTT），双击退出待办页。
    int todo_ptt_seq_ = 0;
    bool todo_ptt_engaged_ = false;
    int64_t last_boot_release_us_ = 0;  // 上次 BOOT 松开时刻：600ms 内再按 = 双击第二击，不启动 PTT
    std::atomic<bool> todo_refresh_pending_{false};  // AI 回复后挂起刷新，等 TTS 播完再拉取

    // 阅读页语音跳转（接口文档 §13 / 方案文档 §2）：正文阅读页长按 BOOT 触发
    // PTT（方案 B：超过长按阈值进入聆听，短按松开仍走单击返回）。对话开始即
    // 启动轮询窗口：后台任务 1s 轮询 GET /reading/voice-jump（兼上下文上报），
    // 窗口由设备本地状态驱动——Listening/Speaking 期间持续，回 Idle 后 15s 收尾，
    // 拉到指令或终态（no_jump/speech_timeout/version_mismatch）提前收窗。
    // voice_jump_seq_ 代次号防串窗：再次长按/配网组合键即作废旧窗口。
    bool reader_ptt_engaged_ = false;          // 长按已触发 PTT，松开时需停止聆听
    std::atomic<uint32_t> voice_jump_seq_{0};  // 轮询窗口代次号（含 PTT 会话代次）

    // 首页按住 BOOT 语音对话（PTT，协议见 docs/首页emoji贴纸下发协议.md）：长按
    // 开通道进聆听（Idle+联网 / Speaking 打断 AI），松开 StopListening 回 Idle
    // （通道保持打开，会话仍激活）；单击退出会话关通道。与待办页/阅读页 PTT 互相
    // 独立：各页独立 engaged 标志 + 代次号防串窗（松开→立刻再按不误停新一轮）。
    // 会话激活期间拨轮按下被吞掉（防误启其他应用），单击 BOOT 才退出会话
    bool home_ptt_engaged_ = false;  // 长按已触发 PTT，松开时需停止聆听
    int home_ptt_seq_ = 0;           // 代次号（同 todo_ptt_seq_ 防串窗写法）
    bool home_conversation_active_ =
        false;  // 会话激活：StartListening 成功发起置位，ExitConversation 清位

    // 阅读页长按拨轮连续翻页（§3.4）：长按触发后启动 esp_timer 周期翻页，
    // 每 400ms 翻一页直到松手。reading_nav_repeat_seq_ 代次号防抖——松手后
    // 递增，排队中的旧翻页 lambda 见到代次不匹配即丢弃，防止松手后还在翻
    std::atomic<bool> reading_nav_repeat_active_{false};
    int reading_nav_repeat_seq_ = 0;
    esp_timer_handle_t reading_nav_repeat_timer_ = nullptr;
    int reading_nav_repeat_dir_ = 0;  // 1=下一页，-1=上一页

    // 拉取云端待办并注入待办页（主任务调用；进入页面与 AI 回复触发刷新共用）。
    // 成功结果过滤离线队列中尚未上报的 id，避免刚完成的条目被服务端旧数据带回；
    // 失败按真实网络状态分流：联网下失败只提示“同步失败”，不误标离线。
    void FetchTodosToDisplay() {
        dolphink::StartTodoFetch(
            [this](dolphink::HttpResult r, std::vector<dolphink::TodoEntry> todos, int done_today) {
                if (display_ == nullptr || !display_->IsTodoMode())
                    return;  // 已退出：丢弃过期结果
                if (r == dolphink::HttpResult::Ok) {
                    std::vector<dolphink::TodoEntry> fresh;
                    fresh.reserve(todos.size());
                    for (auto& t : todos) {
                        if (!dolphink::IsTodoStatusPending(t.id))
                            fresh.push_back(std::move(t));
                    }
                    display_->SetTodoList(fresh, done_today, false);
                } else if (r == dolphink::HttpResult::Unauthorized) {
                    display_->SetTodoUnauthorized();
                } else {
                    display_->SetTodoFetchFailed(!dolphink::NetworkReady());
                }
            });
    }

    // AI 回复后的延迟刷新：等 TTS 播放结束（状态回 Idle）再拉云端待办。
    // assistant 文本到达时 MCP 已执行完、云端数据已是最新，故只挂起标记；
    // HTTPS/TLS 握手与音频解码抢 CPU 曾在 TTS 开头造成可闻卡顿，挪到播完后无感。
    // 判定"播完"要求连续两次 Idle（间隔 500ms），防止文本先于 TTS 到达的竞态；
    // 最多等 60s 防任务泄漏；期间退出待办页则丢弃。
    void RequestTodoRefreshAfterPlayback() {
        if (todo_refresh_pending_.exchange(true))
            return;  // 已在等待，去重
        xTaskCreate(
            [](void* arg) {
                auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(arg);
                auto& app = Application::GetInstance();
                int idle_count = 0;
                for (int i = 0; i < 120 && idle_count < 2; ++i) {  // 120×500ms = 60s 上限
                    if (app.GetDeviceState() == kDeviceStateIdle) {
                        ++idle_count;
                    } else {
                        idle_count = 0;
                    }
                    vTaskDelay(pdMS_TO_TICKS(500));
                }
                self->todo_refresh_pending_.store(false);
                if (idle_count >= 2 && self->display_ != nullptr && self->display_->IsTodoMode()) {
                    app.Schedule([self]() { self->FetchTodosToDisplay(); });
                }
                // 任务函数绝不允许 return 遗漏 vTaskDelete（同 dolphink_sync.cc 的惯例）
                vTaskDelete(nullptr);
            },
            "todo_refresh", 3072, this, 1, nullptr);
    }

    // 进入待办页（主任务调用）：先显示“正在同步…”，用本地缓存预填（离线可展示可
    // 操作）；联网则激活对话（打开音频通道，语音经 MCP 管理待办）、拉取云端待办、
    // 并顺手 flush 离线状态上报队列；无网络且无缓存才显示“网络未连接”。
    void EnterTodoPage() {
        display_->ShowTodoPage();
        std::vector<dolphink::TodoEntry> cached;
        const bool has_cache = dolphink::LoadTodoCache(cached);
        if (has_cache) {
            display_->SetTodoList(cached, 0, !dolphink::NetworkReady());
        }
        if (!dolphink::NetworkReady()) {
            if (!has_cache) {
                display_->SetTodoFetchFailed(true);
            }
            return;
        }
        Application::GetInstance().ToggleChatState();  // 对话功能激活（打开音频通道）
        dolphink::StartTodoStatusSync();               // 顺手 flush 离线修改队列
        FetchTodosToDisplay();
    }

    // 退出待办页（任意任务可调）：结束按住说话、关闭对话通道，回主页。
    // 重 LVGL 操作经 Schedule 移到主任务。
    void LeaveTodoPage() {
        if (todo_ptt_engaged_) {
            todo_ptt_engaged_ = false;
            const int seq = todo_ptt_seq_;
            Application::GetInstance().Schedule([this, seq]() {
                if (seq != todo_ptt_seq_)
                    return;  // 已开始新一轮按住：不误停
                if (Application::GetInstance().GetDeviceState() == kDeviceStateListening) {
                    Application::GetInstance().StopListening();
                }
            });
        }
        home_conversation_active_ = false;  // 待办页退出即关会话，首页激活标志同步作废
        Application::GetInstance().ExitConversation();
        Application::GetInstance().Schedule([this]() { display_->HideTodoPage(); });
    }

    // 首页按住 BOOT 语音对话入口（esp_timer 任务回调）：只做无锁轻判 + 事件式
    // 启动（StartListening 线程安全），重活不经此路径。设备态分流（协议 §C）：
    //   Idle 且联网 → 开通道进聆听（提示音 + ManualStop）；Speaking → 底层自动
    //   打断 AI 重回聆听；Listening → 忽略（已在收音）；其余过渡态不介入。
    // 中心图由 SetStatus 联动（Connecting→thinking、Listening→listening，§2.3）
    void StartHomeVoiceConversation() {
        if (display_ == nullptr || !display_->IsAppSelectorMode() ||
            display_->IsScreensaverMode()) {
            return;  // 仅首页主宫格可见（阅读/待办/屏保/三方阅读二级页不响应）
        }
#if CONFIG_WEREAD_ENABLE
        // 微信读书启动序列期间主页仍显示（书架准备进度画在图标上），须排除；
        // 番茄/微信读书运行中同理
        if (weread::WeReadApp::GetInstance().IsRunning() ||
            weread::WeReadApp::GetInstance().IsLaunchPending() || FanqieAppActive()) {
            return;
        }
#endif
        auto& app = Application::GetInstance();
        const DeviceState state = app.GetDeviceState();
        if (state == kDeviceStateListening)
            return;  // 已在收音：忽略
        if (state != kDeviceStateIdle && state != kDeviceStateSpeaking)
            return;  // Connecting/Activating/WifiConfiguring 等过渡态不介入
        if (state == kDeviceStateIdle && !dolphink::NetworkReady())
            return;  // 离线无法对话（Speaking 态通道已开，直接打断）
        ++home_ptt_seq_;
        home_ptt_engaged_ = true;
        home_conversation_active_ = true;  // StartListening 成功发起（Idle 开通道 / Speaking 打断）
        app.StartListening(true);          // 提示音 + ManualStop；Speaking 态自动打断重回聆听
    }

    // ---- 阅读页语音跳转（接口文档 §13 / 方案文档 §2.2/§7）----

    // 拉到跳转指令：Schedule 到主任务执行（校验→换算→跳页刷屏）。
    // 校验失败（跳转前已离开阅读页/书籍版本变化）由 ExecuteVoiceJump 返回
    // false，这里轻提示收尾；跳转可发生在 TTS 播报期间（§2.2.3）
    void HandleVoiceJumpCommand(const dolphink::VoiceJumpCommand& cmd) {
        Application::GetInstance().Schedule([this, cmd]() {
            if (display_ == nullptr)
                return;
            if (display_->ExecuteVoiceJump(cmd.book_id, cmd.book_updated_at, cmd.pos_type,
                                           cmd.pos_value, cmd.percent, cmd.snippet)) {
                display_->SetReaderVoiceStatus("");  // 顶部状态行恢复操作提示
            } else {
                display_->ShowNotification("语音跳转失败", 2000);
            }
        });
    }

    // 启动轮询窗口（长按 PTT 触发时调用，任意任务）：后台任务每 1s 调一次
    // GET /reading/voice-jump。窗口状态机（全部设备本地判定，服务端不可见对话
    // 状态）：Listening/Speaking 持续轮询 → 回 Idle 后保留 15s 收尾；拉到指令
    // 或终态提前收窗；网络抖动单次失败不收窗（下个周期重试）。代次号不匹配
    // 即退出（再次长按/组合键作废旧窗口）。任务函数所有退出路径必须 vTaskDelete。
    void StartVoiceJumpPoll() {
        struct PollCtx {
            WaveshareEsp32s3ePaper3inch97* self;
            uint32_t seq;
        };
        const uint32_t seq = voice_jump_seq_.fetch_add(1) + 1;
        auto* ctx = new PollCtx{this, seq};
        xTaskCreate(
            [](void* arg) {
                std::unique_ptr<PollCtx> ctx(static_cast<PollCtx*>(arg));
                auto* self = ctx->self;
                auto& app = Application::GetInstance();
                const uint32_t seq = ctx->seq;
                const int64_t start_us = esp_timer_get_time();
                int64_t idle_since_us = -1;  // 连续 Idle 起点（-1 = 非空闲/过渡态）
                bool done = false;
                ESP_LOGI(TAG, "voice jump window %u opened", (unsigned)seq);
                while (!done) {
                    vTaskDelay(pdMS_TO_TICKS(1000));
                    if (seq != self->voice_jump_seq_.load())
                        break;  // 已被新窗口/打断作废
                    const auto state = app.GetDeviceState();
                    if (state == kDeviceStateListening || state == kDeviceStateSpeaking) {
                        idle_since_us = -1;
                    } else if (state == kDeviceStateIdle) {
                        if (idle_since_us < 0)
                            idle_since_us = esp_timer_get_time();
                        if (esp_timer_get_time() - idle_since_us >= 15 * 1000000LL)
                            break;
                    } else {
                        idle_since_us = -1;  // Connecting 等过渡态：视为活跃
                    }
                    if (!dolphink::NetworkReady())
                        continue;
                    auto vc = self->display_->GetVoiceJumpContext();
                    if (!vc.valid)
                        break;  // 已离开正文页/非云端书/页表异常：停止窗口
                    dolphink::VoiceJumpStatus st;
                    dolphink::VoiceJumpCommand cmd;
                    const dolphink::HttpResult r = dolphink::FetchVoiceJump(
                        vc.book_id, vc.updated_at, vc.total_pages, vc.current_page, st, cmd);
                    if (seq != self->voice_jump_seq_.load())
                        break;  // 拉取期间被打断
                    if (r != dolphink::HttpResult::Ok)
                        continue;  // 网络抖动：窗口继续
                    switch (st) {
                        case dolphink::VoiceJumpStatus::kJump:
                            self->HandleVoiceJumpCommand(cmd);
                            done = true;
                            break;
                        case dolphink::VoiceJumpStatus::kNoJump:
                            // 残留防御（§7.5）：窗口启动 3s 内到达视为上一轮残留，
                            // 忽略不收窗（正常轮次从 PTT 到 MCP 完结 ≥3s）
                            if (esp_timer_get_time() - start_us >= 3 * 1000000LL)
                                done = true;
                            break;
                        case dolphink::VoiceJumpStatus::kSpeechTimeout:
                            app.Schedule([self]() {
                                self->display_->ShowNotification("未接收到语音", 2000);
                            });
                            done = true;
                            break;
                        case dolphink::VoiceJumpStatus::kVersionMismatch:
                            app.Schedule([self]() {
                                self->display_->ShowNotification("书籍已更新，语音跳转失败", 2000);
                            });
                            done = true;
                            break;
                        case dolphink::VoiceJumpStatus::kWaiting:
                            break;  // 语音链路处理中：下个周期再拉
                    }
                }
                ESP_LOGI(TAG, "voice jump window %u closed", (unsigned)seq);
                // 收窗清顶部状态行（恢复操作提示）；代次号已变说明新窗口已开，
                // 状态行归新窗口管，不动
                app.Schedule([self, seq]() {
                    if (seq == self->voice_jump_seq_.load()) {
                        self->display_->SetReaderVoiceStatus("");
                    }
                });
                vTaskDelete(nullptr);
            },
            "dphk_vjump", 8192, ctx, 2, nullptr);
    }

    // AI录音：转写文本实时保存到 TF 卡（每句一行，断电最多丢当前句），
    // 录音结束时整篇上传到服务端生成会议标题/摘要（POST /meetings，不做实时上传）
    bool transcribing_ = false;
    std::string transcript_path_;
    time_t transcript_start_ = 0;

    // 录音开始时间 → ISO 8601 UTC（SNTP 时钟为 UTC，无时区语义歧义）
    static std::string FormatIsoUtc(time_t t) {
        struct tm tm_utc;
        gmtime_r(&t, &tm_utc);
        char buf[64];
        snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ", tm_utc.tm_year + 1900,
                 tm_utc.tm_mon + 1, tm_utc.tm_mday, tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec);
        return buf;
    }

    void StartTranscriptFile() {
        transcript_path_.clear();
        if (!display_->MountSdCard()) {
            ESP_LOGW(TAG, "Transcript: SD card unavailable, text will not be saved");
            display_->ShowNotification("TF卡未加载，转写不保存", 2000);
            return;
        }
        mkdir("/sdcard/records", 0777);  // 已存在时返回 EEXIST，忽略
        time_t now = time(nullptr);
        transcript_start_ = now;
        struct tm t;
        localtime_r(&now, &t);
        char name[64];
        snprintf(name, sizeof(name), "/sdcard/records/rec_%04d%02d%02d_%02d%02d%02d.txt",
                 t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
        FILE* f = fopen(name, "w");  // 创建空文件，立即可见供后续上传进程处理
        if (f == nullptr) {
            ESP_LOGE(TAG, "Transcript: failed to create %s", name);
            return;
        }
        fclose(f);
        transcript_path_ = name;
        ESP_LOGI(TAG, "Transcript file: %s", name);
    }

    void AppendTranscript(const std::string& text) {
        if (transcript_path_.empty())
            return;
        // 每句打开-追加-关闭，避免长持句柄；主任务中调用，频率为每句一次，耗时可忽略
        FILE* f = fopen(transcript_path_.c_str(), "a");
        if (f == nullptr)
            return;
        fputs(text.c_str(), f);
        fputc('\n', f);
        fclose(f);
    }

    // 转录结束：转写文件非空时排程整篇上传（POST /meetings，独立后台任务）。
    // 上传 lambda 经 Schedule 入主任务队列，执行时晚于 SetTranscriptionMode(false)
    // 的禁用 lambda——ASR 文本追加必然已停止，避免后台读文件与追加写并发。
    void StopTranscript() {
        if (transcript_path_.empty())
            return;
        std::string path = std::move(transcript_path_);
        transcript_path_.clear();
        struct stat st;
        if (stat(path.c_str(), &st) != 0 || st.st_size == 0) {
            ESP_LOGI(TAG, "Transcript empty: %s, skip upload", path.c_str());
            return;
        }
        time_t start = transcript_start_;
        int duration = (int)(time(nullptr) - start);
        std::string recorded_at = (start > 1600000000) ? FormatIsoUtc(start) : std::string();
        ESP_LOGI(TAG, "Transcript saved: %s (%ld bytes, upload pending)", path.c_str(),
                 (long)st.st_size);
        Application::GetInstance().Schedule([this, path, recorded_at, duration]() {
            dolphink::StartMeetingUpload(path, recorded_at, duration, [this](bool ok) {
                if (display_ != nullptr) {
                    display_->ShowNotification(ok ? "转写已上传" : "转写上传失败", 2000);
                }
            });
        });
    }

    // 进入转录页面：复用对话链路，TTS 静音，仅显示并保存 ASR 文本（主任务调用）
    void StartTranscription() {
        transcribing_ = true;
        StartTranscriptFile();
        Application::GetInstance().SetTranscriptionMode(
            true, [this](const std::string& text) { AppendTranscript(text); });
        display_->SetTranscriptMode(true);
        display_->HideAppSelector();
        Application::GetInstance().ToggleChatState();
    }

    // 未绑定：显示绑定页并启动 Dolphink 同步任务，服务端确认绑定后自动进入转录。
    // 绑定页不依赖 SD，无卡也允许进入激活；转录开始时才检查 SD（无卡仅提示不保存）
    void StartTranscriptionBindWait() {
        display_->ShowBindScreen(dolphink::NetworkReady());
        dolphink::Sync::Callbacks cbs;
        cbs.onBound = [this]() {
            // 绑定确认（主任务）：停止同步任务、退出绑定页，进入转录
            dolphink::Sync::GetInstance().StopAsync();
            display_->ExitBindScreen();
            StartTranscription();
        };
        cbs.onUnbound = [this](bool networkOk) {
            display_->ShowBindScreen(networkOk, false);  // 绑定页不依赖 SD，无卡也放行
        };
        // 书籍同步回调留空：绑定期间/转录期间后台静默同步，不弹通知、不刷书架
        dolphink::Sync::GetInstance().Start(cbs);
    }

    CustomEpdDisplay* display_ = nullptr;
    PowerSaveTimer* power_save_timer_ = nullptr;
    // 应用 busy 看门狗（见 OnAppBusyChanged）：busy 超时强制恢复省电定时
    esp_timer_handle_t busy_watchdog_timer_ = nullptr;
    // 配网 UI（引导页+语音播报）延迟到 Assets::Apply 之后：字体加载完成前页面只用内置字体，
    // 且会与开机 logo 重叠。pending 标志记录"已进配网但资产未应用完"，OnAssetsApplied 补显示
    bool wifi_config_ui_pending_ = false;
    bool assets_applied_ = false;

    // 干净下电：冲刷所有 FILE 流缓冲并卸载 SD 卡，避免硬断电在卡内留下脏 FAT
    // （此前每次关机等同拔卡，是 TF 卡 FAT 扇区读失败 0x107/0x108 的诱因）。
    // 卸载动作放独立 6KB 栈任务执行：关机回调运行在 esp_timer / iot_button 的
    // 小栈（~4KB）上，sdmmc 卸载链峰值约 2.5KB，直接调用有栈溢出风险。
    // 5 秒超时兜底：SD 卡死时仍照常断电，宁可脏卡不能关不了机。
    void PowerOffClean() {
        if (display_ == nullptr) {
            pmic_->PowerOff();
            return;
        }
        struct UnmountCtx {
            WaveshareEsp32s3ePaper3inch97* self;
            volatile bool done;
        };
        UnmountCtx ctx{this, false};
        auto worker = [](void* p) {
            auto* c = static_cast<UnmountCtx*>(p);
            fflush(nullptr);                     // 冲刷所有 FILE 流用户缓冲到 FATFS
            c->self->display_->UnmountSdCard();  // 未挂载时内部直接返回
            c->done = true;
            vTaskDelete(nullptr);
        };
        if (xTaskCreate(worker, "sd_umnt", 6144, &ctx, 5, nullptr) == pdPASS) {
            int waited_ms = 0;
            while (!ctx.done && waited_ms < 5000) {
                vTaskDelay(pdMS_TO_TICKS(50));
                waited_ms += 50;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(300));  // 卡内部写缓存编程时间余量
        pmic_->PowerOff();
    }

    // 应用忙闲看门狗（微信读书/番茄同款 wiring 共用）：busy 报告后若超过
    // 阈值仍未见 busy=false 恢复，强制重新使能省电定时。覆盖两类挂死：
    // 1) 应用后台作业（同步/下载/EspSsl 接收竞态）挂死不回报恢复——此前
    //    SetEnabled(false) 无任何超时兜底，定时器永久禁用导致永不自动关机；
    // 2) 番茄二维码登录页无限驻留（轮询失败静默重试 + 过期自动刷新，
    //    IsBusy 恒真，用户离开设备即触发）。阈值 15 分钟远大于正常作业
    // （扫码登录 <2 分钟，EPUB 移交下载秒级），生效后关机链照常走 600s
    // 超时，重启自然回收卡死任务。回调运行在 esp_timer 任务，与 PowerSaveTimer
    // SetEnabled 的线程约束一致
    static constexpr uint64_t kAppBusyWatchdogUs = 15ULL * 60 * 1000000;

    static void BusyWatchdogExpire(void* arg) {
        auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(arg);
        ESP_LOGW(TAG, "App busy stuck > 15min, force re-enable power save timer");
        if (self->power_save_timer_ != nullptr)
            self->power_save_timer_->SetEnabled(true);
    }

    // busy 回调统一入口：busy=true 禁用定时器并武装看门狗；busy=false 拆看门狗
    // 并恢复定时器。esp_timer_stop 对未启动的一次性定时器返回 INVALID_STATE，
    // 属正常路径，不检查返回值
    void OnAppBusyChanged(bool busy) {
        if (power_save_timer_ == nullptr)
            return;
        if (busy) {
            power_save_timer_->SetEnabled(false);
            if (busy_watchdog_timer_ != nullptr) {
                esp_timer_stop(busy_watchdog_timer_);
                esp_timer_start_once(busy_watchdog_timer_, kAppBusyWatchdogUs);
            }
        } else {
            if (busy_watchdog_timer_ != nullptr)
                esp_timer_stop(busy_watchdog_timer_);
            power_save_timer_->SetEnabled(true);
        }
    }

    // Starting watchdog (30s poll): reset unless device stays in Starting state.
    // Exclude active usage (reading/todo/screensaver/apps). Fire shutdown via Schedule.
    // Threshold is shutdown_sec, same source as idle timeout auto shutdown.
    static void StartingWatchdogTick(void* arg) {
        auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(arg);
        if (Application::GetInstance().GetDeviceState() != kDeviceStateStarting) {
            self->starting_watchdog_ticks_ = 0;
            return;
        }
        auto* display = self->display_;
        bool user_active =
            display != nullptr && (display->IsReadingMode() || display->IsTodoMode() ||
                                   display->IsScreensaverMode() || self->FanqieAppActive());
#if CONFIG_WEREAD_ENABLE
        user_active = user_active || weread::WeReadApp::GetInstance().IsRunning() ||
                      weread::WeReadApp::GetInstance().IsLaunchPending();
#endif
        if (user_active) {
            self->starting_watchdog_ticks_ = 0;
            return;
        }
        if (self->starting_shutdown_triggered_ || self->starting_shutdown_sec_ <= 0) {
            return;
        }
        const int max_ticks = (self->starting_shutdown_sec_ + 29) / 30;
        if (self->starting_watchdog_ticks_ < max_ticks) {
            return;
        }
        self->starting_shutdown_triggered_ = true;
        ESP_LOGW(TAG, "Device stuck in Starting > %ds (wifi not connected), schedule auto shutdown",
                 self->starting_shutdown_sec_);
        Application::GetInstance().Schedule([self]() {
            // Starting 状态下必在主页（屏保/阅读/待办/应用已在 tick 中排除并清零），
            // 关机流程与 OnShutdownRequest 的主页分流一致
            int mode = dolphink::GetScreensaverMode();
            if (mode == 2 || mode == 3) {
                self->EnterStandby();
            } else if (bool final_direct = false;
                       self->display_->ShowScreensaverForPowerOff(&final_direct)) {
                // final_direct：面板已被直驱为屏保终帧（模式一 4 灰直驱，波形已
                // 完成），无需再等 flush；其余模式首帧 flush 完成信号已武装
                if (!final_direct) {
                    self->display_->WaitPowerOffFlushed(20000);
                }
                self->PowerOffClean();
            } else {
                self->display_->ShowPowerOffScreen();
                self->display_->WaitPowerOffFlushed(8000);
                self->PowerOffClean();
            }
        });
    }

    void InitializePowerSaveTimer() {
        // 无人操作自动关机时长：云端配置 shutdown_sec（默认 600，冷生效）
        power_save_timer_ = new PowerSaveTimer(-1, 100, dolphink::GetShutdownSec());
        // busy 看门狗：一次性定时器，随首个 busy 报告启动
        esp_timer_create_args_t watchdog_args = {
            .callback = BusyWatchdogExpire,
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "busy_watchdog",
            .skip_unhandled_events = true,
        };
        ESP_ERROR_CHECK(esp_timer_create(&watchdog_args, &busy_watchdog_timer_));

        // Starting 卡死看门狗（见 StartingWatchdogTick）：30s 周期，阈值与空闲
        // 超时同源（shutdown_sec，冷生效）
        starting_shutdown_sec_ = dolphink::GetShutdownSec();
        esp_timer_create_args_t starting_args = {
            .callback = StartingWatchdogTick,
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "starting_watchdog",
            .skip_unhandled_events = true,
        };
        ESP_ERROR_CHECK(esp_timer_create(&starting_args, &starting_watchdog_timer_));
        esp_timer_start_periodic(starting_watchdog_timer_, 30ULL * 1000000);

        power_save_timer_->OnShutdownRequest([this]() {
            // 屏保页：模式二/三转入 deep sleep 待机循环（§3.3，不 PMIC 断电；
            // 入睡流程含重绘全刷等待，经 Schedule 移主任务执行，esp_timer 栈小）；
            // 模式一/四保持现状直接断电
            if (display_->IsScreensaverMode()) {
                if (!shutdown_scheduled_) {
                    int mode = dolphink::GetScreensaverMode();
                    if (mode == 2 || mode == 3) {
                        shutdown_scheduled_ = true;
                        Application::GetInstance().Schedule([this]() { EnterStandby(); });
                    } else {
                        PowerOffClean();
                    }
                }
                return;
            }
            // 空闲超时关机：先切当前模式屏保帧再断电（§3.1，替代 OFF 字样）。
            // 周期回调每秒重触发，排程一次即可；渲染重活（模式一含 TF 卡挂载/
            // 图片解码）不能在 esp_timer 小栈任务做，整段关机流程移主任务执行
            if (shutdown_scheduled_)
                return;
            shutdown_scheduled_ = true;
            Application::GetInstance().Schedule([this]() {
                // 排队期间状态可能变化，逐项复核
                if (display_->IsScreensaverMode()) {
                    // 排队期间已进屏保：模式二/三转 deep sleep 待机（§3.3），其余直接断电
                    int mode = dolphink::GetScreensaverMode();
                    if (mode == 2 || mode == 3) {
                        EnterStandby();
                    } else {
                        PowerOffClean();
                    }
                    return;
                }
                if (display_->IsReadingMode() || display_->IsTodoMode()) {
#if CONFIG_WEREAD_ENABLE
                    if (weread::WeReadApp::GetInstance().IsRunning() ||
                        weread::WeReadApp::GetInstance().IsLaunchPending()) {
                        // 微信读书托管页保持 OFF 直断（weread 应用态恢复链路复杂，
                        // 不做屏保回跳）
                        display_->ShowPowerOffScreen();
                        display_->WaitPowerOffFlushed(8000);
                        PowerOffClean();
                        return;
                    }
#endif
                    // 阅读/待办页：与主页同款屏保分流（§3.1/§3.3）。屏保是覆盖层，
                    // 不退出阅读会话（无字体释放时序问题）。切屏保前先记录恢复上下文：
                    // 阅读页按书类记录（开机/退出待机后回跳）；待办页不恢复，清旧记录
                    if (display_->IsReadingMode()) {
                        display_->SaveAutoShutdownResumeCtx();
                    } else {
                        dolphink::ClearSsResumeCtx();
                    }
                    int mode = dolphink::GetScreensaverMode();
                    if (mode == 2 || mode == 3) {
                        EnterStandby();  // 内部 Arm + RequestFullFlushNext + ShowScreensaverPage +
                                         // Wait
                    } else if (bool final_direct = false;
                               display_->ShowScreensaverForPowerOff(&final_direct)) {
                        // final_direct：面板已被直驱为屏保终帧（模式一 4 灰直驱，
                        // 波形已完成），无需再等 flush；其余模式首帧 flush 完成
                        // 信号已武装
                        if (!final_direct) {
                            display_->WaitPowerOffFlushed(20000);
                        }
                        PowerOffClean();
                    } else {
                        display_->ShowPowerOffScreen();
                        display_->WaitPowerOffFlushed(8000);
                        PowerOffClean();
                    }
                    return;
                }
#if CONFIG_WEREAD_ENABLE
                if (weread::WeReadApp::GetInstance().IsRunning() ||
                    weread::WeReadApp::GetInstance().IsLaunchPending()) {
                    // 微信读书非阅读页：OFF 直断（同上，不做屏保回跳）
                    display_->ShowPowerOffScreen();
                    display_->WaitPowerOffFlushed(8000);
                    PowerOffClean();
                    return;
                }
#endif
                if (FanqieAppActive()) {
                    // 番茄书架/详情/登录页：记录书架恢复上下文后与主页同款屏保分流
                    dolphink::SaveSsResumeCtx(dolphink::SsResumePage::FanqieShelf, 0, "");
                    int mode = dolphink::GetScreensaverMode();
                    if (mode == 2 || mode == 3) {
                        EnterStandby();
                    } else if (bool final_direct = false;
                               display_->ShowScreensaverForPowerOff(&final_direct)) {
                        // final_direct：面板已被直驱为屏保终帧（模式一 4 灰直驱，
                        // 波形已完成），无需再等 flush；其余模式首帧 flush 完成
                        // 信号已武装
                        if (!final_direct) {
                            display_->WaitPowerOffFlushed(20000);
                        }
                        PowerOffClean();
                    } else {
                        display_->ShowPowerOffScreen();
                        display_->WaitPowerOffFlushed(8000);
                        PowerOffClean();
                    }
                    return;
                }
                // Idle 主页：根据屏保模式分流（§3.3，同"已在屏保"路径语义一致）
                // mode 2/3 → EnterStandby（deep sleep 待机循环，不断电）；
                // mode 1/4 → ShowScreensaverForPowerOff 终帧一次成型后直接 PMIC
                // 断电（模式一同步图片后 4 灰直驱；模式四同步拉阅读记录后渲染，
                // 首帧 flush 完成信号武装，波形完成才返回）；
                // ShowScreensaverForPowerOff 失败（例如 SD 卡挂载异常）→ 回退 OFF 断电
                int mode = dolphink::GetScreensaverMode();
                if (mode == 2 || mode == 3) {
                    EnterStandby();  // 内部 Arm + RequestFullFlushNext + ShowScreensaverPage + Wait
                } else if (bool final_direct = false;
                           display_->ShowScreensaverForPowerOff(&final_direct)) {
                    // final_direct：面板已被直驱为屏保终帧（模式一 4 灰直驱，
                    // 波形已完成），无需再等 flush
                    if (!final_direct) {
                        display_->WaitPowerOffFlushed(20000);
                    }
                    PowerOffClean();
                } else {
                    display_->ShowPowerOffScreen();
                    display_->WaitPowerOffFlushed(8000);
                    PowerOffClean();
                }
            });
        });
        power_save_timer_->SetEnabled(true);
    }

    // 阅读页长按拨轮连续翻页 helper：长按触发后启动 400ms 周期定时器，
    // 每次 tick Schedule 一次翻页到主任务（持 seq 代次号防松手后旧 lambda 误翻）。
    // 仅在本地阅读页或微信读书托管阅读页启动。
    void StartReadingNavRepeat(int dir) {
        reading_nav_repeat_dir_ = dir;
        reading_nav_repeat_seq_++;  // 代次号++，之前排队的旧翻页自动作废
        reading_nav_repeat_active_.store(true);
        ESP_LOGI(TAG, "Reading nav repeat start, dir=%d, seq=%d", dir, reading_nav_repeat_seq_);

        if (reading_nav_repeat_timer_ == nullptr) {
            esp_timer_create_args_t args = {
                .callback =
                    [](void* arg) {
                        auto self = static_cast<WaveshareEsp32s3ePaper3inch97*>(arg);
                        if (!self->reading_nav_repeat_active_.load())
                            return;
                        const int seq = self->reading_nav_repeat_seq_;
                        const int tick_dir = self->reading_nav_repeat_dir_;
                        Application::GetInstance().Schedule([self, seq, tick_dir]() {
                            if (seq != self->reading_nav_repeat_seq_)
                                return;  // 已松手或方向反转，丢弃
                            if (!self->reading_nav_repeat_active_.load())
                                return;
                            if (!self->display_)
                                return;
                            // 重新判定当前模式（Schedule 可能排队较久）
                            if (self->display_->IsReadingMode()) {
                                if (tick_dir > 0)
                                    self->display_->ReadingNavDown();
                                else
                                    self->display_->ReadingNavUp();
                            }
#if CONFIG_WEREAD_ENABLE
                            else if (weread::WeReadApp::GetInstance().IsReadingSession()) {
                                if (tick_dir > 0)
                                    weread::WeReadApp::GetInstance().InputNavDown();
                                else
                                    weread::WeReadApp::GetInstance().InputNavUp();
                            }
#endif
                            else {
                                // 已离开阅读页：主动停掉循环
                                self->StopReadingNavRepeat();
                            }
                        });
                    },
                .arg = this,
                .dispatch_method = ESP_TIMER_TASK,
                .name = "nav_repeat",
                .skip_unhandled_events = true,
            };
            ESP_ERROR_CHECK(esp_timer_create(&args, &reading_nav_repeat_timer_));
        }
        ESP_ERROR_CHECK(esp_timer_start_periodic(reading_nav_repeat_timer_, 400ULL * 1000ULL));
    }

    void StopReadingNavRepeat() {
        if (!reading_nav_repeat_active_.load())
            return;
        reading_nav_repeat_active_.store(false);
        reading_nav_repeat_seq_++;  // 让排队中还没执行的旧翻页 lambda 失效
        ESP_LOGI(TAG, "Reading nav repeat stop");
        if (reading_nav_repeat_timer_ != nullptr) {
            esp_timer_stop(reading_nav_repeat_timer_);
        }
    }

    void InitializeWifiConfigTimeout() {
        // 配网模式下省电定时器不工作（CanEnterSleepMode 要求 Idle），需独立超时关机。
        // 回调运行在 esp_timer 任务；断电前先显示 OFF（与软关机一致）。
        esp_timer_create_args_t timer_args = {
            .callback =
                [](void* arg) {
                    auto self = static_cast<WaveshareEsp32s3ePaper3inch97*>(arg);
                    ESP_LOGW(TAG, "WiFi config mode timeout, powering off");
                    // 配网页为全屏容器会盖住状态栏，置顶首行显示 OFF，刷完上屏后断电
                    self->display_->ShowPowerOffScreen();
                    self->display_->WaitPowerOffFlushed(8000);
                    self->PowerOffClean();
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "wifi_cfg_shutdown",
            .skip_unhandled_events = true,
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &wifi_config_shutdown_timer_));
    }

    void InitializeI2c() {
        i2c_master_bus_config_t i2c_bus_cfg = {};
        i2c_bus_cfg.i2c_port = (i2c_port_t)0;
        i2c_bus_cfg.sda_io_num = AUDIO_CODEC_I2C_SDA_PIN;
        i2c_bus_cfg.scl_io_num = AUDIO_CODEC_I2C_SCL_PIN;
        i2c_bus_cfg.clk_source = I2C_CLK_SRC_DEFAULT;
        i2c_bus_cfg.glitch_ignore_cnt = 7;
        i2c_bus_cfg.intr_priority = 0;
        i2c_bus_cfg.trans_queue_depth = 0;
        i2c_bus_cfg.flags.enable_internal_pullup = 1;
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

#if CONFIG_WEREAD_ENABLE
    // 进入/恢复微信读书：主任务上下文调用（拨轮选择经 Schedule；阅读器退出回调本就在主任务）
    void StartWeReadApp() {
        auto& weread_app = weread::WeReadApp::GetInstance();
        if (weread_app.IsLaunchPending())
            return;  // 后台启动序列进行中：忽略重复触发
        if (!display_->MountSdCard()) {
            display_->ShowNotification("TF卡未加载", 2000);
            return;
        }
        // 省电定时忙闲驱动：启动时先禁用（覆盖启动序列），此后由微信读书
        // 忙闲回调接管——作业态（扫码/同步/下载/清理）禁用，回到书架/详情
        // 等静止页恢复计时，空闲到时照常自动关机。修复整会话禁用导致停在
        // 微信读书页（含下载完成后）永不自动关机
        power_save_timer_->SetEnabled(false);
        weread_app.SetBusyChangedCallback(
            [](void* ctx, bool busy) {
                static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx)->OnAppBusyChanged(busy);
            },
            this);
        weread_app.SetStopCallback(
            [](void* ctx) {
                auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx);
                if (self->power_save_timer_)
                    self->power_save_timer_->SetEnabled(true);
                if (self->display_)
                    self->display_->ShowAppSelector();
            },
            this);
        // EPUB 移交：微信读书把整书缓存产物交给系统阅读器打开（标记来源，
        // 阅读中 BOOT 退出时经 exit 回调回到微信读书书架而非阅读器本书架）
        weread_app.SetOpenBookCallback(
            [](void* ctx, const char* path) {
                auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx);
                // 回调运行在 LVGL 任务（weread UiTick）。复制路径后经 Schedule
                // 移到主任务打开（与书架开书一致）。先原子切到阅读器加载占位，
                // 否则 EnterReadingSession 隐藏 weread UI 后会露出主应用 AI
                // 聊天界面（空窗帧被 e-ink 刷出）。
                if (self->display_) {
                    self->display_->ShowReaderLoadingOverlay(true);
                    std::string book_path = path != nullptr ? path : "";
                    Application::GetInstance().Schedule([self, book_path]() {
                        if (self->display_)
                            self->display_->OpenEpubFile(book_path, true);
                    });
                }
                // 微信读书进入阅读托管：省电与普通阅读页一致（阅读页空闲超时
                // 走 OFF 关机流程）；退出上传的作业态由忙闲回调临时禁用
            },
            this);
        // 阅读退出后的进度上传完成（或失败/无网络）→ 恢复微信读书书架
        weread_app.SetReadingSessionDoneCallback(
            [](void* ctx) { static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx)->StartWeReadApp(); },
            this);
        // 后台启动：主页保留，书架准备进度画在微信读书图标边框上，
        // 就绪后经 ready 回调收起主页（HideAppSelector 同时清除边框）
        weread_app.SetLaunchProgressCallback(
            [](void* ctx, int percent) {
                auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx);
                if (self->display_)
                    self->display_->ShowWeReadLaunchProgress(percent);
            },
            this);
        weread_app.SetLaunchReadyCallback(
            [](void* ctx) {
                static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx)->display_->HideAppSelector();
            },
            this);
        if (weread_app.IsRunning()) {
            display_->HideAppSelector();  // 阅读托管恢复：直接收起主页
            weread_app.ResumeForShelf();  // 阅读托管中：仅恢复 UI 并重建书架
        } else {
            weread_app.StartInBackground(display_);  // 主页保留，图标边框显示准备进度
        }
    }
#endif

    // esp_timer 任务调用：仅配网态 + 配网页显示中武装 3s 自检定时器
    void ArmSelfTestCombo() {
        if (Application::GetInstance().GetDeviceState() != kDeviceStateWifiConfiguring)
            return;
        if (display_ == nullptr || !display_->IsWifiConfigPage() || display_->IsSelfTestMode() ||
            selftest_running_.load()) {
            return;
        }
        esp_timer_stop(selftest_combo_timer_);
        esp_timer_start_once(selftest_combo_timer_, 3000 * 1000ULL);
    }

    // 硬件自检任务（独立 8KB 栈）。逐项串行执行；每项 ESP_LOGI 打串口，
    // 结果行经 Schedule 投主任务追加到屏幕（300ms 间隔节流局刷）。
    // 全程保持 WifiConfiguring 状态（配网不受影响）；只读 pmic_/shtc3_/i2c_bus_
    // 与驱动内部总线锁串行化，不碰音频/协议任务状态。
    void RunSelfTest() {
        int ok_cnt = 0, ng_cnt = 0;
        auto report = [&](bool ok, const char* name, const std::string& detail) {
            ok ? ++ok_cnt : ++ng_cnt;
            std::string line = std::string(ok ? "[OK] " : "[NG] ") + name + "  " + detail;
            ESP_LOGI(TAG, "[SelfTest] %s", line.c_str());
            Application::GetInstance().Schedule([this, line]() {
                display_->AppendSelfTestResult(line);  // 页面已关则内部丢弃
            });
            vTaskDelay(pdMS_TO_TICKS(300));
        };
        char buf[128];

        // 1. 屏幕：本结果页正在渲染即证明
        report(true, "屏幕", "480x800 竖屏");

        // 2. PSRAM
        size_t psram_mb = esp_psram_get_size() / 1024 / 1024;
        snprintf(buf, sizeof(buf), "%u MB", (unsigned)psram_mb);
        report(psram_mb > 0, "PSRAM", buf);

        // 3. 内部 Flash
        uint32_t flash_size = 0;
        esp_flash_get_size(NULL, &flash_size);
        size_t flash_mb = flash_size / 1024 / 1024;
        snprintf(buf, sizeof(buf), "%u MB", (unsigned)flash_mb);
        report(flash_mb > 0, "Flash", buf);

        // 4. NVS
        nvs_stats_t nvs_stats;
        esp_err_t nvs_ret = nvs_get_stats(NULL, &nvs_stats);
        snprintf(buf, sizeof(buf), "已用 %u/%u 条目", (unsigned)nvs_stats.used_entries,
                 (unsigned)(nvs_stats.used_entries + nvs_stats.free_entries));
        report(nvs_ret == ESP_OK, "NVS", buf);

        // 5. SD 卡（MountSdCard 幂等；失败延时重试一次，缓解与 custom_font
        // 后台任务并发 mount 的竞态——对方成功后本调用直接返回 true）
        bool sd_ok = display_->MountSdCard();
        if (!sd_ok) {
            vTaskDelay(pdMS_TO_TICKS(1500));
            sd_ok = display_->MountSdCard();
        }
        if (sd_ok) {
            // xtensa 工具链无 sys/statvfs.h，用 esp_vfs_fat_info 直接取容量
            uint64_t total_mb = 0, free_mb = 0;
            if (esp_vfs_fat_info(SD_MOUNT_POINT, &total_mb, &free_mb) == ESP_OK) {
                total_mb /= 1024 * 1024;
                free_mb /= 1024 * 1024;
            }
            snprintf(buf, sizeof(buf), "总 %llu MB 余 %llu MB", (unsigned long long)total_mb,
                     (unsigned long long)free_mb);
            report(true, "SD 卡", buf);
        } else {
            report(false, "SD 卡", "挂载失败");
        }

        // 6. PMIC/电池（直读 Axp2101 API，不走 Board::GetBatteryLevel 以免
        // 触发 power_save_timer_ 副作用）
        int level = pmic_->GetBatteryLevel();
        bool charging = pmic_->IsCharging();
        snprintf(buf, sizeof(buf), "电量 %d%%%s", level, charging ? " 充电中" : "");
        report(level >= 0 && level <= 100, "PMIC", buf);

        // 7. 温湿度 SHTC3
        float temp_c = 0.0f, hum_rh = 0.0f;
        bool shtc3_ok = shtc3_ != nullptr && shtc3_->Read(temp_c, hum_rh);
        snprintf(buf, sizeof(buf), "%.1f°C %.0f%%RH", temp_c, hum_rh);
        report(shtc3_ok, "温湿度", buf);

        // 8. IMU QMI8658：独立 dev 探测（0x6B 优先，个别批次 0x6A）。
        // 驱动 init 失败路径不释放已添加的 i2c 设备，失败后手动 rm 再兜底
        qmi8658_dev_t imu = {};
        esp_err_t imu_ret = qmi8658_init(&imu, i2c_bus_, QMI8658_ADDRESS_HIGH);
        if (imu_ret != ESP_OK) {
            if (imu.dev_handle != nullptr)
                i2c_master_bus_rm_device(imu.dev_handle);
            imu = {};
            imu_ret = qmi8658_init(&imu, i2c_bus_, QMI8658_ADDRESS_LOW);
        }
        if (imu_ret == ESP_OK) {
            qmi8658_set_accel_unit_mps2(&imu, true);
            qmi8658_enable_sensors(&imu, QMI8658_ENABLE_ACCEL);
            vTaskDelay(pdMS_TO_TICKS(100));  // 等首个采样
            float ax = 0, ay = 0, az = 0;
            imu_ret = qmi8658_read_accel(&imu, &ax, &ay, &az);
            snprintf(buf, sizeof(buf), "a=(%.1f, %.1f, %.1f) m/s²", ax, ay, az);
            report(imu_ret == ESP_OK, "IMU", buf);
            qmi8658_enable_sensors(&imu, QMI8658_DISABLE_ALL);
        } else {
            snprintf(buf, sizeof(buf), "init 失败 0x%02X/0x%02X", QMI8658_ADDRESS_HIGH,
                     QMI8658_ADDRESS_LOW);
            report(false, "IMU", buf);
        }
        if (imu.dev_handle != nullptr) {
            i2c_master_bus_rm_device(imu.dev_handle);  // 成功路径收尾释放
            imu.dev_handle = nullptr;
        }

        // 9. 音频 ES8311（I2C 应答探测；播放链路已由配网提示音证明）。
        // AUDIO_CODEC_ES8311_ADDR 是 esp_codec_dev 的 8 位地址(0x30)，
        // i2c_master_probe 需要 7 位地址(0x18)
        esp_err_t es_ret = i2c_master_probe(i2c_bus_, AUDIO_CODEC_ES8311_ADDR >> 1, 200);
        snprintf(buf, sizeof(buf), "0x%02X 应答", (unsigned)(AUDIO_CODEC_ES8311_ADDR >> 1));
        report(es_ret == ESP_OK, "ES8311", buf);

        // 10. WiFi 热点（配网态必有值）
        std::string ap_ssid = WifiManager::GetInstance().GetApSsid();
        snprintf(buf, sizeof(buf), "%s", ap_ssid.c_str());
        report(!ap_ssid.empty(), "热点", buf);

        // 11. 按键电平（信息项恒 OK；BOOT/拨轮低电平=按下，PWR 高电平=按下）
        snprintf(buf, sizeof(buf), "BOOT=%d UP=%d PRESS=%d DOWN=%d PWR=%d",
                 gpio_get_level(BOOT_BUTTON_GPIO), gpio_get_level(TOGGLE_UP_GPIO),
                 gpio_get_level(TOGGLE_PRESS_GPIO), gpio_get_level(TOGGLE_DOWN_GPIO),
                 gpio_get_level(VBAT_PWR_GPIO));
        report(true, "按键", buf);

        // 收尾：结果定稿后全刷重建基帧防残影；running 标志在主任务序内清除，
        // 保证先于下一次触发判定
        Application::GetInstance().Schedule([this, ok_cnt, ng_cnt]() {
            display_->RequestFullFlushNext();
            display_->AppendSelfTestResult(ng_cnt == 0 ? "自检完成：全部通过"
                                                       : "自检完成：" + std::to_string(ok_cnt) +
                                                             " 项通过，" + std::to_string(ng_cnt) +
                                                             " 项异常");
            selftest_running_.store(false);
        });
    }

#if CONFIG_WEREAD_ENABLE
    // 番茄离线书架数据源：manifest 记录（source='fanqie' 且文件在卡非空）优先，
    // manifest 缺失/记录丢 source（如旧固件云端同步重写 manifest）时按目录扫描
    // 自愈——番茄文件名恒为 "<id>_<书名>.md"，id/书名可从文件名反推（主书架
    // RefreshLocalShelf 同款自愈思路）。LVGL 任务内调用（manifest 读取内部互斥）。
    // 排序（最近阅读优先）由 FanqieApp 统一处理。
    static std::vector<fanqie::ShelfBook> LoadCachedFanqieBooks() {
        std::vector<fanqie::ShelfBook> out;
        struct stat st;
        unsigned manifest_fanqie = 0, dir_added = 0;
        // 1) manifest 记录：权威来源（id/title/lastRead 齐全）
        const std::string fanqie_dir = dolphink::kFanqieDir;
        for (const auto& b : dolphink::LoadManifest()) {
            if (b.source != "fanqie")
                continue;
            ++manifest_fanqie;
            const std::string path = fanqie_dir + "/" + b.file;
            if (stat(path.c_str(), &st) != 0 || S_ISDIR(st.st_mode) || st.st_size <= 0)
                continue;
            fanqie::ShelfBook sb;
            sb.book_id = std::to_string(b.id);
            sb.title = b.title.empty() ? "番茄书籍" : b.title;
            sb.cached = 2;  // 文件已在盘：直接可读
            sb.last_read = b.lastRead;
            out.push_back(std::move(sb));
        }
        // 2) 目录扫描兜底：补上 manifest 没有但盘上有的书（按 id 去重）
        DIR* dir = opendir(dolphink::kFanqieDir);
        if (dir == nullptr) {
            ESP_LOGW(TAG, "fanqie dir open failed: %s", dolphink::kFanqieDir);
        } else {
            struct dirent* ent;
            while ((ent = readdir(dir)) != nullptr) {
                const char* name = ent->d_name;
                const size_t len = strlen(name);
                if (len < 6 || strcmp(name + len - 3, ".md") != 0)
                    continue;  // 最短 "<1>_<1>.md" 为 6 字符
                // 前缀必须全数字 + 首个 '_' 分隔（<id>_<书名>.md）
                size_t sep = 0;
                bool digits_ok = isdigit((unsigned char)name[0]) != 0;
                for (size_t i = 0; i < len - 3; ++i) {
                    if (name[i] == '_') {
                        sep = i;
                        break;
                    }
                    if (!isdigit((unsigned char)name[i])) {
                        digits_ok = false;
                        break;
                    }
                }
                if (!digits_ok || sep == 0 || sep + 2 > len - 3)
                    continue;
                const long id = atol(name);
                bool dup = false;
                for (const auto& sb : out) {
                    if (sb.book_id == std::to_string(id)) {
                        dup = true;
                        break;
                    }
                }
                if (dup || id <= 0)
                    continue;
                const std::string path = fanqie_dir + "/" + name;
                if (stat(path.c_str(), &st) != 0 || S_ISDIR(st.st_mode) || st.st_size <= 0)
                    continue;
                fanqie::ShelfBook sb;
                sb.book_id = std::to_string(id);
                sb.title = std::string(name + sep + 1, len - 3 - (sep + 1));
                if (sb.title.empty())
                    sb.title = "番茄书籍";
                sb.cached = 2;
                out.push_back(std::move(sb));
                ++dir_added;
            }
            closedir(dir);
        }
        ESP_LOGI(TAG, "fanqie offline shelf: %u book(s) (manifest=%u, dir_scan=%u)",
                 (unsigned)out.size(), manifest_fanqie, dir_added);
        return out;
    }

    // 进入番茄小说：主任务上下文调用（拨轮选择经 Schedule）。
    // 交互模型与微信读书一致：独立 worker + LVGL 定时器，输入只经原子标志投递。
    void StartFanqieApp() {
        auto& fanqie_app = fanqie::FanqieApp::GetInstance();
        if (fanqie_app.IsRunning())
            return;
        if (!display_->MountSdCard()) {
            display_->ShowNotification("TF卡未加载", 2000);
            return;
        }
        // 离线书架数据源 + 脏进度补传：网络不可用时书架退化为本地已缓存书籍
        // （已下载的书离线可读）；上次离线阅读遗留的脏进度联网后自动 PUT 服务端
        fanqie_app.SetOfflineShelfProvider(&WaveshareEsp32s3ePaper3inch97::LoadCachedFanqieBooks);
        dolphink::StartProgressFlush();
        // 省电定时忙闲驱动（与微信读书同款）：启动时先禁用，作业态（连接/扫码/
        // 登录过渡）禁用，书架/详情等静止页恢复计时，空闲到时照常自动关机
        power_save_timer_->SetEnabled(false);
        fanqie_app.SetBusyChangedCallback(
            [](void* ctx, bool busy) {
                static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx)->OnAppBusyChanged(busy);
            },
            this);
        fanqie_app.SetStopCallback(
            [](void* ctx) {
                auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx);
                if (self->power_save_timer_)
                    self->power_save_timer_->SetEnabled(true);
                if (self->display_)
                    self->display_->ShowAppSelector();
            },
            this);
        // 移交阅读：cached=ready 时携云端 books id，经板级下载番茄书并进阅读器
        // （回调运行在 LVGL 任务，重活经 Schedule 移主任务）
        fanqie_app.SetOpenBookCallback(
            [](void* ctx, long books_id, const char* title) {
                auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx);
                if (self->display_ == nullptr)
                    return;
                // 回调运行在 LVGL 任务（番茄 StartReading：Stop(false) 删 root_ 后
                // 同步调本回调）。先原子切到阅读器加载占位（同微信读书 EPUB 移交），
                // 否则删 root 露出的主应用 AI 聊天界面空窗帧会被 e-ink 刷出；
                // epub=false 使占位帧按普通文本书模式渲染，OpenFanqieBook 保持该模式
                if (self->display_) {
                    self->display_->ShowReaderLoadingOverlay(false);
                }
                std::string book_title = title != nullptr ? title : "";
                Application::GetInstance().Schedule([self, books_id, book_title]() {
                    if (self->display_) {
                        // OpenFanqieBook 约定持锁调用：番茄 Stop(false) 删 root_ 触发的
                        // 全屏重绘仍在 LVGL 任务渲染中，无锁操作对象树会与渲染并发
                        // 损坏 children 链（曾致主任务在 invalidate 树遍历中死循环）
                        DisplayLockGuard lock(self->display_);
                        self->display_->OpenFanqieBook(books_id, book_title);
                    }
                });
            },
            this);
        if (display_)
            display_->HideAppSelector();  // 收起主页（应用根容器随后全屏覆盖）
        fanqie_app.Start(display_);
    }

    // 番茄应用运行中（按键路由/省电路径判定用）
    bool FanqieAppActive() { return fanqie::FanqieApp::GetInstance().IsRunning(); }
#endif

    void InitializeButtons() {
        // BOOT + 拨轮按下同时按住 2 秒：任意状态强制进入 Wi-Fi 配网模式（含联网/扫描中）
        esp_timer_create_args_t combo_timer_args = {
            .callback =
                [](void* arg) {
                    auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(arg);
                    ESP_LOGI(TAG, "BOOT + wheel combo held 2s, entering WiFi config mode");
                    self->combo_triggered_ = true;
                    // 组合键优先：取消待办页 PTT，避免配网同时还在录音说话
                    if (self->todo_ptt_engaged_) {
                        self->todo_ptt_engaged_ = false;
                        const int seq = self->todo_ptt_seq_;
                        Application::GetInstance().Schedule([self, seq]() {
                            if (seq != self->todo_ptt_seq_)
                                return;
                            if (Application::GetInstance().GetDeviceState() ==
                                kDeviceStateListening) {
                                Application::GetInstance().StopListening();
                            }
                        });
                    }
                    // 组合键优先：取消阅读页语音跳转 PTT + 作废轮询窗口
                    if (self->reader_ptt_engaged_) {
                        self->reader_ptt_engaged_ = false;
                        self->voice_jump_seq_++;
                        Application::GetInstance().Schedule([self]() {
                            // 作废代次号后旧窗口收尾不会清状态行，这里补清
                            self->display_->SetReaderVoiceStatus("");
                            if (Application::GetInstance().GetDeviceState() ==
                                kDeviceStateListening) {
                                Application::GetInstance().StopListening();
                            }
                        });
                    }
                    // 组合键优先：取消首页 PTT 并作废会话激活标志（进配网后对话
                    // 链路将重置，残留标志会让拨轮按下被误吞）
                    if (self->home_ptt_engaged_) {
                        self->home_ptt_engaged_ = false;
                        const int seq = self->home_ptt_seq_;
                        self->home_conversation_active_ = false;
                        Application::GetInstance().Schedule([self, seq]() {
                            if (seq != self->home_ptt_seq_)
                                return;
                            if (Application::GetInstance().GetDeviceState() ==
                                kDeviceStateListening) {
                                Application::GetInstance().StopListening();
                            }
                        });
                    }
                    auto state = Application::GetInstance().GetDeviceState();
                    if (state == kDeviceStateWifiConfiguring || state == kDeviceStateAudioTesting) {
                        return;  // 已在配网模式
                    }
                    self->EnterWifiConfigMode();
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "wifi_combo",
            .skip_unhandled_events = true};
        ESP_ERROR_CHECK(esp_timer_create(&combo_timer_args, &wifi_combo_timer_));

        // 配网页显示中 BOOT+拨轮同按 3 秒 → 硬件自检。与上方 2s 配网组合键
        // 共存：3s 按住途中 2s 定时器触发但因已在配网态提前 return，无害。
        esp_timer_create_args_t selftest_timer_args = {
            .callback =
                [](void* arg) {
                    auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(arg);
                    if (Application::GetInstance().GetDeviceState() != kDeviceStateWifiConfiguring)
                        return;
                    if (self->display_ == nullptr || !self->display_->IsWifiConfigPage() ||
                        self->display_->IsSelfTestMode() || self->selftest_running_.load()) {
                        return;
                    }
                    ESP_LOGI(TAG, "BOOT + wheel held 3s in config mode, starting self-test");
                    self->combo_triggered_ = true;  // 吞掉 3s 松开可能产生的点击（防御）
                    self->selftest_running_.store(true);
                    Application::GetInstance().Schedule(
                        [self]() { self->display_->ShowSelfTestPage(); });
                    xTaskCreate(
                        [](void* arg) {
                            static_cast<WaveshareEsp32s3ePaper3inch97*>(arg)->RunSelfTest();
                            vTaskDelete(nullptr);
                        },
                        "selftest", 8192, self, 2, nullptr);
                },
            .arg = this,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "selftest_combo",
            .skip_unhandled_events = true};
        ESP_ERROR_CHECK(esp_timer_create(&selftest_timer_args, &selftest_combo_timer_));

        boot_button_.OnPressDown([this]() {
            if (power_save_timer_)
                power_save_timer_->WakeUp();
            boot_pressed_ = true;
            if (wheel_pressed_) {
                esp_timer_stop(wifi_combo_timer_);
                esp_timer_start_once(wifi_combo_timer_, 2000 * 1000ULL);
                ArmSelfTestCombo();
            }
            // 待办页 PTT：按下立即开始聆听（离线时对话不可用，不启动）。
            // 距上次松开不足 600ms 视为双击的第二击：不启动 PTT，避免退出
            // 待办页的双击误触发新一轮对话。
            if (display_ != nullptr && display_->IsTodoMode() && dolphink::NetworkReady()) {
                const int64_t now = esp_timer_get_time();
                const bool rapid_repress =
                    last_boot_release_us_ != 0 && now - last_boot_release_us_ < 600 * 1000LL;
                if (!rapid_repress) {
                    ++todo_ptt_seq_;
                    todo_ptt_engaged_ = true;
                    Application::GetInstance().StartListening(
                        true);  // 空闲态自动开通道进入聆听，开始收音播提示音
                    Application::GetInstance().Schedule([this]() {
                        display_->TodoSetListening(true);  // 底行提示“正在聆听 · 松开结束”
                    });
                }
            }
        });
        boot_button_.OnPressUp([this]() {
            boot_pressed_ = false;
            last_boot_release_us_ = esp_timer_get_time();
            esp_timer_stop(wifi_combo_timer_);
            esp_timer_stop(selftest_combo_timer_);
            // 待办页 PTT：松开结束说话。停止任务排入主任务队列（排在
            // ContinueOpenAudioChannel 之后），通道打开后必能看到 Listening 再停；
            // 代次号不等说明用户已开始新一轮按住，不误停。
            if (todo_ptt_engaged_) {
                todo_ptt_engaged_ = false;
                const int seq = todo_ptt_seq_;
                Application::GetInstance().Schedule([this, seq]() {
                    if (seq != todo_ptt_seq_)
                        return;
                    if (Application::GetInstance().GetDeviceState() == kDeviceStateListening) {
                        Application::GetInstance().StopListening();
                    }
                    display_->TodoSetListening(false);  // 底行恢复默认提示
                });
            }
            // 阅读页 PTT：松开结束说话（长按触发过才有效）。同待办页：停止任务
            // 排入主任务队列，代次号不等说明已开始新一轮长按，不误停
            if (reader_ptt_engaged_) {
                reader_ptt_engaged_ = false;
                const uint32_t seq = voice_jump_seq_.load();
                Application::GetInstance().Schedule([this, seq]() {
                    if (seq != voice_jump_seq_.load())
                        return;
                    if (Application::GetInstance().GetDeviceState() == kDeviceStateListening) {
                        Application::GetInstance().StopListening();
                    }
                    display_->SetReaderVoiceStatus("思考中…");  // 识别文字到达后自动替换
                });
            }
            // 首页 PTT：松开结束收音（长按触发过才有效）。停止任务排入主任务
            // 队列，代次号不等说明已开始新一轮按住，不误停。回 Idle 后通道保持
            // 打开（会话仍激活），单击 BOOT 退出
            if (home_ptt_engaged_) {
                home_ptt_engaged_ = false;
                const int seq = home_ptt_seq_;
                Application::GetInstance().Schedule([this, seq]() {
                    if (seq != home_ptt_seq_)
                        return;
                    if (Application::GetInstance().GetDeviceState() == kDeviceStateListening) {
                        Application::GetInstance().StopListening();
                    }
                });
            }
            if (!boot_pressed_ && !wheel_pressed_)
                combo_triggered_ = false;
        });

        // 长按 BOOT 分流（回调运行在 esp_timer 任务：只做无锁轻判，重活由
        // 轮询任务与主任务承担）：
        //  - 阅读页（云端书正文页）：按住说话触发语音跳转（方案 B：按住超过长按
        //    阈值 800ms 进入聆听，听到提示音再开口，避免前半句落在收音窗口外；
        //    短按松开仍走单击返回——iot_button 长按后松开上报
        //    BUTTON_LONG_PRESS_UP，不产生 BUTTON_SINGLE_CLICK）。仅电子书应用正文
        //    阅读页（云端书）生效：微信读书会话/EPUB/待办页/排版菜单均不响应；
        //    离线或非 Idle 状态不启动；
        //  - 首页主宫格：按住语音对话（StartHomeVoiceConversation，与阅读/待办页
        //    PTT 互相独立）
        boot_button_.OnLongPress([this]() {
            if (power_save_timer_)
                power_save_timer_->WakeUp();
            if (display_ != nullptr && display_->IsVoiceJumpReady() && dolphink::NetworkReady()) {
                auto& app = Application::GetInstance();
                if (app.GetDeviceState() != kDeviceStateIdle)
                    return;
                reader_ptt_engaged_ = true;
                app.StartListening(true);  // 空闲态自动开通道进入聆听，开始收音播提示音
                StartVoiceJumpPoll();      // 对话开始即开轮询窗口（兼上下文上报）
                app.Schedule([this]() {
                    if (reader_ptt_engaged_)
                        display_->SetReaderVoiceStatus("聆听中…");
                });
                return;
            }
            // 首页按住 BOOT 语音对话（首页不可见时内部无动作）
            StartHomeVoiceConversation();
        });

        toggle_press_.OnPressDown([this]() {
            if (power_save_timer_)
                power_save_timer_->WakeUp();
            wheel_pressed_ = true;
            if (boot_pressed_) {
                esp_timer_stop(wifi_combo_timer_);
                esp_timer_start_once(wifi_combo_timer_, 2000 * 1000ULL);
                ArmSelfTestCombo();
            }
        });
        toggle_press_.OnPressUp([this]() {
            wheel_pressed_ = false;
            esp_timer_stop(wifi_combo_timer_);
            esp_timer_stop(selftest_combo_timer_);
            if (!boot_pressed_ && !wheel_pressed_)
                combo_triggered_ = false;
        });

        boot_button_.OnClick([this]() {
            if (combo_triggered_)
                return;  // 组合键已触发配网，吞掉本次松开产生的点击
            auto& app = Application::GetInstance();
            // 自检结果页：单击 BOOT 返回配网页（销毁覆盖层即露出下方配网页）
            if (display_ != nullptr && display_->IsSelfTestMode()) {
                app.Schedule([this]() { display_->HideSelfTestPage(); });
                return;
            }
            // 注：启动/扫描阶段不再响应 BOOT 单击进配网（设备会长时间停留在
            // Starting 状态退避扫描，误碰会误入配网）。进配网统一走
            // BOOT + 拨轮同按 2 秒的组合键。
            if (power_save_timer_)
                power_save_timer_->WakeUp();
            // 待办页：BOOT 按下即 PTT（每次按下都开始聆听），单击不再承担返回
            // 职责；退出待办页走双击（OnDoubleClick 切换）
            if (display_->IsTodoMode()) {
                return;
            }
            // 微信读书运行中：BOOT = 返回/取消，交给应用状态机
            // （阅读托管中除外：输入归阅读器，翻页/退出由其处理）
#if CONFIG_WEREAD_ENABLE
            if (weread::WeReadApp::GetInstance().IsRunning() &&
                !weread::WeReadApp::GetInstance().IsReadingSession()) {
                weread::WeReadApp::GetInstance().InputBack();
                return;
            }
            // 番茄小说运行中：BOOT = 返回/取消，交给应用状态机
            if (FanqieAppActive()) {
                fanqie::FanqieApp::GetInstance().InputBack();
                return;
            }
#endif
            // BOOT 单击 = 返回上一级（原双击拨轮职责）
            if (display_->IsReadingMode()) {
                // 重 LVGL 操作经 Schedule 移到主任务（阅读器→书架，书架→首页）
                app.Schedule([this]() { display_->ReadingDoubleClick(); });
                return;
            }
            if (display_->IsReaderSelectorMode()) {
                // 三方阅读选择页：BOOT 返回主宫格（重 LVGL 操作经 Schedule 移到主任务）
                Application::GetInstance().Schedule([this]() { display_->ShowAppSelector(); });
                return;
            }
            if (display_->IsAppSelectorMode()) {
                // 首页单击：会话激活中（首页按住对话后未退出，通道保持打开）→
                // 退出会话关闭通道回 Idle；平时无动作（原「无上级可返回」行为保持）
                if (home_conversation_active_) {
                    home_conversation_active_ = false;
                    app.ExitConversation();
                }
                return;  // 已在首页，无上级可返回
            }
            // AI录音转写记录浏览：BOOT 返回（详情→列表→关闭回转写页，不退出转录）
            if (display_->IsRecordBrowseMode()) {
                app.Schedule([this]() { display_->RecordBack(); });
                return;
            }
            // 对话中（AI对话/AI录音）：退出会话，关闭通道回 Idle，状态机恢复干净
            if (transcribing_) {
                transcribing_ = false;
                // 先停 ASR 追加（禁用 lambda 先入主任务队列），再排程上传：
                // 保证上传开始时转写文件不再被写入
                app.SetTranscriptionMode(false);
                StopTranscript();
            }
            home_conversation_active_ = false;  // 会话在此统一收口（含首页激活标志作废）
            app.ExitConversation();
            // 重 LVGL 操作经 Schedule 移到主任务
            app.Schedule([this]() {
                display_->HideRecordListPage();  // 防御：关闭可能残留的转写记录覆盖层
                display_->SetTranscriptMode(false);
                display_->ShowAppSelector();
            });
        });

        // BOOT 双击：微信读书书架 <-> 设置页互切；主页 <-> 待办页互切
        // （进待办页：云端同步待办 + 激活对话；出待办页：结束对话回主页）。
        // 注意：双击回调运行在 esp_timer 任务，重 LVGL 操作经 Schedule 移到主任务。
        boot_button_.OnDoubleClick([this]() {
            if (power_save_timer_)
                power_save_timer_->WakeUp();
#if CONFIG_WEREAD_ENABLE
            if (weread::WeReadApp::GetInstance().IsLaunchPending())
                return;  // 后台启动中：忽略切换
            if (weread::WeReadApp::GetInstance().IsRunning() &&
                !weread::WeReadApp::GetInstance().IsReadingSession()) {
                Application::GetInstance().Schedule(
                    [this]() { weread::WeReadApp::GetInstance().ToggleSettingsPage(); });
                return;
            }
            if (FanqieAppActive())
                fanqie::FanqieApp::GetInstance()
                    .InputSettings();  // 书架双击：进设置页（页内状态机自决）
#endif
            const bool in_todo = display_->IsTodoMode();
            if (!in_todo && !display_->IsAppSelectorMode())
                return;
            if (in_todo) {
                LeaveTodoPage();
                return;
            }
            Application::GetInstance().Schedule([this]() { EnterTodoPage(); });
        });

        // 长按（约 1.5 秒，超过组件长按阈值后触发）：与超时自动关机同一套表现——
        // Idle 页先切当前模式屏保帧作为视觉反馈（§3.1，取消 OFF 字样）；屏保页/
        // 阅读/待办/微信读书保持原流程（屏保直接断电、其余显示 OFF）。
        // 松手后等刷新完成再断电；若一直按住超过 8 秒，PMIC 硬件直接断电兜底
        // （固件卡死时唯一关机手段）。
        pwr_button_.OnLongPress([this]() {
            if (display_->IsScreensaverMode()) {
                power_off_pending_ = true;  // 屏保页：画面已在屏上，松手直接断电
                return;
            }
            bool to_screensaver = !display_->IsReadingMode() && !display_->IsTodoMode();
#if CONFIG_WEREAD_ENABLE
            if (to_screensaver &&
                (weread::WeReadApp::GetInstance().IsRunning() ||
                 weread::WeReadApp::GetInstance().IsLaunchPending() || FanqieAppActive())) {
                to_screensaver = false;
            }
#endif
            if (to_screensaver) {
                // 先武装 flush 完成信号（轻量，任意任务可调）：保证松手后
                // WaitPowerOffFlushed 能等到屏保帧上屏，不受排程先后影响；
                // 渲染重活经 Schedule 移主任务（按钮回调任务栈小）
                display_->ArmPowerOffFlushNotify();
                Application::GetInstance().Schedule(
                    [this]() { display_->ShowScreensaverForPowerOff(); });
                power_off_via_screensaver_ = true;
                power_off_pending_ = true;
                return;
            }
            display_->ShowPowerOffScreen();
            power_off_pending_ = true;
        });
        // 单击：阅读页（本地电子书正文）标记魔法书签；首页显示版本号+TF用量
        // 3s 后切时间；其他页面无动作
        pwr_button_.OnClick([this]() {
            // 调试：单击打印 PWRON 相关寄存器（开机方式跳变排查，读即清 IRQ 标志）
            if (pmic_ != nullptr)
                pmic_->DumpPwrOnRegs();
            if (power_save_timer_)
                power_save_timer_->WakeUp();
            if (display_ == nullptr)
                return;
            if (display_->IsReaderMode()) {
                UploadCurrentPageBookmark();
                return;
            }
            if (!display_->IsReadingMode() && !display_->IsTodoMode()) {
#if CONFIG_WEREAD_ENABLE
                if (weread::WeReadApp::GetInstance().IsRunning() ||
                    weread::WeReadApp::GetInstance().IsLaunchPending() || FanqieAppActive()) {
                    return;
                }
#endif
                Application::GetInstance().Schedule(
                    [this]() { display_->ShowHomeVersionThenTime(); });
            }
        });
        // 双击：主页 <-> 屏保页互切（仅主页可进入；阅读/待办/微信读书时忽略）。
        // 屏保页双击一律回主页，与开关机无关（关机走长按/超时路径）。
        // 注意：双击回调运行在 esp_timer 任务，重 LVGL 操作经 Schedule 移到主任务。
        pwr_button_.OnDoubleClick([this]() {
            if (power_save_timer_)
                power_save_timer_->WakeUp();
            if (display_ == nullptr)
                return;
            if (display_->IsScreensaverMode()) {
                Application::GetInstance().Schedule([this]() { display_->HideScreensaverPage(); });
                return;
            }
            if (display_->IsReadingMode() || display_->IsTodoMode())
                return;
#if CONFIG_WEREAD_ENABLE
            if (weread::WeReadApp::GetInstance().IsRunning() ||
                weread::WeReadApp::GetInstance().IsLaunchPending() || FanqieAppActive()) {
                return;
            }
#endif
            Application::GetInstance().Schedule([this]() { display_->ShowScreensaverPage(); });
        });
        pwr_button_.OnPressUp([this]() {
            if (!power_off_pending_)
                return;
            power_off_pending_ = false;
            // 等待 LVGL 任务把 OFF/屏保帧刷上屏（长按期间多半已刷完，此处即刻返回）；
            // 屏保帧渲染更重（模式一含 TF 卡挂载+解码），超时放宽到 20s；
            // 超时兜底断电，避免面板异常时永远卡住
            const bool via_screensaver = power_off_via_screensaver_;
            power_off_via_screensaver_ = false;
            display_->WaitPowerOffFlushed(via_screensaver ? 20000 : 8000);
            PowerOffClean();
        });
    }

    // 魔法书签：把当前阅读页实际显示正文上传服务端（后台任务），状态栏提示结果。
    // 断网直接提示不可用；非 Dolphink 云端书（微信读书/EPUB）提示不支持。
    void UploadCurrentPageBookmark() {
        Application::GetInstance().Schedule([this]() {
            if (display_ == nullptr || !display_->IsReaderMode())
                return;  // 执行前已离开阅读页
            if (!dolphink::NetworkReady()) {
                display_->ShowNotification("断网，书签不可用", 2000);
                return;
            }
            long book_id = 0;
            float progress = 0.0f;
            std::string content;
            if (!display_->GetBookmarkContent(&book_id, &progress, content)) {
                display_->ShowNotification("当前书不支持书签", 2000);
                return;
            }
            dolphink::StartBookmarkUpload(
                book_id, content, progress, [this](dolphink::HttpResult r) {
                    Application::GetInstance().Schedule([this, r]() {
                        if (r == dolphink::HttpResult::Ok) {
                            display_->ShowNotification("书签已添加", 2000);
                        } else if (r == dolphink::HttpResult::NetworkError) {
                            display_->ShowNotification("断网，书签不可用", 2000);
                        } else {
                            display_->ShowNotification("书签添加失败", 2000);
                        }
                    });
                });
        });
    }

    void InitializeToggleSwitch() {
        // 上拨：首页选择上一个应用（仅首页反转）/ 阅读上一页等其余页面不变
        toggle_up_.OnPressDown([this]() {
            ESP_LOGI(TAG, "toggle up pressed");
            if (power_save_timer_)
                power_save_timer_->WakeUp();  // 任意拨动动作延迟休眠
            if (!display_)
                return;
            // 待办页：选中上移
            if (display_->IsTodoMode()) {
                Application::GetInstance().Schedule([this]() { display_->TodoNavUp(); });
                return;
            }
            // AI录音转写记录浏览：列表选中上移 / 详情上翻
            if (display_->IsRecordBrowseMode()) {
                Application::GetInstance().Schedule([this]() { display_->RecordNavUp(); });
                return;
            }
            // 微信读书运行中：拨轮导航交给应用状态机（阅读托管中除外）
#if CONFIG_WEREAD_ENABLE
            if (weread::WeReadApp::GetInstance().IsRunning() &&
                !weread::WeReadApp::GetInstance().IsReadingSession()) {
                weread::WeReadApp::GetInstance().InputNavUp();
                return;
            }
            // 番茄小说运行中：拨轮导航交给应用状态机
            if (FanqieAppActive()) {
                fanqie::FanqieApp::GetInstance().InputNavUp();
                return;
            }
#endif
            if (display_->IsReadingMode() || display_->IsAppSelectorMode() ||
                display_->IsReaderSelectorMode()) {
                // 重 LVGL 操作经 Schedule 移到主任务（执行时重新判定模式，防状态已切换）
                Application::GetInstance().Schedule([this]() {
                    if (display_->IsReadingMode()) {
                        display_->ReadingNavUp();
                    } else if (display_->IsAppSelectorMode()) {
                        display_->SelectPrevApp();  // 仅首页反转：上拨选上一个应用
                    } else if (display_->IsReaderSelectorMode()) {
                        display_->ReaderNavUp();  // 三方阅读页：上拨选左侧
                    }
                });
            }
        });

        // 上拨长按 600ms：阅读页启动连续上翻循环（每 400ms 一页，松手即停）
        toggle_up_.OnLongPress([this]() {
            if (!display_)
                return;
            if (display_->IsReadingMode()) {
                StartReadingNavRepeat(-1);
                return;
            }
#if CONFIG_WEREAD_ENABLE
            if (weread::WeReadApp::GetInstance().IsReadingSession()) {
                StartReadingNavRepeat(-1);
                return;
            }
#endif
        });
        toggle_up_.OnPressUp([this]() { StopReadingNavRepeat(); });

        // 下拨：首页选择下一个应用（仅首页反转）/ 阅读下一页等其余页面不变
        toggle_down_.OnPressDown([this]() {
            ESP_LOGI(TAG, "toggle down pressed");
            if (power_save_timer_)
                power_save_timer_->WakeUp();
            if (!display_)
                return;
            // 待办页：选中下移
            if (display_->IsTodoMode()) {
                Application::GetInstance().Schedule([this]() { display_->TodoNavDown(); });
                return;
            }
            // AI录音转写记录浏览：列表选中下移 / 详情下翻
            if (display_->IsRecordBrowseMode()) {
                Application::GetInstance().Schedule([this]() { display_->RecordNavDown(); });
                return;
            }
            // 微信读书运行中：拨轮导航交给应用状态机（阅读托管中除外）
#if CONFIG_WEREAD_ENABLE
            if (weread::WeReadApp::GetInstance().IsRunning() &&
                !weread::WeReadApp::GetInstance().IsReadingSession()) {
                weread::WeReadApp::GetInstance().InputNavDown();
                return;
            }
            // 番茄小说运行中：拨轮导航交给应用状态机
            if (FanqieAppActive()) {
                fanqie::FanqieApp::GetInstance().InputNavDown();
                return;
            }
#endif
            if (display_->IsReadingMode() || display_->IsAppSelectorMode() ||
                display_->IsReaderSelectorMode()) {
                // 重 LVGL 操作经 Schedule 移到主任务（执行时重新判定模式，防状态已切换）
                Application::GetInstance().Schedule([this]() {
                    if (display_->IsReadingMode()) {
                        display_->ReadingNavDown();
                    } else if (display_->IsAppSelectorMode()) {
                        display_->SelectNextApp();  // 仅首页反转：下拨选下一个应用
                    } else if (display_->IsReaderSelectorMode()) {
                        display_->ReaderNavDown();  // 三方阅读页：下拨选右侧
                    }
                });
            }
        });

        // 下拨长按 600ms：阅读页启动连续下翻循环（每 400ms 一页，松手即停）
        toggle_down_.OnLongPress([this]() {
            if (!display_)
                return;
            if (display_->IsReadingMode()) {
                StartReadingNavRepeat(1);
                return;
            }
#if CONFIG_WEREAD_ENABLE
            if (weread::WeReadApp::GetInstance().IsReadingSession()) {
                StartReadingNavRepeat(1);
                return;
            }
#endif
        });
        toggle_down_.OnPressUp([this]() { StopReadingNavRepeat(); });

        // 按下：选择并进入当前应用 / 阅读打开文件
        toggle_press_.OnClick([this]() {
            if (combo_triggered_)
                return;  // 组合键已触发配网，吞掉本次松开产生的点击
            ESP_LOGI(TAG, "toggle press clicked");
            if (power_save_timer_)
                power_save_timer_->WakeUp();
            if (!display_)
                return;
            // 会话激活中（首页按住对话后未退出）：吞掉拨轮按下，防误启其他应用
            // （退出会话走 BOOT 单击）。屏保页覆盖下同样拦截
            if (home_conversation_active_ && display_->IsAppSelectorMode()) {
                return;
            }
            // 待办页：拨轮按下 = 标记完成当前选中项（列表移除 + 离线入队/联网上报）
            if (display_->IsTodoMode()) {
                Application::GetInstance().Schedule([this]() { display_->TodoToggleDone(); });
                return;
            }
            // AI录音转写记录浏览：列表按下查看详情（详情中无动作）
            if (display_->IsRecordBrowseMode()) {
                Application::GetInstance().Schedule([this]() { display_->RecordPress(); });
                return;
            }
            // AI录音转写页：拨轮按下 = 点击“转写记录”按钮，打开记录列表
            if (transcribing_) {
                Application::GetInstance().Schedule([this]() { display_->ShowRecordListPage(); });
                return;
            }
            // 微信读书运行中：拨轮按下交给应用状态机（确认/翻页动作，阅读托管中除外）
#if CONFIG_WEREAD_ENABLE
            if (weread::WeReadApp::GetInstance().IsRunning() &&
                !weread::WeReadApp::GetInstance().IsReadingSession()) {
                weread::WeReadApp::GetInstance().InputPress();
                return;
            }
            // 番茄小说运行中：拨轮按下交给应用状态机（确认/触发动作）
            if (FanqieAppActive()) {
                fanqie::FanqieApp::GetInstance().InputPress();
                return;
            }
#endif
            if (display_->IsReadingMode()) {
                Application::GetInstance().Schedule([this]() { display_->ReadingPress(); });
            } else if (display_->IsReaderSelectorMode()) {
                // 三方阅读选择页：按下进入左侧微信读书 / 右侧番茄小说
                int rd_idx = display_->GetReaderSelected();
#if CONFIG_WEREAD_ENABLE
                if (rd_idx == 0) {
                    Application::GetInstance().Schedule([this]() { StartWeReadApp(); });
                } else if (rd_idx == 1) {
                    Application::GetInstance().Schedule([this]() { StartFanqieApp(); });
                }
#else
                (void)rd_idx;
                display_->ShowNotification("三方阅读未启用", 2000);
#endif
            } else if (display_->IsAppSelectorMode()) {
                int app_idx = display_->GetSelectedApp();
                if (app_idx == 1) {
                    // AI对话 → 进入小智对话（重 LVGL 操作经 Schedule 移到主任务）
                    // 依赖联网（MQTT/WebSocket 对话链路）：离线直接提示，不进入
                    Application::GetInstance().Schedule([this]() {
                        if (!dolphink::NetworkReady()) {
                            display_->ShowNotification("需要网络连接才可使用", 2000);
                            return;
                        }
                        display_->HideAppSelector();
                        Application::GetInstance().ToggleChatState();
                    });
                } else if (app_idx == 2) {
                    // AI录音 → 会议转写依赖联网（ASR 走对话链路、结束上传会议转写）：
                    // 离线直接提示，不进入；已绑定直接进入转录页，
                    // 未绑定 → 绑定页等待，绑定确认后自动进入。
                    // SD 卡 IO 和 LVGL 操作都在主任务执行，避免阻塞 esp_timer 任务
                    Application::GetInstance().Schedule([this]() {
                        if (!dolphink::NetworkReady()) {
                            display_->ShowNotification("需要网络连接才可使用", 2000);
                            return;
                        }
                        if (dolphink::LoadBoundFlag()) {
                            StartTranscription();
                        } else {
                            StartTranscriptionBindWait();
                        }
                    });
                } else if (app_idx == 3) {
                    // 电子书 → 进入阅读应用（重 LVGL 操作经 Schedule 移到主任务）
                    Application::GetInstance().Schedule([this]() { display_->OpenReadApp(); });
                } else if (app_idx == 0) {
                    // 三方阅读 → 二级选择页（微信读书 / 番茄小说）
                    Application::GetInstance().Schedule(
                        [this]() { display_->ShowReaderSelector(); });
                }
            }
        });

        // 双击按下：不再响应导航（返回职责已移至 BOOT 单击），仅作为操作动作延迟休眠
        toggle_press_.OnDoubleClick([this]() {
            if (power_save_timer_)
                power_save_timer_->WakeUp();
        });
    }

    // 晃动翻书（倾斜翻页）启动：进入阅读页时调用（开关状态来自云端配置同步）。
    // 翻页触发时回调延迟省电休眠（与拨轮按键行为一致）。
    void StartTiltPageTurn() {
        auto wake = [](void* c) {
            auto* board = static_cast<WaveshareEsp32s3ePaper3inch97*>(c);
            if (board->power_save_timer_)
                board->power_save_timer_->WakeUp();
        };
        dolphink::tilt::StartPageTurnTilt(i2c_bus_, display_, wake, this);
    }

    void InitializeAxp2101() {
        ESP_LOGI(TAG, "Init AXP2101");
        pmic_ = new Pmic(i2c_bus_, 0x34);
    }

    // ---- 语音 MCP 工具（self.app.open / self.book.open）----
    // 回调经 McpServer 的 Application::Schedule 包装在主任务执行，可直接调用
    // 板级/显示层函数（同拨轮 Schedule lambda 的上下文）。前置检查与拨轮启动
    // 路径保持一致（联网应用先 NetworkReady，启动函数内部自理挂卡/绑定态）。

    // ASCII 大小写不敏感（UTF-8 中文按字节原样比较，不引入新依赖）
    static std::string ToLowerAscii(std::string s) {
        for (auto& c : s) {
            c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        }
        return s;
    }

    // 语音打开应用：仅主页（应用选择器显示中）响应
    ReturnValue HandleAppOpenTool(const std::string& name) {
        if (display_ == nullptr || !display_->IsAppSelectorMode()) {
            return std::string("当前不在主页，无法打开应用");
        }
        if (name == "weread" || name == "fanqie") {
#if CONFIG_WEREAD_ENABLE
            if (!dolphink::NetworkReady()) {
                if (name == "weread") {
                    return std::string("设备未联网，无法打开微信读书");
                }
                return std::string("设备未联网，无法打开番茄小说");
            }
            if (name == "weread") {
                StartWeReadApp();
                return std::string("已打开微信读书");
            }
            StartFanqieApp();
            return std::string("已打开番茄小说");
#else
            return std::string("设备未启用三方阅读");
#endif
        } else if (name == "transcription") {
            if (!dolphink::NetworkReady()) {
                return std::string("设备未联网，无法打开AI录音转写");
            }
            if (dolphink::LoadBoundFlag()) {
                StartTranscription();
            } else {
                StartTranscriptionBindWait();
            }
            return std::string("已打开AI录音转写");
        } else if (name == "ebook") {
            display_->OpenReadApp();  // 绑定检查在内部（书架/绑定页分流）
            return std::string("已打开电子书书架");
        } else if (name == "todo") {
            EnterTodoPage();
            return std::string("已打开待办");
        } else if (name == "screensaver") {
            display_->ShowScreensaverPage();
            return std::string("已进入屏保");
        }
        return std::string("不支持的应用：" + name);
    }

    // 语音打开书（三源跨书架匹配）。候选源：
    // - 微信读书：WeReadStore 本地 shelf.bin 只读扫描（应用未运行，无并发写者）
    // - 番茄小说：LoadCachedFanqieBooks（本地已落盘书，可离线直开）
    // - 电子书：dolphink 云端书（进应用时由 RefreshLocalShelf 重建内存书架；
    //   主页语音调用前先主动重建一次，重启后内存快照为空也可用）
    // 两级匹配：先精确（书名相等，ASCII 不区分大小写）后子串互含；同级命中
    // 唯一直接开书，跨源/多本命中列候选（文案按源前缀分组）。
    ReturnValue HandleBookOpenTool(const std::string& title_query) {
        if (display_ == nullptr || !display_->IsAppSelectorMode()) {
            return std::string("当前不在主页，无法打开书籍");
        }
        // 三个源都依赖 TF 卡（云端书文件/shelf.bin/番茄目录），先幂等挂卡
        display_->MountSdCard();

        struct VoiceBook {
            const char* source;  // 候选文案源标签（决定分组顺序）
            std::string title;
            long id = 0;          // 电子书：dolphink 书 id；番茄：books_id
            std::string file;     // 电子书：云端书文件名
            std::string book_id;  // 微信读书：shelf.bin bookId
            bool ready = false;   // 电子书：已下载完成；微信读书：整书已缓存
        };
        // 收集顺序即候选文案源顺序（微信读书 → 番茄 → 电子书）
        std::vector<VoiceBook> books;
#if CONFIG_WEREAD_ENABLE
        {
            HalFile shelf_file;
            uint32_t shelf_rows = 0;
            if (WeReadStore::openShelf(shelf_file, shelf_rows)) {
                for (uint32_t row = 0; row < shelf_rows; ++row) {
                    WeReadStore::ShelfRecord rec;
                    if (!WeReadStore::readShelfRecord(shelf_file, row, rec) ||
                        rec.bookId[0] == '\0') {
                        continue;
                    }
                    VoiceBook book;
                    book.source = "微信读书";
                    book.title = rec.title;
                    book.book_id = rec.bookId;
                    book.ready = WeReadStore::bookCached(rec);
                    books.push_back(std::move(book));
                }
            }
        }
        for (const auto& entry : LoadCachedFanqieBooks()) {
            VoiceBook book;
            book.source = "番茄小说";
            book.title = entry.title;
            book.id = atol(entry.book_id.c_str());
            book.ready = true;  // 仅收录已落盘书（OpenFanqieBook 快路径可直开）
            books.push_back(std::move(book));
        }
#endif
        dolphink::RefreshLocalShelf();
        for (const auto& item : dolphink::SnapshotShelf()) {
            VoiceBook book;
            book.source = "电子书";
            book.title = item.title;
            book.id = item.id;
            book.file = item.file;
            book.ready = item.state == dolphink::BookState::kReady;
            books.push_back(std::move(book));
        }

        if (books.empty()) {
            return std::string("书架为空或尚未同步，请先同步书架");
        }

        const std::string query = ToLowerAscii(title_query);
        // 两级匹配：exact 仅书名相等；非 exact 子串互含（兼容一期语义）
        auto match = [&query](const VoiceBook& book, bool exact) {
            const std::string title = ToLowerAscii(book.title);
            return exact ? title == query
                         : (title.find(query) != std::string::npos ||
                            query.find(title) != std::string::npos);
        };
        std::vector<const VoiceBook*> hits;
        for (bool exact : {true, false}) {
            hits.clear();
            for (const auto& book : books) {
                if (match(book, exact)) {
                    hits.push_back(&book);
                }
            }
            if (!hits.empty()) {
                break;  // 精确层命中则不退化到子串层
            }
        }
        if (hits.empty()) {
            return std::string("书架中没有找到《" + title_query + "》相关的书");
        }
        if (hits.size() > 1) {
            // 候选文案按源分组："微信读书《X》《Y》、番茄小说《Z》"
            std::string names;
            const char* last_source = nullptr;
            int shown = 0;
            for (const auto* hit : hits) {
                if (shown >= 3) {
                    break;
                }
                if (last_source == nullptr || strcmp(last_source, hit->source) != 0) {
                    if (shown > 0) {
                        names += "、";
                    }
                    names += hit->source;
                    last_source = hit->source;
                }
                names += "《" + hit->title + "》";
                ++shown;
            }
            return std::string("找到了" + std::to_string(hits.size()) + "本书符合《" + title_query +
                               "》：" + names + "，请确认书名");
        }
        const VoiceBook& book = *hits.front();

#if CONFIG_WEREAD_ENABLE
        if (strcmp(book.source, "微信读书") == 0) {
            if (!book.ready && !dolphink::NetworkReady()) {
                return std::string("《" + book.title + "》尚未缓存且设备未联网，无法打开");
            }
            // 登记后启动/进入微信读书：书架就绪时按手动点击同款链路自动开书
            // （已缓存直接移交阅读器；未缓存联网下载完成后移交）
            weread::WeReadApp::GetInstance().RequestAutoOpenBook(book.book_id.c_str());
            StartWeReadApp();
            return book.ready ? std::string("已打开微信读书《" + book.title + "》")
                              : std::string("已找到微信读书《" + book.title +
                                            "》，正在下载整书，完成后自动打开");
        }
        if (strcmp(book.source, "番茄小说") == 0) {
            if (!dolphink::NetworkReady()) {
                return std::string("设备未联网，无法打开番茄小说");
            }
            dolphink::StartProgressFlush();  // 与进番茄应用同款脏进度补传（幂等）
            // 等价入口：无需先起番茄应用，持锁直调 OpenFanqieBook——已落盘走
            // 快路径，缺失时后台下载；退出阅读器回番茄书架（from_fanqie 路由）
            DisplayLockGuard lock(display_);
            display_->OpenFanqieBook(book.id, book.title);
            return std::string("已打开番茄小说《" + book.title + "》");
        }
#endif
        if (!book.ready) {
            return std::string("《" + book.title + "》尚未下载完成，请稍后再试");
        }
        // OpenBookFile 内部完成挂卡 + stat 校验（无卡/文件缺失返回 false）
        if (!display_->OpenBookFile(book.file, book.id)) {
            return std::string("《" + book.title + "》的文件读取失败，请检查TF卡");
        }
        return std::string("已打开《" + book.title + "》");
    }

    void InitializeTools() {
        auto& mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.disp.network", "重新配网", PropertyList(),
                           [this](const PropertyList&) -> ReturnValue {
                               EnterWifiConfigMode();
                               return true;
                           });
        mcp_server.AddTool(
            "self.app.open",
            "打开设备上的应用。name 可选值：weread(微信读书)、fanqie(番茄小说)、ebook(电子书书架)、"
            "transcription(AI录音转写)、todo(待办)、screensaver(屏保)",
            PropertyList({
                Property("name", kPropertyTypeString),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                return HandleAppOpenTool(properties["name"].value<std::string>());
            });
        mcp_server.AddTool(
            "self.book.open",
            "打开一本书。title 为书名或书名片段；匹配电子书书架、微信读书书架与番茄小说，"
            "未命中或多本命中时返回候选",
            PropertyList({
                Property("title", kPropertyTypeString),
            }),
            [this](const PropertyList& properties) -> ReturnValue {
                return HandleBookOpenTool(properties["title"].value<std::string>());
            });
    }

    void InitializeEpdDisplay() {
        custom_epd_spi_t epd_spi_data = {};
        epd_spi_data.cs = EPD_CS_PIN;
        epd_spi_data.dc = EPD_DC_PIN;
        epd_spi_data.rst = EPD_RST_PIN;
        epd_spi_data.busy = EPD_BUSY_PIN;
        epd_spi_data.mosi = EPD_MOSI_PIN;
        epd_spi_data.scl = EPD_SCK_PIN;
        epd_spi_data.spi_host = EPD_SPI_NUM;
        epd_spi_data.buffer_len = 48000;
        display_ = new CustomEpdDisplay(
            NULL, NULL, EXAMPLE_LCD_WIDTH, EXAMPLE_LCD_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y,
            DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY, epd_spi_data, standby_wake_);
        // 屏保模式三温湿度页：注入 SHTC3 阻塞测量回调（回调在主任务、持显示锁
        // 上下文执行，单次测量约 20ms，与 ES8311 共总线，读数失败返回 false）
        shtc3_ = new Shtc3(i2c_bus_);
        display_->SetScreensaverClimateReader(
            [](void* ctx, float* temperature_c, float* humidity_rh) -> bool {
                return static_cast<Shtc3*>(ctx)->Read(*temperature_c, *humidity_rh);
            },
            shtc3_);
        // 待办页拨轮按下完成待办：先离线入队（NVS 持久），联网后后台 PATCH 上报。
        // 回调在主任务上下文（TodoToggleDone 内触发）。
        display_->SetTodoCompleteCallback(
            [](void* ctx, long id) { dolphink::QueueTodoStatus(id, true); }, this);
        // AI 回复到达后挂起刷新，等 TTS 播放结束再拉云端待办：语音添加/删除的
        // 结果播完即反映到列表，且 HTTPS/TLS 握手不再与音频解码抢 CPU
        display_->SetTodoRefreshCallback(
            [](void* ctx) {
                static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx)->RequestTodoRefreshAfterPlayback();
            },
            this);
        // 阅读页倾斜翻页：进入阅读页（微信读书移交书/本地电子书正文页）按开关启动
        // QMI8658 倾斜检测，退出自动停止并关加速度计。回调在主任务、持显示锁触发
        // （启停均轻量）。开关经阅读页长按拨轮 3s 切换，NVS 持久。
        display_->SetReaderPageActiveCallback(
            [](void* ctx, bool active) {
                auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx);
                if (active) {
                    if (dolphink::tilt::IsTiltTurnEnabled())
                        self->StartTiltPageTurn();
                } else {
                    dolphink::tilt::StopPageTurnTilt();
                }
            },
            this);
        // 摇晃消除残影：开机常驻 QMI8658 检测任务（内部每秒保活加速度计），
        // 连续摇晃 3s（间隙容差 500ms）触发一次全刷。白名单限首页（2x2 宫格）、
        // 三方阅读选择页与微信读书 App 自有界面；正文阅读页不参与——晃动翻页
        // 手势本身就是连续摇晃，连摇 3s 会被误判触发全刷打断翻页（2.9.0 退化
        // 回退）。触发经 Schedule 投递主任务，执行时重判页面，屏保/待机等状态不刷
        dolphink::shake::StartShakeRefresh(
            i2c_bus_, display_,
            [](void* ctx) -> bool {
                auto* d = static_cast<CustomEpdDisplay*>(ctx);
                if (d == nullptr || d->IsScreensaverMode())
                    return false;
                // 正文阅读页（TXT/EPUB，含移交书）：晃动手势归倾斜翻页，
                // 不做 3s 摇晃全刷。须先于 weread 分支判定——移交阅读期间
                // App 隐藏待命（IsRunning 仍为 true），否则双通道放行
                if (d->IsReaderPageMode())
                    return false;
                if (d->IsAppSelectorMode() || d->IsReaderSelectorMode())
                    return true;
#if CONFIG_WEREAD_ENABLE
                // 微信读书 App 自有 UI（书架/详情/简介等）：运行中即允许；
                // 移交原生阅读器期间已由上面的 IsReaderPageMode 排除
                if (weread::WeReadApp::GetInstance().IsRunning())
                    return true;
#endif
                return false;
            },
            display_);
#if CONFIG_WEREAD_ENABLE
        // 阅读器退出（书来自微信读书移交）→ 先上传本地进度（静默，携带进度参数），
        // 完成/失败/无网络后经 ReadingSessionDone 回调 → StartWeReadApp 显示书架。
        // 回调在主任务上下文触发（BackToBookshelf 经 Schedule 执行）。
        display_->SetExitToWeReadCallback(
            [](void* ctx, const char* bookId, float fraction, uint32_t tocIndex) {
                auto* self = static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx);
                if (bookId != nullptr && bookId[0] != '\0') {
                    self->display_->ShowNotification("正在同步阅读进度…", 1500);
                    weread::WeReadApp::GetInstance().ExitReadingWithSync(bookId, fraction,
                                                                         tocIndex);
                    return;
                }
                self->StartWeReadApp();  // 进度不可得（非微信读书书等）：直接回书架
            },
            this);
        // 阅读器退出（书来自番茄移交）→ 重启番茄应用回到书架，
        // 书架列表由应用 Checking → OpenShelf 重新拉取刷新。回调在主任务上下文触发。
        display_->SetExitToFanqieCallback(
            [](void* ctx) { static_cast<WaveshareEsp32s3ePaper3inch97*>(ctx)->StartFanqieApp(); },
            this);
#endif
        // 首页信息区联网更新：后台等联网 → GET /dashboard（属地天气+农历+黄历）→
        // 主任务经 SetHomeInfo 刷新；原始数据同步缓存到屏保默认页；未绑定/无网络
        // 时保持默认占位文案。待机唤醒不起（联网校准由 StandbyCalibrate 亲自做，
        // 不让停泊任务被网络恢复事件唤醒后与它竞争渲染/HTTP）
        if (!standby_wake_) {
            dolphink::StartHomeDashboardUpdate([this](const std::string& weather_line,
                                                      const std::string& almanac_text,
                                                      const dolphink::DashboardInfo& dash) {
                if (display_ == nullptr)
                    return;
                // 同步落 NVS 缓存：deep sleep 待机快速唤醒跨重启读取（§3.3），
                // 屏保模式二的天气/农历不因重启变占位文案
                dolphink::SaveDashboardCache(dash);
                CustomEpdDisplay::HomeInfo info{
                    weather_line.empty() ? nullptr : weather_line.c_str(),
                    almanac_text.empty() ? nullptr : almanac_text.c_str()};
                display_->SetHomeInfo(info);
                display_->SetScreensaverDashboard(dash);
            });
            // 设备配置云同步：开机联网后双向同步音量与晃动翻页开关（云端/本机双向，
            // 冲突由服务端按版本裁决），差异项落 NVS
            dolphink::StartDeviceConfigSync();
            // 自定义字体检查/下载：服务端有更新则下载到 TF 卡，等空闲安全窗口重启生效；
            // 进度/结果文本同 OTA 路径写入状态栏（SetChatMessage("system") → 状态栏 label）
            custom_font::StartFontUpdateCheck([this](const std::string& status) {
                if (display_ != nullptr)
                    display_->SetChatMessage("system", status.c_str());
            });
            // 首页 emoji 贴纸同步（协议见 docs/首页emoji贴纸下发协议.md）：后台
            // check/增量下载到 TF 卡，落盘新贴纸后经 Schedule 在主任务回调 →
            // 显示层按当前阶段重解析中心图。无 TF 卡/服务端未上线全静默，
            // 语音对话功能本身不受影响
            emoji_sync::StartEmojiSync([this]() {
                if (display_ != nullptr)
                    display_->NotifyEmojiSyncUpdated();
            });
        }
    }

public:
    WaveshareEsp32s3ePaper3inch97()
        : boot_button_(BOOT_BUTTON_GPIO, false, 800, 400),
          pwr_button_(VBAT_PWR_GPIO, 1),
          toggle_up_(TOGGLE_UP_GPIO, false, 600),
          toggle_down_(TOGGLE_DOWN_GPIO, false, 600),
          toggle_press_(TOGGLE_PRESS_GPIO) {
        // [诊断 Bug 1] 开机即打印 reset_reason 和 deep sleep 唤醒源
        ESP_LOGI(TAG, "Boot: reset_reason=%d, wakeup_cause=%d", (int)esp_reset_reason(),
                 (int)esp_sleep_get_wakeup_cause());
        // deep sleep 待机快速唤醒（§3.3）：只保留 I2C/PMIC/显示/温湿度最小链路，
        // 跳过省电定时器、配网超时、按钮路由、MCP 工具与各联网后台任务——快速
        // 路径在 app_main 早期经 HandleStandbyWake 渲染入睡/低电关机，不让任何
        // 组件被网络恢复事件唤醒后触碰音频/TF 卡/应用层
        standby_wake_ = board_standby::IsStandbyWake();
        ESP_LOGI(TAG, "Boot: IsStandbyWake=%d", standby_wake_ ? 1 : 0);
        InitializeI2c();
        InitializeAxp2101();
        InitializeEpdDisplay();
        if (!standby_wake_) {
            InitializePowerSaveTimer();
            InitializeWifiConfigTimeout();
            InitializeButtons();
            InitializeToggleSwitch();
            InitializeTools();
        }
    }

    virtual AudioCodec* GetAudioCodec() override {
        static Es8311AudioCodec audio_codec(
            i2c_bus_, I2C_NUM_0, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR);
        return &audio_codec;
    }

    virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        static bool last_discharging = false;
        charging = pmic_->IsCharging();
        discharging = pmic_->IsDischarging();
        if (discharging != last_discharging) {
            // 待机唤醒不初始化省电定时器（§3.3），此时仅读电量
            if (power_save_timer_ != nullptr)
                power_save_timer_->SetEnabled(discharging);
            last_discharging = discharging;
        }

        level = pmic_->GetBatteryLevel();
        return true;
    }

    // 进入 deep sleep 待机循环（§3.3）：屏保模式二/三空闲超时不再 PMIC 断电。
    // 把当前屏保帧全刷重建基帧（兼防残影），记录 RTC 状态，配置 60s timer +
    // BOOT 键低电平唤醒后入睡。快速唤醒从 HandleStandbyWake（app_main 早期）进入。
    // 阻塞等待全刷上屏（约 3-4s，esp_timer 任务上下文可接受，同 OFF 流程）
    void EnterStandby() {
        // [诊断 Bug 1] 入睡前置位：确认唤醒前 GPIO 电平与上次重启原因
        int boot_gpio = gpio_get_level((gpio_num_t)BOOT_BUTTON_GPIO);
        int pwr_gpio = gpio_get_level((gpio_num_t)VBAT_PWR_GPIO);
        ESP_LOGI(TAG, "EnterStandby pre-sleep GPIO: BOOT(GPIO0)=%d, PWR(GPIO1)=%d, reset_reason=%d",
                 boot_gpio, pwr_gpio, (int)esp_reset_reason());

        auto& st = board_standby::rtc;
        st.magic = board_standby::kMagic;
        st.mode = dolphink::GetScreensaverMode();
        st.wake_count = 0;
        // 上次校准时刻：当前联网视为已校准（dashboard 刚拉过），否则待校准，
        // 首次唤醒即尝试联网
        st.last_calib = dolphink::NetworkReady() ? time(nullptr) : 0;
        // 停省电定时器：待机期不关机，防止入睡流程中再次触发关机回调
        if (power_save_timer_ != nullptr)
            power_save_timer_->SetEnabled(false);
        ESP_LOGI(TAG, "Enter standby (mode %d), calib age %llds", st.mode,
                 (long long)(st.last_calib == 0 ? -1 : time(nullptr) - st.last_calib));
        // 当前帧全刷重建基帧（重绘 + 全刷波形，兼防残影），等上屏后入睡。
        // 先武装 flush 完成信号：本流程此前的渲染均为普通局刷，无信号可等
        display_->ArmPowerOffFlushNotify();
        display_->RequestFullFlushNext();
        display_->ShowScreensaverPage();
        display_->WaitPowerOffFlushed(15000);
        esp_sleep_enable_timer_wakeup(60ULL * 1000000ULL);
        // BOOT ext1 ANY_LOW + PWR ext0 高电平（按键唤醒即退出待机回首页，见下）
        ConfigureStandbyWakeup();
        // [诊断 Bug 1] 配置 EXT1 唤醒后、进入 deep sleep 前，再确认一次 GPIO 电平
        boot_gpio = gpio_get_level((gpio_num_t)BOOT_BUTTON_GPIO);
        pwr_gpio = gpio_get_level((gpio_num_t)VBAT_PWR_GPIO);
        ESP_LOGI(TAG,
                 "EnterStandby post-configure GPIO: BOOT(GPIO0)=%d, PWR(GPIO1)=%d → deep sleep",
                 boot_gpio, pwr_gpio);
        esp_deep_sleep_start();  // 不返回
    }

    // deep sleep 待机快速唤醒（§3.3，app_main 在应用启动前调用，主任务上下文）：
    // 内置资产字体渲染当前模式页（跳过音频/网络/TF 卡/自定义字体，不调
    // OnAssetsApplied——那会触发 TF 卡自定义字体后台加载），局刷上屏后重新入睡；
    // 距上次校准 ≥1h 先联网校准（SNTP+dashboard，成功后全刷防残影）；电量 <10%
    // 且未充电：刷"电量不足"页后清待机标记关机。本函数不返回
    bool HandleStandbyWake() override {
        if (!standby_wake_)
            return false;
        auto& st = board_standby::rtc;
        ESP_LOGI(TAG, "Standby wake #%u (mode %d)", (unsigned)st.wake_count, st.mode);
        // 内置资产字体/主题（flash 分区），屏保页建容器时才有主题字体可用
        Assets::GetInstance().Apply();
        // 低电量保护（§3.3）：未充电且 <10% → 电量不足页 → 清标记正常关机
        int level = 0;
        bool charging = false, discharging = false;
        GetBatteryLevel(level, charging, discharging);
        if (!charging && level < 10) {
            ESP_LOGW(TAG, "Battery %d%%, exiting standby for power off", level);
            board_standby::rtc.magic = 0;
            display_->ShowStandbyLowBatteryPage();
            display_->WaitPowerOffFlushed(10000);
            pmic_->PowerOff();  // 待机期未挂 TF 卡，无需 PowerOffClean
            while (true) {
                vTaskDelay(portMAX_DELAY);  // 断电完成前挂起
            }
        }
        // 渲染当前模式页：模式二注入 NVS 缓存 dashboard（天气/农历跨重启不丢），
        // 模式三走 SHTC3 实测（InitializeEpdDisplay 已接线）；局刷上屏
        if (st.mode == 2) {
            dolphink::DashboardInfo info;
            if (dolphink::LoadDashboardCache(info)) {
                display_->SetScreensaverDashboard(info);
            }
        }
        display_->ArmPowerOffFlushNotify();
        display_->ShowScreensaverPage();
        display_->WaitPowerOffFlushed(10000);
        // 每小时联网校准：SNTP 校时 + GET /dashboard（天气/湿度/农历），重绘全刷
        time_t now = time(nullptr);
        if (st.last_calib == 0 || now - st.last_calib >= 3600) {
            StandbyCalibrate();
            st.last_calib = time(nullptr);  // 无论成败，一小时后再试（防离线期反复重试）
        }
        st.wake_count++;
        esp_sleep_enable_timer_wakeup(60ULL * 1000000ULL);
        ConfigureStandbyWakeup();
        esp_deep_sleep_start();  // 不返回
        return true;
    }

    // 待机唤醒的按键唤醒配置（EXT0 与 EXT1 可共存，S3 支持两种触发并行）：
    // - BOOT 键（GPIO0，低有效，板级外部上拉保证正常态为高）→ ext1 ANY_LOW
    // - PWR 键（GPIO1，高有效，常态低电平）→ ext0 高电平触发。ext1 只能整组
    //   统一极性，与 BOOT 的 ANY_LOW 冲突（之前把 GPIO1 塞进 ANY_LOW 导致
    //   一入睡立即假唤醒必现重启），故 PWR 单独走 ext0。
    //   睡眠期用 RTC 域下拉保持 GPIO1 低电平——Button 驱动配的数字域下拉
    //   在 deep sleep 不保留，悬空漂高会误触发 ext0。
    void ConfigureStandbyWakeup() {
        esp_sleep_enable_ext1_wakeup_io(1ULL << BOOT_BUTTON_GPIO, ESP_EXT1_WAKEUP_ANY_LOW);
        rtc_gpio_pullup_en((gpio_num_t)BOOT_BUTTON_GPIO);
        rtc_gpio_pulldown_dis((gpio_num_t)BOOT_BUTTON_GPIO);
        esp_sleep_enable_ext0_wakeup((gpio_num_t)VBAT_PWR_GPIO, 1);
        rtc_gpio_pulldown_en((gpio_num_t)VBAT_PWR_GPIO);
        rtc_gpio_pullup_dis((gpio_num_t)VBAT_PWR_GPIO);
    }

    // 待机唤醒的整点联网校准（§3.3）：独立连接（不经 StartNetwork——那会接 UI
    // 回调/配网降级，待机路径没有应用层消费那些事件）。无保存凭据/连不上则跳过，
    // 照常入睡。全程阻塞主任务（待机路径无其他工作，可接受）
    void StandbyCalibrate() {
        auto& wifi = WifiManager::GetInstance();
        if (!wifi.IsInitialized()) {
            WifiManagerConfig config;
            config.ssid_prefix = "Xiaozhi";
            wifi.Initialize(config);
        }
        if (SsidManager::GetInstance().GetSsidList().empty()) {
            ESP_LOGI(TAG, "Standby calib: no saved wifi, skip");
            return;
        }
        wifi.StartStation();
        bool ready = false;
        for (int i = 0; i < 40 && !ready; ++i) {  // ≤20s
            vTaskDelay(pdMS_TO_TICKS(500));
            ready = dolphink::NetworkReady();
        }
        if (!ready) {
            ESP_LOGW(TAG, "Standby calib: wifi not ready, skip");
            return;
        }
        // SNTP 校时。固件全局约定系统时钟存"北京墙钟"（ota.cc serverTime+offset
        // 同款，localtime_r 直读北京时间）；SNTP 返回真 UTC，+8h 落回系统时钟
        esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
        esp_err_t sntp_err = esp_netif_sntp_init(&sntp_cfg);
        if (sntp_err == ESP_OK || sntp_err == ESP_ERR_INVALID_STATE) {
            esp_netif_sntp_start();
            esp_netif_sntp_sync_wait(pdMS_TO_TICKS(8000));  // 超时即放弃校时
            esp_netif_sntp_deinit();
        }
        time_t utc = time(nullptr);
        if (utc > 1580515200) {  // 2020-02-01 前视为未校准，不落钟
            struct timeval tv;
            tv.tv_sec = utc + 8 * 3600;
            tv.tv_usec = 0;
            settimeofday(&tv, nullptr);
        }
        // 刷新天气/农历缓存并重绘当前页（数据有变则全刷防残影，无变则局刷）
        dolphink::DashboardInfo info;
        if (dolphink::FetchDashboard(info) == dolphink::HttpResult::Ok) {
            dolphink::SaveDashboardCache(info);
            display_->SetScreensaverDashboard(info);
        }
        display_->RequestFullFlushNext();
        display_->ShowScreensaverPage();
        display_->WaitPowerOffFlushed(15000);
    }

    virtual Display* GetDisplay() override { return display_; }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level != PowerSaveLevel::LOW_POWER) {
            power_save_timer_->WakeUp();
        }
        WifiBoard::SetPowerSaveLevel(level);
    }

    // 进入配网模式：公共逻辑（热点/提示音/状态切换）之上叠加引导页与超时关机定时器。
    // 首次开机无 SSID 与组合键两条路径都经由 StartWifiConfigMode 进入，统一覆盖。
    // 引导页与语音播报延迟到 Assets::Apply 之后（ShowWifiConfigUi/OnAssetsApplied），期间保持开机
    // logo。
    void StartWifiConfigMode() override {
        WifiBoard::StartWifiConfigMode();
        // 进入配网超时未完成 → 自动关机（防忘关耗电）；时长与日常空闲关机共用云端配置
        esp_timer_stop(wifi_config_shutdown_timer_);
        esp_timer_start_once(wifi_config_shutdown_timer_,
                             (uint64_t)dolphink::GetShutdownSec() * 1000000ULL);
    }

    // 配网引导页 + 语音播报（可能由 StartWifiConfigMode 或 OnAssetsApplied 触发）
    void ShowWifiConfigUi() override {
        if (assets_applied_) {
            // 可能从非主任务调用，经 Schedule 到主任务再操作 LVGL
            Application::GetInstance().Schedule([this]() { ShowWifiConfigPageWithSound(); });
        } else {
            wifi_config_ui_pending_ = true;
        }
    }

    // 开机 Assets::Apply() 完成回调（主任务，早于 HideBootLogo）：同步显示挂起的配网页，
    // 页面渲染在开机 logo 之下，logo 揭开即直接露出引导页，不闪首页
    void OnAssetsApplied() override {
        assets_applied_ = true;
        // 自定义字体后台加载（NVS gate：未启用零开销）：TF 读卡耗时数秒，放后台任务
        // 避免阻塞主任务/开机画面；应用时加字体覆盖锁，激活流程 Assets::Apply 重载
        // 内置资产字体不会把自定义字体冲掉。失败静默回退内置字体
        custom_font::StartFontLoad();
        if (wifi_config_ui_pending_) {
            ShowWifiConfigPageWithSound();
            dolphink::ClearSsResumeCtx();  // 配网启动：过期上下文不恢复
            return;
        }
        // 自动关机前页面恢复（§恢复）：OnShutdownRequest 切屏保前经 dolphink NVS
        // 记录的上下文在此一次性消费。本回调内 logo 尚未揭开，恢复动作经 Schedule
        // 排到 logo 揭开之后——先见首页，随后挂载 TF 卡再跳转
        Application::GetInstance().Schedule([this]() { ResumeFromScreensaverCtx(); });
    }

    // 自动关机/待机唤醒后的页面回跳（主任务，logo 揭开后执行）：读出并清除屏保前
    // 页面上下文，按记录恢复。一次性消费：无论恢复成败不留过期记录
    void ResumeFromScreensaverCtx() {
        dolphink::SsResumePage page;
        long long book_id = 0;
        std::string path;
        if (!dolphink::LoadSsResumeCtx(page, book_id, path))
            return;
        dolphink::ClearSsResumeCtx();
        ESP_LOGI(TAG, "Resume pre-screensaver page: %d id=%lld path=%s", (int)page, book_id,
                 path.c_str());
        switch (page) {
            case dolphink::SsResumePage::Book: {
                // 番茄书按路径前缀识别退出路由（回番茄书架），云端书回系统书架；
                // 进度由水位链路恢复。开书链路对文件做落盘 stat，开机时 TF 卡尚未
                // 挂载会误报"书籍缺失"——入口内先确保挂载
                bool from_fanqie = path.rfind(dolphink::kFanqieDir, 0) == 0;
                if (!display_->ResumeOpenBookFullPath(path, (long)book_id, from_fanqie)) {
                    display_->ShowNotification("TF 卡未就绪，未能恢复上次阅读", 2000);
                }
                break;
            }
            case dolphink::SsResumePage::Epub:
                // OpenEpubFile 自带挂载；from_we_read=false：微信读书应用此时未运行，
                // 退出路由走系统书架；阅读位置由 OpenEpubBook 的 NVS 章/页恢复
                display_->OpenEpubFile(path, false);
                break;
            case dolphink::SsResumePage::FanqieShelf:
                StartFanqieApp();  // 登录态/书架缓存由番茄应用自恢复
                break;
            default:
                break;
        }
    }

    // 主任务调用
    void ShowWifiConfigPageWithSound() {
        wifi_config_ui_pending_ = false;
        auto& wifi = WifiManager::GetInstance();
        display_->ShowWifiConfigPage(wifi.GetApSsid(), wifi.GetApWebUrl());
        Application::GetInstance().PlaySound(Lang::Sounds::OGG_WIFICONFIG);
    }

    void OnNetworkEvent(NetworkEvent event, const std::string& data) override {
        WifiBoard::OnNetworkEvent(event, data);
        // 配网成功（收到凭据退出配网）：停超时关机，关引导页返回首页
        if (event == NetworkEvent::WifiConfigModeExit) {
            esp_timer_stop(wifi_config_shutdown_timer_);
            // 开机进配网时 dashboard 任务等联网超时已放弃：配网成功后补拉
            // 首页城市/天气/农历/黄历（此前任务已放弃或仍在等待时为 no-op）
            dolphink::RetryHomeDashboardUpdate();
            Application::GetInstance().Schedule([this]() {
                display_->HideSelfTestPage();  // 自检结果页一并关闭（若在显示）
                display_->HideWifiConfigPage();
            });
        }
        // 网络恢复：flush 离线待办状态上报队列（队列空/已在同步时为 no-op）
        if (event == NetworkEvent::Connected) {
            dolphink::StartTodoStatusSync();
            dolphink::reading_session::Flush();  // 上报时机之一：网络恢复（§3.4）
        }
    }
};

DECLARE_BOARD(WaveshareEsp32s3ePaper3inch97);