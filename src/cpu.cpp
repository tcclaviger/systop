// systop — CPU load, frequency and temperature monitoring.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu.h"
#include <algorithm>
#include <cinttypes>
#include <climits>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <unistd.h>

namespace {

using namespace sysfs::units;

// /proc/stat holds one line per logical CPU plus a few summary lines. Sized to
// comfortably hold a very large machine's worth.
constexpr size_t kProcStatBufSize = 32768;

// Drivers exposing a whole-package temperature: k10temp on AMD, coretemp on
// Intel. Listed in preference order; anything else contributes zones only.
constexpr const char* kPackageDrivers[] = {"k10temp", "coretemp"};

// temp1_input is the package reading on both of the above.
constexpr const char* kPackageTempFile = "temp1_input";

constexpr char kLabelSuffix[] = "_label";
constexpr char kInputSuffix[] = "_input";

// "cpu7" -> 7, or -1 when the name is not exactly cpu<digits>. Guards against
// matching the cpufreq and cpuidle sibling directories.
int parse_cpu_index(const char* name) {
    constexpr char kPrefix[] = "cpu";
    constexpr size_t kPrefixLen = sizeof(kPrefix) - 1;
    if (strncmp(name, kPrefix, kPrefixLen) != 0) return -1;

    const char* p = name + kPrefixLen;
    if (*p == '\0') return -1;
    int index = 0;
    for (; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return -1;
        if (index > INT_MAX / 10) return -1;
        index = index * 10 + (*p - '0');
    }
    return index;
}

}  // namespace

CpuMonitor::CpuMonitor(sysfs::Roots roots) : roots_(std::move(roots)) {}

CpuMonitor::~CpuMonitor() {
    if (stat_fd_ >= 0) close(stat_fd_);
}

void CpuMonitor::init() {
    detect_topology();
    detect_temp_sensors();
    stat_fd_ = open(roots_.proc_file("stat").c_str(), O_RDONLY | O_CLOEXEC);
    poll();  // establish the first /proc/stat baseline
}

void CpuMonitor::detect_topology() {
    cpu_to_core_.clear();
    core_first_cpu_.clear();
    sorted_cores_.clear();

    // Enumerate the CPUs the kernel actually presents rather than trusting
    // std::thread::hardware_concurrency: that reports only online CPUs, and
    // indices stop being contiguous once any CPU is offlined, so deriving a
    // range from a count would read the wrong directories.
    DIR* dir = opendir(roots_.cpu.c_str());
    if (!dir) return;

    std::set<int> cores;
    for (struct dirent* entry = readdir(dir); entry != nullptr; entry = readdir(dir)) {
        const int cpu = parse_cpu_index(entry->d_name);
        if (cpu < 0) continue;

        const std::string cpu_dir = roots_.cpu + "/" + entry->d_name;
        // Where topology is unavailable -- common on ARM parts and inside
        // containers -- treat each thread as its own core.
        const int core_id =
            static_cast<int>(sysfs::read_int(cpu_dir + "/topology/core_id", cpu));

        cpu_to_core_[cpu] = core_id;
        if (cores.insert(core_id).second) core_first_cpu_[core_id] = cpu;
        else if (cpu < core_first_cpu_[core_id]) core_first_cpu_[core_id] = cpu;
    }
    closedir(dir);

    sorted_cores_.assign(cores.begin(), cores.end());
}

void CpuMonitor::detect_temp_sensors() {
    pkg_temp_path_.clear();
    zone_paths_.clear();

    DIR* dir = opendir(roots_.hwmon.c_str());
    if (!dir) return;

    // Collect candidates first so the preferred driver can be chosen
    // deterministically; readdir order is unspecified.
    std::vector<std::pair<std::string, std::string>> candidates;  // name, path
    for (struct dirent* entry = readdir(dir); entry != nullptr; entry = readdir(dir)) {
        if (entry->d_name[0] == '.') continue;
        const std::string path = roots_.hwmon + "/" + entry->d_name;
        std::string name = sysfs::read_file(path + "/name");
        if (!name.empty()) candidates.emplace_back(std::move(name), path);
    }
    closedir(dir);

    std::string chosen;
    for (const char* driver : kPackageDrivers) {
        for (const auto& candidate : candidates) {
            if (candidate.first == driver) { chosen = candidate.second; break; }
        }
        if (!chosen.empty()) break;
    }
    if (chosen.empty()) return;

    if (sysfs::exists(chosen + "/" + kPackageTempFile))
        pkg_temp_path_ = chosen + "/" + kPackageTempFile;

    // Every other labelled sensor on that chip becomes a zone carrying the
    // driver's own label. This picks up Tccd1..TccdN on AMD and the per-core
    // sensors on Intel without hardcoding how many exist.
    DIR* chip = opendir(chosen.c_str());
    if (!chip) return;

    constexpr size_t kSuffixLen = sizeof(kLabelSuffix) - 1;
    std::vector<std::pair<std::string, std::string>> found;  // label, path
    for (struct dirent* entry = readdir(chip); entry != nullptr; entry = readdir(chip)) {
        const size_t name_len = strlen(entry->d_name);
        if (name_len <= kSuffixLen) continue;
        if (strcmp(entry->d_name + name_len - kSuffixLen, kLabelSuffix) != 0) continue;

        const std::string label_path = chosen + "/" + entry->d_name;
        std::string label = sysfs::read_file(label_path);
        if (label.empty()) continue;

        std::string input_path = label_path;
        input_path.replace(input_path.size() - kSuffixLen, kSuffixLen, kInputSuffix);
        if (!sysfs::exists(input_path)) continue;
        if (input_path == pkg_temp_path_) continue;  // already the package

        found.emplace_back(std::move(label), std::move(input_path));
    }
    closedir(chip);

    // Sort by label so zone order is stable between runs.
    std::sort(found.begin(), found.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto& entry : found) zone_paths_.emplace_back(entry.second, entry.first);
}

void CpuMonitor::read_temps() {
    summary_.pkg_temp = 0;
    summary_.pkg_temp_present = false;
    summary_.zones.clear();

    if (!pkg_temp_path_.empty()) {
        int value = 0;
        if (sysfs::read_scaled(pkg_temp_path_, kMilliCelsiusPerCelsius, value)) {
            summary_.pkg_temp = value;
            summary_.pkg_temp_present = true;
        }
    }

    for (const auto& zone : zone_paths_) {
        int value = 0;
        if (!sysfs::read_scaled(zone.first, kMilliCelsiusPerCelsius, value)) continue;
        summary_.zones.push_back({zone.second, value});
    }
}

void CpuMonitor::poll() {
    if (stat_fd_ < 0) return;
    if (lseek(stat_fd_, 0, SEEK_SET) < 0) return;

    char buf[kProcStatBufSize];
    const ssize_t n = read(stat_fd_, buf, sizeof(buf) - 1);
    if (n <= 0) return;
    buf[n] = '\0';

    std::unordered_map<int, int64_t> busy_sum;
    std::unordered_map<int, int> busy_count;
    for (const int core : sorted_cores_) {
        busy_sum[core] = 0;
        busy_count[core] = 0;
    }

    for (char* p = buf; *p != '\0';) {
        char* eol = strchr(p, '\n');
        if (!eol) break;

        // Per-CPU lines only ("cpu0 ..."), not the "cpu " aggregate.
        if (p[0] == 'c' && p[1] == 'p' && p[2] == 'u' && p[3] >= '0' && p[3] <= '9') {
            int cpu = 0;
            uint64_t user, nice, sys, idle, iowait, irq, softirq, steal;
            const int matched =
                sscanf(p,
                       "cpu%d %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64
                       " %" SCNu64 " %" SCNu64 " %" SCNu64 " %" SCNu64,
                       &cpu, &user, &nice, &sys, &idle, &iowait, &irq, &softirq, &steal);
            if (matched == 9) {
                const uint64_t now_idle = idle + iowait;
                const uint64_t now_total =
                    user + nice + sys + idle + iowait + irq + softirq + steal;

                int busy = 0;
                auto prev = prev_.find(cpu);
                if (prev != prev_.end() && now_total >= prev->second.total) {
                    const uint64_t total_delta = now_total - prev->second.total;
                    const uint64_t idle_delta =
                        now_idle >= prev->second.idle ? now_idle - prev->second.idle : 0;
                    if (total_delta > 0 && idle_delta <= total_delta) {
                        busy = static_cast<int>((total_delta - idle_delta) * 100 /
                                                total_delta);
                    }
                }
                prev_[cpu] = {now_total, now_idle};

                auto core = cpu_to_core_.find(cpu);
                if (core != cpu_to_core_.end()) {
                    busy_sum[core->second] += busy;
                    busy_count[core->second]++;
                }
            }
        }
        p = eol + 1;
    }

    cores_.resize(sorted_cores_.size());
    int64_t total_busy = 0, total_mhz = 0;
    int freq_samples = 0;

    for (size_t i = 0; i < sorted_cores_.size(); i++) {
        const int core = sorted_cores_[i];
        CoreStats& stats = cores_[i];
        stats.core_id = core;

        const int count = busy_count[core];
        stats.busy_percent = count > 0 ? static_cast<int>(busy_sum[core] / count) : 0;

        const std::string freq_path = roots_.cpu + "/cpu" +
                                      std::to_string(core_first_cpu_[core]) +
                                      "/cpufreq/scaling_cur_freq";
        const int64_t khz = cache_.read_int(freq_path, -1);
        stats.freq_present = khz >= 0;
        stats.freq_mhz =
            stats.freq_present ? static_cast<int>(khz / kKilohertzPerMegahertz) : 0;

        total_busy += stats.busy_percent;
        if (stats.freq_present) {
            total_mhz += stats.freq_mhz;
            freq_samples++;
        }
    }

    const int core_count = static_cast<int>(sorted_cores_.size());
    summary_.avg_busy = core_count > 0 ? static_cast<int>(total_busy / core_count) : 0;
    summary_.avg_mhz = freq_samples > 0 ? static_cast<int>(total_mhz / freq_samples) : 0;

    read_temps();
}
