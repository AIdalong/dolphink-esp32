#include "HalStorage.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <esp_log.h>
#include <esp_vfs_fat.h>
#include <freertos/semphr.h>

#include <cstdio>
#include <cstring>

#include "Logging.h"

namespace {

constexpr const char* kTag = "wr:HAL";
constexpr size_t kReadChunk = 512;

const char* basenameOf(const char* path) {
  if (!path) return "";
  const char* slash = strrchr(path, '/');
  return slash ? slash + 1 : path;
}

// Build parent directory path; returns false when there is no parent.
bool parentOf(const char* path, std::string& out) {
  const char* slash = strrchr(path, '/');
  if (!slash) return false;
  out.assign(path, slash - path);
  return out.size() > 0;
}

bool isDirectoryPath(const char* path) {
  struct stat st = {};
  return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool createDirectory(const char* path) {
  if (::mkdir(path, 0777) == 0) return true;
  // Existing directory is success, matching SdFat mkdir(pFlag=true) semantics.
  return errno == EEXIST && isDirectoryPath(path);
}

}  // namespace

HalStorage HalStorage::instance;

HalStorage::HalStorage() { storageMutex = xSemaphoreCreateRecursiveMutex(); }

bool HalStorage::begin() {
  StorageLock lock;
  struct stat st = {};
  initialized = stat("/sdcard", &st) == 0 && S_ISDIR(st.st_mode);
  return initialized;
}

bool HalStorage::ready() const { return initialized; }

bool HalStorage::getSpace(uint64_t& totalBytes, uint64_t& freeBytes) {
  StorageLock lock;
  FATFS* fs = nullptr;
  DWORD freeClusters = 0;
  if (f_getfree("/sdcard:", &freeClusters, &fs) != FR_OK || !fs) {
    totalBytes = 0;
    freeBytes = 0;
    return false;
  }
  const uint64_t clusterBytes = static_cast<uint64_t>(fs->csize) * fs->ssize;
  totalBytes = (static_cast<uint64_t>(fs->n_fatent) - 2) * clusterBytes;
  freeBytes = static_cast<uint64_t>(freeClusters) * clusterBytes;
  return true;
}

void HalStorage::prepareForDeepSleep() {}

bool HalStorage::beginUsbDrive() { return false; }
bool HalStorage::disconnectUsbDriveHost() { return false; }
void HalStorage::endUsbDrive() {}
UsbDriveState HalStorage::usbDriveState() const { return UsbDriveState::Unsupported; }

std::vector<String> HalStorage::listFiles(const char* path, int maxFiles) {
  StorageLock lock;
  std::vector<String> names;
  if (!path) return names;
  DIR* dir = opendir(path);
  if (!dir) return names;
  while (names.size() < static_cast<size_t>(maxFiles)) {
    struct dirent* entry = readdir(dir);
    if (!entry) break;
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
    names.emplace_back(entry->d_name);
  }
  closedir(dir);
  return names;
}

String HalStorage::readFile(const char* path) {
  StorageLock lock;
  String content;
  if (!path) return content;
  FILE* f = fopen(path, "rb");
  if (!f) return content;
  struct stat st = {};
  if (fstat(fileno(f), &st) != 0 || st.st_size <= 0 || st.st_size > 1024 * 1024) {
    fclose(f);
    return content;
  }
  std::string buffer;
  buffer.resize(static_cast<size_t>(st.st_size));
  const size_t got = fread(buffer.data(), 1, buffer.size(), f);
  fclose(f);
  if (got != buffer.size()) return content;
  return String(buffer);
}

bool HalStorage::readFileToStream(const char* path, Print& out, size_t chunkSize) {
  StorageLock lock;
  if (!path) return false;
  FILE* f = fopen(path, "rb");
  if (!f) return false;
  std::unique_ptr<uint8_t[]> chunk(new (std::nothrow) uint8_t[chunkSize]);
  bool ok = chunk != nullptr;
  if (ok) {
    size_t got;
    while ((got = fread(chunk.get(), 1, chunkSize, f)) > 0) {
      out.write(chunk.get(), got);
    }
  }
  fclose(f);
  return ok;
}

size_t HalStorage::readFileToBuffer(const char* path, char* buffer, size_t bufferSize, size_t maxBytes) {
  StorageLock lock;
  if (!path || !buffer || bufferSize == 0) return 0;
  FILE* f = fopen(path, "rb");
  if (!f) return 0;
  size_t toRead = bufferSize - 1;
  if (maxBytes > 0 && maxBytes < toRead) toRead = maxBytes;
  const size_t got = fread(buffer, 1, toRead, f);
  fclose(f);
  buffer[got] = '\0';
  return got;
}

bool HalStorage::writeFile(const char* path, const String& content) {
  StorageLock lock;
  if (!path) return false;
  FILE* f = fopen(path, "wb");
  if (!f) return false;
  const size_t wrote = fwrite(content.c_str(), 1, content.length(), f);
  fclose(f);
  return wrote == content.length();
}

bool HalStorage::ensureDirectoryExists(const char* path) {
  StorageLock lock;
  if (!path || path[0] == '\0') return false;
  if (isDirectoryPath(path)) return true;
  // Create parents left to right: /sdcard/a/b/c. Keep the leading slash so the
  // path stays absolute: a relative path ("sdcard/a") never matches a VFS mount
  // point and mkdir fails with ENOENT. The first segment is the mount root
  // itself ("/sdcard") and must not be passed to mkdir (FatFs rejects the
  // drive root with FR_INVALID_NAME).
  std::string current;
  const char* p = path;
  bool firstSegment = true;
  while (*p) {
    while (*p == '/') ++p;
    const char* end = strchr(p, '/');
    if (!end) end = p + strlen(p);
    if (end > p) {
      current += '/';
      current.append(p, end - p);
      if (!firstSegment && !createDirectory(current.c_str())) return false;
      firstSegment = false;
    }
    if (*end == '\0') break;
    p = end;
  }
  return isDirectoryPath(path);
}

// ---------------------------------------------------------------------------
// HalFile

class HalFile::Impl {
 public:
  FILE* f = nullptr;
  DIR* d = nullptr;
  bool isDir = false;
  std::string path;

  ~Impl() {
    closeFile();
    closeDir();
  }

  void closeFile() {
    if (f) {
      fclose(f);
      f = nullptr;
    }
  }

  void closeDir() {
    if (d) {
      closedir(d);
      d = nullptr;
    }
  }
};

HalFile HalStorage::open(const char* path, const oflag_t oflag) {
  StorageLock lock;
  std::unique_ptr<HalFile::Impl> impl(new (std::nothrow) HalFile::Impl());
  if (!impl || !path) return HalFile();
  impl->path = path;

  if (isDirectoryPath(path)) {
    impl->d = opendir(path);
    impl->isDir = impl->d != nullptr;
    if (!impl->d) return HalFile();
    return HalFile(std::move(impl));
  }

  const bool write = (oflag & (O_WRONLY | O_RDWR)) != 0;
  const char* mode = write ? ((oflag & O_APPEND) ? "ab" : "r+b") : "rb";
  if (write && (oflag & O_CREAT)) mode = (oflag & O_APPEND) ? "ab" : "wb";
  impl->f = fopen(path, mode);
  if (!impl->f) return HalFile();
  return HalFile(std::move(impl));
}

bool HalStorage::mkdir(const char* path, const bool pFlag) {
  StorageLock lock;
  if (!path || path[0] == '\0') return false;
  if (isDirectoryPath(path)) return true;
  if (!pFlag) return createDirectory(path);
  return ensureDirectoryExists(path);
}

bool HalStorage::exists(const char* path) {
  StorageLock lock;
  struct stat st = {};
  return stat(path, &st) == 0;
}

bool HalStorage::remove(const char* path) {
  StorageLock lock;
  return unlink(path) == 0;
}

bool HalStorage::rename(const char* oldPath, const char* newPath) {
  StorageLock lock;
  return ::rename(oldPath, newPath) == 0;
}

bool HalStorage::rmdir(const char* path) {
  StorageLock lock;
  return ::rmdir(path) == 0;
}

bool HalStorage::openFileForRead(const char* moduleName, const char* path, HalFile& file) {
  file = open(path, O_RDONLY);
  if (!file) {
    LOG_ERR("HAL", "%s: open read failed: %s", moduleName ? moduleName : "?", path ? path : "");
    return false;
  }
  return true;
}

bool HalStorage::openFileForRead(const char* moduleName, const std::string& path, HalFile& file) {
  return openFileForRead(moduleName, path.c_str(), file);
}

bool HalStorage::openFileForRead(const char* moduleName, const String& path, HalFile& file) {
  return openFileForRead(moduleName, path.c_str(), file);
}

bool HalStorage::openFileForWrite(const char* moduleName, const char* path, HalFile& file) {
  file = open(path, O_WRONLY | O_CREAT | O_TRUNC);
  if (!file) {
    LOG_ERR("HAL", "%s: open write failed: %s", moduleName ? moduleName : "?", path ? path : "");
    return false;
  }
  return true;
}

bool HalStorage::openFileForWrite(const char* moduleName, const std::string& path, HalFile& file) {
  return openFileForWrite(moduleName, path.c_str(), file);
}

bool HalStorage::openFileForWrite(const char* moduleName, const String& path, HalFile& file) {
  return openFileForWrite(moduleName, path.c_str(), file);
}

bool HalStorage::removeDir(const char* path) {
  StorageLock lock;
  if (!path || !isDirectoryPath(path)) return false;
  DIR* dir = opendir(path);
  if (!dir) return false;
  bool ok = true;
  while (struct dirent* entry = readdir(dir)) {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
    std::string child = std::string(path) + "/" + entry->d_name;
    if (isDirectoryPath(child.c_str())) {
      ok = removeDir(child.c_str()) && ok;
    } else {
      ok = (unlink(child.c_str()) == 0) && ok;
    }
  }
  closedir(dir);
  if (ok) ok = ::rmdir(path) == 0;
  if (!ok) LOG_ERR("HAL", "removeDir failed: %s", path);
  return ok;
}

HalStorage::StorageLock::StorageLock() {
  xSemaphoreTakeRecursive(HalStorage::instance.storageMutex, portMAX_DELAY);
}

HalStorage::StorageLock::~StorageLock() { xSemaphoreGiveRecursive(HalStorage::instance.storageMutex); }

HalFile::HalFile() = default;

HalFile::~HalFile() = default;

HalFile::HalFile(std::unique_ptr<Impl> impl) : impl(std::move(impl)) {}

HalFile::HalFile(HalFile&&) = default;
HalFile& HalFile::operator=(HalFile&&) = default;

void HalFile::flush() {
  if (impl && impl->f) fflush(impl->f);
}

size_t HalFile::getName(char* name, size_t len) {
  if (!impl || !name || len == 0) return 0;
  const char* base = basenameOf(impl->path.c_str());
  const size_t n = strlen(base);
  if (n >= len) return 0;
  memcpy(name, base, n + 1);
  return n;
}

size_t HalFile::size() { return fileSize(); }

size_t HalFile::fileSize() {
  if (!impl) return 0;
  if (impl->f) {
    struct stat st = {};
    if (fstat(fileno(impl->f), &st) != 0) return 0;
    return static_cast<size_t>(st.st_size);
  }
  return 0;
}

uint64_t HalFile::fileSize64() { return fileSize(); }

bool HalFile::seek(size_t pos) { return seek64(static_cast<uint64_t>(pos)); }

bool HalFile::seek64(uint64_t pos) {
  if (!impl || !impl->f) return false;
  return fseeko(impl->f, static_cast<off_t>(pos), SEEK_SET) == 0;
}

bool HalFile::seekCur(int64_t offset) {
  if (!impl || !impl->f) return false;
  return fseeko(impl->f, static_cast<off_t>(offset), SEEK_CUR) == 0;
}

bool HalFile::seekSet(size_t offset) { return seek64(static_cast<uint64_t>(offset)); }

int HalFile::available() const {
  if (!impl || !impl->f) return 0;
  const long current = ftello(impl->f);
  struct stat st = {};
  if (current < 0 || fstat(fileno(impl->f), &st) != 0) return 0;
  const auto remaining = static_cast<long>(st.st_size - current);
  return remaining > 0 ? static_cast<int>(remaining) : 0;
}

size_t HalFile::position() const {
  if (!impl || !impl->f) return 0;
  const long current = ftello(impl->f);
  return current < 0 ? 0 : static_cast<size_t>(current);
}

int HalFile::read(void* buf, size_t count) {
  if (!impl || !impl->f) return -1;
  return static_cast<int>(fread(buf, 1, count, impl->f));
}

int HalFile::read() {
  if (!impl || !impl->f) return -1;
  return fgetc(impl->f);
}

size_t HalFile::write(const uint8_t* buf, size_t count) {
  if (!impl || !impl->f || !buf) return 0;
  return fwrite(buf, 1, count, impl->f);
}

size_t HalFile::write(const void* buf, size_t count) {
  return write(reinterpret_cast<const uint8_t*>(buf), count);
}

size_t HalFile::write(uint8_t b) { return write(&b, 1); }

bool HalFile::rename(const char* newPath) {
  if (!impl || !newPath) return false;
  if (impl->f) {
    // POSIX rename works on open files, but flush first.
    fflush(impl->f);
  }
  return ::rename(impl->path.c_str(), newPath) == 0;
}

bool HalFile::isDirectory() const { return impl && impl->isDir; }

void HalFile::rewindDirectory() {
  if (impl && impl->d) rewinddir(impl->d);
}

bool HalFile::close() {
  if (!impl) return false;
  const bool wasOpen = impl->f || impl->d;
  impl->closeFile();
  impl->closeDir();
  impl->isDir = false;
  return wasOpen;
}

HalFile HalFile::openNextFile() {
  if (!impl || !impl->d) return HalFile();
  std::string child;
  while (true) {
    struct dirent* entry = readdir(impl->d);
    if (!entry) return HalFile();
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
    child = impl->path + "/" + entry->d_name;
    break;
  }
  struct stat st = {};
  if (stat(child.c_str(), &st) != 0) return HalFile();
  if (S_ISDIR(st.st_mode)) {
    DIR* d = opendir(child.c_str());
    if (!d) return HalFile();
    auto dirImpl = std::make_unique<Impl>();
    dirImpl->d = d;
    dirImpl->isDir = true;
    dirImpl->path = child;
    return HalFile(std::move(dirImpl));
  }
  FILE* f = fopen(child.c_str(), "rb");
  if (!f) return HalFile();
  auto fileImpl = std::make_unique<Impl>();
  fileImpl->f = f;
  fileImpl->path = child;
  return HalFile(std::move(fileImpl));
}

bool HalFile::isOpen() const {
  return impl && (impl->f || impl->d);
}

HalFile::operator bool() const { return isOpen(); }
