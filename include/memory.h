#pragma once
#include <cstdint>

struct MemStats {
    int64_t total_kb;
    int64_t used_kb;
    int64_t avail_kb;
    int64_t cached_kb;  // includes buffers
    int percent;
};

class MemoryMonitor {
public:
    ~MemoryMonitor();
    void poll();
    const MemStats& stats() const { return stats_; }

private:
    MemStats stats_{};
    int meminfo_fd_ = -1;
};
