// systop — system memory monitoring.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "memory.h"
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace {

// /proc/meminfo is around 50 short lines; this holds it with room to spare.
constexpr size_t kMeminfoBufSize = 8192;

// One field to extract. Keyed on the exact label including the colon so that
// "Cached:" cannot be satisfied by "SwapCached:".
struct Field {
    const char* label;
    int64_t MemStats::*target;
};

// Buffers is folded into cached for display, so it is accumulated separately
// and added afterwards.
struct Parsed {
    int64_t total = 0;
    int64_t avail = 0;
    int64_t cached = 0;
    int64_t buffers = 0;
    int64_t swap_total = 0;
    int64_t swap_free = 0;
};

}  // namespace

MemoryMonitor::MemoryMonitor(sysfs::Roots roots) : roots_(std::move(roots)) {}

MemoryMonitor::~MemoryMonitor() {
    if (meminfo_fd_ >= 0) close(meminfo_fd_);
}

void MemoryMonitor::poll() {
    if (meminfo_fd_ < 0) {
        meminfo_fd_ = open(roots_.proc_file("meminfo").c_str(), O_RDONLY | O_CLOEXEC);
        if (meminfo_fd_ < 0) return;
    }
    if (lseek(meminfo_fd_, 0, SEEK_SET) < 0) return;

    char buf[kMeminfoBufSize];
    const ssize_t n = read(meminfo_fd_, buf, sizeof(buf) - 1);
    if (n <= 0) return;
    buf[n] = '\0';

    Parsed parsed;
    const struct {
        const char* label;
        int64_t Parsed::*target;
    } fields[] = {
        {"MemTotal:", &Parsed::total},
        {"MemAvailable:", &Parsed::avail},
        {"Cached:", &Parsed::cached},
        {"Buffers:", &Parsed::buffers},
        {"SwapTotal:", &Parsed::swap_total},
        {"SwapFree:", &Parsed::swap_free},
    };

    for (char* p = buf; *p != '\0';) {
        char* eol = strchr(p, '\n');
        if (!eol) break;
        *eol = '\0';

        for (const auto& field : fields) {
            const size_t len = strlen(field.label);
            if (strncmp(p, field.label, len) != 0) continue;
            int64_t value = 0;
            if (sscanf(p + len, " %" SCNd64, &value) == 1) parsed.*field.target = value;
            break;
        }
        p = eol + 1;
    }

    stats_.total_kb = parsed.total;
    stats_.avail_kb = parsed.avail;
    // Used is derived from MemAvailable rather than MemFree: MemFree excludes
    // reclaimable page cache and so overstates usage substantially.
    stats_.used_kb = parsed.total > parsed.avail ? parsed.total - parsed.avail : 0;
    stats_.cached_kb = parsed.cached + parsed.buffers;
    stats_.swap_total_kb = parsed.swap_total;
    stats_.swap_used_kb =
        parsed.swap_total > parsed.swap_free ? parsed.swap_total - parsed.swap_free : 0;
    stats_.percent =
        parsed.total > 0 ? static_cast<int>(stats_.used_kb * 100 / parsed.total) : 0;
}
