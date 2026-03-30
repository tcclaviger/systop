#pragma once
#include "sysfs.h"
#include <string>
#include <vector>
#include <cstdio>
#include <ctime>

struct GpuStats {
    int index = 0;
    int usage = 0;
    int mem_used_mb = 0;
    int mem_total_mb = 0;
    int mem_percent = 0;
    int temp_edge = 0;
    int temp_junction = 0;
    int temp_mem = 0;
    int sclk_mhz = 0;
    int mclk_mhz = 0;
    int power_avg_w = 0;
    int power_cap_w = 0;
    int fan_rpm = 0;
    int fan_percent = 0;
    bool valid = false;
    std::string name;
    std::string power_level;
};

class GpuMonitor {
public:
    ~GpuMonitor();
    GpuMonitor() = default;
    GpuMonitor(const GpuMonitor&) = delete;
    GpuMonitor& operator=(const GpuMonitor&) = delete;

    void detect();
    void poll();
    void poll_power_levels(int min_interval_s);
    const std::vector<GpuStats>& stats() const { return stats_; }
    int count() const { return static_cast<int>(cards_.size()); }

private:
    struct CardInfo {
        std::string drm_path;
        std::string hwmon_path;
        std::string marketing_name;
    };
    std::vector<CardInfo> cards_;
    std::vector<GpuStats> stats_;
    sysfs::CachedReader cache_;

    // Async rocm-smi polling
    FILE* smi_pipe_ = nullptr;
    char smi_buf_[4096];
    int smi_off_ = 0;
    time_t smi_last_ = 0;
    std::vector<std::string> power_levels_;
    void parse_smi_output();

    // Marketing name cache (persists across re-detects)
    std::unordered_map<std::string, std::string> name_cache_;
    bool names_loaded_ = false;
};
