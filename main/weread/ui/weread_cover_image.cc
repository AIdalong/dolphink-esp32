#include "weread_cover_image.h"

#include <esp_heap_caps.h>
#include <cstdio>
#include <cstring>

#include "../../compat/Logging.h"

namespace weread {

namespace {

uint16_t GrayTo565(uint8_t gray) {
    // 灰度 → RGB565（灰度下 r=g=b，量化到 5/6/5 位）
    const uint16_t r = gray >> 3;
    const uint16_t g = gray >> 2;
    const uint16_t b = gray >> 3;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

uint16_t ReadU16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t ReadU32(const uint8_t* p) { return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)); }
int32_t ReadS32(const uint8_t* p) { return (int32_t)ReadU32(p); }

}  // namespace

CoverImage::~CoverImage() { Release(); }

void CoverImage::Release() {
    if (data_ != nullptr) {
        heap_caps_free(data_);
        data_ = nullptr;
    }
    // 同步清掉描述符：dsc() 由 loaded_ 守卫，这里兜底保证释放后描述符不留旧值。
    dsc_ = {};
    loaded_ = false;
}

bool CoverImage::Load(const std::string& path) {
    Release();

    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) {
        LOG_ERR("CV", "open fail: %s", path.c_str());
        return false;
    }

    // 1-bit 封面 BMP 全文件只有几 KB：一次读入内存再解析，
    // 避免逐行 fread（旧实现每张 160+ 次碎 IO，翻页时 9 张串行放大了卡顿）。
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    const long fileSize = ftell(f);
    if (fileSize < 54 || fileSize > 256 * 1024 || fseek(f, 0, SEEK_SET) != 0) {
        LOG_ERR("CV", "bad size %ld: %s", fileSize, path.c_str());
        fclose(f);
        return false;
    }
    const size_t fileBytes = (size_t)fileSize;
    uint8_t* file = (uint8_t*)heap_caps_malloc(fileBytes, MALLOC_CAP_SPIRAM);
    if (file == nullptr) file = (uint8_t*)heap_caps_malloc(fileBytes, MALLOC_CAP_8BIT);
    if (file == nullptr || fread(file, 1, fileBytes, f) != fileBytes) {
        if (file != nullptr) heap_caps_free(file);
        fclose(f);
        return false;
    }
    fclose(f);

    // BMP 文件头 14 字节 + DIB 头 40 字节
    if (file[0] != 'B' || file[1] != 'M') {
        heap_caps_free(file);
        return false;
    }
    const uint32_t dibSize = ReadU32(file + 14);
    const int32_t widthRaw = ReadS32(file + 18);
    const int32_t heightRaw = ReadS32(file + 22);
    const uint16_t bpp = ReadU16(file + 28);
    const uint32_t clrUsed = dibSize >= 46 ? ReadU32(file + 46) : 0;

    // DIB 头至少 40 字节且不得越出文件（防 32 位回绕产生假偏移）
    if (dibSize < 40 || 14 + (size_t)dibSize > fileBytes) {
        heap_caps_free(file);
        return false;
    }

    if (widthRaw <= 0 || heightRaw == 0 || (bpp != 1 && bpp != 2 && bpp != 8 && bpp != 24)) {
        LOG_ERR("CV", "unsupported bmp %dx%d bpp=%u", (int)widthRaw, (int)heightRaw, (unsigned)bpp);
        heap_caps_free(file);
        return false;
    }
    const bool topDown = heightRaw < 0;
    const int width = widthRaw;
    const int height = topDown ? -heightRaw : heightRaw;
    // 封面尺寸护栏：防止异常文件撑爆 PSRAM（140x194 缩略图 RGB565 约 54KB）
    if (width > 480 || height > 800 || (int64_t)width * height > 480 * 800) {
        LOG_ERR("CV", "cover too large %dx%d", width, height);
        heap_caps_free(file);
        return false;
    }

    // 调色板（bpp<=8）：紧跟 DIB 头之后，每项 4 字节 BGRx
    uint8_t palette[256][4] = {};
    uint32_t paletteEntries = 0;
    if (bpp <= 8) {
        paletteEntries = clrUsed == 0 ? (1u << bpp) : clrUsed;
        const size_t palettePos = 14 + (size_t)dibSize;
        if (paletteEntries > 256 || palettePos + (size_t)paletteEntries * 4 > fileBytes) {
            heap_caps_free(file);
            return false;
        }
        for (uint32_t i = 0; i < paletteEntries; i++) {
            memcpy(palette[i], file + palettePos + i * 4, 4);
        }
    }

    const size_t rowBytes = ((size_t)bpp * width + 31) / 32 * 4;
    const size_t pixelCount = (size_t)width * height;
    const size_t outBytes = pixelCount * 2;  // RGB565
    const size_t pixelPos = 14 + (size_t)dibSize + (size_t)paletteEntries * 4;
    if (pixelPos + rowBytes * (size_t)height > fileBytes) {
        LOG_ERR("CV", "truncated bmp: %s", path.c_str());
        heap_caps_free(file);
        return false;
    }

    uint8_t* out = (uint8_t*)heap_caps_malloc(outBytes, MALLOC_CAP_SPIRAM);
    if (out == nullptr) out = (uint8_t*)heap_caps_malloc(outBytes, MALLOC_CAP_8BIT);
    if (out == nullptr) {
        LOG_ERR("CV", "OOM %u bytes", (unsigned)outBytes);
        heap_caps_free(file);
        return false;
    }
    auto* out16 = (uint16_t*)out;

    for (int y = 0; y < height; y++) {
        const uint8_t* row = file + pixelPos + (size_t)y * rowBytes;
        // BMP 行序默认自底向上
        const int outY = topDown ? y : (height - 1 - y);
        uint16_t* dst = out16 + (size_t)outY * width;
        for (int x = 0; x < width; x++) {
            uint8_t gray;
            if (bpp == 8) {
                const uint8_t idx = row[x];
                gray = (uint8_t)((palette[idx][0] * 11 + palette[idx][1] * 59 + palette[idx][2] * 30) / 100);
            } else if (bpp == 1) {
                const uint8_t bit = (row[x >> 3] >> (7 - (x & 7))) & 1;
                gray = bit ? 255 : 0;
            } else if (bpp == 2) {
                const uint8_t code = (row[x >> 2] >> (6 - 2 * (x & 3))) & 3;
                // 自产 2-bit 灰度：0 最黑，3 最白
                gray = (uint8_t)(code * 85);
            } else {  // 24
                const size_t o = (size_t)x * 3;
                gray = (uint8_t)((row[o] * 11 + row[o + 1] * 59 + row[o + 2] * 30) / 100);
            }
            dst[x] = GrayTo565(gray);
        }
    }
    heap_caps_free(file);

    data_ = out;
    dsc_ = {};
    dsc_.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc_.header.cf = LV_COLOR_FORMAT_RGB565;
    dsc_.header.w = width;
    dsc_.header.h = height;
    dsc_.header.stride = width * 2;
    dsc_.data = data_;
    dsc_.data_size = outBytes;
    loaded_ = true;
    LOG_INF("CV", "loaded %s %dx%d", path.c_str(), width, height);
    return true;
}

}  // namespace weread
