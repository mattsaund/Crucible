// SPDX-License-Identifier: MIT
//
// See file_lock.hpp.
#include "crucible/util/file_lock.hpp"

#include <system_error>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <fcntl.h>
#  include <sys/file.h>
#  include <unistd.h>
#endif

namespace crucible::util {

FileLock::FileLock(const std::filesystem::path& file) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
#if defined(_WIN32)
    // Shared with nobody: a second open is refused for as long as this one is.
    HANDLE opened = CreateFileW(file.wstring().c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (opened != INVALID_HANDLE_VALUE) {
        file_ = opened;
        held_ = true;
    }
#else
    // Not inherited: a pip or a tar started meanwhile would keep it held.
    file_ = ::open(file.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    held_ = file_ >= 0 && ::flock(file_, LOCK_EX | LOCK_NB) == 0;
#endif
}

FileLock::~FileLock() {
#if defined(_WIN32)
    if (file_ != nullptr) {
        CloseHandle(file_);
    }
#else
    if (file_ >= 0) {
        ::close(file_);
    }
#endif
}

}  // namespace crucible::util
