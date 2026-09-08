// systop — CPU load, frequency and temperature monitoring.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "sysfs.h"
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

struct CoreStats {
    int core_id = 0;
    int busy_percent = 0;
    int freq_mhz = 0;
    bool freq_present = false;
};

// One labelled temperature sensor on the package.
//
// Held as a list rather than fixed ccd1/ccd2 fields: the number of sensors is
// a property of the part, not a constant. A 9950X exposes two CCD sensors, a
// Threadripper or EPYC many more, and Intel or ARM parts publish an entirely
// different set of labels. The driver's own label is kept verbatim so the
// display never has to guess what a zone represents.
struct CpuTempZone {
    std::string label;  // as published by the driver, e.g. "Tccd1"
    int celsius = 0;
};

struct CpuSummary {
    int avg_busy = 0;
    int avg_mhz = 0;
    int pkg_temp = 0;
    bool pkg_temp_present = false;
    std::vector<CpuTempZone> zones;
};

class CpuMonitor {
public:
    explicit CpuMonitor(sysfs::Roots roots = {});
    ~CpuMonitor();
    CpuMonitor(const CpuMonitor&) = delete;
    CpuMonitor& operator=(const CpuMonitor&) = delete;

    void init();
    void poll();

    const std::vector<CoreStats>& cores() const { return cores_; }
    const CpuSummary& summary() const { return summary_; }
    int core_count() const { return static_cast<int>(cores_.size()); }
    int thread_count() const { return static_cast<int>(cpu_to_core_.size()); }

private:
    struct ThreadPrev {
        uint64_t total = 0;
        uint64_t idle = 0;
    };

    sysfs::Roots roots_;
    int stat_fd_ = -1;

    std::unordered_map<int, int> cpu_to_core_;     // logical cpu -> core id
    std::unordered_map<int, int> core_first_cpu_;  // core id -> first logical cpu
    std::vector<int> sorted_cores_;
    std::unordered_map<int, ThreadPrev> prev_;
    std::vector<CoreStats> cores_;
    CpuSummary summary_;
    sysfs::CachedReader cache_;

    // Discovered temperature sources: absolute path paired with its label.
    std::string pkg_temp_path_;
    std::vector<std::pair<std::string, std::string>> zone_paths_;

    void detect_topology();
    void detect_temp_sensors();
    void read_temps();
};
