#pragma once
#include <functional>
#include <memory>
#include <string>

class LvglFont;

// ============================================================================
// 三字号自定义字体（TF 卡整组方案，服务端接口见 docs/阅读多字号字体方案.md）：
//  - 开机联网后 GET /font/check?cap=multi（新老固件唯一分流依据，必须携带），
//    服务端一次下发 30/34/38 三份 cbin 元数据（type=custom|builtin，共享 version）；
//    有变化则逐份 GET /font/download?size=N 流式下载 .part，三份全部 CRC 通过后
//    原子提交（先 rename 三份 .bin 再写 font_group.meta，断电自愈），任一份失败
//    整组作废，保留旧存档，下个开机周期重来（运行期不重试：check 风暴告警约束）；
//  - 组 meta：/sdcard/font/font_group.meta（第1行 version，第2行 type
//    custom/builtin，第3~5行三份 CRC32 hex，顺序 30/34/38）；文件按字号命名
//    font_<size>.bin；首次升级发现旧单文件存档（custom_font.bin + font.meta）
//    直接删除，不做回退兼容（方案 §3.3/§4）；
//  - 开机资产应用完成后后台加载：type=custom 加载 30 号 blob 应用为全局 UI 字体
//    （字体覆盖锁）；type=builtin 跳过（flash 内置 30px 同源，30 号文件仅存不用，
//    维持三份一体的下载不变量）；
//  - 阅读字号 blob（34/38）生命周期收口到单一串行管理任务（方案 §3.4）：
//    请求队列 + 代数号，释放前经 Application::Schedule 在主任务完成零引用回绑
//    （正文/菜单 label 重绑主题字体 + UI 覆盖锁回绑内置）——cbin 字形原地引用
//    blob，释放即野指针；历史教训：两任务并发建毁字体会损坏 PSRAM 堆自由链表。
// ============================================================================

namespace custom_font {

// 排版档位（与服务端产物 font_<size>.bin 一一对应；行距 0/2/4/6/8 仅排版参数）
constexpr int kFontSmall = 30;
constexpr int kFontMedium = 34;
constexpr int kFontLarge = 38;

// 开机 Assets::Apply() 之后调用：触发自定义字体后台加载（幂等）。
// NVS gate（dolphink/font_enabled）未启用立即返回零开销；启用后由字体管理任务
// 先预载上次阅读字号（rd_font_sz，34/38 有效时——先于 30 号抢占 PSRAM 大洞，
// 首开书零读卡），再按组 meta 决定是否加载 30 号 UI 字体（type=custom）。
void StartFontLoad();

// 开机联网后触发一次（独立一次性后台任务，顺序固定：先 OTA 后字体）：
// check?cap=multi → 整组下载（10% 步进进度）→ 原子提交。
// type=custom 提交后等空闲安全窗口重启生效（UI 字体既有路径）；type=builtin
// 无需重启，34/38 文件就绪即用（下次开书直接生效）。
// on_status 在主任务回调进度/结果文本（同 OTA：写入首页状态栏，可传空省略）。
void StartFontUpdateCheck(
    const std::function<void(const std::string& status)>& on_status = nullptr);

// ---- 阅读字体管理（串行管理任务收口，常驻策略）----

// 请求阅读正文字体。size=30 恒回调 nullptr（正文用当前生效 30 号：主题字体 /
// UI 覆盖字体，零 blob 流转）；34/38 命中驻留立即回调现有实例（零读卡），
// 否则先释放旧驻留阅读 blob（30 号 UI 字体常驻不动；水位不足时兜底释放 30 号
// 重试一次），再读卡加载（bpp2 后 1.5~1.9MB，3~5s @10MHz SPI，绝不能放主任务）。
// 加载失败回调 nullptr（调用方回退小号排版）。回调经 Application::Schedule 在
// 主任务触发；被更新请求取代的排队请求跳过加载直接回调 nullptr，由调用方按
// 代数丢弃——保证等待方（开书任务）必然被唤醒。
void RequestReaderFont(int size, uint32_t token,
                       const std::function<void(std::shared_ptr<LvglFont> font)>& cb);

// 释放阅读字体（串行队列，幂等）。常驻策略：仅作「阅读会话结束」提示，
// blob 跨会话驻留不释放（重进零开销）；真正释放只发生在字号切换与重启。
void ReleaseReaderFont(uint32_t token);

// 退出中/大号阅读后回载 30 号 UI 字体（type=custom 时）：就绪后主任务重挂字体
// 覆盖锁（一次全局字体跳变，可接受）；已驻留 / 无需回载时无动作。回载失败静默
// 保持内置字体，下个开机周期重试。
void ReloadUiFont();

// ---- 状态查询（字号面板降级提示，方案 §3.9）----
bool GroupReady();             // 本地整组存档可用（font_enabled + meta 可读 + 三份齐全）
bool SizeAvailable(int size);  // 30 恒 true；34/38 需整组可用

// 覆盖前的内置字体（首次设置 UI 覆盖前在主任务抓取的主题字体；可能为空——
// 极端时序下主题未就绪）。供显示层 DetachReaderFontsForSwap 显式回绑，
// 保证 30 号 UI blob 可安全释放（换载 34/38 需要它让出 ~1.2MB 连续 PSRAM）。
std::shared_ptr<LvglFont> FallbackFont();

}  // namespace custom_font
