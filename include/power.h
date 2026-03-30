#pragma once
#include <cstdio>

struct PowerStats {
    double pkg_watt;
    double cor_watt;
    double soc_watt;
    bool available;
};

class PowerMonitor {
public:
    ~PowerMonitor() { shutdown(); }
    PowerMonitor() = default;
    PowerMonitor(const PowerMonitor&) = delete;
    PowerMonitor& operator=(const PowerMonitor&) = delete;

    void init();
    void poll();
    void shutdown();
    const PowerStats& stats() const { return stats_; }

private:
    FILE* pipe_ = nullptr;
    PowerStats stats_{0, 0, 0, false};
};
