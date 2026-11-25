#pragma once
// ============================================================================
// 阅读会话计时与批量上报（docs/289需求文档.md §3.4/§4.3.1）
//
// 只覆盖系统阅读器（云端书 / TF 本地书 / 微信读书移交 EPUB），微信读书自有
// 阅读会话不埋点。活跃判定以翻页为唯一锚点：
//   - 翻页刷新活跃时间戳，无翻页 5 分钟结束当前会话段；
//   - 持续活跃翻页 30 分钟硬切一段再续，单条 activeSec 自然 ≤1800；
//   - 会话段结束写入 TF 卡 JSONL 持久队列（上限 200 条，满丢最旧）；
//   - 退出阅读器 / 进屏保 / 网络恢复触发批量 POST /reading/sync；
//   - 响应 accepted/duplicated/rejected 均为确定性结果，直接从队列删除，
//     仅网络类失败保留队列重试。
// ============================================================================

#include <string>
#include <vector>

namespace dolphink {

// 一条阅读会话段（POST /reading/sync 的 sessions[] 条目）
struct ReadingSessionSegment {
    std::string uuid;             // 设备端 uuid v4（36 字符）
    long book_id = 0;             // 云端书 id；0 = 无服务端 id（本地书/移交书）
    std::string book_title;       // 书名快照（与 bookId 至少一个存在）
    long long started_at_ms = 0;  // epoch 毫秒
    long long ended_at_ms = 0;
    int active_sec = 0;     // 活跃秒数（切段保证 ≤1800）
    bool finished = false;  // 翻到最后一页置位；服务端仅对有 bookId 的书生效
};

namespace reading_session {

// 打开书成功时调用（主任务持锁上下文安全）：开启会话计时。
// book_path 作会话去重键（同书重开/字号重排不重置会话）；title 为空时从
// 路径推导书名；book_id=0 表示无云端 id。时钟未同步（未 SNTP 对时）时不计时。
void Begin(const std::string& book_path, const std::string& title, long book_id);

// 翻页锚点（上一页/下一页收口处调用）：刷新活跃时间；持续活跃满 30 分钟
// 硬切一段。首段以首次翻页为起点（打开书后未翻页不计时长）。
void PageTurn();

// 进入读完页时置位（服务端 finished_at 首报胜出，仅云端书生效）
void MarkFinished();

// 退出阅读器：结束当前会话段（如有）并触发一次批量上报
void End();

// 触发一次批量上报（网络恢复/进入屏保等时机）：无待报数据/未联网静默；
// 一次性后台任务执行，任务在飞时 no-op
void Flush();

}  // namespace reading_session
}  // namespace dolphink
