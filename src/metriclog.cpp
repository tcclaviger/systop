// systop — JSON Lines metric log.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "metriclog.h"
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

volatile std::sig_atomic_t g_reopen_log = 0;

namespace {

// Permissions for a newly created log. Group readable so the conventional
// Debian log-reading group can be granted access, never world readable.
constexpr mode_t kLogMode = 0640;
constexpr mode_t kLogDirMode = 0750;

double elapsed_seconds(const struct timespec& a, const struct timespec& b) {
    return static_cast<double>(b.tv_sec - a.tv_sec) +
           static_cast<double>(b.tv_nsec - a.tv_nsec) / 1e9;
}

bool make_parents(const std::string& path, std::string& error) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos || slash == 0) return true;
    const std::string dir = path.substr(0, slash);

    for (size_t i = 1; i <= dir.size(); i++) {
        if (i < dir.size() && dir[i] != '/') continue;
        const std::string part = dir.substr(0, i);
        if (mkdir(part.c_str(), kLogDirMode) != 0 && errno != EEXIST) {
            error = "cannot create " + part + ": " + strerror(errno);
            return false;
        }
    }
    return true;
}

}  // namespace

MetricLog::~MetricLog() { close(); }

bool MetricLog::open_path(std::string& error) {
    if (!make_parents(path_, error)) return false;

    // O_APPEND so concurrent writers cannot interleave mid-record, and so a
    // rotation that moves the file does not leave this process writing into a
    // hole at a stale offset.
    fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, kLogMode);
    if (fd_ < 0) {
        error = "cannot open " + path_ + ": " + strerror(errno);
        return false;
    }
    return true;
}

bool MetricLog::open(const Config& cfg, std::string& error) {
    close();
    path_ = cfg.log_path;
    interval_s = cfg.log_interval_s;
    have_last_ = false;

    if (path_.empty()) {
        error = "no log path configured";
        return false;
    }
    return open_path(error);
}

bool MetricLog::reopen(std::string& error) {
    if (path_.empty()) return false;
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    return open_path(error);
}

void MetricLog::close() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

void MetricLog::maybe_write(const std::string& line) {
    if (fd_ < 0 || line.empty()) return;

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return;

    if (!have_last_) {
        next_write_ = now;
        have_last_ = true;
    }

    // Scheduled against a deadline that advances by exactly one interval,
    // rather than by comparing elapsed time against the interval, so the
    // long-run rate stays exact instead of drifting by the work time.
    //
    // The tolerance matters as much as the deadline. The caller ticks at the
    // sample rate, which is the same rate as the log when both are set to
    // 0.1s, and its real period is a shade over the nominal one. Without
    // slack, a tick landing a fraction before the deadline is rejected and the
    // record does not appear until the following tick -- producing a doubled
    // gap. Accepting anything within a tenth of an interval absorbs that
    // without letting the rate run fast.
    const double tolerance_s = interval_s * 0.1;
    if (elapsed_seconds(next_write_, now) < -tolerance_s) return;

    // Advance to the next deadline, skipping any that have already passed so a
    // stall does not cause a burst of catch-up writes.
    do {
        const auto whole = static_cast<time_t>(interval_s);
        const auto nsec = static_cast<long>((interval_s - static_cast<double>(whole)) * 1e9);
        next_write_.tv_sec += whole;
        next_write_.tv_nsec += nsec;
        if (next_write_.tv_nsec >= 1000000000L) {
            next_write_.tv_sec += next_write_.tv_nsec / 1000000000L;
            next_write_.tv_nsec %= 1000000000L;
        }
    } while (elapsed_seconds(next_write_, now) >= 0.0);

    // The snapshot is already one line terminated by a newline, which is
    // exactly the JSON Lines form, so it is written through unchanged.
    size_t offset = 0;
    while (offset < line.size()) {
        const ssize_t n = ::write(fd_, line.data() + offset, line.size() - offset);
        if (n > 0) {
            offset += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        // A full disk or a revoked descriptor must not take the collector down;
        // drop the record and carry on.
        break;
    }
}
