#include "weread_qr.h"

#include <esp_heap_caps.h>
#include <cstring>

#include "../../compat/Logging.h"
#include "../vendor/qrcode/qrcode.h"

namespace weread {

QrImage::~QrImage() { Release(); }

void QrImage::Release() {
    if (data_ != nullptr) {
        heap_caps_free(data_);
        data_ = nullptr;
    }
    ok_ = false;
}

bool QrImage::Render(const char* url) {
    Release();
    if (url == nullptr || url[0] == '\0')
        return false;

    // 从 v4 起逐级尝试（ECC_LOW 容量最大），登录 URL 一般 100~250 字节。
    // 注意：ricmoo 库的 qrcode_initBytes 不校验数据是否超容量（见 qrcode.c 的
    // "@TODO: Return error if data is too big"），超长时会静默生成坏码——定位角
    // 正常但数据区比特流损坏，扫码器识别到码却解不出来。必须先按标准 QR
    // byte 模式 + ECC_LOW 容量表（v1..v40）自选最小可用版本，再交给库编码。
    static const uint16_t kByteCapLow[40] = {
        17,   32,   53,   78,   106,  134,  154,  192,  224,  274,   // v1..v10
        318,  370,  428,  461,  523,  589,  644,  718,  792,  858,   // v11..v20
        929,  1003, 1091, 1171, 1273, 1367, 1465, 1528, 1628, 1732,  // v21..v30
        1840, 1952, 2068, 2188, 2303, 2431, 2563, 2699, 2809, 3057,  // v31..v40
    };
    const size_t url_len = strlen(url);
    int min_version = 1;
    while (min_version <= 40 && kByteCapLow[min_version - 1] < url_len)
        min_version++;
    if (min_version > 40) {
        LOG_ERR("QR", "url too long: %u bytes", (unsigned)url_len);
        return false;
    }

    QRCode qrcode = {};
    uint8_t* modules = nullptr;
    int version = 0;
    for (int v = min_version; v <= 25; v++) {
        modules = (uint8_t*)heap_caps_malloc(qrcode_getBufferSize(v), MALLOC_CAP_8BIT);
        if (modules == nullptr)
            return false;
        if (qrcode_initText(&qrcode, modules, v, ECC_LOW, url) == 0) {
            version = v;
            break;
        }
        heap_caps_free(modules);
        modules = nullptr;
    }
    if (version == 0) {
        LOG_ERR("QR", "url too long: %u", (unsigned)strlen(url));
        return false;
    }

    // 模块数 + 4 静区，放大到 ~340px 屏宽级别
    const int m = qrcode.size;  // e.g. v10 → 57
    const int quiet = 2;
    int scale = 340 / (m + quiet * 2);
    if (scale < 3)
        scale = 3;
    if (scale > 8)
        scale = 8;
    const int size = (m + quiet * 2) * scale;

    const size_t outBytes = (size_t)size * size * 2;
    data_ = (uint8_t*)heap_caps_malloc(outBytes, MALLOC_CAP_SPIRAM);
    if (data_ == nullptr)
        data_ = (uint8_t*)heap_caps_malloc(outBytes, MALLOC_CAP_8BIT);
    if (data_ == nullptr) {
        heap_caps_free(modules);
        LOG_ERR("QR", "OOM %u", (unsigned)outBytes);
        return false;
    }
    auto* out16 = (uint16_t*)data_;
    for (int i = 0; i < size * size; i++)
        out16[i] = 0xFFFF;  // 白底

    for (int my = 0; my < m; my++) {
        for (int mx = 0; mx < m; mx++) {
            if (!qrcode_getModule(&qrcode, mx, my))
                continue;
            const int baseX = (mx + quiet) * scale;
            const int baseY = (my + quiet) * scale;
            for (int dy = 0; dy < scale; dy++) {
                uint16_t* row = out16 + (size_t)(baseY + dy) * size + baseX;
                for (int dx = 0; dx < scale; dx++)
                    row[dx] = 0x0000;
            }
        }
    }
    // 排查扫码问题：dump 模块矩阵（'#'=黑 '.'=白），供 PC 端重建验证生成数据是否正确。
    // 必须在释放 modules 前输出。日志量约 m 行，验证完可关掉。
#ifndef WEREAD_QR_DUMP_MODULES
#define WEREAD_QR_DUMP_MODULES 1
#endif
#if WEREAD_QR_DUMP_MODULES
    {
        char line[152];
        for (int my = 0; my < m; my++) {
            for (int mx = 0; mx < m && mx < 149; mx++)
                line[mx] = qrcode_getModule(&qrcode, mx, my) ? '#' : '.';
            line[m > 149 ? 149 : m] = '\0';
            ESP_LOGI("wr:QR", "ROW %02d %s", my, line);
        }
    }
#endif
    heap_caps_free(modules);
    // 排查扫码问题：输出渲染参数，模块数过高（点距太小）会难以识别
    LOG_INF("QR", "rendered version=%d modules=%d scale=%d size=%d", version, m, scale, size);

    dsc_ = {};
    dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    dsc_.header.w = size;
    dsc_.header.h = size;
    dsc_.header.stride = size * 2;
    dsc_.data = data_;
    dsc_.data_size = outBytes;
    ok_ = true;
    LOG_INF("QR", "rendered v%d %dx%d modules", version, m, m);
    return true;
}

}  // namespace weread
