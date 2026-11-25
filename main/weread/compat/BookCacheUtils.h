#pragma once

// CrossMux BookCacheUtils shim. WeRead only uses clearBookCache() to clean up
// a partially downloaded book's cache directory when the download is aborted.

#include <string>

// Clears the cache directory associated with a book file. Returns true when
// there is nothing to clear or the clear succeeded.
bool clearBookCache(const std::string& path);

// Returns the path-keyed cache directory, or an empty string for non-book files.
std::string bookCachePath(const std::string& path);
