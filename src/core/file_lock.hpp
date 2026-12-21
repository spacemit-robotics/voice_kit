// Copyright (C) 2026 SpacemiT (Hangzhou) Technology Co. Ltd.
// SPDX-License-Identifier: Apache-2.0
#ifndef FILE_LOCK_HPP
#define FILE_LOCK_HPP
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <filesystem>  // NOLINT(build/c++17) - VoiceKit requires C++17
#include <stdexcept>

namespace voicekit {
struct FileLock {
    FileLock() = default;
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    int fd = -1;
    void acquire(const std::filesystem::path& path) {
        fd = open((path.string() + ".lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB)) {
            if (fd >= 0)
                close(fd);
            fd = -1;
            throw std::runtime_error("cannot lock " + path.string());
        }
    }
    ~FileLock() {
        if (fd >= 0)
            close(fd);
    }
};
}  // namespace voicekit

#endif  // FILE_LOCK_HPP
