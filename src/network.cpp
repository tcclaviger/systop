// systop — network interface throughput monitoring.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "network.h"
#include <algorithm>
#include <cstring>
#include <dirent.h>

namespace {

constexpr int64_t kBitsPerByte = 8;
constexpr int64_t kBitsPerMegabit = 1000000;

// Loopback carries no meaningful throughput information and would otherwise
// dominate the display on an otherwise idle machine.
constexpr char kLoopback[] = "lo";

double elapsed_seconds(const struct timespec& a, const struct timespec& b) {
    return static_cast<double>(b.tv_sec - a.tv_sec) +
           static_cast<double>(b.tv_nsec - a.tv_nsec) / 1e9;
}

}  // namespace

NetworkMonitor::NetworkMonitor(sysfs::Roots roots) : roots_(std::move(roots)) {}

void NetworkMonitor::set_filter(NetFilter filter, std::vector<std::string> names) {
    filter_ = filter;
    filter_names_ = std::move(names);
}

bool NetworkMonitor::accepts(const std::string& name, const std::string& dir) const {
    if (name == kLoopback) return false;

    switch (filter_) {
        case NetFilter::List:
            return std::find(filter_names_.begin(), filter_names_.end(), name) !=
                   filter_names_.end();
        case NetFilter::All:
            return true;
        case NetFilter::Physical:
            // A device symlink means the interface is backed by real hardware,
            // which excludes bridges, bonds, tunnels and veth pairs.
            return sysfs::exists(dir + "/device");
    }
    return false;
}

void NetworkMonitor::detect() {
    ifaces_.clear();
    stats_.clear();
    cache_.invalidate();
    have_prev_time_ = false;

    DIR* dir = opendir(roots_.net.c_str());
    if (!dir) return;

    std::vector<std::string> names;
    for (struct dirent* entry = readdir(dir); entry != nullptr; entry = readdir(dir)) {
        if (entry->d_name[0] == '.') continue;
        const std::string name = entry->d_name;
        if (!accepts(name, roots_.net + "/" + name)) continue;
        names.push_back(name);
    }
    closedir(dir);

    // Stable display order; readdir order is unspecified.
    std::sort(names.begin(), names.end());

    for (auto& name : names) {
        IfacePrev prev;
        prev.name = std::move(name);
        ifaces_.push_back(std::move(prev));
    }
}

void NetworkMonitor::poll() {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return;

    const double dt = have_prev_time_ ? elapsed_seconds(prev_time_, now) : 0.0;
    const bool have_interval = have_prev_time_ && dt > 0.0;
    prev_time_ = now;
    have_prev_time_ = true;

    stats_.resize(ifaces_.size());
    for (size_t i = 0; i < ifaces_.size(); i++) {
        IfacePrev& prev = ifaces_[i];
        IfaceStats& s = stats_[i];
        s.name = prev.name;

        const std::string base = roots_.net + "/" + prev.name;
        const std::string stat_base = base + "/statistics/";

        // speed reads as -1 on a down link and is absent on virtual devices.
        const int64_t speed = cache_.read_int(base + "/speed", -1);
        s.link_speed_present = speed > 0;
        s.link_speed_mbps = s.link_speed_present ? static_cast<int>(speed) : 0;

        const auto rx_bytes =
            static_cast<uint64_t>(cache_.read_int(stat_base + "rx_bytes", 0));
        const auto tx_bytes =
            static_cast<uint64_t>(cache_.read_int(stat_base + "tx_bytes", 0));
        const auto rx_packets =
            static_cast<uint64_t>(cache_.read_int(stat_base + "rx_packets", 0));
        const auto tx_packets =
            static_cast<uint64_t>(cache_.read_int(stat_base + "tx_packets", 0));

        if (prev.have_prev && have_interval) {
            // Counters are monotonic but reset when a driver reloads, so a
            // backwards step is treated as no traffic rather than as an
            // enormous delta.
            const uint64_t rx_delta =
                rx_bytes >= prev.rx_bytes ? rx_bytes - prev.rx_bytes : 0;
            const uint64_t tx_delta =
                tx_bytes >= prev.tx_bytes ? tx_bytes - prev.tx_bytes : 0;
            const uint64_t rx_pkt_delta =
                rx_packets >= prev.rx_packets ? rx_packets - prev.rx_packets : 0;
            const uint64_t tx_pkt_delta =
                tx_packets >= prev.tx_packets ? tx_packets - prev.tx_packets : 0;

            // Divided by the measured interval, not an assumed second: the
            // sample period is configurable from 0.1s upwards, so a hardcoded
            // divisor would misreport by exactly that factor.
            s.rx_bps =
                static_cast<int64_t>(static_cast<double>(rx_delta) * kBitsPerByte / dt);
            s.tx_bps =
                static_cast<int64_t>(static_cast<double>(tx_delta) * kBitsPerByte / dt);
            s.rx_pps = static_cast<int64_t>(static_cast<double>(rx_pkt_delta) / dt);
            s.tx_pps = static_cast<int64_t>(static_cast<double>(tx_pkt_delta) / dt);

            if (s.rx_bps > prev.rx_max_bps) prev.rx_max_bps = s.rx_bps;
            if (s.tx_bps > prev.tx_max_bps) prev.tx_max_bps = s.tx_bps;
            if (prev.rx_min_bps < 0 || s.rx_bps < prev.rx_min_bps)
                prev.rx_min_bps = s.rx_bps;
            if (prev.tx_min_bps < 0 || s.tx_bps < prev.tx_min_bps)
                prev.tx_min_bps = s.tx_bps;
        } else {
            s.rx_bps = s.tx_bps = s.rx_pps = s.tx_pps = 0;
        }

        prev.rx_bytes = rx_bytes;
        prev.tx_bytes = tx_bytes;
        prev.rx_packets = rx_packets;
        prev.tx_packets = tx_packets;
        prev.have_prev = true;

        if (s.link_speed_present) {
            const int64_t link_bps =
                static_cast<int64_t>(s.link_speed_mbps) * kBitsPerMegabit;
            s.rx_pct = std::min(100, static_cast<int>(s.rx_bps * 100 / link_bps));
            s.tx_pct = std::min(100, static_cast<int>(s.tx_bps * 100 / link_bps));
        } else {
            s.rx_pct = 0;
            s.tx_pct = 0;
        }

        s.rx_max_bps = prev.rx_max_bps;
        s.rx_min_bps = prev.rx_min_bps;
        s.tx_max_bps = prev.tx_max_bps;
        s.tx_min_bps = prev.tx_min_bps;
    }
}
