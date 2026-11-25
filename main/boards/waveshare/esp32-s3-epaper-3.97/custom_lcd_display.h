#ifndef __CUSTOM_LCD_DISPLAY_H__
#define __CUSTOM_LCD_DISPLAY_H__

#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <sd_protocol_types.h>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "dolphink_sync.h"
#include "lcd_display.h"
#include "lvgl_display/lvgl_image.h"

class EpubLiteReader;  // weread/reader/epub_lite.h（全局命名空间，与 ZipFile 一致）
class LvglFont;        // display/lvgl_display/lvgl_font.h（正文槽位仅持 shared_ptr）
namespace weread {
class QrImage;  // weread/ui/weread_qr.h
}

/* Display color */
typedef enum {
    DRIVER_COLOR_WHITE = 0xff,
    DRIVER_COLOR_BLACK = 0x00,
    FONT_BACKGROUND = DRIVER_COLOR_WHITE,
} COLOR_IMAGE;

typedef struct {
    uint8_t cs;
    uint8_t dc;
    uint8_t rst;
    uint8_t busy;
    uint8_t mosi;
    uint8_t scl;
    int spi_host;
    int buffer_len;
} custom_epd_spi_t;

class CustomEpdDisplay : public LcdDisplay {
public:
    CustomEpdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                     int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                     bool swap_xy, custom_epd_spi_t _epd_spi_data, bool standby_resume = false);
    ~CustomEpdDisplay();

    void EPD_Init();    /* 墨水屏初始化 */
    void EPD_Clear();   /* 清空屏幕 */
    void EPD_Display(); /* 刷buffer到墨水屏 */
    void EPD_Sleep();

    /*快速刷新*/
    void EPD_DisplayPartBaseImage();
    void EPD_Init_Partial();
    void EPD_DisplayPart();
    void EPD_DrawColorPixel(uint16_t x, uint16_t y, uint8_t color);

    // 四阶灰度（仅屏保 BMP 图片路径）：微雪官方 4GRAY 方案，OTP 波形
    // （0x1A=0x5A 选波形 + 0x22=0xD7 触发），双 RAM 平面组合 2bpp 灰度，
    // 全刷约 3 秒，不支持局刷。UI 其余部分保持 1bpp 黑白局刷。
    void EPD_Init_4Gray();
    void EPD_Display4Gray();  // 发送 plane24_/plane26_ 并触发全刷
    // 退出 4 灰后恢复黑白局刷模式（SWRESET；base 重建由下次 flush 全刷完成）
    void EPD_RestoreBW();                                // 退出 4 灰后恢复黑白局刷模式
    void RenderScreensaverImage4Gray();                  // L8 解码缓存 -> 双平面量化 -> 4 灰全刷
    bool BuildScreensaverGrayPlanes(const uint8_t* l8);  // 任意 480x800 L8 → 双平面

    // Display 接口：置位后下一段 flush 改走全刷（EPD_DisplayPartBaseImage，
    // 以当前帧重建 base 并清残影），由 flush_cb 一次性消费
    void RequestFullRefresh() override { shelf_full_refresh_pending_ = true; }
    // 强制下一段 flush 走全刷：主动失效整屏立即产生一次 flush（区别于
    // RequestFullRefresh 仅置位等待自然重绘），以当前帧重建 base 清残影。
    // 摇晃消除残影等主动触发用；须在主任务调用（持显示锁内部完成）
    void ForceFullRefresh();

    // 应用选择器模式：开机默认显示 2x2 应用网格
    void ShowAppSelector();
    void HideAppSelector();
    void SelectNextApp();  // 顺时针选择下一个
    void SelectPrevApp();  // 逆时针选择上一个
    int GetSelectedApp() const { return selected_app_; }
    bool IsAppSelectorMode() const { return app_selector_mode_; }

    // 三方阅读选择页：主宫格"三方阅读"进入后的二级页，左右两个应用
    // （微信读书 / 番茄小说）。拨轮上=选左、下=选右，按下进入对应应用，
    // BOOT 单击返回主宫格。
    void ShowReaderSelector();
    void ReaderNavUp();    // 上拨：选左侧应用（微信读书）
    void ReaderNavDown();  // 下拨：选右侧应用（番茄小说）
    int GetReaderSelected() const { return reader_selected_; }
    bool IsReaderSelectorMode() const { return reader_selector_mode_; }

    // 主页信息区（日期/星期/城市天气/黄历）：
    // 日期+星期由内部时钟每分钟自动刷新；城市天气/黄历由板级联网拉取
    // dolphink dashboard 接口后经本接口下发（离线保持占位文案），显示层零改动。
    struct HomeInfo {
        const char* weather_text;  // 如 "杭州市 · 晴 25°C"（nullptr 则保持不变）
        const char*
            almanac_text;  // 如 "农历八月廿八 · 丙午年\n宜：祭祀 ｜ 忌：无"（nullptr 则保持不变）
    };
    void SetHomeInfo(const HomeInfo& info);

    // 待办事项页：与主页通过 BOOT 双击互切（板级路由）。进入即云端同步未完成待办
    // （GET /todos，板级触发，含本地缓存离线展示）并激活对话：按住 BOOT 说话经
    // 语音 MCP 管理待办。拨轮上下选择、按下标记完成（离线先入队，联网后上报）。
    bool IsTodoMode() const { return todo_mode_; }
    void ShowTodoPage();             // 从主页进入待办页（非主页模式时无动作），先显示“正在同步…”
    void HideTodoPage();             // 返回主页（已在主页时无动作）
    void TodoNavUp();                // 选中上移
    void TodoNavDown();              // 选中下移
    void TodoToggleDone();           // 按下：完成当前选中项（移除 + 触发完成回调）
    void TodoSetListening(bool on);  // 按住 BOOT：底行显示“正在聆听”提示/恢复默认
    // 云端同步结果注入（主任务调用）：渲染未完成待办（最多 6 行）；offline=true 时
    // 标题/底行显示离线态。SetTodoFetchFailed(offline) 处理同步失败：真离线转离线态
    // （保留缓存列表），联网下失败仅显示“同步失败”占位（有缓存则保留列表）
    void SetTodoList(const std::vector<dolphink::TodoEntry>& items, int done_today, bool offline);
    void SetTodoFetchFailed(bool network_error);
    void SetTodoUnauthorized();  // 401：清列表显示“设备未绑定，请在网页端绑定”
    // 待办完成回调（主任务上下文，勾选移除后触发）：板级入队并上报状态
    void SetTodoCompleteCallback(void (*callback)(void* arg, long id), void* arg) {
        todo_done_cb_ = callback;
        todo_done_cb_ctx_ = arg;
    }
    // AI 开始回复（assistant 消息到达）时触发（主任务上下文）：板级重拉云端待办，
    // 让语音添加/删除的结果立即反映到列表
    void SetTodoRefreshCallback(void (*callback)(void* arg), void* arg) {
        todo_refresh_cb_ = callback;
        todo_refresh_ctx_ = arg;
    }

    // 阅读模式：由拨动开关导航
    void OpenReadApp();         // 进入阅读应用（从应用选择器）：绑定检查→书架/绑定页
    void ReadingNavDown();      // 下拨：书架下移/阅读器下一页/绑定页重查
    void ReadingNavUp();        // 上拨：书架上移/阅读器上一页
    void ReadingPress();        // 按下：打开文件/绑定页立即重查
    void ReadingDoubleClick();  // 双击：返回上一级

    bool IsReadingMode() const { return reading_mode_ != kReadingNone; }
    bool IsBookshelfMode() const { return reading_mode_ == kReadingBookshelf; }
    bool IsReaderMode() const { return reading_mode_ == kReadingReader; }
    bool IsBindMode() const { return reading_mode_ == kReadingBind; }
    // 阅读页（正文翻页界面，微信读书移交书与本地电子书共用）：倾斜翻页激活判定
    bool IsReaderPageMode() const {
        return reading_mode_ == kReadingReader || reading_mode_ == kReadingEpub;
    }
    // 排版菜单（字号/行距面板）是否打开：打开期间挂起倾斜翻页（既有约定）
    bool IsReaderMenuActive() const { return reader_menu_active_; }
    // 字体管理任务回调（经 Application::Schedule 投递到主任务）：blob 释放前的
    // 零引用清扫（阅读字号局部样式移除 + 全屏 StripLocalFontRefs + 字形缓存清空，
    // 方案 §3.4）。release_ui=true 额外解除 UI 覆盖锁（显式回绑内置字体，返回值
    // 表示是否成功，false 时覆盖对象被兜底持有、调用方禁止释放）；false 时 30 号
    // UI 字体常驻不动（仅返回清扫是否完成，调用方不得据此释放 s_ui_font）
    bool DetachReaderFontsForSwap(bool release_ui);
    // 递归摘除活动屏幕对象树上「已解析字体 == font」的局部字体样式（回归主题
    // 继承）。释放曾作为主题/槽位字体的 cbin blob 前必须清扫：局部样式优先于
    // 主题，任何遗留指针都会在渲染周期悬空（Cache error / MMU fault）。
    // 需持锁调用
    void StripLocalFontRefs(lv_obj_t* obj, const lv_font_t* font);
    // 魔法书签：取当前页实际显示正文与折算进度（仅 kReadingReader 的云端书；
    // 微信读书/EPUB/未就绪返回 false）。需持显示锁调用。
    bool GetBookmarkContent(long* book_id, float* progress, std::string& content);

    // ---- 阅读页语音跳转（接口文档 §13 / 方案文档 §2/§6/§7）----
    // 仅云端 md 书正文页生效（EPUB/微信读书无 bookId，不响应）。
    // 当前阅读上下文快照（轮询任务每 1s 调用，内部持显示锁）：书籍后台加载中
    // 时 valid=true 但 total_pages=0（接口约定：服务端对页码意图回「稍后再试」，
    // chapter/plot 不受影响）；非正文页/非云端书/页表未就绪返回 valid=false
    struct VoiceJumpContext {
        bool valid = false;
        long book_id = 0;
        std::string updated_at;
        int total_pages = 0;
        int current_page = 0;  // 1 起的人类页码
    };
    VoiceJumpContext GetVoiceJumpContext();
    // 长按 PTT 前置判定（按键回调在 esp_timer 任务，无锁轻读——重活/加锁一律
    // 禁止，避免阻塞 esp_timer）：正文页 + 非加载中 + 排版菜单未打开
    bool IsVoiceJumpReady() const {
        return reading_mode_ == kReadingReader && !reader_loading_.load() && !reader_menu_active_;
    }
    // 执行跳转指令（主任务调用，板级经 Schedule 投递）：二次校验 bookId/
    // updatedAt（§6.4）→ offset/percent 换算页码 → 跳页刷屏 + 保存进度。
    // 校验失败/页表缺失返回 false（调用方提示），不做部分状态变更
    bool ExecuteVoiceJump(long book_id, const std::string& updated_at, const std::string& pos_type,
                          long pos_value, double percent, const std::string& snippet);
    // 阅读页顶部状态行：空串 = 恢复默认提示「按住BOOT对话」；非空 = 显示语音
    // 交互状态（聆听中…/思考中…/识别文字，识别文字经 SetChatMessage("user")
    // 自动路由）。仅云端书正文页渲染，其他页面忽略（空串仍复位激活标记）
    void SetReaderVoiceStatus(const std::string& status);

    // 通知提示：阅读页全屏容器盖住标准状态栏，阅读时改在页码行临时显示提示
    void ShowNotification(const char* notification, int duration_ms = 3000) override;
    void ShowNotification(const std::string& notification, int duration_ms = 3000) override;
    // 关机画面：置顶全屏容器 + 居中 OFF，任何页面（阅读/待办/书架等）上均可见。
    // 屏保/4 灰模式不适用（flush 避让 EPD），调用方需先判断。需持显示锁内部完成。
    void ShowPowerOffScreen();
    // 等待 OFF 画面刷上屏（渲染在 LVGL 任务异步完成后由 flush_cb 通知）。
    // 必须在 ShowPowerOffScreen 之后调用；超时返回 false，调用方可照常断电
    bool WaitPowerOffFlushed(uint32_t timeout_ms);
    // 武装一次“下一帧已上屏”通知：下一段 flush 完成时 Give，供 WaitPowerOffFlushed
    // 等待。轻量（建信号量 + 原子置位），可在按钮/esp_timer 等小栈任务先行武装，
    // 再经 Schedule 排入主任务做重渲染，避免“渲染前先等待”错过信号
    void ArmPowerOffFlushNotify();
    // 关机前切屏保（§3.1）：以当前云配置模式渲染屏保帧，替代 OFF 字样。已在屏保
    // 返回 false（调用方直接断电）。内部武装 flush 完成信号，供 WaitPowerOffFlushed
    // 等帧上屏后断电。实际刷屏由 LVGL 任务异步完成；模式一含 TF 卡挂载/图片解码
    // 等重活，必须在主任务调用（按钮/esp_timer 等小栈任务请经 Schedule）。
    // 关机路径为终帧一次成型：模式一先同步完成图片同步再直驱 4 灰（final_direct=
    // true，面板已是终帧，调用方跳过 WaitPowerOffFlushed 直接断电）；模式四先
    // 同步拉取阅读记录再渲染，避免后台回填的 Schedule 回调在主任务阻塞等待期间
    // 永远排队不上（旧数据定格/必等满超时）
    bool ShowScreensaverForPowerOff(bool* final_direct = nullptr);
    // 自动关机跳屏保前的页面快照（主任务调用，内部持锁）：阅读页按书类记录
    // （微信读书 EPUB / 本地文本书含番茄），供开机/退出待机后回跳；非阅读页返回
    // false，由调用方决定清旧记录或按应用态记录（番茄书架）
    bool SaveAutoShutdownResumeCtx();
    // deep sleep 待机（§3.3）：请求下一段 flush 改走全刷（EPD_DisplayPartBaseImage，
    // 同时重建 0x24/0x26 双平面基帧，兼防残影）；用于进入待机与整点校准后的重绘
    void RequestFullFlushNext();
    // 待机低电量页（§3.3）：全屏白底 + "电量不足，请充电后开机"，武装 flush 完成
    // 信号，调用方 WaitPowerOffFlushed 后断电。须在主任务调用
    void ShowStandbyLowBatteryPage();
    // 进入/退出阅读页时回调（主任务上下文，持显示锁触发；板级据此启停倾斜翻页）
    void SetReaderPageActiveCallback(void (*callback)(void* arg, bool active), void* arg) {
        reader_page_active_cb_ = callback;
        reader_page_active_ctx_ = arg;
    }

    // 绑定确认后退出绑定页（复位阅读模式，不回应用选择器，屏幕由调用方接管）
    void ExitBindScreen();
    // 进入绑定页模式（已在该页则仅更新状态行；AI录音/电子书共用）
    // require_sd：同步回调路径传 true（防御关机卸载 SD 后再操作容器）；
    // 主动进入（用户按键链路）保持缺省 false——绑定页不依赖 SD，无卡也允许进入激活
    void ShowBindScreen(bool networkOk, bool require_sd = false);

    // Wi-Fi 配网引导页：全屏覆盖，显示热点名与配置网址；进入配网模式时由板级调用，
    // 配网成功（ConfigModeExit）后调用 HideWifiConfigPage 返回首页
    bool IsWifiConfigPage() const { return wifi_config_container_ != nullptr; }
    void ShowWifiConfigPage(const std::string& ap_ssid, const std::string& web_url);
    void HideWifiConfigPage();

    // 硬件自检结果页：配网页之上全屏覆盖层（自检项逐行追加），
    // 单击 BOOT 由板级路由调用 HideSelfTestPage 返回配网页
    bool IsSelfTestMode() const { return selftest_container_ != nullptr; }
    void ShowSelfTestPage();
    void AppendSelfTestResult(const std::string& line);
    void HideSelfTestPage();

    // 开机 logo：显示 logo.bmp 2 秒，由 Application::Initialize 调度
    void ShowBootLogo() override;
    void HideBootLogo() override;

    // EPUB 阅读器：微信读书移交或外部直接打开（自动持锁 + 挂 SD）。
    // from_we_read=true 时退出阅读回到"上一级"会触发 exit-to-WeRead 回调
    // （携带 bookId 与本地进度，板级可先发起云端进度同步），而不是阅读器自身书架。
    void OpenEpubFile(const std::string& path, bool from_we_read = false);
    // 番茄小说移交阅读（FanqieApp"开始阅读"回调，见 docs/番茄小说接入方案设计-v2.md）：
    // 书未落盘时先展示下载占位页，后台 DownloadFanqieBook（登记 manifest，
    // source='fanqie'）完成后进入阅读器。需经 Application::Schedule 在主任务调用。
    void OpenFanqieBook(long books_id, const std::string& title);
    // 按路径打开本地文本书（云端书架/番茄共用链路，自动持锁 + 挂 SD；后台加载
    // 完成后经 FinishBookOpen 按水位偏移定位）。屏保恢复回跳也从这里进入
    void OpenBookFullPath(const std::string& full_path, long book_id, bool from_fanqie = false);
    // 屏保恢复回跳专用：开机时 TF 卡尚未挂载，直接 stat 会误报"书籍缺失"——
    // 先确保挂载（无卡/卡故障返回 false，调用方提示并留主页），再持锁开书
    bool ResumeOpenBookFullPath(const std::string& full_path, long book_id, bool from_fanqie);
    // 语音开书（MCP self.book.open）：按书架文件名打开云端书（主任务调用）。
    // 内部完成挂卡 + 文件存在校验（stat，与 OpenBookFullPath 落盘二次确认同
    // 口径），无卡/文件缺失返回 false（调用方提示），存在则持锁走
    // OpenBookFullPath 打开链路（占位页 → 后台建页表 → FinishBookOpen）
    bool OpenBookFile(const std::string& file, long book_id);
    // 阅读器加载占位（内部持锁）。微信读书移交时在 LVGL 任务先原子切换到阅读容器
    // （隐藏聊天区/应用选择器并显示"正在加载书籍…"），再由主任务异步 OpenEpubFile，
    // 避免空窗帧露出主应用 AI 聊天界面。
    void ShowReaderLoadingOverlay(bool epub);  // epub=false：普通文本书占位（番茄移交）
    void SetExitToWeReadCallback(void (*callback)(void* arg, const char* bookId, float fraction,
                                                  uint32_t tocIndex),
                                 void* arg) {
        exit_to_we_read_cb_ = callback;
        exit_to_we_read_ctx_ = arg;
    }
    // 番茄书退出阅读器回调（BackToBookshelf 锁外触发，主任务上下文）：
    // 板级据此重启番茄应用回到书架（书架列表由应用重新拉取）
    void SetExitToFanqieCallback(void (*callback)(void* arg), void* arg) {
        exit_to_fanqie_cb_ = callback;
        exit_to_fanqie_ctx_ = arg;
    }

    // 微信读书进度同步面板：EPUB 阅读中按下触发（非微信读书产物时无动作）
    void OpenWereadProgressSync();
    // 当前 EPUB 若为微信读书产物：取 bookId + 本地进度（全书 fraction / toc 序号）。
    // 需持锁调用（阅读器状态读取）。非微信读书书返回 false。
    bool GetCurrentWereadProgress(char* bookId, size_t bookIdSize, float* fraction,
                                  uint32_t* tocIndex);
    // 应用云端进度：由 WeReadApp 回调，写回页码并刷新阅读页
    void ApplyWereadProgress(const char* bookId, uint32_t tocIndex, float chapterFraction);
    static void ApplyWereadProgressTrampoline(void* ctx, const char* bookId, uint32_t tocIndex,
                                              float chapterFraction);
    int FindEpubChapterForToc(uint32_t tocIndex) const;

    // AI录音转写显示模式：user 消息追加显示，满一页自动清空重开
    void SetTranscriptMode(bool enable);
    // AI录音转写记录浏览：转写页底部“转写记录”按钮（拨轮按下 = 点击）进入。
    // 覆盖层盖在转写页上（转写后台继续），列表/详情两级；输入由板级路由。
    bool IsRecordBrowseMode() const { return record_browse_mode_; }
    void ShowRecordListPage();  // 打开记录列表（仅转写模式有效）
    void HideRecordListPage();  // 关闭覆盖层回转写页
    void RecordNavUp();         // 列表：选中上移；详情：上翻一页
    void RecordNavDown();       // 列表：选中下移；详情：下翻一页
    void RecordPress();         // 列表：查看选中记录详情（详情中无动作）
    void RecordBack();          // BOOT 返回：详情→列表→关闭回转写页
    // 转写模式下状态栏 speaking 显示为「转写中」
    void SetStatus(const char* status) override;

    // SD 卡挂载（AI录音转写保存与阅读应用共用）
    bool MountSdCard();
    void UnmountSdCard();

    // 屏保页：主页双击 power 进入，再次双击返回主页。模式一（图片模式）为
    // 现状行为：TF 卡有缓存 BMP 显示图片（每次进入后台校验更新，有新图自动
    // 重绘），无缓存显示默认信息页（时间/日期/城市天气/农历/黄历 + "你怎么
    // 这么好看"）。模式二/三/四为信息页（云配置 screensaver_mode 冷生效），
    // 不加载 BMP、不做图片同步，进入即渲染对应模式页
    bool IsScreensaverMode() const { return screensaver_mode_; }
    void ShowScreensaverPage();  // 进入（主页时调用，持锁内部完成）
    void HideScreensaverPage();  // 返回主页
    // 模式三温湿度页：注入 SHTC3 阻塞测量回调（板级调用；回调在主任务、
    // 持显示锁上下文执行，单次测量约 20ms，失败返回 false）
    void SetScreensaverClimateReader(bool (*reader)(void* ctx, float* temperature_c,
                                                    float* humidity_rh),
                                     void* ctx) {
        screensaver_climate_reader_ = reader;
        screensaver_climate_ctx_ = ctx;
    }

    // 主页 dashboard 更新后同步缓存到屏保默认页（进入屏保立即可用，无需等当次拉取）
    void SetScreensaverDashboard(const dolphink::DashboardInfo& info);
    // 屏保模式四数据回填（主任务上下文；屏保显示中且为模式四时立即重绘）
    void SetScreensaverReadingStats(const dolphink::ReadingStats& stats);
    // 屏保页底部状态行（检查/下载进度/结果文本；须在主任务上下文调用）
    void ShowScreensaverStatus(const std::string& status);

    // 首页单击 power：状态栏显示固件版本号 + TF 存储用量 + 电量百分比（SD 未
    // 挂载时后台挂载后补显），3 秒后切换为当前时间显示
    void ShowHomeVersionThenTime();
    // 首页 TF 用量补显（后台挂载任务完成后回调）：仍处于版本号展示窗口时
    // 把状态栏文本更新为 "v版本号 x/x 电量%"，已切时间或已离开主页则忽略
    void ApplyHomeTfUsage(const std::string& tf);

    // 微信读书启动进度条：主页保留时在微信读书图标上方画一条横线，随书架准备进度从左到右填充。
    // 主宫格与三方阅读二级页（reader_boxes_[0]）两处生效，挂在当前可见选择页的图标上方。
    // percent<0 = 启动已接收（先给短线确认）；0-100 = 按比例填充；随 HideAppSelector 收起
    void ShowWeReadLaunchProgress(int percent);

    // 重写显示方法：竖屏 + 居中文字 + 无表情 + 节流刷新
    void SetupUI() override;
    void SetChatMessage(const char* role, const char* content) override;
    void SetEmotion(const char* emotion) override;
    void ClearChatMessages() override;
    void SetPreviewImage(std::unique_ptr<LvglImage> image) override;
    void SetTheme(Theme* theme) override;

    // ---- 首页中心 emoji 贴纸（协议见 docs/首页emoji贴纸下发协议.md）----
    // 四宫格中心图按 设备状态（聆听/说话/思考）与 AI 情绪切换，决策表 §2.3：
    // 状态图 > 情绪图 > 内置兜底（回退链 情绪 key → neutral → 内置读书海豚）。
    // SetStatus/SetEmotion 内部联动；仅主宫格首页可见时切图，不污染其他页面。

    // 按 key 直显 TF 卡贴纸（emoji_sync 解码缓存命中直接用；未命中/无卡走回退
    // 链回退内置图）。仅首页可见时执行，主任务调用（内部持锁，可能触发 TF 卡
    // 懒挂载与读卡）
    void SetHomeEmojiByKey(const char* key);
    // emoji 贴纸同步落盘完成回调（emoji_sync 经 Application::Schedule 投递，
    // 主任务上下文）：按当前阶段重解析中心图，新贴纸就位立即生效（判重保证
    // 无变化不刷屏）
    void NotifyEmojiSyncUpdated();

private:
    // 首页中心 emoji 阶段机（§2.3 显示决策的状态判定源；由 SetStatus 的状态栏
    // 文本关键词驱动，回首页时按最近阶段补摆图）
    enum class HomeEmojiPhase { kIdle, kListening, kConnecting, kSpeaking };
    HomeEmojiPhase home_emoji_phase_ = HomeEmojiPhase::kIdle;
    std::string home_emoji_emotion_;      // 最近一次 LLM emotion（原文）
    std::string home_emoji_applied_key_;  // 当前中心图对应 key（"" = 内置图），判重防重复刷屏
    void TrackHomeEmojiPhase(const char* status);      // SetStatus 联动（内部持锁）
    void ApplyHomeEmojiForPhase();                     // 按阶段解析 key 并切图（需持锁）
    void ApplyHomeEmojiByKey(const std::string& key);  // key → 贴纸/回退链切图（需持锁）
    const custom_epd_spi_t epd_spi_data;
    const int Width;
    const int Height;
    spi_device_handle_t spi;
    uint8_t* buffer = NULL;

    // LVGL 竖屏分辨率（物理屏 800x480 旋转 90 度为 480x800）
    static constexpr int kLvglWidth = 480;
    static constexpr int kLvglHeight = 800;

    static void lvgl_flush_cb(lv_display_t* disp, const lv_area_t* area, uint8_t* color_p);

    // 对话区双 label：AI 输出（上方框居中）+ 用户输入（下方框居中）
    // chat_message_label_（基类成员）复用为 AI 输出 label
    lv_obj_t* ai_box_ = nullptr;                   // AI 输出圆角框
    lv_obj_t* user_box_ = nullptr;                 // 用户输入圆角框
    lv_obj_t* chat_message_label_user_ = nullptr;  // 用户输入 label
    std::string last_user_input_;                  // 缓存最近一次用户输入，供新一轮刷新时回显
    bool new_round_pending_ = false;               // true 表示有用户输入待新一轮 AI 响应时刷新

    // AI录音转写显示
    bool transcript_mode_ = false;               // true 时 user 消息追加显示、满页清空
    std::string transcript_text_;                // 当前页已累积的转写文本
    lv_obj_t* transcript_record_btn_ = nullptr;  // 转写页底部“转写记录”按钮
    void AppendTranscriptText(const std::string& text);

    // AI录音转写记录浏览（覆盖层；仅转写模式内使用）
    bool record_browse_mode_ = false;
    bool record_detail_ = false;  // true = 详情视图
    int record_selected_ = 0;
    int record_top_ = 0;                      // 列表可见窗口起始索引
    std::vector<std::string> record_paths_;   // 记录文件绝对路径（新→旧）
    std::vector<std::string> record_labels_;  // 显示名 "2026-10-09 14:30:05"
    lv_obj_t* record_container_ = nullptr;    // 全屏覆盖容器（列表视图）
    lv_obj_t* record_title_label_ = nullptr;
    lv_obj_t* record_list_ = nullptr;
    lv_obj_t* record_hint_label_ = nullptr;
    lv_obj_t* record_detail_box_ = nullptr;  // 详情视图（record_container_ 子级，可滚动）
    lv_obj_t* record_detail_label_ = nullptr;
    static constexpr int kRecordPageSize = 6;  // 列表可见行数
    void EnsureRecordContainer();              // 懒创建覆盖容器（需持显示锁）
    void ScanRecordFiles();                    // 扫描 /sdcard/records/*.txt（需持显示锁）
    void RenderRecordList();                   // 全量重建可见行（需持显示锁）
    void ShowRecordDetail();                   // 打开选中记录详情（需持显示锁）

    // 应用选择器
    static constexpr int APP_COUNT = 4;

    bool app_selector_mode_ = true;               // 开机默认显示应用选择器
    int selected_app_ = 1;                        // 默认选中"口语"（对应小智对话）
    lv_obj_t* app_selector_container_ = nullptr;  // 应用选择器容器
    lv_obj_t* app_boxes_[APP_COUNT] = {};         // 4 个应用圆角框
    lv_obj_t* app_labels_[APP_COUNT] = {};        // 4 个应用文字 label

    // 三方阅读选择页（二级页，与主宫格互斥显示）
    bool reader_selector_mode_ = false;
    int reader_selected_ = 0;  // 0=微信读书（左） 1=番茄小说（右）
    lv_obj_t* reader_selector_container_ = nullptr;
    lv_obj_t* reader_boxes_[2] = {};
    lv_obj_t* reader_labels_[2] = {};
    void UpdateReaderSelectorHighlight();  // 需持显示锁

    // 二级页顶部提示条：本页为不透明全屏容器，盖住基类 ShowNotification 所在的
    // 状态栏（无卡进微信读书/番茄小说时看不到"TF卡未加载"），改在页内同位置显示
    lv_obj_t* reader_selector_notify_label_ = nullptr;
    lv_timer_t* selector_hint_timer_ = nullptr;  // 提示自动隐藏的一次性 timer
    void HideSelectorHint();
    static void SelectorHintTimerCb(lv_timer_t* timer);

    // 四宫格中心挖空区（app_selector_container_ 子级，随其显隐）：白色圆盘遮住
    // 各框朝向中心的内角，四段圆弧延续框线收口，中央贴阅读海豚 emoji（无外框）
    lv_obj_t* home_emoji_cut_ = nullptr;         // 中心圆形挖空白盘
    lv_obj_t* home_emoji_arcs_[APP_COUNT] = {};  // 四段圆弧：各框朝向中心的框线
    lv_obj_t* home_emoji_img_ = nullptr;         // 中央 emoji 图（src 由 ShowBootLogo 填充）
    std::unique_ptr<LvglAllocatedImage> home_emoji_image_;  // emoji 解码结果（PSRAM）

    // 微信读书启动进度条（app_selector_container_/reader_selector_container_ 子级，
    // 按当前可见选择页重挂父容器）：图标上方一条横线
    lv_obj_t* launch_bar_ = nullptr;
    void HideWeReadLaunchProgress();

    // 主页信息区（app_selector_container_ 子容器，随其显隐）
    lv_obj_t* home_date_label_ = nullptr;     // 日期+星期（时钟自动刷新）
    lv_obj_t* home_weather_label_ = nullptr;  // 城市+天气（mock）
    lv_obj_t* home_almanac_label_ = nullptr;  // 黄历（mock）
    lv_timer_t* home_clock_timer_ = nullptr;  // 1s 空转、跨分钟才刷新墨水屏
    char cached_home_date_[32] = {};          // 已显示的日期串，避免重复重绘
    void UpdateHomeDateTime();                // 需在 LVGL 任务内调用（timer 回调/SetupUI）
    static void HomeClockTimerCb(lv_timer_t* timer);
    // 首页单击 power：版本号 3s 后切时间的一次性 timer（触发后由 LVGL 自动删除）
    lv_timer_t* home_version_timer_ = nullptr;
    static void HomeVersionTimerCb(lv_timer_t* timer);
    lv_timer_t* reader_hint_timer_ = nullptr;  // 页码行提示的一次性恢复 timer
    void RestoreReaderPageLabel();
    static void ReaderHintTimerCb(lv_timer_t* timer);

    // 书架页顶部提示条：阅读容器为不透明全屏，盖住状态栏（同三方阅读二级页），
    // 书架态的通知（无卡书架为空/同步结果）改在页内顶部显示
    lv_obj_t* bookshelf_notify_label_ = nullptr;
    lv_timer_t* bookshelf_hint_timer_ = nullptr;
    void HideBookshelfHint();
    static void BookshelfHintTimerCb(lv_timer_t* timer);

    // 待办事项页（云端同步数据，BOOT 双击与主页互切，按住 BOOT 语音管理）
    struct TodoItem {
        long id = 0;
        std::string content;
    };
    bool todo_mode_ = false;
    int todo_selected_ = 0;             // 当前选中行
    int todo_scroll_offset_ = 0;        // 列表视口首行 index（选中行超出 8 行可见区时滚动）
    std::vector<TodoItem> todo_items_;  // 未完成待办（云端同步）
    int todo_done_today_ = 0;           // 今日已完成数（标题展示）
    std::string todo_status_;           // 非空时列表区显示占位文本（同步中/暂无/失败）
    bool todo_offline_ = false;         // 离线态：标题“（离线）”+ 底行提示修改待联网同步
    bool todo_listening_ = false;       // 按住 BOOT 聆听中：底行显示“正在聆听”
    lv_obj_t* todo_container_ = nullptr;
    lv_obj_t* todo_title_label_ = nullptr;
    lv_obj_t* todo_list_ = nullptr;
    lv_obj_t* todo_hint_label_ =
        nullptr;  // 底部引导固定 2 行：操作提示 + 动态行（聆听/离线/识别文字）
    // 待办完成回调（主任务上下文，勾选移除后触发）：板级入队并上报状态
    void (*todo_done_cb_)(void*, long) = nullptr;
    void* todo_done_cb_ctx_ = nullptr;
    void (*todo_refresh_cb_)(void*) = nullptr;
    void* todo_refresh_ctx_ = nullptr;
    void EnsureTodoContainer();  // 懒创建全屏容器（需持显示锁）
    void RenderTodoList();       // 全量重建列表（需持显示锁）
    void UpdateTodoHint();       // 按状态刷新底行文本（需持显示锁）

    // 屏保页（覆盖层；主页双击 power 与主页互切）
    bool screensaver_mode_ = false;
    int screensaver_page_mode_ = 1;           // 云配置屏保模式 1~4（进入时读取，冷生效）
    bool screensaver_showing_image_ = false;  // 当前显示 BMP 图片（否则默认信息页）
    lv_obj_t* screensaver_container_ = nullptr;
    lv_obj_t* screensaver_image_ = nullptr;       // BMP 屏保图（L8 灰度）
    lv_obj_t* screensaver_info_label_ = nullptr;  // 默认页/信息区文本（居中多行，主题字体）
    lv_obj_t* screensaver_date_label_ = nullptr;  // 模式二：日期星期行（主题字体）
    lv_obj_t* screensaver_time_label_ =
        nullptr;  // 模式二：大字时间（montserrat_48，表盘 canvas 分配失败时的回退）
    lv_obj_t* screensaver_clock_canvas_ = nullptr;  // 模式二：模拟表盘（360×360 L8 canvas）
    uint8_t* ss_clock_buf_ = nullptr;  // 表盘 canvas 缓冲（PSRAM ~130KB，跨页面复用，析构释放）
    lv_obj_t* screensaver_climate_temp_label_ = nullptr;  // 模式三：温度大字（montserrat_48）
    lv_obj_t* screensaver_climate_rh_label_ = nullptr;    // 模式三：湿度大字（montserrat_48）
    lv_obj_t* screensaver_climate_temp_cap_ = nullptr;    // 模式三："温度"小字
    lv_obj_t* screensaver_climate_rh_cap_ = nullptr;      // 模式三："湿度"小字
    bool (*screensaver_climate_reader_)(void* ctx, float*, float*) = nullptr;  // 板级注入
    void* screensaver_climate_ctx_ = nullptr;
    char cached_ss_climate_[64] = {};                // 模式三已渲染温湿度串（判重）
    int ss_climate_tick_ = 0;                        // 模式三 1s tick 计数（60s 重测）
    lv_obj_t* screensaver_reading_cap_ = nullptr;    // 模式四："最近阅读"小字
    lv_obj_t* screensaver_reading_title_ = nullptr;  // 模式四：书名
    lv_obj_t* screensaver_reading_bar_ = nullptr;    // 模式四：进度条
    dolphink::ReadingStats screensaver_stats_;       // 模式四缓存 stats（进入屏保拉取一次的快照）
    std::string cached_ss_reading_;                  // 模式四已渲染内容（判重）
    // 模式四底图页：嵌入资产 reading_mem_bg.png（480x800 L8，数字区已挖空）+
    // Ss4 槽位标签叠加动态数字；整帧在 flush_cb 捕获转 4 灰双平面直驱面板
    lv_obj_t* ss4_slots_[19] = {};                      // 槽位标签（懒创建，见 kSs4Slot 枚举）
    std::unique_ptr<LvglAllocatedImage> ss4_bg_image_;  // 底图 PNG 解码包装（LVGL 绘制时解码）
    bool ss4_bg_failed_ = false;                        // 底图解码失败（本次开机不再重试）
    uint8_t* ss4_compose_buf_ = nullptr;                // flush 捕获整帧 L8（PSRAM 384KB）
    bool ss4_capture_pending_ = false;                  // 下一段整屏 flush 捕获为 4 灰帧
    std::string cached_ss4_content_;                    // 底图页已渲染内容（判重）
    lv_obj_t* screensaver_status_label_ = nullptr;      // 底部状态行：检查/下载进度/结果
    lv_timer_t* screensaver_clock_timer_ = nullptr;     // 1s 检查，跨分钟才重绘默认页
    dolphink::DashboardInfo screensaver_info_;          // 最近一次 dashboard 数据（时钟重绘用）
    std::string cached_screensaver_text_;               // 已渲染默认页文本（相同则不重绘）
    char cached_ss_time_[8] = {};                       // 模式二已显示时间串（跨分钟判重）
    char cached_ss_date_[40] = {};                      // 模式二已显示日期串（跨天判重）
    uint8_t* screensaver_image_buf_ = nullptr;          // 480x800 L8 旋转后像素（PSRAM）
    lv_image_dsc_t screensaver_image_dsc_ = {};
    bool screensaver_image_ready_ = false;
    // 4 灰双平面（各 48000 字节 PSRAM，随图片解码缓存一起构建/释放）
    uint8_t* screensaver_plane24_ = nullptr;  // 0x24 平面（灰度高 bit）
    uint8_t* screensaver_plane26_ = nullptr;  // 0x26 平面（灰度低 bit）
    bool four_gray_active_ = false;           // 面板当前处于 4 灰模式（LVGL flush 需避让）
    bool bw_base_pending_ = false;            // 4 灰退出后等待用 UI 帧全刷重建 base
    // deep sleep 待机（§3.3）：构造时面板 RAM 保持上一次的待机帧，跳过清屏闪白；
    // standby_full_flush_pending_ 置位后下一段 flush 改走全刷重建基帧（防残影）
    bool standby_resume_ = false;
    bool standby_full_flush_pending_ = false;
    bool shelf_full_refresh_pending_ = false;  // 进入书架后等待一次性全刷（清除翻页/浏览残影）
    // 关机切屏保（ShowScreensaverForPowerOff）：置位后 ShowScreensaverPage 在锁内
    // 转成 standby_full_flush_pending_（模式一 BW 预览首帧也走全刷，与模式二/三/四
    // 全刷语义一致）。锁外只写本标志、锁内消费，避免被无关 flush 提前抢走
    bool poweroff_screensaver_pending_ = false;
    // 关机路径面板已被直驱为终帧（模式一同步后 4 灰直驱，无 flush 依赖）：
    // ShowScreensaverForPowerOff 经此返回 final_direct，调用方跳过 flush 等待
    bool screensaver_final_direct_ = false;
    lv_obj_t* poweroff_container_ = nullptr;  // 关机画面（lv_layer_top 置顶，懒创建）
    // OFF 上屏完成通知：ShowPowerOffScreen 置 pending，flush_cb 清位并 Give；
    // 关机流程 WaitPowerOffFlushed 等待后断电（替代固定长延时）
    std::atomic<bool> poweroff_flush_pending_{false};
    SemaphoreHandle_t poweroff_flush_sem_ = nullptr;
    void EnsureScreensaverContainer();  // 懒创建覆盖容器 + 时钟 timer（需持显示锁）
    bool LoadScreensaverImage();        // 读 TF 卡 BMP → 阈值二值化 + 旋转 L8（需持显示锁）
    void FreeScreensaverImage();        // 释放图片内存（需持显示锁）
    void RenderScreensaverImage();      // 显示图片（需持显示锁）
    void RenderScreensaverDefault();    // 默认信息页（需持显示锁，文本未变不重绘）
    // 非图片模式分发（模式二/三/四，需持显示锁）：按云配置渲染对应模式页。
    // fetch_stats_async=false（关机路径）：模式四不做后台阅读记录回填——关机
    // 流程会阻塞主任务等待上屏，后台回填的回调永远排队不上；数据由调用方同步
    // 预取后写入 screensaver_stats_
    void RenderScreensaverInfoPage(bool fetch_stats_async = true);
    // 模式二时间页：模拟表盘（canvas）+ 日期星期/数字时间 + 城市/天气/气温湿度
    // + 农历 + 宜忌（需持显示锁；时间跨分钟重绘表盘/日期区域，其余文本变化才重绘）
    void RenderScreensaverTimePage();
    // 模式二表盘绘制：360×360 L8 canvas 上画黑白表盘（外圈/刻度/数字/时针分针）
    void DrawScreensaverClockFace(int hour, int minute);
    // 模式三温湿度页：SHTC3 实测温度/湿度大字 + 更新时间（需持显示锁；
    // 每 60s 重测一次，读数未变不重绘）
    void RenderScreensaverClimatePage();
    // 模式四阅读记录页：最近在读书名 + 进度条 + 今日/连续/累计统计（需持显示锁，
    // 数据来自缓存的 stats，判重不重绘）
    void RenderScreensaverReadingPage();
    // 模式四底图页：reading_mem_bg.png + 槽位动态数字（需持显示锁）。整帧经
    // flush 捕获转 4 灰直驱面板；返回 false = 底图解码失败（调用方回退文字页）
    bool RenderScreensaverReadingImagePage();
    bool LoadReadingMemBg();  // 解码嵌入 PNG → 480x800 L8（需持显示锁）
    // flush_cb 捕获路径：RGB565 整帧 → 4 级量化 L8 → 双平面 → 4 灰全刷直驱面板
    void CaptureReadingGrayFrame(const uint16_t* fb);
    // 触发一次后台 stats 拉取（进入模式四屏保与每小时刷新；在飞任务存在时跳过）
    void FetchReadingStatsForScreensaver();
    static void ScreensaverClockTimerCb(lv_timer_t* timer);

    // 阅读功能
    enum ReadingMode {
        kReadingNone = 0,
        kReadingBookshelf,
        kReadingReader,
        kReadingEpub,
        kReadingBind
    };
    ReadingMode reading_mode_ = kReadingNone;
    // 模式统一收口：进入/退出阅读页（kReadingReader/kReadingEpub）时触发激活回调
    void SetReadingMode(ReadingMode mode);
    void (*reader_page_active_cb_)(void*, bool) = nullptr;
    void* reader_page_active_ctx_ = nullptr;
    bool reading_from_weread_ = false;  // 当前书来自微信读书移交（退出时回微信读书而非本书架）
    void (*exit_to_we_read_cb_)(void*, const char*, float, uint32_t) = nullptr;
    void* exit_to_we_read_ctx_ = nullptr;
    bool reading_from_fanqie_ = false;  // 当前书来自番茄移交（退出时回番茄书架而非本书架）
    void (*exit_to_fanqie_cb_)(void*) = nullptr;
    void* exit_to_fanqie_ctx_ = nullptr;

    // Dolphink 云端同步（设备绑定 + 书籍/进度同步，见 dolphink_sync.h）
    lv_obj_t* bind_container_ = nullptr;     // 绑定页容器（kReadingBind）
    lv_obj_t* bind_status_label_ = nullptr;  // 状态行（检查中/等待网络/未绑定）
    lv_obj_t* bind_mac_label_ = nullptr;     // 本机 MAC（大字）
    lv_obj_t* bind_url_label_ = nullptr;     // 注册/绑定指引
    lv_obj_t* bind_hint_label_ = nullptr;    // 底部按键提示
    std::string bind_status_shown_;          // 已显示状态文本（相同则不重绘 e-paper）
    void EnsureBindScreen();                 // 懒创建绑定页（需持显示锁）
    void HideBindScreen();                   // 退出绑定页（删对象，需持显示锁）

    // Wi-Fi 配网引导页（全屏覆盖容器，懒创建，需持显示锁）
    lv_obj_t* wifi_config_container_ = nullptr;
    lv_obj_t* wifi_config_title_label_ = nullptr;
    lv_obj_t* wifi_config_body_label_ = nullptr;
    lv_obj_t* wifi_config_hint_label_ = nullptr;
    std::string wifi_config_body_shown_;  // 已显示正文（相同则不重绘 e-paper）
    // 电子说明书二维码（扫码打开在线文档；QrImage 自管理 PSRAM 像素缓冲）
    lv_obj_t* wifi_config_qr_image_ = nullptr;
    lv_obj_t* wifi_config_qr_label_ = nullptr;
    weread::QrImage* wifi_config_qr_ = nullptr;

    // 硬件自检结果页（全屏覆盖容器，懒创建，需持显示锁）
    lv_obj_t* selftest_container_ = nullptr;
    lv_obj_t* selftest_title_label_ = nullptr;
    lv_obj_t* selftest_result_label_ = nullptr;
    lv_obj_t* selftest_hint_label_ = nullptr;
    std::string selftest_results_shown_;  // 已显示结果文本（逐行追加）

    void RefreshBookshelf();       // 书架模式下按云端快照重绘（下载状态/进度变化时调用）
    void MarkDolphinkProgress();   // 退出阅读器：云端书进度水位合并 + 置脏（文本模式）
    void ApplyDolphinkProgress();  // 打开云端书：服务端水位高于本地时跳转

    // SD 卡
    bool sd_mounted_ = false;
    sdmmc_card_t* sd_card_ = nullptr;
    // 挂载互斥：主任务开书/回跳与 custom_font 后台任务并发 MountSdCard 时，
    // spi_bus_initialize 二次初始化同总线会 INVALID_STATE，误判"TF 卡未就绪"
    std::mutex sd_mount_mutex_;

    // 书架（只展示云端同步的书籍）
    std::vector<dolphink::ShelfItem> bookshelf_items_;
    int bookshelf_selected_ = 0;                  // 全局索引（0 ~ total-1），跨页时自动翻页
    int bookshelf_page_ = 0;                      // 当前书架页
    static constexpr int kBookshelfPageSize = 9;  // 3 行 × 3 列

    // 阅读器
    std::string reader_text_;  // 非流式：当前文件完整文本；流式（大文件）：不持有全文
    int reader_current_page_ = 0;
    int reader_total_pages_ = 0;
    std::string reader_lines_;         // 当前页内容（简化：用文本分页）
    int reader_chars_per_page_ = 0;    // 每页字符数（动态计算）
    std::string current_book_path_;    // 当前打开文件的完整路径（用于记忆页码）
    std::string reader_page_content_;  // 当前页实际显示正文（魔法书签取文用）
    // 语音跳转（§13）：当前云端书 id/版本缓存（OpenCloudBook 时从 manifest 取，
    // 轮询上下文与指令校验用，避免每秒重复读 SD manifest；0 = 非云端书）
    long reader_book_id_ = 0;
    std::string reader_book_updated_at_;
    // 顶部语音状态行（SetReaderVoiceStatus）：云端书正文页常驻显示，空闲时是
    // 操作提示「按住BOOT对话」，语音交互期间是实时状态；本地书/EPUB 隐藏
    lv_obj_t* reader_voice_label_ = nullptr;
    bool reader_voice_active_ = false;  // 语音交互状态激活中（翻页时保留状态文本）

    // 大文件流式阅读（文件超过内存上限时启用）：页表常驻内存（每页 4 字节），
    // 正文翻页时按页从 SD 卡读取，内存占用与书体积无关。
    // 页边界优先对齐 \n\n 段落边界，残行并入下块；页表落盘 .idx 缓存，重复打开秒开
    bool reader_streaming_ = false;              // true = 流式模式生效
    int reader_fd_ = -1;                         // 流式模式持有的文件描述符
    size_t reader_file_size_ = 0;                // 文件总字节数
    std::vector<uint32_t> reader_page_offsets_;  // 每页首字符的字节偏移（UTF-8 字符边界）

    // 云端书后台打开：重活（整读/建页表）在独立任务中执行，不持显示锁，
    // 加载期间 UI、滚轮、音频回调照常运行；reader_open_seq_ 为打开代数，
    // 换书/退出时递增，在途任务在每个 I/O 检查点比对后自行取消。
    // 三者均为 atomic：任务与 UI 线程无锁同步，避免提交路径与退出路径互等
    std::atomic<bool> reader_loading_{false};            // true = 书籍后台加载中（翻页/保存被挂起）
    std::atomic<bool> reader_open_task_running_{false};  // 后台打开任务存活标志
    std::atomic<uint32_t> reader_open_seq_{0};           // 打开代数
    int reader_turn_flush_cnt_ = 0;  // 阅读页累计翻页计数（满 50 清零并全刷一次；开书时重置）

    // 阅读 UI
    lv_obj_t* reading_container_ = nullptr;    // 书架 + 阅读器容器
    lv_obj_t* bookshelf_list_ = nullptr;       // 书架列表
    lv_obj_t* reader_text_label_ = nullptr;    // 阅读器文本
    lv_obj_t* reader_page_label_ = nullptr;    // 页码 label
    lv_obj_t* reader_finish_label_ = nullptr;  // 读完页 label（居中"本书已读完/按下重新开始"）
    bool reader_finished_ = false;  // 读完页状态（仅 kReadingReader，最后一页再向后翻进入）
    lv_obj_t* bookshelf_hint_label_ = nullptr;  // 书架底部提示

    // EPUB 阅读器（kReadingEpub）：逐章按需解压，页码含章号
    std::unique_ptr<EpubLiteReader> epub_reader_;
    int epub_chapter_ = -1;  // 当前章（-1 = 非 EPUB 阅读）

    // 开机图（assets/boot_logo.png，lodepng 解码显示）
    lv_obj_t* boot_logo_ = nullptr;
    std::unique_ptr<LvglAllocatedImage> boot_logo_image_;

    // 阅读功能方法
    void EnsureReadingContainer();
    void ShowBookshelf();
    void HideReadingView();
    void UpdateBookshelfHighlight();
    void OpenCloudBook(const dolphink::ShelfItem& item);  // 打开已下载的云端书（启动后台加载）
    void FinishBookOpen(uint32_t restore_off =
                            0);  // 后台加载完成后的提交（持锁调用；restore_off>0 按字节偏移定位）
    // 显示“加载中”占位页（持锁调用）。rebuild_base=false 时不强制全刷重建 base：
    // 占位屏已在屏（番茄移交 overlay 已全刷）时仅换文案，避免同一占位屏重复全刷
    void ShowReaderLoading(bool rebuild_base = true);
    void EnsureReaderWidgets();                      // 创建/复用阅读器控件（持锁调用）
    static void BookOpenTaskEntry(void* arg);        // 后台打开任务入口
    static void FanqieDownloadTaskEntry(void* arg);  // 番茄书下载任务入口（OpenFanqieBook）
    void ReadFileContent(const std::string& path, uint32_t open_seq);
    bool OpenStreamingBook(const std::string& path,
                           uint32_t open_seq);           // 大文件：建页表，正文按页流式读取
    bool LoadStreamingPage(int page, std::string& out);  // 流式：从 SD 卡读取指定页切片
    bool LoadPageTableCache(const std::string& path, const struct stat& st);  // 读 .idx 页表缓存
    void SavePageTableCache(const std::string& path, const struct stat& st);  // 写 .idx 页表缓存
    void CloseStreamingReader();        // 释放流式阅读资源（幂等）
    void StopStreamingOrPendingOpen();  // 取消在途加载任务并释放流式资源（持锁调用）

    // 实测分页：用 lv_txt_get_size 按 label 实际换行口径逐页测量定边界，
    // 彻底消除"估行容量 > 实际容量"导致的页尾裁剪丢字。
    // 页表结构不变（每页起始字节偏移），云端进度仍按 页码/总页数 比例互通
    lv_coord_t ReaderTextHeight() const;  // 正文可用高度（与阅读控件一致）
    bool BuildMemoryPageTable();          // 对 reader_text_（小文件/EPUB 章节）建页表
    bool BuildStreamingPageTable(uint32_t open_seq, size_t start_off);  // 流式：边扫描 fd 边建页表
    void ComputeCharsPerPage();
    void CalculateReaderLayout();
    void ShowReaderPage();
    void ReaderPrevPage();
    void ReaderNextPage();
    // 翻页累计满阈值（50 次）置位一次全刷清残影：仅成功翻页路径调用（持锁上下文），
    // 开书时清零重新累计
    void BumpReaderTurnFlush();
    bool OpenEpubBook(const std::string& path);  // 需持锁；打开 EPUB 并恢复上次章/页
    bool LoadEpubChapter(int chapter);           // 载入章节文本并重算分页
    void CloseEpub();                            // 释放 EPUB 资源与章节文本
    void BackToBookshelf();
    void BackToAppSelector();
    static std::string MakeBookKey(const std::string& path);  // 文件路径 → NVS 键
    void SaveReadingPosition();     // 退出阅读器前保存当前阅读位置（字节偏移，方案 §3.10）
    void RestoreReadingPosition();  // 打开文件后恢复上次阅读位置（按页表重定位）

    // ---- 阅读排版：字号（30/34/38）+ 行距（0/2/4/6/8），仅设备端 NVS 持久化
    // （方案 §3.6）。仅 kReadingReader 生效；EPUB 恒用主题字体（分页同口径）。
    // 正文字体与主题字体分离：30 号 = 当前生效 30 号（零流转）；34/38 = TF 卡
    // cbin blob（生命周期收口在 custom_font 管理任务，正文槽位仅持 shared_ptr）
    int reader_font_size_ = 30;                   // NVS reader_font_size（排版期望档位）
    int reader_line_space_ = 0;                   // NVS reader_line_space（行距，默认 0）
    std::shared_ptr<LvglFont> reader_body_font_;  // 34/38 阅读字体实例（nullptr = 主题字体）
    int reader_font_slot_size_ = 30;              // reader_body_font_ 实际对应字号
    uint32_t reader_font_gen_ = 0;                // 字体请求代数（过期回调丢弃）
    uint32_t reader_font_req_gen_ = 0;            // 在途请求代数（回调对账）
    int reader_font_req_size_ = 0;                // 在途请求字号
    enum class ReaderFontAction { kNone, kOpenBook, kOpenBookEpub, kReflow, kRestore };
    ReaderFontAction reader_font_action_ = ReaderFontAction::kNone;  // 字体就绪后的待办
    uint32_t reader_font_reflow_off_ = 0;  // kReflow：换排版前的页首字节偏移
    bool reader_font_degraded_ = false;    // 降级内置（面板可见提示，方案 §3.9）
    // 排版菜单（交互移植 weread 分支：列表态 → 调整态（拨轮调值+预览）→ 按下确认）
    bool reader_menu_active_ = false;
    bool reader_menu_adjusting_ = false;
    // 换载冻结：detach 已移除槽位 blob 但新字号未就绪时置位——此窗口内 label
    // 局部样式指针已悬空，EPD 冻结在旧帧（hidden 拦截一切重绘），新字号就绪
    // 回调解冻。防止过渡期任何 invalidate 用野指针渲染
    bool reader_menu_freeze_ = false;
    int reader_menu_sel_ = 0;                         // 0=字号 1=行距
    int reader_menu_font_ = 30;                       // 调整态当前字号（30/34/38）
    int reader_menu_space_ = 0;                       // 调整态当前行距（0/2/4/6/8）
    lv_timer_t* reader_menu_render_timer_ = nullptr;  // 调整态防抖合并（停手重绘）
    void LoadReaderTypography();                      // 读 NVS（打开云端书时调用，持锁）
    std::string ReaderIdxPath(const std::string& book_path) const;  // <书>.f<字号>s<行距>.idx
    int EffectiveReaderFontSize() const;                            // 实际生效字号（降级/30 号=30）
    const lv_font_t* ReaderBodyFont() const;                        // 分页/渲染统一正文字体实例
    // ---- 阅读显示形态：空行折叠 + 段首缩进（详见 ReaderNormalizeDisplay）
    // reader_page_flags_：流式每页 1 字节页首标志，bit0=页首为段内续行
    // （渲染页首段不加缩进），与 reader_page_offsets_ 等长，随 .idx 持久化
    std::vector<uint8_t> reader_page_flags_;
    // 段界口径：true=每个 '\n' 即段（.txt / EPUB 块级文本），false=空行段界（.md）
    bool reader_para_every_nl_ = false;
    void ApplyReaderLabelStyle();    // 正文 label 字体+行距（需持锁）
    void ProceedBookOpenWithFont();  // 按需请求字体，就绪后启动开书任务
    void OnReaderFontReady(int size, uint32_t token, std::shared_ptr<LvglFont> font);
    void StartBookOpenTask();                        // 提交后台开书任务（持锁调用）
    void StartBookOpenTaskWithOffset(uint32_t off);  // 带恢复偏移的开书任务
    int ReaderFindPageByOffset(uint32_t off) const;  // 字节偏移 → 页号（页表二分）
    void ReflowReader(uint32_t orig_off);            // 排版生效后保持阅读位置重排
    void ApplyReaderTypography();                    // 菜单确认后排版生效
    void OpenReaderTypographyMenu();                 // 阅读页按下：打开排版菜单
    void CloseReaderMenuWidgets();                   // 纯关闭菜单态（确认路径复用）
    void CloseReaderTypographyMenu();                // 返回取消：未确认恢复原档位
    void RequestMenuPreviewFont();                   // 调整态预览字体按需加载
    void ReaderMenuNav(int dir);                     // 调整态拨轮调值
    void ReaderMenuConfirm();                        // 调整态按下确认
    void RenderReaderMenu();                         // 菜单文本重绘（需持锁）
    static void ReaderMenuRenderTimerCb(lv_timer_t* timer);
    void ScheduleReaderMenuRender();  // 防抖合并：停手后仅执行一次重绘
    void CancelReaderMenuRender();
    void DetachReaderFontSlot();  // 清正文槽成员 + label 重绑（需持锁）
    void OnReaderExited();        // 退出阅读收口：菜单关闭+字体释放+UI 回载

    void spi_gpio_init();
    void spi_port_init();
    void read_busy();
    void UpdateAppSelectorHighlight();

    void set_cs_1() { gpio_set_level((gpio_num_t)epd_spi_data.cs, 1); }
    void set_cs_0() { gpio_set_level((gpio_num_t)epd_spi_data.cs, 0); }
    void set_dc_1() { gpio_set_level((gpio_num_t)epd_spi_data.dc, 1); }
    void set_dc_0() { gpio_set_level((gpio_num_t)epd_spi_data.dc, 0); }
    void set_rst_1() { gpio_set_level((gpio_num_t)epd_spi_data.rst, 1); }
    void set_rst_0() { gpio_set_level((gpio_num_t)epd_spi_data.rst, 0); }

    void SPI_SendByte(uint8_t data);
    void EPD_SendData(uint8_t data);
    void EPD_SendCommand(uint8_t command);
    void writeBytes(uint8_t* buffer, int len);
    void writeBytes(const uint8_t* buffer, int len);
    void EPD_SetWindows(uint16_t Xstart, uint16_t Ystart, uint16_t Xend, uint16_t Yend);
    void EPD_SetCursor(uint16_t Xstart, uint16_t Ystart);
    void EPD_TurnOnDisplay();
    void EPD_TurnOnDisplayPart();
};

#endif  // __CUSTOM_LCD_DISPLAY_H__