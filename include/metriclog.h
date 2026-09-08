// systop — JSON Lines metric log.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "config.h"
#include <csignal>
#include <ctime>
#include <string>

// Appends the collected snapshot to a file, one minified JSON object per line
// (JSON Lines / ndjson), at an interval independent of the sample rate.
//
// A plain file rather than the journal: this is high-rate structured metric
// data, up to ten records a second, and journald is an event log. It rate
// limits by default, stores each record with substantial per-entry overhead,
// and is not intended to be queried as a time series. A sidecar file also
// hands the data to logrotate and to ordinary text tooling unchanged.
//
// Rotation is handled by reopening on SIGHUP rather than by copytruncate,
// which has an inherent race: anything written between the copy and the
// truncate is lost.
class MetricLog {
public:
    MetricLog() = default;
    ~MetricLog();
    MetricLog(const MetricLog&) = delete;
    MetricLog& operator=(const MetricLog&) = delete;

    // Opens the log, creating parent directories as needed. Returns false with
    // a reason on failure; logging is optional, so callers warn and continue.
    bool open(const Config& cfg, std::string& error);
    void close();

    bool active() const { return fd_ >= 0; }

    // Writes one record if the configured interval has elapsed. `line` is the
    // snapshot, which already ends in a newline.
    void maybe_write(const std::string& line);

    // Reopens the path, for use after a rotation. Safe to call when closed.
    bool reopen(std::string& error);

private:
    int fd_ = -1;
    std::string path_;
    double interval_s = 1.0;
    struct timespec next_write_ {};
    bool have_last_ = false;

    bool open_path(std::string& error);
};

// Set from a SIGHUP handler; polled by the main loop. Declared here so both
// binaries share one flag.
extern volatile std::sig_atomic_t g_reopen_log;
