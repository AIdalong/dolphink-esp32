#pragma once

// 精简 EPUB 解析器（新写，CrossMux 无对应物；见 port-weread-to-epaper-xiaozhi.md）：
//   zip 中央目录 → META-INF/container.xml → OPF manifest/spine。
// 不引入 XML 库：元素/属性用 strstr 级扫描，足以处理微信读书整书缓存产物
// （WeReadClient packageBook 生成的 OEBPS/content.opf）与常规 EPUB。
//
// 内存策略：OPF/单章 XHTML 短暂驻留 heap（S3 有 PSRAM，单条目上限 4MB）；
// 章节纯文本逐章落盘缓存到 /sdcard/weread/epub-cache/<fnv1a>/ch_NNNN.txt，
// 重复打开同一本书时直接命中缓存。

#include <string>
#include <vector>

#include "ZipFile.h"

class EpubLiteReader {
public:
    static constexpr size_t kMaxEntryBytes = 4 * 1024 * 1024;  // 单条目解压上限
    static constexpr int kMaxChapters = 2048;

    bool open(const std::string& path);
    void close();

    bool isOpen() const { return open_; }
    const std::string& title() const { return title_; }
    int chapterCount() const { return static_cast<int>(spine_.size()); }

    // 第 index 章在 zip 内的路径（微信读书产物形如 OEBPS/ch000012.xhtml）。
    // 用于把章号反查回 toc 序号：spine 顺序与 toc 顺序一致，但可能存在跳章，
    // 因此序号必须从文件名解析而不是直接取下标。
    bool spineHref(int index, std::string& out) const;

    // 加载第 index 章的纯文本（命中逐章缓存直接读；否则解压 + 剥 XHTML + 写缓存）。
    bool loadChapterText(int index, std::string& out);

private:
    bool readEntry(const std::string& name, std::string& out);
    bool parseContainer(std::string& opfPath);
    bool parseOpf(const std::string& data);
    std::string cacheDir() const;
    std::string chapterCachePath(int index) const;

    ZipFile zip_;
    bool open_ = false;
    std::string filePath_;
    std::string title_;
    std::string opfDir_;               // OPF 所在目录（含结尾 '/'）
    std::vector<std::string> spine_;   // zip 内 XHTML 路径（spine 顺序）
};

// XHTML → 纯文本：丢弃所有标签；<style>/<script>/<head>/<title> 整块丢弃；
// 块级标签转换行；解码常见命名实体与数字实体；源文本空白折叠为单空格
//（换行只由块级标签产生），段间多空行折叠为单个换行。
bool stripXhtmlToText(const char* src, size_t len, std::string& out);
