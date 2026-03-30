#pragma once
#include "gpu.h"
#include "cpu.h"
#include "memory.h"
#include "network.h"
#include "power.h"

class SocketApi {
public:
    ~SocketApi() { shutdown(); }
    SocketApi() = default;
    SocketApi(const SocketApi&) = delete;
    SocketApi& operator=(const SocketApi&) = delete;

    bool init(const char* path = "/tmp/systop.sock");
    void shutdown();

    // Serialize current stats into dynamically sized buffer (call once per frame)
    void update_json(const GpuMonitor& gpu,
                     const CpuMonitor& cpu,
                     const MemoryMonitor& mem,
                     const NetworkMonitor& net,
                     const PowerMonitor& power);

    // Non-blocking: accept one pending client, write buffer, close.
    void poll_clients();

    int fd() const { return listen_fd_; }

private:
    int listen_fd_ = -1;
    char sock_path_[108]{};
    char* json_buf_ = nullptr;
    int json_cap_ = 0;
    int json_len_ = 0;

    int build_json(char* buf, int cap,
                   const GpuMonitor& gpu, const CpuMonitor& cpu,
                   const MemoryMonitor& mem, const NetworkMonitor& net,
                   const PowerMonitor& power);
};
