#pragma once
#include "sysfs.h"
#include <string>
#include <vector>
#include <unordered_map>
#include <cstdint>

struct CoreStats {
    int core_id;
    int busy_percent;
    int freq_mhz;
};

struct CpuSummary {
    int avg_busy;
    int avg_mhz;
    int pkg_temp;       // °C, from k10temp/coretemp
    int ccd1_temp;
    int ccd2_temp;
};

class CpuMonitor {
public:
    ~CpuMonitor();
    void init();
    void poll();
    const std::vector<CoreStats>& cores() const { return cores_; }
    const CpuSummary& summary() const { return summary_; }
    int core_count() const { return static_cast<int>(cores_.size()); }
    int thread_count() const { return num_cpus_; }

private:
    struct ThreadPrev {
        uint64_t total;
        uint64_t idle;
    };

    int num_cpus_ = 0;
    int stat_fd_ = -1;
    std::unordered_map<int, int> cpu_to_core_;          // thread -> core_id
    std::unordered_map<int, int> core_first_cpu_;        // core_id -> first thread
    std::vector<int> sorted_cores_;
    std::unordered_map<int, ThreadPrev> prev_;
    std::vector<CoreStats> cores_;
    CpuSummary summary_{};
    sysfs::CachedReader cache_;

    // hwmon paths
    std::string hwmon_dir_;
    std::string ccd1_path_;
    std::string ccd2_path_;

    void detect_topology();
    void detect_temp_sensors();
};
