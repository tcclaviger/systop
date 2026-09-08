// systop — CPU package power monitoring.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "power.h"
#include "sysfs.h"
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

namespace {

// The energy delta must be divided by real elapsed time, and CLOCK_MONOTONIC
// cannot jump backwards when the wall clock is stepped.
double elapsed_seconds(const struct timespec& a, const struct timespec& b) {
    return static_cast<double>(b.tv_sec - a.tv_sec) +
           static_cast<double>(b.tv_nsec - a.tv_nsec) / 1e9;
}

}  // namespace

// ── RAPL ────────────────────────────────────────────────────────

bool PowerMonitor::rapl_init() {
    DIR* d = opendir(roots_.powercap.c_str());
    if (!d) {
        rapl_status_ = RaplStatus::NoPowercap;
        return false;
    }

    // Entries look like "intel-rapl:0" (a package) and "intel-rapl:0:0" (a
    // subdomain such as core or dram). We want the package, whose name file
    // reads "package-N". On multi-socket machines this takes socket 0.
    std::string found;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        if (e->d_name[0] == '.') continue;
        std::string dir = roots_.powercap + "/" + e->d_name;
        std::string name = sysfs::read_file(dir + "/name");
        if (name.rfind("package-", 0) != 0) continue;
        if (name == "package-0") { found = dir; break; }
        if (found.empty()) found = dir;  // accept any package if 0 is absent
    }
    closedir(d);

    if (found.empty()) {
        rapl_status_ = RaplStatus::NoPackage;
        return false;
    }

    rapl_path_ = found + "/energy_uj";

    // The wrap point is published separately and stays world readable even
    // where the counter itself does not, so read it before opening the counter.
    rapl_max_range_uj_ =
        static_cast<uint64_t>(sysfs::read_int(found + "/max_energy_range_uj", 0));

    // O_CLOEXEC so the descriptor is never inherited by a child process.
    rapl_fd_ = open(rapl_path_.c_str(), O_RDONLY | O_CLOEXEC);
    if (rapl_fd_ < 0) {
        rapl_status_ = (errno == EACCES || errno == EPERM)
                           ? RaplStatus::PermissionDenied
                           : RaplStatus::NoPackage;
        return false;
    }

    rapl_status_ = RaplStatus::Ok;
    return true;
}

bool PowerMonitor::rapl_poll() {
    if (rapl_fd_ < 0) return false;

    if (lseek(rapl_fd_, 0, SEEK_SET) < 0) return false;
    char buf[32];
    ssize_t n = read(rapl_fd_, buf, sizeof(buf) - 1);
    if (n <= 0) return false;
    buf[n] = '\0';

    errno = 0;
    char* end = nullptr;
    unsigned long long raw = strtoull(buf, &end, 10);
    if (end == buf || errno == ERANGE) return false;
    uint64_t energy_uj = static_cast<uint64_t>(raw);

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return false;

    // Power is a rate, so the first reading only establishes a baseline.
    if (!have_prev_) {
        prev_energy_uj_ = energy_uj;
        prev_time_ = now;
        have_prev_ = true;
        return false;
    }

    double dt = elapsed_seconds(prev_time_, now);

    // The counter free-runs and wraps at max_energy_range_uj. On this class of
    // hardware that is about 65.5 kJ, which at 200 W wraps roughly every five
    // minutes, so wrapping is routine rather than exceptional.
    uint64_t delta_uj;
    if (energy_uj >= prev_energy_uj_) {
        delta_uj = energy_uj - prev_energy_uj_;
    } else if (rapl_max_range_uj_ > 0) {
        delta_uj = (rapl_max_range_uj_ - prev_energy_uj_) + energy_uj;
    } else {
        // Went backwards with no known wrap point: drop the sample rather than
        // report a fabricated figure.
        prev_energy_uj_ = energy_uj;
        prev_time_ = now;
        return false;
    }

    prev_energy_uj_ = energy_uj;
    prev_time_ = now;

    // Below a millisecond the reading is mostly quantisation noise; the
    // hardware updates the counter at roughly that rate.
    if (dt < 0.001) return false;

    // A delta of a full wrap or more means an entire cycle was missed, so the
    // true energy is unknowable. Skipping beats under-reporting.
    if (rapl_max_range_uj_ > 0 && delta_uj >= rapl_max_range_uj_) return false;

    double watts = (static_cast<double>(delta_uj) / 1e6) / dt;

    // Guard against a counter reset or a suspend/resume producing nonsense.
    if (watts < 0.0 || watts > 10000.0) return false;

    stats_.pkg_watt = watts;
    stats_.available = true;
    stats_.source = PowerSource::Rapl;
    return true;
}

// ── turbostat (legacy fallback) ─────────────────────────────────

bool PowerMonitor::turbostat_init() {
    // Only viable where a passwordless sudo rule already exists; never prompt.
    if (system("command -v turbostat >/dev/null 2>&1 && sudo -n true 2>/dev/null") != 0)
        return false;

    pipe_ = popen("sudo -n turbostat --quiet --Summary --show PkgWatt --interval 1 2>/dev/null", "r");
    if (!pipe_) return false;

    int fd = fileno(pipe_);
    if (fd >= 0) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    return true;
}

void PowerMonitor::turbostat_poll() {
    if (!pipe_) return;

    char buf[256];
    while (fgets(buf, sizeof(buf), pipe_)) {
        if (strstr(buf, "PkgWatt")) continue;  // header line
        double pkg = 0;
        if (sscanf(buf, "%lf", &pkg) == 1) {
            stats_.pkg_watt = pkg;
            stats_.available = true;
            stats_.source = PowerSource::Turbostat;
        }
    }
    if (!feof(pipe_)) clearerr(pipe_);
}

// ── Public interface ────────────────────────────────────────────

void PowerMonitor::init(const Config& cfg) {
    // RAPL first: no external package, no subprocess, no sudo.
    if (rapl_init()) return;

    // turbostat is opt-in only. It needs a kernel-version-specific package and
    // a passwordless sudo rule, both a far wider grant than the single-file
    // udev rule RAPL needs, so it is never enabled automatically.
    if (cfg.turbostat == Tristate::On) turbostat_init();
}

void PowerMonitor::poll() {
    if (rapl_fd_ >= 0) {
        rapl_poll();
        return;
    }
    turbostat_poll();
}

void PowerMonitor::shutdown() {
    if (rapl_fd_ >= 0) {
        close(rapl_fd_);
        rapl_fd_ = -1;
    }
    if (pipe_) {
        pclose(pipe_);
        pipe_ = nullptr;
    }
}
