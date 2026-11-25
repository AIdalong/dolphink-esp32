#include "epub_lite.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctype.h>

#include "../compat/HalStorage.h"
#include "../compat/Logging.h"

namespace {

bool startsWith(const char* s, size_t len, size_t pos, const char* prefix) {
    const size_t plen = strlen(prefix);
    return pos + plen <= len && memcmp(s + pos, prefix, plen) == 0;
}

// 在 [begin, end) 范围内查找 name="value" 属性，value 写入 out。
bool findAttr(const char* data, size_t len, size_t begin, size_t end, const char* name, std::string& out) {
    char pat[40];
    snprintf(pat, sizeof(pat), "%s=\"", name);
    const size_t patLen = strlen(pat);
    if (patLen >= sizeof(pat)) return false;
    for (size_t i = begin; i + patLen < end; ++i) {
        if (data[i] != pat[0]) continue;
        if (memcmp(data + i, pat, patLen) != 0) continue;
        const size_t vstart = i + patLen;
        const void* q = memchr(data + vstart, '"', end - vstart);
        if (q == nullptr) return false;
        const size_t vend = vstart + static_cast<size_t>(static_cast<const char*>(q) - (data + vstart));
        out.assign(data + vstart, vend - vstart);
        return true;
    }
    return false;
}

// 取 [begin, end) 内的标签体（<tag ...>gt</tag> 中间部分），写入 out。
bool findElementText(const std::string& data, const char* openTag, const char* closeTag, std::string& out) {
    const size_t o = data.find(openTag);
    if (o == std::string::npos) return false;
    const size_t gt = data.find('>', o);
    if (gt == std::string::npos) return false;
    const size_t c = data.find(closeTag, gt + 1);
    if (c == std::string::npos || c <= gt + 1) return false;
    out.assign(data, gt + 1, c - gt - 1);
    return true;
}

std::string urlDecode(const std::string& in) {
    if (in.find('%') == std::string::npos) return in;
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            const int hi = hexVal(in[i + 1]);
            const int lo = hexVal(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

// 解析 href：URL 解码、去 fragment、相对 OPF 目录补前缀、去 zip 根前导 '/'。
std::string resolveHref(const std::string& opfDir, const std::string& href) {
    std::string decoded = urlDecode(href);
    const size_t hash = decoded.find('#');
    if (hash != std::string::npos) decoded.resize(hash);
    while (!decoded.empty() && decoded[0] == '/') decoded.erase(0, 1);
    if (decoded.empty() || opfDir.empty()) return decoded;
    return opfDir + decoded;
}

bool isHtmlMediaType(const std::string& mt) {
    return mt.find("html") != std::string::npos;  // application/xhtml+xml / text/html
}

bool isBlockTag(const char* name, size_t len) {
    static const char* kBlocks[] = {"p", "div", "br", "hr", "h1", "h2", "h3", "h4", "h5", "h6",
                                    "li", "tr", "td", "th", "table", "ul", "ol", "dl", "dd", "dt",
                                    "blockquote", "section", "article", "header", "footer",
                                    "figure", "figcaption", "main", "nav", "aside", "pre", "center"};
    for (const char* b : kBlocks) {
        if (strlen(b) == len && memcmp(b, name, len) == 0) return true;
    }
    return false;
}

bool isSkipTag(const char* name, size_t len) {  // 标签内容整块丢弃
    static const char* kSkip[] = {"style", "script", "head", "title"};
    for (const char* s : kSkip) {
        if (strlen(s) == len && memcmp(s, name, len) == 0) return true;
    }
    return false;
}

// 实体解码：src[0] == '&'。成功时 consumed 为消耗字节数、codepoint 为码点。
bool decodeEntity(const char* src, size_t len, size_t& consumed, uint32_t& codepoint) {
    if (len < 3) return false;
    if (src[1] == '#') {
        size_t i = 2;
        bool hex = false;
        if (i < len && (src[i] == 'x' || src[i] == 'X')) {
            hex = true;
            ++i;
        }
        uint32_t value = 0;
        while (i < len && src[i] != ';') {
            const int d = hex ? (isdigit((unsigned char)src[i]) ? src[i] - '0'
                                 : (tolower((unsigned char)src[i]) - 'a' >= 0 &&
                                            tolower((unsigned char)src[i]) - 'a' < 6
                                        ? tolower((unsigned char)src[i]) - 'a' + 10
                                        : -1))
                              : (isdigit((unsigned char)src[i]) ? src[i] - '0' : -1);
            if (d < 0) return false;
            value = value * (hex ? 16 : 10) + static_cast<uint32_t>(d);
            if (value > 0x10FFFF) return false;
            ++i;
        }
        if (i >= len || src[i] != ';' || i <= 2) return false;
        consumed = i + 1;
        codepoint = value;
        return true;
    }
    static const struct {
        const char* name;
        uint32_t cp;
    } kNamed[] = {
        {"amp;", '&'},         {"lt;", '<'},    {"gt;", '>'},    {"quot;", '"'},
        {"apos;", '\''},       {"nbsp;", ' '},  {"hellip;", 0x2026}, {"mdash;", 0x2014},
        {"ndash;", 0x2013},    {"ldquo;", 0x201C}, {"rdquo;", 0x201D}, {"lsquo;", 0x2018},
        {"rsquo;", 0x2019},    {"middot;", 0xB7},
    };
    for (const auto& n : kNamed) {
        const size_t nl = strlen(n.name);
        if (len - 1 >= nl && memcmp(src + 1, n.name, nl) == 0) {
            consumed = 1 + nl;
            codepoint = n.cp;
            return true;
        }
    }
    return false;
}

void appendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

}  // namespace

bool stripXhtmlToText(const char* src, size_t len, std::string& out) {
    if (src == nullptr) return false;
    out.clear();
    out.reserve(len);

    char skipTag[16] = {};
    size_t skipTagLen = 0;
    bool inSkip = false;
    bool pendingNewline = false;
    bool lastSpace = true;  // 折叠空白：行首/重复空格不输出

    auto flushPending = [&]() {
        if (pendingNewline) {
            out.push_back('\n');
            pendingNewline = false;
        }
    };

    size_t i = 0;
    while (i < len) {
        const char c = src[i];
        if (c == '<') {
            if (startsWith(src, len, i, "<!--")) {  // 注释：扫到 "-->"
                size_t j = i + 4;
                while (j + 2 < len && !(src[j] == '-' && src[j + 1] == '-' && src[j + 2] == '>')) ++j;
                i = (j + 2 < len) ? j + 3 : len;
                continue;
            }
            size_t j = i + 1;
            bool closing = false;
            if (j < len && src[j] == '/') {
                closing = true;
                ++j;
            }
            const size_t nameStart = j;
            while (j < len && (isalnum((unsigned char)src[j]) || src[j] == ':')) ++j;
            const size_t nameLen = j - nameStart;
            if (nameLen == 0) {  // '<' 后不是标签（如 "a < b"）→ 保留字符
                flushPending();
                out.push_back('<');
                lastSpace = false;
                ++i;
                continue;
            }
            // 跳到标签结束（引号感知，属性值里可能含 '>'）
            size_t k = j;
            char quote = 0;
            while (k < len) {
                const char kc = src[k];
                if (quote != 0) {
                    if (kc == quote) quote = 0;
                } else if (kc == '"' || kc == '\'') {
                    quote = kc;
                } else if (kc == '>') {
                    break;
                }
                ++k;
            }
            i = (k < len) ? k + 1 : len;

            if (inSkip) {
                if (closing && nameLen == skipTagLen && memcmp(src + nameStart, skipTag, nameLen) == 0) {
                    inSkip = false;
                }
                continue;
            }
            if (isSkipTag(src + nameStart, nameLen)) {
                if (!closing) {
                    inSkip = true;
                    skipTagLen = nameLen < sizeof(skipTag) ? nameLen : sizeof(skipTag) - 1;
                    memcpy(skipTag, src + nameStart, skipTagLen);
                }
                continue;
            }
            if (isBlockTag(src + nameStart, nameLen)) pendingNewline = true;
            continue;
        }
        if (inSkip) {
            ++i;
            continue;
        }
        if (c == '&') {
            size_t consumed = 0;
            uint32_t cp = 0;
            if (decodeEntity(src + i, len - i, consumed, cp)) {
                if (cp == ' ') {
                    if (!lastSpace) {
                        out.push_back(' ');
                        lastSpace = true;
                    }
                } else {
                    flushPending();
                    appendUtf8(out, cp);
                    lastSpace = false;
                }
                i += consumed;
                continue;
            }
            flushPending();
            out.push_back('&');  // 未识别实体原样保留
            lastSpace = false;
            ++i;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            // 源文本空白折叠为单空格；换行由块级标签产生
            if (!lastSpace) {
                out.push_back(' ');
                lastSpace = true;
            }
            ++i;
            continue;
        }
        flushPending();
        out.push_back(c);
        lastSpace = false;
        ++i;
    }

    while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) out.pop_back();
    return true;
}

// ---------------------------------------------------------------------------
// EpubLiteReader
// ---------------------------------------------------------------------------

bool EpubLiteReader::open(const std::string& path) {
    close();
    filePath_ = path;

    if (!zip_.open(path)) {
        LOG_ERR("EPUB", "open zip failed: %s", path.c_str());
        return false;
    }

    std::string opfPath;
    if (!parseContainer(opfPath)) {
        close();
        return false;
    }

    std::string opfData;
    if (!readEntry(opfPath, opfData)) {
        close();
        return false;
    }

    const size_t slash = opfPath.rfind('/');
    opfDir_ = (slash == std::string::npos) ? std::string() : opfPath.substr(0, slash + 1);

    if (!parseOpf(opfData) || spine_.empty()) {
        LOG_ERR("EPUB", "no spine items in %s", opfPath.c_str());
        close();
        return false;
    }

    open_ = true;
    LOG_INF("EPUB", "opened %s: title='%s' chapters=%d", path.c_str(), title_.c_str(), chapterCount());
    return true;
}

bool EpubLiteReader::spineHref(int index, std::string& out) const {
    if (index < 0 || index >= static_cast<int>(spine_.size())) return false;
    out = spine_[index];
    return true;
}

void EpubLiteReader::close() {
    zip_.close();
    open_ = false;
    title_.clear();
    title_.shrink_to_fit();
    opfDir_.clear();
    opfDir_.shrink_to_fit();
    spine_.clear();
    spine_.shrink_to_fit();
    filePath_.clear();
    filePath_.shrink_to_fit();
}

bool EpubLiteReader::readEntry(const std::string& name, std::string& out) {
    size_t inflated = 0;
    if (!zip_.getInflatedFileSize(name.c_str(), &inflated) || inflated > kMaxEntryBytes) {
        LOG_ERR("EPUB", "entry too large or missing: %s (%zu)", name.c_str(), inflated);
        return false;
    }
    size_t size = 0;
    uint8_t* data = zip_.readFileToMemory(name.c_str(), &size);
    if (data == nullptr) {
        LOG_ERR("EPUB", "failed to extract: %s", name.c_str());
        return false;
    }
    out.assign(reinterpret_cast<const char*>(data), size);
    free(data);
    return true;
}

bool EpubLiteReader::parseContainer(std::string& opfPath) {
    std::string data;
    if (!readEntry("META-INF/container.xml", data)) return false;

    size_t pos = data.find("<rootfile");
    while (pos != std::string::npos) {
        const size_t tagEnd = data.find('>', pos);
        if (tagEnd == std::string::npos) break;
        if (findAttr(data.data(), data.size(), pos, tagEnd, "full-path", opfPath) && !opfPath.empty()) {
            return true;
        }
        pos = data.find("<rootfile", tagEnd);
    }
    LOG_ERR("EPUB", "container.xml: rootfile full-path not found");
    return false;
}

bool EpubLiteReader::parseOpf(const std::string& data) {
    findElementText(data, "<dc:title", "</dc:title>", title_);
    while (!title_.empty() && isspace((unsigned char)title_.back())) title_.pop_back();

    // manifest：收集 html 类条目 id → href
    std::vector<std::string> ids;
    std::vector<std::string> hrefs;
    size_t pos = 0;
    while ((pos = data.find("<item ", pos)) != std::string::npos) {
        const size_t tagEnd = data.find('>', pos);
        if (tagEnd == std::string::npos) break;
        std::string id, href, mt;
        findAttr(data.data(), data.size(), pos, tagEnd, "id", id);
        findAttr(data.data(), data.size(), pos, tagEnd, "href", href);
        findAttr(data.data(), data.size(), pos, tagEnd, "media-type", mt);
        if (!id.empty() && !href.empty() && isHtmlMediaType(mt)) {
            ids.push_back(std::move(id));
            hrefs.push_back(std::move(href));
        }
        pos = tagEnd;
    }

    // spine：按 itemref 顺序解析章节路径
    spine_.clear();
    pos = 0;
    while ((pos = data.find("<itemref", pos)) != std::string::npos) {
        const size_t tagEnd = data.find('>', pos);
        if (tagEnd == std::string::npos) break;
        std::string idref;
        findAttr(data.data(), data.size(), pos, tagEnd, "idref", idref);
        if (!idref.empty()) {
            for (size_t k = 0; k < ids.size(); ++k) {
                if (ids[k] == idref) {
                    spine_.push_back(resolveHref(opfDir_, hrefs[k]));
                    break;
                }
            }
            if (static_cast<int>(spine_.size()) >= kMaxChapters) break;
        }
        pos = tagEnd;
    }
    return !spine_.empty();
}

std::string EpubLiteReader::cacheDir() const {
    char hex[32];
    snprintf(hex, sizeof(hex), "%016llx",
             static_cast<unsigned long long>(ZipFile::fnvHash64(filePath_.data(), filePath_.size())));
    return std::string("/sdcard/weread/epub-cache/") + hex;
}

std::string EpubLiteReader::chapterCachePath(int index) const {
    char name[24];
    snprintf(name, sizeof(name), "/ch_%04d.txt", index);
    return cacheDir() + name;
}

bool EpubLiteReader::loadChapterText(int index, std::string& out) {
    if (!open_ || index < 0 || index >= chapterCount()) return false;

    // 1) 逐章明文缓存命中 → 直接读
    const std::string cachePath = chapterCachePath(index);
    if (Storage.exists(cachePath.c_str())) {
        HalFile f = Storage.open(cachePath.c_str(), O_RDONLY);
        if (f.isOpen()) {
            const size_t size = f.size();
            out.resize(size);
            if (size == 0 || f.read(out.data(), size) == static_cast<int>(size)) return true;
            out.clear();  // 缓存损坏 → 重新生成
        }
    }

    // 2) 解压 XHTML 并剥出纯文本
    std::string xhtml;
    if (!readEntry(spine_[static_cast<size_t>(index)], xhtml)) return false;
    if (!stripXhtmlToText(xhtml.data(), xhtml.size(), out)) return false;
    xhtml.clear();
    xhtml.shrink_to_fit();

    // 3) 写缓存（失败不影响本次阅读）
    Storage.ensureDirectoryExists(cacheDir().c_str());
    HalFile f = Storage.open(cachePath.c_str(), O_WRONLY | O_CREAT | O_TRUNC);
    if (f.isOpen() && !out.empty()) {
        f.write(reinterpret_cast<const uint8_t*>(out.data()), out.size());
        f.flush();
    }
    return true;
}
