#include "BookCacheUtils.h"

#include <Epub.h>
#include <HalStorage.h>

#include <Logging.h>

namespace {
bool hasEpubExtension(const std::string& path) {
  return path.size() >= 5 && path.rfind(".epub") == path.size() - 5;
}
}  // namespace

std::string bookCachePath(const std::string& path) {
  if (!hasEpubExtension(path)) return {};
  return Epub(path, "/sdcard").getCachePath();
}

bool clearBookCache(const std::string& path) {
  if (!hasEpubExtension(path)) return true;
  const bool cleared = Epub(path, "/sdcard").clearCache();
  if (!cleared) {
    LOG_ERR("BookCache", "Failed to clear cache for: %s", path.c_str());
    return false;
  }
  LOG_DBG("BookCache", "Cleared cache for: %s", path.c_str());
  return true;
}
