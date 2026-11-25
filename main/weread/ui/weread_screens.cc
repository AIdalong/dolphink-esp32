// WeReadApp 界面绘制实现：全部在 LVGL 定时器（主任务）上下文执行。
// 布局基于 480x800 竖屏；文字样式（字体/颜色）从 screen 继承。

#include <lvgl.h>
#include <cstdio>

#include "../../compat/Logging.h"
#include "weread_app.h"
#include "weread_qr.h"

namespace weread {

using WeReadStore::kCoverThumbHeight;
using WeReadStore::kCoverThumbWidth;

namespace {

constexpr int kTopBarHeight = 46;   // 状态栏占位（与宿主 top_bar_ 高度近似）
constexpr int kSidePad = 8;

lv_obj_t* MakeLabel(lv_obj_t* parent, const char* text, lv_align_t align, int x, int y,
                    lv_text_align_t text_align = LV_TEXT_ALIGN_CENTER, int width = 0) {
    lv_obj_t* label = lv_label_create(parent);
    lv_label_set_text(label, text);
    if (width > 0) {
        lv_obj_set_width(label, width);
        lv_label_set_long_mode(label, LV_LABEL_LONG_WRAP);
    }
    lv_obj_set_style_text_align(label, text_align, 0);
    lv_obj_align(label, align, x, y);
    return label;
}

lv_obj_t* MakeButtonRow(lv_obj_t* parent, const char* text, bool selected, int width = 0) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_set_size(box, width > 0 ? width : LV_HOR_RES - kSidePad * 8, 56);
    lv_obj_set_style_radius(box, 8, 0);
    lv_obj_set_style_pad_all(box, 4, 0);
    lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(box, LV_LAYOUT_NONE, 0);
    lv_obj_set_style_bg_opa(box, selected ? LV_OPA_20 : LV_OPA_TRANSP, 0);
    if (selected) lv_obj_set_style_bg_color(box, lv_color_black(), 0);
    lv_obj_set_style_border_width(box, selected ? 3 : 1, 0);
    lv_obj_set_style_border_color(box, lv_color_black(), 0);
    lv_obj_set_style_border_opa(box, selected ? LV_OPA_COVER : LV_OPA_40, 0);
    MakeLabel(box, text, LV_ALIGN_CENTER, 0, 0);
    return box;
}

// 划线/书评列表行：正文预览（最多两行）+ 来源小字
lv_obj_t* MakeBrowseRow(lv_obj_t* parent, const char* preview, const char* meta, bool selected) {
    lv_obj_t* box = lv_obj_create(parent);
    lv_obj_set_size(box, LV_HOR_RES - kSidePad * 4, 96);
    lv_obj_set_style_radius(box, 8, 0);
    lv_obj_set_style_pad_all(box, 4, 0);
    lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(box, LV_LAYOUT_NONE, 0);
    lv_obj_set_style_bg_opa(box, selected ? LV_OPA_20 : LV_OPA_TRANSP, 0);
    if (selected) lv_obj_set_style_bg_color(box, lv_color_black(), 0);
    lv_obj_set_style_border_width(box, selected ? 3 : 1, 0);
    lv_obj_set_style_border_color(box, lv_color_black(), 0);
    lv_obj_set_style_border_opa(box, selected ? LV_OPA_COVER : LV_OPA_40, 0);
    MakeLabel(box, preview, LV_ALIGN_TOP_LEFT, 0, 0, LV_TEXT_ALIGN_LEFT, LV_HOR_RES - kSidePad * 6);
    if (meta != nullptr && meta[0] != '\0') {
        MakeLabel(box, meta, LV_ALIGN_BOTTOM_LEFT, 0, 0, LV_TEXT_ALIGN_LEFT, LV_HOR_RES - kSidePad * 6);
    }
    return box;
}

}  // namespace

// ---------------------------------------------------------------------------
// 屏幕重建入口
// ---------------------------------------------------------------------------

void WeReadApp::ReleasePageCovers() {
    for (int i = 0; i < kShelfPerPage; ++i) {
        page_covers_[i].Release();
    }
    covers_page_ = -1;
}

void WeReadApp::RebuildScreen() {
    if (root_ == nullptr) return;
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

    // 进度控件引用失效
    progress_stage_ = nullptr;
    progress_count_ = nullptr;
    progress_bar_ = nullptr;
    clearing_label_ = nullptr;

    switch (state_) {
        case State::Disclaimer:
            DrawDisclaimer(body_);
            break;
        case State::Home:
            DrawHome(body_);
            break;
        case State::Connecting:
            DrawBusy(body_, "正在连接微信读书…", nullptr, true);
            break;
        case State::Qr:
            DrawQr(body_);
            break;
        case State::LoginConfirmed:
            DrawNotice(body_, "登录成功", nullptr);
            break;
        case State::Syncing:
            DrawBusy(body_, "正在同步书架…", nullptr, true);
            break;
        case State::DetailLoading:
            DrawBusy(body_, "正在获取书籍详情…", nullptr, true);
            break;
        case State::DetailCoverLoading:
            DrawBusy(body_, "正在获取封面…", nullptr, true);
            break;
        case State::Detail:
            DrawDetail(body_);
            break;
        case State::Introduction:
            DrawIntroduction(body_);
            break;
        case State::Downloading:
            DrawDownloading(body_);
            break;
        case State::Cancelling:
            DrawBusy(body_, "正在取消…", nullptr, false);
            break;
        case State::OpenBook: {
            const std::string path = WeReadStore::finalBookPath(pending_book_);
            DrawNotice(body_, "书籍已就绪", "按下滚轮打开  BOOT 返回");
            break;
        }
        case State::Error:
            DrawError(body_);
            break;
        case State::LogoutError:
            DrawNotice(body_, "退出登录失败", "按下返回");
            break;
        case State::ClearingCache:
            DrawClearingCache(body_);
            break;
        case State::CacheCleared:
            DrawNotice(body_, "缓存已清空", "按下返回");
            break;
        case State::CacheClearError:
            DrawNotice(body_, "清理失败", "按下重试，BOOT 返回");
            break;
        case State::ProgressSync:
            DrawBusy(body_, "正在同步阅读进度…", nullptr, true);
            break;
        case State::SyncChoice:
            DrawSyncChoice(body_);
            break;
        case State::SyncNotice:
            DrawSyncNotice(body_);
            break;
        case State::BrowseLoading:
            DrawBusy(body_, "正在缓存划线书评…", nullptr, true);
            break;
        case State::Browse:
            DrawBrowse(body_);
            break;
        case State::BrowseText:
            DrawBrowseText(body_);
            break;
    }
}

// ---------------------------------------------------------------------------
// 各屏绘制
// ---------------------------------------------------------------------------

void WeReadApp::DrawBusy(lv_obj_t* parent, const char* title, const char* hint, bool cancellable) {
    MakeLabel(parent, title, LV_ALIGN_CENTER, 0, -40);
    if (hint != nullptr) MakeLabel(parent, hint, LV_ALIGN_CENTER, 0, 20);
    MakeLabel(parent, cancellable ? "BOOT 键取消" : "请稍候…", LV_ALIGN_BOTTOM_MID, 0, -16);
}

// 清空缓存进度屏：clearing_label_ 由后台任务驱动 1s 刷新（TickClearingCache）
void WeReadApp::DrawClearingCache(lv_obj_t* parent) {
    clearing_label_ = MakeLabel(parent, "正在清理缓存… 0/0", LV_ALIGN_CENTER, 0, -20);
    MakeLabel(parent, "条目较多时需要等待 · 请勿断电", LV_ALIGN_CENTER, 0, 24);
}

void WeReadApp::DrawDisclaimer(lv_obj_t* parent) {
    MakeLabel(parent, "使用声明", LV_ALIGN_TOP_MID, 0, 12);
    static const char* kParagraphs[] = {
        "微信读书功能为社区实现的第三方客户端，与微信读书官方无关。",
        "使用本功能需要登录你的微信读书账号。登录凭据仅保存在本机存储卡，不会上传到任何第三方服务器。",
        "请合理控制访问频率。因违规使用导致的账号风险由用户自行承担。",
    };
    int y = 64;
    for (const char* text : kParagraphs) {
        MakeLabel(parent, text, LV_ALIGN_TOP_LEFT, kSidePad * 2, y, LV_TEXT_ALIGN_LEFT,
                  LV_HOR_RES - kSidePad * 6);
        y += 110;  // 预留 3~4 行换行空间
    }
    // 两个按钮等宽并排：宽 216，中心偏移 ±116 → 左 [16,232]、右 [248,464]，
    // 保证边框完整落在 480 宽屏内（按钮整行宽度会越界被 body_ 裁剪）。
    constexpr int kDialogButtonWidth = 216;
    constexpr int kDialogButtonOffset = 116;
    lv_obj_t* cancel = MakeButtonRow(parent, "取消", disclaimer_selected_ == 0, kDialogButtonWidth);
    lv_obj_align(cancel, LV_ALIGN_BOTTOM_MID, -kDialogButtonOffset, -24);
    lv_obj_t* confirm = MakeButtonRow(parent, "确认", disclaimer_selected_ == 1, kDialogButtonWidth);
    lv_obj_align(confirm, LV_ALIGN_BOTTOM_MID, kDialogButtonOffset, -24);
}

void WeReadApp::DrawHome(lv_obj_t* parent) {
    if (home_tab_ == HomeTab::Settings) {
        DrawManageList(parent);
        return;
    }
    if (shelf_count_ == 0) {
        MakeLabel(parent, "书架为空", LV_ALIGN_CENTER, 0, -60);
        MakeLabel(parent, "按 BOOT 返回", LV_ALIGN_BOTTOM_MID, 0, -16);
        return;
    }

    const int page = shelf_selected_ / kShelfPerPage;
    const uint32_t first = (uint32_t)page * kShelfPerPage;
    const int items = (int)((shelf_count_ - first < kShelfPerPage) ? shelf_count_ - first : kShelfPerPage);

    // 按需加载当前页封面
    if (covers_page_ != page) {
        ReleasePageCovers();
        for (int i = 0; i < items; i++) {
            WeReadStore::ShelfRecord rec;
            if (!WeReadStore::readShelfRecord(shelf_file_, ShelfRowForDisplay(first + i), rec)) continue;
            page_covers_[i].Load(WeReadStore::coverPath(WeReadStore::bookDirectory(rec.bookId)));
        }
        covers_page_ = page;
    }

    // 封面网格 3x3：格 150x224，封面 100x138 顶部对齐，书名固定两行（水平居中，超宽自动省略号）。
    // 格高收缩后第 3 行底部(body 内 692)与底部操作引导(顶部 700)留 8px 间隙，不再重叠；
    // 书名区固定高度（2×行高）且用 LONG_DOT，超两行打点截断，不会再向上生长压到封面。
    constexpr int kCellW = 150, kCellH = 224, kGap = 6;
    const int gridW = kShelfColumns * kCellW + (kShelfColumns - 1) * kGap;
    const int x0 = (LV_HOR_RES - gridW) / 2;
    for (int i = 0; i < kShelfPerPage; i++) {
        const int col = i % kShelfColumns, row = i / kShelfColumns;
        const int cx = x0 + col * (kCellW + kGap);
        const int cy = 8 + row * (kCellH + kGap);
        const bool hasItem = i < items;
        const bool selected = hasItem && (first + i == (uint32_t)shelf_selected_);

        lv_obj_t* cell = lv_obj_create(parent);
        lv_obj_set_size(cell, kCellW, kCellH);
        lv_obj_align(cell, LV_ALIGN_TOP_LEFT, cx, cy);
        lv_obj_set_style_radius(cell, 6, 0);
        lv_obj_set_style_pad_all(cell, 2, 0);
        lv_obj_set_scrollbar_mode(cell, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_style_layout(cell, LV_LAYOUT_NONE, 0);
        lv_obj_set_style_bg_opa(cell, selected ? LV_OPA_20 : LV_OPA_TRANSP, 0);
        if (selected) lv_obj_set_style_bg_color(cell, lv_color_black(), 0);
        lv_obj_set_style_border_width(cell, selected ? 3 : 1, 0);
        lv_obj_set_style_border_color(cell, lv_color_black(), 0);
        lv_obj_set_style_border_opa(cell, selected ? LV_OPA_COVER : LV_OPA_30, 0);

        if (!hasItem) continue;
        WeReadStore::ShelfRecord rec;
        if (!WeReadStore::readShelfRecord(shelf_file_, ShelfRowForDisplay(first + i), rec)) continue;

        // 书名：固定两行高度的定宽标签，LONG_DOT 超出部分自动以 … 截断；
        // 顶部紧跟封面（间隙 4px），单行书名也贴着封面下方，两行书名正好填到格子底部。
        // 已缓存整书的书名加下划线。
        const int line_h = lv_obj_get_style_text_font(cell, LV_PART_MAIN)->line_height;
        lv_obj_t* title = MakeLabel(cell, rec.title, LV_ALIGN_TOP_MID, 0,
                                    2 + kCoverThumbHeight + 4, LV_TEXT_ALIGN_CENTER, kCellW - 8);
        lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
        lv_obj_set_height(title, line_h * 2);
        if (ShelfRowCached(ShelfRowForDisplay(first + i))) {
            lv_obj_set_style_text_decor(title, LV_TEXT_DECOR_UNDERLINE, 0);
        }

        if (page_covers_[i].dsc() != nullptr) {
            lv_obj_t* img = lv_image_create(cell);
            lv_image_set_src(img, page_covers_[i].dsc());
            lv_obj_align(img, LV_ALIGN_TOP_MID, 0, 2);
        } else {
            lv_obj_t* ph = lv_obj_create(cell);  // 封面缺失占位框
            lv_obj_set_size(ph, kCoverThumbWidth, kCoverThumbHeight);
            lv_obj_align(ph, LV_ALIGN_TOP_MID, 0, 2);
            lv_obj_set_style_radius(ph, 0, 0);
            lv_obj_set_style_border_width(ph, 1, 0);
            lv_obj_set_style_border_color(ph, lv_color_black(), 0);
            lv_obj_set_style_border_opa(ph, LV_OPA_40, 0);
            lv_obj_set_style_bg_opa(ph, LV_OPA_TRANSP, 0);
        }
    }
    MakeLabel(parent, "BOOT 退出 · 双击 BOOT 设置", LV_ALIGN_BOTTOM_MID, 0, -16);
}

void WeReadApp::DrawManageList(lv_obj_t* parent) {
    // 设置页（无标题）：双击 BOOT 进入/返回书架，拨轮上下选 3 项，按下执行
    static const char* kEntries[kManageEntryCount] = {"刷新书架", "清空缓存", "退出登录"};
    for (int i = 0; i < kManageEntryCount; i++) {
        lv_obj_t* box = MakeButtonRow(parent, kEntries[i], i == manage_selected_);
        lv_obj_align(box, LV_ALIGN_TOP_MID, 0, 240 + i * 72);
    }
    MakeLabel(parent, "双击 BOOT 返回书架", LV_ALIGN_BOTTOM_MID, 0, -16);
}

void WeReadApp::DrawQr(lv_obj_t* parent) {
    MakeLabel(parent, "打开微信扫一扫登录", LV_ALIGN_TOP_MID, 0, 10);
    if (qr_image_ != nullptr && qr_image_->dsc() != nullptr) {
        lv_obj_t* img = lv_image_create(parent);
        lv_image_set_src(img, qr_image_->dsc());
        lv_obj_align(img, LV_ALIGN_CENTER, 0, 0);
    } else {
        MakeLabel(parent, "二维码生成失败", LV_ALIGN_CENTER, 0, 0);
    }
    MakeLabel(parent, "登录后自动继续 · BOOT 返回首页", LV_ALIGN_BOTTOM_MID, 0, -16);
}

void WeReadApp::DrawDetail(lv_obj_t* parent) {
    if (!detail_loaded_) {
        DrawBusy(parent, "详情数据不可用", nullptr, false);
        return;
    }
    // 左侧封面（100x138 缩略图），右侧书名/作者
    const std::string bookDir = WeReadStore::bookDirectory(pending_book_.bookId);
    if (detail_cover_book_[0] == '\0' || strcmp(detail_cover_book_, pending_book_.bookId) != 0) {
        detail_cover_.Release();
        detail_cover_.Load(WeReadStore::coverPath(bookDir));
        strncpy(detail_cover_book_, pending_book_.bookId, sizeof(detail_cover_book_) - 1);
        detail_cover_book_[sizeof(detail_cover_book_) - 1] = '\0';
    }
    if (detail_cover_.dsc() != nullptr) {
        lv_obj_t* img = lv_image_create(parent);
        lv_image_set_src(img, detail_cover_.dsc());
        lv_obj_align(img, LV_ALIGN_TOP_LEFT, kSidePad * 2, 12);
    } else {
        lv_obj_t* ph = lv_obj_create(parent);
        lv_obj_set_size(ph, kCoverThumbWidth, kCoverThumbHeight);
        lv_obj_align(ph, LV_ALIGN_TOP_LEFT, kSidePad * 2, 12);
        lv_obj_set_style_radius(ph, 0, 0);
        lv_obj_set_style_border_width(ph, 1, 0);
        lv_obj_set_style_border_opa(ph, LV_OPA_40, 0);
        lv_obj_set_style_bg_opa(ph, LV_OPA_TRANSP, 0);
    }

    // 书名：固定两行高度（2×行高）+ LONG_DOT，超宽自动以 … 截断。
    // 默认 LONG_WRAP 高度自适应会让超长书名向下生长，压到作者/评分行。
    const int title_line_h =
        lv_obj_get_style_text_font(parent, LV_PART_MAIN)->line_height;
    lv_obj_t* title = MakeLabel(parent, detail_.title, LV_ALIGN_TOP_LEFT, kCoverThumbWidth + kSidePad * 4, 20,
                                LV_TEXT_ALIGN_LEFT, LV_HOR_RES - kCoverThumbWidth - kSidePad * 6);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_obj_set_height(title, title_line_h * 2);
    LV_UNUSED(title);
    char author[128];
    snprintf(author, sizeof(author), "%s", detail_.author);
    MakeLabel(parent, author, LV_ALIGN_TOP_LEFT, kCoverThumbWidth + kSidePad * 4, 96, LV_TEXT_ALIGN_LEFT,
              LV_HOR_RES - kCoverThumbWidth - kSidePad * 6);
    // 评分/字数
    char meta[96] = {};
    if (detail_.newRating > 0) {
        snprintf(meta, sizeof(meta), "评分 %.1f · %lu 字", detail_.newRating / 10.0f,
                 (unsigned long)detail_.totalWords);
    }
    MakeLabel(parent, meta, LV_ALIGN_TOP_LEFT, kCoverThumbWidth + kSidePad * 4, 130, LV_TEXT_ALIGN_LEFT,
              LV_HOR_RES - kCoverThumbWidth - kSidePad * 6);

    // 动作列表（查看简介/阅读/缓存整书）：整书 EPUB 已生成时第 3 项显示"已缓存"
    const bool bookCached = WeReadStore::bookCached(pending_book_);
    const char* kActions[kDetailActionCount] = {"查看简介", "阅读", bookCached ? "已缓存" : "缓存整书"};
    for (int i = 0; i < kDetailActionCount; i++) {
        lv_obj_t* box = MakeButtonRow(parent, kActions[i], i == detail_selected_);
        lv_obj_align(box, LV_ALIGN_BOTTOM_MID, 0, -48 - (kDetailActionCount - 1 - i) * 66);
    }
    MakeLabel(parent, "BOOT 返回书架", LV_ALIGN_BOTTOM_MID, 0, -16);
}

void WeReadApp::DrawIntroduction(lv_obj_t* parent) {
    MakeLabel(parent, "简介", LV_ALIGN_TOP_MID, 0, 8);
    if (detail_intro_.empty()) {
        MakeLabel(parent, "（暂无简介）", LV_ALIGN_CENTER, 0, 0);
        MakeLabel(parent, "BOOT 返回", LV_ALIGN_BOTTOM_MID, 0, -16);
        return;
    }
    constexpr int kCharsPerPage = 280;
    const size_t start = (size_t)intro_page_ * kCharsPerPage;
    const size_t end = (start + kCharsPerPage < detail_intro_.size()) ? start + kCharsPerPage : detail_intro_.size();
    const std::string page = detail_intro_.substr(start, end - start);
    MakeLabel(parent, page.c_str(), LV_ALIGN_TOP_LEFT, kSidePad * 2, 48, LV_TEXT_ALIGN_LEFT,
              LV_HOR_RES - kSidePad * 4);
    char pageIndicator[48];
    snprintf(pageIndicator, sizeof(pageIndicator), "第 %d / %d 页", intro_page_ + 1, intro_page_count_);
    MakeLabel(parent, pageIndicator, LV_ALIGN_BOTTOM_MID, 0, -16);
}

void WeReadApp::DrawDownloading(lv_obj_t* parent) {
    progress_shown_stage_ = -1;  // 屏幕重建后强制刷新一次（缓存的是已显示值）
    progress_stage_ = MakeLabel(parent, "阶段 1/4 · 缓存章节", LV_ALIGN_CENTER, 0, -60);
    progress_count_ = MakeLabel(parent, "0 / 0", LV_ALIGN_CENTER, 0, -10);
    progress_bar_ = lv_bar_create(parent);
    lv_obj_set_size(progress_bar_, LV_HOR_RES - kSidePad * 12, 16);
    lv_obj_align(progress_bar_, LV_ALIGN_CENTER, 0, 40);
    lv_bar_set_range(progress_bar_, 0, 100);
    lv_bar_set_value(progress_bar_, 0, LV_ANIM_OFF);
    MakeLabel(parent, "BOOT 键取消", LV_ALIGN_BOTTOM_MID, 0, -16);
    RefreshProgress();
}

void WeReadApp::DrawError(lv_obj_t* parent) {
    MakeLabel(parent, "出错了", LV_ALIGN_TOP_MID, 0, 60);
    MakeLabel(parent, ErrorMessage(), LV_ALIGN_CENTER, 0, -20, LV_TEXT_ALIGN_CENTER, LV_HOR_RES - kSidePad * 8);
    MakeLabel(parent, "按下重试 · BOOT 返回书架", LV_ALIGN_BOTTOM_MID, 0, -16);
}

void WeReadApp::DrawNotice(lv_obj_t* parent, const char* title, const char* subtitle) {
    MakeLabel(parent, title, LV_ALIGN_CENTER, 0, -40);
    if (subtitle != nullptr && subtitle[0] != '\0') {
        MakeLabel(parent, subtitle, LV_ALIGN_CENTER, 0, 20, LV_TEXT_ALIGN_CENTER, LV_HOR_RES - kSidePad * 8);
    }
    MakeLabel(parent, "按下继续", LV_ALIGN_BOTTOM_MID, 0, -16);
}

void WeReadApp::DrawSyncChoice(lv_obj_t* parent) {
    MakeLabel(parent, "阅读进度不一致", LV_ALIGN_TOP_MID, 0, 12);

    char localBuf[64];
    snprintf(localBuf, sizeof(localBuf), "本机 %.1f%%", sync_local_fraction_ * 100.0f);
    char remoteBuf[64];
    snprintf(remoteBuf, sizeof(remoteBuf), "云端 %.1f%%", op_sync_remote_permille_.load() / 10.0f);
    char both[144];
    snprintf(both, sizeof(both), "%s　·　%s", localBuf, remoteBuf);
    MakeLabel(parent, both, LV_ALIGN_TOP_MID, 0, 70);

    static const char* kChoices[kSyncChoiceCount] = {"下载云端进度到本机", "上传本机进度到云端"};
    for (int i = 0; i < kSyncChoiceCount; i++) {
        lv_obj_t* box = MakeButtonRow(parent, kChoices[i], i == sync_selected_);
        lv_obj_align(box, LV_ALIGN_TOP_MID, 0, 140 + i * 76);
    }
    MakeLabel(parent, "上传会同时上报本次阅读时长", LV_ALIGN_BOTTOM_MID, 0, -44,
              LV_TEXT_ALIGN_CENTER, LV_HOR_RES - kSidePad * 4);
    MakeLabel(parent, "按下确认 · BOOT 返回", LV_ALIGN_BOTTOM_MID, 0, -16);
}

void WeReadApp::DrawSyncNotice(lv_obj_t* parent) {
    const char* title = "进度已是最新";
    const char* subtitle = "无需同步";
    switch (sync_notice_kind_) {
        case SyncNoticeKind::UpToDate:
            break;
        case SyncNoticeKind::Applied:
            title = "已应用云端进度";
            subtitle = "阅读位置已跳转";
            break;
        case SyncNoticeKind::Uploaded:
            title = "已上传本机进度";
            subtitle = "阅读时长已一并上报";
            break;
        case SyncNoticeKind::RemoteUnavailable:
            title = "云端进度不可用";
            subtitle = "保持当前阅读位置";
            break;
    }
    DrawNotice(parent, title, subtitle);
}

void WeReadApp::DrawBrowse(lv_obj_t* parent) {
    MakeLabel(parent, BrowseTabTitle(), LV_ALIGN_TOP_MID, 0, 6);
    const int count = BrowseItemCount();
    if (count == 0) {
        MakeLabel(parent, "（暂无内容）", LV_ALIGN_CENTER, 0, 0);
        MakeLabel(parent, "上/下拨切换标签 · BOOT 返回", LV_ALIGN_BOTTOM_MID, 0, -16);
        return;
    }
    // 6 行窗口滚动：行高 96，步进 100
    for (int row = 0; row < kBrowseVisibleRows; row++) {
        const int index = browse_top_ + row;
        if (index >= count) break;
        char preview[kBrowsePreviewBytes + 1] = {};
        char meta[96] = {};
        if (!ReadBrowseRow(index, preview, sizeof(preview), meta, sizeof(meta))) continue;
        lv_obj_t* box = MakeBrowseRow(parent, preview, meta, index == browse_selected_);
        lv_obj_align(box, LV_ALIGN_TOP_LEFT, kSidePad * 2, 44 + row * 100);
    }
    char hint[64];
    snprintf(hint, sizeof(hint), "%d/%d · BOOT 返回", browse_selected_ + 1, count);
    MakeLabel(parent, "顶格继续上/下拨可切换标签", LV_ALIGN_BOTTOM_MID, 0, -48);
    MakeLabel(parent, hint, LV_ALIGN_BOTTOM_MID, 0, -16);
}

void WeReadApp::DrawBrowseText(lv_obj_t* parent) {
    MakeLabel(parent, BrowseTabTitle(), LV_ALIGN_TOP_MID, 0, 6);
    char meta[256] = {};
    if (browse_record_.chapter[0] != '\0' || browse_record_.author[0] != '\0') {
        const bool both = browse_record_.chapter[0] != '\0' && browse_record_.author[0] != '\0';
        snprintf(meta, sizeof(meta), "%s%s%s", browse_record_.chapter, both ? " · " : "", browse_record_.author);
        MakeLabel(parent, meta, LV_ALIGN_TOP_LEFT, kSidePad * 2, 44, LV_TEXT_ALIGN_LEFT, LV_HOR_RES - kSidePad * 4);
    }

    const std::string text = BrowseTextPageText(browse_text_page_);
    if (text.empty()) {
        MakeLabel(parent, "（无正文）", LV_ALIGN_CENTER, 0, 0);
    } else {
        MakeLabel(parent, text.c_str(), LV_ALIGN_TOP_LEFT, kSidePad * 2, 92, LV_TEXT_ALIGN_LEFT,
                  LV_HOR_RES - kSidePad * 4);
    }

    char footer[96];
    if (browse_text_truncated_ && browse_text_page_ + 1 == browse_text_pages_) {
        snprintf(footer, sizeof(footer), "第 %d/%d 页 · 内容过长已截断", browse_text_page_ + 1, browse_text_pages_);
    } else {
        snprintf(footer, sizeof(footer), "第 %d/%d 页", browse_text_page_ + 1, browse_text_pages_);
    }
    MakeLabel(parent, footer, LV_ALIGN_BOTTOM_MID, 0, -48);
    MakeLabel(parent, "上/下拨翻页 · 按下或 BOOT 返回", LV_ALIGN_BOTTOM_MID, 0, -16);
}

void WeReadApp::RefreshProgress() {
    if (progress_bar_ == nullptr) return;
    const auto stage = static_cast<WeReadClient::Operation::ProgressStage>(op_stage_.load());
    const int stageIdx = (int)stage > 3 ? 0 : (int)stage;
    const uint32_t completed = op_completed_.load();
    const uint32_t total = op_total_.load();
    // 数值无变化时跳过：lv_label_set_text 即使文本相同也会失效重绘，
    // 200ms 一次的整屏 e-paper flush 会饿死 IDLE/音频任务（task_wdt、AFE 缓冲满）
    if (stageIdx == progress_shown_stage_ && completed == progress_shown_completed_ &&
        total == progress_shown_total_) {
        return;
    }
    progress_shown_stage_ = stageIdx;
    progress_shown_completed_ = completed;
    progress_shown_total_ = total;
    static const char* kStageNames[] = {"缓存章节", "准备资源", "下载图片", "打包书籍"};
    char stageBuf[64];
    snprintf(stageBuf, sizeof(stageBuf), "阶段 %d/4 · %s", stageIdx + 1, kStageNames[stageIdx]);
    lv_label_set_text(progress_stage_, stageBuf);

    char countBuf[48];
    snprintf(countBuf, sizeof(countBuf), "%lu / %lu", (unsigned long)completed, (unsigned long)total);
    lv_label_set_text(progress_count_, countBuf);
    lv_bar_set_value(progress_bar_, total > 0 ? (int)((uint64_t)completed * 100 / total) : 0, LV_ANIM_OFF);
}

}  // namespace weread
