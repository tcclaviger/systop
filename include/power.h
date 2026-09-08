// systop — CPU package power monitoring.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "config.h"
#include "sysfs.h"
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

// How CPU package power was obtained, so the UI and --check-deps can explain
// an unavailable reading instead of just showing N/A.
enum class PowerSource {
    None,        // nothing usable found
    Rapl,        // powercap RAPL energy counter (preferred, no external tools)
    Turbostat,   // legacy: turbostat subprocess via sudo
};

// Why RAPL could not be used. Drives the hint printed by --check-deps.
enum class RaplStatus {
    Ok,
    NoPowercap,     // /sys/class/powercap absent: no RAPL driver loaded
    NoPackage,      // powercap present but no package-N domain
    PermissionDenied,  // energy_uj exists but is not readable by this user
};

struct PowerStats {
    double pkg_watt = 0.0;
    bool available = false;
    PowerSource source = PowerSource::None;
};

// Reads CPU package power.
//
// Primary source is the powercap RAPL energy counter, which needs no external
// package. The kernel ships /sys/class/powercap/intel-rapl:*/energy_uj as mode
// 0400 root as a PLATYPUS mitigation (CVE-2020-8694 / CVE-2020-12912), so an
// unprivileged process normally cannot read it. The shipped udev rule grants
// group read to the dedicated systop account; where that rule is absent the
// monitor degrades to reporting power as unavailable.
//
// Despite the "intel-rapl" naming, intel_rapl_msr binds AMD Zen and later, so
// this path works on both vendors.
class PowerMonitor {
public:
    explicit PowerMonitor(sysfs::Roots roots = {}) : roots_(std::move(roots)) {}
    ~PowerMonitor() { shutdown(); }
    PowerMonitor(const PowerMonitor&) = delete;
    PowerMonitor& operator=(const PowerMonitor&) = delete;

    void init(const Config& cfg);
    void poll();
    void shutdown();

    const PowerStats& stats() const { return stats_; }
    RaplStatus rapl_status() const { return rapl_status_; }
    const std::string& rapl_path() const { return rapl_path_; }

private:
    sysfs::Roots roots_;

    // ── RAPL ────────────────────────────────────────────────────
    int rapl_fd_ = -1;
    std::string rapl_path_;
    RaplStatus rapl_status_ = RaplStatus::NoPowercap;
    uint64_t rapl_max_range_uj_ = 0;  // counter wraps at this value
    uint64_t prev_energy_uj_ = 0;
    struct timespec prev_time_{};
    bool have_prev_ = false;

    bool rapl_init();
    bool rapl_poll();

    // ── turbostat (legacy fallback) ─────────────────────────────
    FILE* pipe_ = nullptr;
    bool turbostat_init();
    void turbostat_poll();

    PowerStats stats_;
};
