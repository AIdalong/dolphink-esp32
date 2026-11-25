#pragma once
// ============================================================================
// 首页 emoji 贴纸同步（协议见 docs/首页emoji贴纸下发协议.md）
//
// 首页按住 BOOT 语音对话时，四宫格中心图按设备状态（聆听/说话/思考）与 AI 情绪
// 切换。受 OTA 分区余量限制贴纸不随固件打包：固件内置 1 张兜底图（读书海豚），
// 其余贴纸由服务端下发到 TF 卡，开机后台拉取（首次存量、后续按 CRC 增量）。
//
//  - 开机联网后 GET /api/device/emoji/check（MAC 鉴权，同 dolphink 设备接口）：
//    200 解析 {enabled, version, stickers:[{key,size,crc}]}；404/失败/enabled=
//    false 全静默退出（服务端未上线/未开启，固件零感知，不影响开机流程）；
//  - 与本地 /sdcard/emoji/manifest.json 比对 version 增量拉取：本地文件存在且
//    CRC32 一致 → 跳过；否则 GET /emoji/{key} 流式下载 → size+CRC 校验 → 落盘
//    <key>.png（.part + rename 原子提交，同 custom_font）。单文件失败本轮跳过，
//    下个开机周期重试；完成后重写 manifest（仅收录本地校验通过的贴纸，多余 key
//    随之清理，本地残留 PNG 不主动删除）并经 Application::Schedule 在主任务回调
//    on_updated（显示层按当前阶段重解析中心图）；
//  - HTTP 客户端：单个长生命周期 keep-alive 客户端串行复用——组件 EspTcp 接收
//    任务与 HttpClient 生命周期存在销毁竞态（已复现崩溃，见 dolphink_sync.cc
//    DoRequest 注释），emoji 请求量小（1 次 check + ≤9 次下载）不反复建毁；
//  - 显示侧缓存：GetDecodedSticker 读 TF 卡 PNG 进 PSRAM 常驻（LRU 上限 9 张，
//    单张 ≤32KB），包成 LvglAllocatedImage 供 lv_img_set_src 直接使用。RGBA 解码
//    由 LVGL 渲染管线完成，与 ShowBootLogo 对内置 emoji_reading.png 的处理一致。
// ============================================================================

#include <functional>

class LvglImage;

namespace emoji_sync {

// 开机联网后触发一次后台同步（幂等，仅首次调用生效；独立一次性 FreeRTOS 任务，
// 不阻塞 UI/主循环）。on_updated 在主任务回调（仅本轮落盘了新贴纸时触发）：
// 显示层据此按当前阶段重解析首页中心图。
void StartEmojiSync(const std::function<void()>& on_updated = nullptr);

// 取贴纸图（仅主任务调用；创建 LvglAllocatedImage 涉及 LVGL 图片解码器，调用方
// 须持显示锁——同 ShowBootLogo 的持锁解码约束；返回后调用方应在持锁窗口内完成
// lv_img_set_src）。命中 PSRAM 常驻缓存直接返回；未命中读 TF 卡
// /sdcard/emoji/<key>.png（懒挂载）。无 TF 卡/文件缺失/超限 → false（调用方走
// 回退链：情绪 key → neutral → 内置图），绝不抛异常不崩溃。
// *out_image 返回缓存常驻对象指针（存活至进程结束或被惰性清理替换，勿释放）。
bool GetDecodedSticker(const char* key, const LvglImage** out_image);

}  // namespace emoji_sync
