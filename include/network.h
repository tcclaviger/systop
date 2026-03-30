#pragma once
#include "sysfs.h"
#include <string>
#include <vector>
#include <cstdint>

struct IfaceStats {
    std::string name;
    int link_speed_mbps = 0;
    int64_t rx_bps = 0;
    int64_t tx_bps = 0;
    int64_t rx_pps = 0;
    int64_t tx_pps = 0;
    int rx_pct = 0;
    int tx_pct = 0;
    int rx_max_mbps = 0;
    int rx_min_mbps = 0;
    int tx_max_mbps = 0;
    int tx_min_mbps = 0;
};

class NetworkMonitor {
public:
    void detect();
    void poll();
    const std::vector<IfaceStats>& stats() const { return stats_; }

private:
    struct IfacePrev {
        std::string name;
        uint64_t rx_bytes;
        uint64_t tx_bytes;
        uint64_t rx_packets;
        uint64_t tx_packets;
        int rx_max;
        int rx_min;
        int tx_max;
        int tx_min;
    };
    std::vector<IfacePrev> ifaces_;
    std::vector<IfaceStats> stats_;
    sysfs::CachedReader cache_;
};
