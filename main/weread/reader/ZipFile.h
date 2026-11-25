#pragma once

// 精简版 zip 读取器（自 CrossMux lib/ZipFile 移植，只保留 EPUB 阅读所需路径）：
// - 中央目录定位（EOCD 扫描）+ 单条目定位；
// - 单条目解压到内存（stored / deflated），deflate 走 compat/InflateStream（tinfl）；
// - 条目名枚举（container.xml 定位用）。
// 裁掉：InflateReader 前缀探测、readFileToStream、批量尺寸查询、中央目录游标缓存。

#include "../compat/HalStorage.h"

#include <cstdint>
#include <string>
#include <string_view>

class ZipFile {
 public:
  struct FileStatSlim {
    uint16_t method;             // Compression method
    uint32_t compressedSize;     // Compressed size
    uint32_t uncompressedSize;   // Uncompressed size
    uint32_t localHeaderOffset;  // Offset of local file header
  };

  // FNV-1a 64-bit hash computed from char buffer (no std::string allocation)
  static uint64_t fnvHash64(const char* s, size_t len) {
    uint64_t hash = 14695981039346656037ull;
    for (size_t i = 0; i < len; i++) {
      hash ^= static_cast<uint8_t>(s[i]);
      hash *= 1099511628211ull;
    }
    return hash;
  }

  ZipFile() = default;
  ~ZipFile() { close(); }
  ZipFile(const ZipFile&) = delete;
  ZipFile& operator=(const ZipFile&) = delete;

  bool isOpen() const { return !!file; }
  // 打开 zip 并重置解析缓存（可对同一对象换文件重开）。
  bool open(const std::string& filePath);
  bool close();

  bool getInflatedFileSize(const char* filename, size_t* size);

  // 解压整个条目到 malloc 缓冲（调用方 free）。失败返回 nullptr。
  uint8_t* readFileToMemory(const char* filename, size_t* size = nullptr, bool trailingNullByte = false);

  // 回调接收 (路径, crc32, compressedSize)。需要事先 open()。
  template <typename F>
  bool enumerateFileEntries(F&& callback) {
    if (!isOpen() || !loadZipDetails()) return false;

    if (!file.seek(zipDetails.centralDirOffset)) return false;
    char itemName[256];

    for (uint16_t i = 0; i < zipDetails.totalEntries; ++i) {
      CentralEntry entry;
      if (!readCentralEntry(entry, itemName, sizeof(itemName))) return false;
      if (entry.nameLength < sizeof(itemName)) {
        callback(std::string_view{itemName, entry.nameLength}, entry.crc32, entry.compressedSize);
      }
    }
    return true;
  }

 private:
  struct CentralEntry {
    uint16_t method = 0;
    uint32_t crc32 = 0;
    uint32_t compressedSize = 0;
    uint32_t uncompressedSize = 0;
    uint32_t localHeaderOffset = 0;
    uint16_t nameLength = 0;
  };
  struct ZipDetails {
    uint32_t centralDirOffset;
    uint16_t totalEntries;
    bool isSet;
  };

  bool loadFileStatSlim(const char* filename, FileStatSlim* fileStat);
  long getDataOffset(const FileStatSlim& fileStat);
  bool loadZipDetails();
  bool readCentralEntry(CentralEntry& entry, char* name, size_t nameCapacity);

  std::string filePath_;
  HalFile file;
  ZipDetails zipDetails = {0, 0, false};
};
