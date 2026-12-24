// SPDX-License-Identifier: MIT
//
// One Crucible at a time.
//
// The window and cruciblecli's engine are two programs over the same folders,
// often both open, and each runs the same daily jobs. A lock on a file says
// which of them has one in hand: the system lets go of it with the program,
// however that ends, so nothing is left locked by one that crashed.
#pragma once

#include <filesystem>

namespace crucible::util {

/// Held while it lives, when it got it: `if (const FileLock lock(file); lock)`.
/// It does not wait.
class FileLock {
public:
    explicit FileLock(const std::filesystem::path& file);
    ~FileLock();
    FileLock(const FileLock&)            = delete;
    FileLock& operator=(const FileLock&) = delete;

    explicit operator bool() const { return held_; }

private:
    bool held_ = false;
#if defined(_WIN32)
    void* file_ = nullptr;
#else
    int file_ = -1;
#endif
};

}  // namespace crucible::util
