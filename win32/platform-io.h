// SPDX-FileCopyrightText: 2026 Paolo Anzani
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace microcodex::platform {

#ifdef _WIN32
using IoSize = int;
#else
using IoSize = ssize_t;
#endif

inline int openFile(const std::filesystem::path& path, const int flags, const int mode = 0) {
#ifdef _WIN32
    // Windows text mode rewrites newlines and invalidates byte offsets.
    return ::_wopen(path.c_str(), flags | _O_BINARY, mode);
#else
    return ::open(path.c_str(), flags, mode);
#endif
}

inline IoSize writeFile(const int descriptor, const void* bytes, std::size_t size) {
#ifdef _WIN32
    const unsigned int chunk = size > static_cast<std::size_t>(0x7fffffff) ? 0x7fffffffU : static_cast<unsigned int>(size);
    return ::_write(descriptor, bytes, chunk);
#else
    return ::write(descriptor, bytes, size);
#endif
}

inline IoSize readFile(const int descriptor, void* bytes, std::size_t size) {
#ifdef _WIN32
    const unsigned int chunk = size > static_cast<std::size_t>(0x7fffffff) ? 0x7fffffffU : static_cast<unsigned int>(size);
    return ::_read(descriptor, bytes, chunk);
#else
    return ::read(descriptor, bytes, size);
#endif
}

inline int closeFile(const int descriptor) {
#ifdef _WIN32
    return ::_close(descriptor);
#else
    return ::close(descriptor);
#endif
}

inline int syncFile(const int descriptor) {
#ifdef _WIN32
    return ::_commit(descriptor);
#else
    return ::fsync(descriptor);
#endif
}

inline int truncateFile(const int descriptor, const std::uint64_t size) {
#ifdef _WIN32
    return ::_chsize_s(descriptor, static_cast<__int64>(size));
#else
    return ::ftruncate(descriptor, static_cast<off_t>(size));
#endif
}

inline int unlinkFile(const std::filesystem::path& path) {
#ifdef _WIN32
    return ::_wunlink(path.c_str());
#else
    return ::unlink(path.c_str());
#endif
}

inline std::int64_t openFileLength(const int descriptor) {
#ifdef _WIN32
    return ::_filelengthi64(descriptor);
#else
    struct stat information {};
    if (::fstat(descriptor, &information) != 0) return -1;
    return static_cast<std::int64_t>(information.st_size);
#endif
}

inline std::string homeDirectory() {
#ifdef _WIN32
    if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') return home;
    if (const char* profile = std::getenv("USERPROFILE"); profile != nullptr && *profile != '\0') return profile;
    const char* drive = std::getenv("HOMEDRIVE");
    const char* path = std::getenv("HOMEPATH");
    if (drive != nullptr && path != nullptr) return std::string(drive) + path;
    return {};
#else
    if (const char* home = std::getenv("HOME"); home != nullptr) return home;
    return {};
#endif
}

}  // namespace microcodex::platform
