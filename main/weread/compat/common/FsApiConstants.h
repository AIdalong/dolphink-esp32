#pragma once

// Stand-in for SdFat's common/FsApiConstants.h.
// CrossMux's HalStorage.h only needs the `oflag_t` type and the POSIX O_*
// flags (HalFile callers use openFileForRead/openFileForWrite, never raw
// SdFat-specific constants), so we simply re-use <fcntl.h> values and let the
// compat HalStorage implementation forward them to POSIX open().

#include <fcntl.h>

using oflag_t = int;
