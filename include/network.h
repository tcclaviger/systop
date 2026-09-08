// systop — network interface throughput monitoring.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "config.h"
#include "sysfs.h"
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

struct IfaceStats {
    std::string name;
    int link_speed_mbps = 0;
    bool link_speed_present = false;
    int64_t rx_bps = 0;
    int64_t tx_bps = 0;
    int64_t rx_pps = 0;
    int64_t tx_pps = 0;
    int rx_pct = 0;
    int tx_pct = 0;
    int64_t rx_max_bps = 0;
    int64_t rx_min_bps = -1;
    int64_t tx_max_bps = 0;
    int64_t tx_min_bps = -1;
};

class NetworkMonitor {
public:
    explicit NetworkMonitor(sysfs::Roots roots = {});

    // Which interfaces to report. Re-running detect() applies a changed filter.
    void set_filter(NetFilter filter, std::vector<std::string> names);

    void detect();
    void poll();
    const std::vector<IfaceStats>& stats() const { return stats_; }

private:
    struct IfacePrev {
        std::string name;
        uint64_t rx_bytes = 0;
        uint64_t tx_bytes = 0;
        uint64_t rx_packets = 0;
        uint64_t tx_packets = 0;
        int64_t rx_max_bps = 0;
        int64_t rx_min_bps = -1;
        int64_t tx_max_bps = 0;
        int64_t tx_min_bps = -1;
        bool have_prev = false;
    };

    sysfs::Roots roots_;
    NetFilter filter_ = NetFilter::Physical;
    std::vector<std::string> filter_names_;

    std::vector<IfacePrev> ifaces_;
    std::vector<IfaceStats> stats_;
    sysfs::CachedReader cache_;

    // Rates are per second, so they need the real elapsed interval rather than
    // an assumed one: the sample period is configurable from 0.1s upwards, and
    // dividing by a hardcoded second would misreport by that factor.
    struct timespec prev_time_ {};
    bool have_prev_time_ = false;

    bool accepts(const std::string& name, const std::string& dir) const;
};
