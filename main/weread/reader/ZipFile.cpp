#include "ZipFile.h"

#include "../compat/CompatMemory.h"
#include "../compat/InflateStream.h"
#include "../compat/Logging.h"

#include <algorithm>
#include <cstdlib>
#include <limits>

#include "ZipParsing.h"

namespace {
constexpr uint16_t ZIP_METHOD_STORED = 0;
constexpr uint16_t ZIP_METHOD_DEFLATED = 8;

struct ZipInflateCtx {
  HalFile* file = nullptr;
  size_t fileRemaining = 0;
  uint8_t* readBuf = nullptr;
  size_t readBufSize = 0;
};

size_t zipFillCallback(void* vctx, const uint8_t** data) {
  auto* ctx = static_cast<ZipInflateCtx*>(vctx);
  if (ctx->fileRemaining == 0) return 0;

  const size_t toRead = ctx->fileRemaining < ctx->readBufSize ? ctx->fileRemaining : ctx->readBufSize;
  const int result = ctx->file->read(ctx->readBuf, toRead);
  // HalFile::read() returns a negative int on error. Treat it as end-of-stream
  // rather than letting the negative-to-size_t conversion underflow fileRemaining.
  if (result < 0) {
    LOG_ERR("ZIP", "Failed to read compressed data: %d", result);
    return 0;
  }
  const size_t bytesRead = static_cast<size_t>(result);
  ctx->fileRemaining -= bytesRead;

  *data = ctx->readBuf;
  return bytesRead;
}
}  // namespace

bool ZipFile::open(const std::string& filePath) {
  close();
  filePath_ = filePath;
  zipDetails.isSet = false;
  if (!Storage.openFileForRead("ZIP", filePath_, file)) {
    filePath_.clear();
    return false;
  }
  return true;
}

bool ZipFile::close() {
  if (file) {
    // Explicit close() required: member variable persists beyond function scope
    file.close();
  }
  filePath_.clear();
  return true;
}

bool ZipFile::loadFileStatSlim(const char* filename, FileStatSlim* fileStat) {
  if (!isOpen() || !loadZipDetails()) return false;

  if (!file.seek(zipDetails.centralDirOffset)) return false;
  char itemName[256];

  for (uint16_t visited = 0; visited < zipDetails.totalEntries; ++visited) {
    CentralEntry entry;
    if (!readCentralEntry(entry, itemName, sizeof(itemName))) break;

    if (entry.nameLength < sizeof(itemName) && strcmp(itemName, filename) == 0) {
      fileStat->method = entry.method;
      fileStat->compressedSize = entry.compressedSize;
      fileStat->uncompressedSize = entry.uncompressedSize;
      fileStat->localHeaderOffset = entry.localHeaderOffset;
      return true;
    }
  }

  return false;
}

bool ZipFile::readCentralEntry(CentralEntry& entry, char* name, const size_t nameCapacity) {
  constexpr size_t CENTRAL_HEADER_SIZE = 46;
  uint8_t header[CENTRAL_HEADER_SIZE];
  if (file.read(header, sizeof(header)) != static_cast<int>(sizeof(header)) ||
      zipParsing::readLe32(header) != 0x02014b50) {
    return false;
  }

  entry.method = zipParsing::readLe16(header + 10);
  entry.crc32 = zipParsing::readLe32(header + 16);
  entry.compressedSize = zipParsing::readLe32(header + 20);
  entry.uncompressedSize = zipParsing::readLe32(header + 24);
  entry.nameLength = zipParsing::readLe16(header + 28);
  const uint16_t extraLength = zipParsing::readLe16(header + 30);
  const uint16_t commentLength = zipParsing::readLe16(header + 32);
  entry.localHeaderOffset = zipParsing::readLe32(header + 42);

  const uint64_t variableLength = static_cast<uint64_t>(entry.nameLength) + extraLength + commentLength;
  if (!zipParsing::rangeWithin(file.position(), variableLength, file.size())) return false;

  if (entry.nameLength < nameCapacity) {
    if (file.read(name, entry.nameLength) != static_cast<int>(entry.nameLength)) return false;
    name[entry.nameLength] = '\0';
  } else if (!file.seekCur(entry.nameLength)) {
    return false;
  }
  return file.seekCur(static_cast<uint32_t>(extraLength) + commentLength);
}

long ZipFile::getDataOffset(const FileStatSlim& fileStat) {
  if (!isOpen()) return -1;

  constexpr auto localHeaderSize = 30;

  uint8_t pLocalHeader[localHeaderSize];
  const uint64_t fileOffset = fileStat.localHeaderOffset;

  if (!zipParsing::rangeWithin(fileOffset, localHeaderSize, file.size()) || !file.seek(fileOffset)) {
    LOG_ERR("ZIP", "Local file header is outside the archive");
    return -1;
  }
  const size_t read = file.read(pLocalHeader, localHeaderSize);

  if (read != localHeaderSize) {
    LOG_ERR("ZIP", "Something went wrong reading the local header");
    return -1;
  }

  if (zipParsing::readLe32(pLocalHeader) != 0x04034b50 /* ZIP local file header signature */) {
    LOG_ERR("ZIP", "Not a valid zip file header");
    return -1;
  }

  const uint16_t filenameLength = zipParsing::readLe16(pLocalHeader + 26);
  const uint16_t extraOffset = zipParsing::readLe16(pLocalHeader + 28);
  const uint64_t dataOffset = fileOffset + localHeaderSize + filenameLength + extraOffset;
  if (dataOffset > file.size() || dataOffset > static_cast<uint64_t>(std::numeric_limits<long>::max())) {
    LOG_ERR("ZIP", "Local file data offset is outside the archive");
    return -1;
  }
  return static_cast<long>(dataOffset);
}

bool ZipFile::loadZipDetails() {
  if (zipDetails.isSet) {
    return true;
  }

  if (!isOpen()) return false;

  const size_t fileSize = file.size();
  if (fileSize < 22) {
    LOG_ERR("ZIP", "File too small to be a valid zip");
    return false;  // Minimum EOCD size is 22 bytes
  }

  // We scan the last 1KB (or the whole file if smaller) for the EOCD signature
  const size_t scanRange = fileSize > 1024 ? 1024 : fileSize;
  const auto buffer = makeUniqueNoThrow<uint8_t[]>(scanRange);
  if (!buffer) {
    LOG_ERR("ZIP", "Failed to allocate memory for EOCD scan buffer");
    return false;
  }

  if (!file.seek(fileSize - scanRange) || file.read(buffer.get(), scanRange) != static_cast<int>(scanRange)) {
    LOG_ERR("ZIP", "Failed to read EOCD scan range");
    return false;
  }

  zipParsing::EocdFields fields;
  if (!zipParsing::findEocd(buffer.get(), scanRange, fileSize, fields)) {
    LOG_ERR("ZIP", "EOCD signature not found in zip file");
    return false;
  }

  zipDetails.totalEntries = fields.totalEntries;
  zipDetails.centralDirOffset = fields.centralDirOffset;
  zipDetails.isSet = true;
  return true;
}

bool ZipFile::getInflatedFileSize(const char* filename, size_t* size) {
  FileStatSlim fileStat = {};
  if (!loadFileStatSlim(filename, &fileStat)) {
    return false;
  }

  *size = static_cast<size_t>(fileStat.uncompressedSize);
  return true;
}

uint8_t* ZipFile::readFileToMemory(const char* filename, size_t* size, const bool trailingNullByte) {
  if (!isOpen()) return nullptr;

  FileStatSlim fileStat = {};
  if (!loadFileStatSlim(filename, &fileStat)) return nullptr;

  const long fileOffset = getDataOffset(fileStat);
  if (fileOffset < 0) return nullptr;

  const size_t archiveSize = file.size();
  const size_t dataOffset = static_cast<size_t>(fileOffset);
  if (!zipParsing::rangeWithin(dataOffset, fileStat.compressedSize, archiveSize)) {
    LOG_ERR("ZIP", "Compressed data extends beyond the archive");
    return nullptr;
  }

  if (!file.seek(dataOffset)) return nullptr;

  const auto deflatedDataSize = fileStat.compressedSize;
  const auto inflatedDataSize = fileStat.uncompressedSize;
  size_t dataSize = 0;
  if (!zipParsing::checkedOutputSize(inflatedDataSize, trailingNullByte, dataSize)) {
    LOG_ERR("ZIP", "Inflated data size overflow");
    return nullptr;
  }
  auto data = makeUniqueNoThrow<uint8_t[]>(std::max<size_t>(dataSize, 1));
  if (data == nullptr) {
    LOG_ERR("ZIP", "Failed to allocate memory for output buffer (%zu bytes)", dataSize);
    return nullptr;
  }

  if (fileStat.method == ZIP_METHOD_STORED) {
    // no deflation, just read content
    const size_t dataRead = file.read(data.get(), inflatedDataSize);

    if (dataRead != inflatedDataSize) {
      LOG_ERR("ZIP", "Failed to read data");
      return nullptr;
    }
  } else if (fileStat.method == ZIP_METHOD_DEFLATED) {
    auto fileReadBuffer = makeUniqueNoThrow<uint8_t[]>(1024);
    if (!fileReadBuffer) {
      LOG_ERR("ZIP", "Failed to allocate memory for zip file read buffer");
      return nullptr;
    }

    ZipInflateCtx ctx;
    ctx.file = &file;
    ctx.fileRemaining = deflatedDataSize;
    ctx.readBuf = fileReadBuffer.get();
    ctx.readBufSize = 1024;

    // One-shot mode: `data` holds the entire output, so back-references
    // resolve inside it and no 32KB window is allocated.
    InflateStream inflate;
    if (!inflate.init(false)) {
      LOG_ERR("ZIP", "Failed to init inflate stream");
      return nullptr;
    }
    inflate.setFill(zipFillCallback, &ctx);

    if (!inflate.read(data.get(), inflatedDataSize)) {
      LOG_ERR("ZIP", "Failed to inflate file");
      return nullptr;
    }
  } else {
    LOG_ERR("ZIP", "Unsupported compression method");
    return nullptr;
  }

  if (trailingNullByte) data[inflatedDataSize] = '\0';
  if (size) *size = inflatedDataSize;
  return data.release();
}
