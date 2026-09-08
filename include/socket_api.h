// systop — read-only JSON snapshot over a unix socket.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "config.h"
#include "cpu.h"
#include "gpu.h"
#include "memory.h"
#include "network.h"
#include "power.h"
#include <string>
#include <vector>

// Publishes the collected snapshot on an AF_UNIX socket.
//
// The channel is deliberately unidirectional. A connecting client is never
// read from: no request is parsed, no command is accepted, and nothing a peer
// sends can influence this process. The server writes the current snapshot and
// closes. That is why the socket needs no authentication beyond filesystem
// permissions -- there is no operation for a caller to invoke.
//
// AF_UNIX also confines it to the local host: there is no network listener, so
// it is reachable only by processes that can traverse to its path.
class SocketApi {
public:
    SocketApi() = default;
    ~SocketApi();
    SocketApi(const SocketApi&) = delete;
    SocketApi& operator=(const SocketApi&) = delete;

    // Creates the listening socket. Returns false and leaves the object
    // inactive on failure; the caller decides whether that is fatal.
    bool init(const Config& cfg, std::string& error);
    void shutdown();

    // Serialise current state. Call once per sample.
    //
    // GPU figures are whatever the asynchronous collector last published, which
    // at short intervals may be older than the rest of the sample. The age is
    // published alongside so a consumer can judge freshness rather than having
    // to assume it.
    void update(const GpuMonitor& gpu, const CpuMonitor& cpu, const MemoryMonitor& mem,
                const NetworkMonitor& net, const PowerMonitor& power);

    // Accept pending clients and hand each the snapshot. Never blocks: a peer
    // that will not read is dropped rather than stalling the collector.
    void serve_pending();

    int fd() const { return listen_fd_; }
    bool active() const { return listen_fd_ >= 0; }

    // The most recent snapshot, reused by the metric log.
    const std::string& snapshot() const { return json_; }

    // How often clients are currently asking for data, in seconds, or a
    // negative value when nobody has connected recently.
    //
    // Derived purely from the arrival times of connections. Nothing a client
    // sends is read, so this does not weaken the read-only guarantee: the
    // daemon observes that a client called, not anything it said.
    //
    // This is what lets the collector sample only as fast as something is
    // actually watching, rather than running at the fastest rate any client
    // might one day want.
    double observed_demand_interval() const;

private:
    int listen_fd_ = -1;
    std::string sock_path_;
    std::string json_;

    // Clients still being written to. A slow reader is carried across polls
    // rather than blocking the sampler, and dropped once it stops making
    // progress.
    struct PendingWrite {
        int fd = -1;
        size_t offset = 0;
        int stalled_rounds = 0;
    };
    std::vector<PendingWrite> writing_;

    // Arrival times of recent connections, oldest first. A short ring is
    // enough: the median gap over a handful of samples tracks a client's
    // polling rate closely while ignoring one late arrival.
    static constexpr size_t kDemandWindow = 8;
    struct timespec arrivals_[kDemandWindow]{};
    size_t arrival_count_ = 0;
    size_t arrival_next_ = 0;

    void note_arrival();

    void build_json(const GpuMonitor& gpu, const CpuMonitor& cpu,
                    const MemoryMonitor& mem, const NetworkMonitor& net,
                    const PowerMonitor& power);
    void pump_writes();
};

// Escapes a string for use inside a JSON string literal, per RFC 8259.
void json_escape(const std::string& in, std::string& out);
