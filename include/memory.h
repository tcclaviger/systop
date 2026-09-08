// systop — system memory monitoring.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "sysfs.h"
#include <cstdint>

struct MemStats {
    int64_t total_kb = 0;
    int64_t used_kb = 0;
    int64_t avail_kb = 0;
    int64_t cached_kb = 0;  // includes buffers
    int64_t swap_total_kb = 0;
    int64_t swap_used_kb = 0;
    int percent = 0;
};

class MemoryMonitor {
public:
    explicit MemoryMonitor(sysfs::Roots roots = {});
    ~MemoryMonitor();
    MemoryMonitor(const MemoryMonitor&) = delete;
    MemoryMonitor& operator=(const MemoryMonitor&) = delete;

    void poll();
    const MemStats& stats() const { return stats_; }

private:
    sysfs::Roots roots_;
    MemStats stats_;
    int meminfo_fd_ = -1;
};
