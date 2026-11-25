#pragma once

// CrossMux Epub shim. The WeRead core only touches two members
// (WeReadClient.cpp persistCoverOverride): getCachePath() and
// getCoverOverridePath(). Same layout as CrossMux: a hashed cache directory
// keyed by the book file path, with the downloaded cover override inside.

#include <functional>

#include <string>
#include <utility>

class Epub {
 public:
  Epub(std::string filepath, const std::string& cacheDir) : filepath_(std::move(filepath)) {
    cachePath_ = cacheDir + "/epub_" + std::to_string(std::hash<std::string>{}(filepath_));
  }

  const std::string& getCachePath() const { return cachePath_; }
  const std::string& getPath() const { return filepath_; }
  std::string getCoverOverridePath() const { return cachePath_ + "/cover.override"; }
  bool hasCoverOverride() const;
  // Removes the cache directory (used when a book download is abandoned).
  bool clearCache() const;

 private:
  std::string filepath_;
  std::string cachePath_;
};
