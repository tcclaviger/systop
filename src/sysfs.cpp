// systop — cached sysfs and procfs readers.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "sysfs.h"
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sysfs {
namespace {

// sysfs attributes are single values, not documents. A small bound keeps every
// read on the stack and caps what a malformed or hostile file can cost.
constexpr size_t kAttrBufSize = 256;

// Parses a leading integer, rejecting input with no digits at all. Trailing
// text is tolerated because several attributes append a unit suffix.
bool parse_int(const char* text, int64_t& out) {
    errno = 0;
    char* end = nullptr;
    long long v = strtoll(text, &end, 10);
    if (end == text || errno == ERANGE) return false;
    out = static_cast<int64_t>(v);
    return true;
}

}  // namespace

std::string read_file(const std::string& path) {
    // O_CLOEXEC: these descriptors must never survive into a child process.
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    char buf[kAttrBufSize];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return {};
    buf[n] = '\0';
    if (char* nl = strchr(buf, '\n')) *nl = '\0';
    return buf;
}

int64_t read_int(const std::string& path, int64_t fallback) {
    auto s = read_file(path);
    if (s.empty()) return fallback;
    int64_t v;
    return parse_int(s.c_str(), v) ? v : fallback;
}

bool exists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

bool read_scaled(const std::string& path, int64_t divisor, int& out) {
    if (divisor == 0) return false;
    auto s = read_file(path);
    if (s.empty()) return false;
    int64_t v;
    if (!parse_int(s.c_str(), v)) return false;
    out = static_cast<int>(v / divisor);
    return true;
}

// ── CachedReader ────────────────────────────────────────────────

CachedReader::~CachedReader() { invalidate(); }

void CachedReader::invalidate() {
    for (auto& kv : fds_)
        if (kv.second >= 0) close(kv.second);
    fds_.clear();
}

int CachedReader::get_fd(const std::string& path) {
    auto it = fds_.find(path);
    // A cached -1 means a previous open failed; remember that rather than
    // retrying a missing attribute on every poll.
    if (it != fds_.end()) return it->second;

    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    fds_[path] = fd;
    return fd;
}

int64_t CachedReader::read_int(const std::string& path, int64_t fallback) {
    int64_t value;
    return read_raw(path, value) ? value : fallback;
}

bool CachedReader::read_scaled(const std::string& path, int64_t divisor, int& out) {
    if (divisor == 0) return false;
    int64_t value;
    if (!read_raw(path, value)) return false;
    out = static_cast<int>(value / divisor);
    return true;
}

bool CachedReader::read_raw(const std::string& path, int64_t& out) {
    const int fd = get_fd(path);
    if (fd < 0) return false;
    if (lseek(fd, 0, SEEK_SET) < 0) return false;

    char buf[kAttrBufSize];
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    if (n <= 0) return false;
    buf[n] = '\0';

    return parse_int(buf, out);
}

}  // namespace sysfs
