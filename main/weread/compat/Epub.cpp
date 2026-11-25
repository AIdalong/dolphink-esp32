#include "Epub.h"

#include <HalStorage.h>

bool Epub::hasCoverOverride() const {
  return Storage.exists(getCoverOverridePath().c_str());
}

bool Epub::clearCache() const {
  if (!Storage.exists(cachePath_.c_str())) return true;
  return Storage.removeDir(cachePath_.c_str());
}
