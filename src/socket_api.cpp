// systop — read-only JSON snapshot over a unix socket.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "socket_api.h"
#include <cerrno>
#include <cinttypes>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <grp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

// Readers are transient and served immediately, so the backlog only needs to
// absorb a burst of simultaneous connects.
constexpr int kListenBacklog = 16;

// A client making no progress for this many consecutive polls is dropped, so a
// peer that connects and never reads cannot accumulate descriptors.
constexpr int kMaxStalledRounds = 4;

// Ceiling on concurrent partial writes, so a burst of non-reading clients
// cannot exhaust the descriptor table.
constexpr size_t kMaxPendingWrites = 32;

constexpr int64_t kBitsPerMegabit = 1000000;

// A client that has not reconnected within this many seconds is treated as
// gone, and the collector is free to fall back to its idle rate.
constexpr double kDemandStaleSeconds = 5.0;

double seconds_between(const struct timespec& a, const struct timespec& b) {
    return static_cast<double>(b.tv_sec - a.tv_sec) +
           static_cast<double>(b.tv_nsec - a.tv_nsec) / 1e9;
}

void append_int(std::string& out, int64_t value) {
    char buf[32];
    // PRId64, not %ld: long is 32 bits on armhf and i386, where %ld would read
    // the wrong argument width.
    const int n = snprintf(buf, sizeof(buf), "%" PRId64, value);
    if (n > 0) out.append(buf, static_cast<size_t>(n));
}

void append_key(std::string& out, const char* key) {
    out += '"';
    out += key;
    out += "\":";
}

void append_string_field(std::string& out, const char* key, const std::string& value) {
    append_key(out, key);
    out += '"';
    json_escape(value, out);
    out += '"';
}

void append_int_field(std::string& out, const char* key, int64_t value) {
    append_key(out, key);
    append_int(out, value);
}

int zone_by_label(const CpuSummary& summary, const char* label) {
    for (const CpuTempZone& zone : summary.zones)
        if (zone.label == label) return zone.celsius;
    return 0;
}

}  // namespace

void json_escape(const std::string& in, std::string& out) {
    for (const char raw : in) {
        const auto c = static_cast<unsigned char>(raw);
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                // Everything below 0x20 must be escaped. Emitted as \u00XX
                // rather than dropped, so the output stays a faithful record of
                // what the kernel reported. Marketing names come from an
                // external tool, so this is not hypothetical.
                if (c < 0x20) {
                    char buf[7];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
}

SocketApi::~SocketApi() { shutdown(); }

bool SocketApi::init(const Config& cfg, std::string& error) {
    // A client disconnecting mid-write would otherwise raise SIGPIPE and kill
    // the collector.
    signal(SIGPIPE, SIG_IGN);

    if (cfg.socket_path.empty()) {
        error = "no socket path configured";
        return false;
    }

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (cfg.socket_path.size() >= sizeof(addr.sun_path)) {
        error = "socket path exceeds " + std::to_string(sizeof(addr.sun_path) - 1) +
                " bytes: " + cfg.socket_path;
        return false;
    }
    memcpy(addr.sun_path, cfg.socket_path.c_str(), cfg.socket_path.size());

    listen_fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
        error = std::string("socket: ") + strerror(errno);
        return false;
    }

    // Remove a socket left by an unclean exit -- but only ever a socket. If the
    // path holds anything else that is a misconfiguration, and unlinking it
    // could destroy real data.
    struct stat st;
    if (lstat(cfg.socket_path.c_str(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            error = "refusing to replace non-socket at " + cfg.socket_path;
            close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        unlink(cfg.socket_path.c_str());
    }

    // Bind with everything masked off, then widen deliberately, so the socket
    // is never briefly more permissive than intended.
    const mode_t saved_umask = umask(0777);
    const int rc =
        bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    umask(saved_umask);

    if (rc < 0) {
        error = "bind " + cfg.socket_path + ": " + strerror(errno);
        close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    sock_path_ = cfg.socket_path;

    if (!cfg.socket_group.empty()) {
        // getgrnam_r rather than getgrnam: the latter returns a pointer into a
        // shared static buffer.
        char buf[4096];
        struct group grp {};
        struct group* result = nullptr;
        if (getgrnam_r(cfg.socket_group.c_str(), &grp, buf, sizeof(buf), &result) == 0 &&
            result != nullptr) {
            if (chown(sock_path_.c_str(), static_cast<uid_t>(-1), result->gr_gid) != 0)
                error = "could not set socket group: " + std::string(strerror(errno));
        } else {
            error = "unknown group: " + cfg.socket_group;
        }
    }

    if (chmod(sock_path_.c_str(), cfg.socket_mode) != 0)
        error = "could not set socket mode: " + std::string(strerror(errno));

    if (listen(listen_fd_, kListenBacklog) < 0) {
        error = "listen: " + std::string(strerror(errno));
        shutdown();
        return false;
    }

    return true;
}

void SocketApi::shutdown() {
    for (PendingWrite& w : writing_)
        if (w.fd >= 0) close(w.fd);
    writing_.clear();

    if (listen_fd_ >= 0) {
        close(listen_fd_);
        listen_fd_ = -1;
    }
    if (!sock_path_.empty()) {
        unlink(sock_path_.c_str());
        sock_path_.clear();
    }
}

void SocketApi::build_json(const GpuMonitor& gpu, const CpuMonitor& cpu,
                           const MemoryMonitor& mem, const NetworkMonitor& net,
                           const PowerMonitor& power) {
    // The schema is append-only. Every key present in earlier releases is
    // still emitted under the same name with the same meaning, because
    // third-party readers consume this; new information is added alongside the
    // original fields, never in place of them.
    std::string& out = json_;
    out.clear();
    out += '{';

    // Whole-second wall clock, retained because existing readers expect it.
    struct timespec wall;
    clock_gettime(CLOCK_REALTIME, &wall);
    append_int_field(out, "timestamp", static_cast<int64_t>(wall.tv_sec));

    // Millisecond resolution, because at a 0.1s logging interval whole seconds
    // cannot distinguish consecutive records from one another.
    out += ',';
    append_int_field(out, "timestamp_ms",
                     static_cast<int64_t>(wall.tv_sec) * 1000 +
                         static_cast<int64_t>(wall.tv_nsec / 1000000));

    // How stale the GPU block is. The GPU collector runs asynchronously so a
    // slow card cannot hold up a sample, which means these figures are
    // best-effort rather than exactly on the sample instant.
    out += ',';
    append_int_field(out, "gpu_age_ms",
                     static_cast<int64_t>(gpu.age_seconds() * 1000.0));

    // ── GPU ─────────────────────────────────────────────────────
    out += ",\"gpu\":[";
    const auto& gpus = gpu.stats();
    for (size_t i = 0; i < gpus.size(); i++) {
        const GpuStats& g = gpus[i];
        if (i > 0) out += ',';
        out += '{';
        append_int_field(out, "index", g.index);
        out += ',';
        append_int_field(out, "usage", g.usage);
        out += ',';
        append_int_field(out, "mem_used_mb", g.mem_used_mb);
        out += ',';
        append_int_field(out, "mem_total_mb", g.mem_total_mb);
        out += ',';
        append_int_field(out, "mem_percent", g.mem_percent);
        out += ',';
        append_int_field(out, "temp_edge", g.temp_edge.or_zero());
        out += ',';
        append_int_field(out, "temp_junction", g.temp_junction.or_zero());
        out += ',';
        append_int_field(out, "temp_mem", g.temp_mem.or_zero());
        out += ',';
        append_int_field(out, "sclk_mhz", g.sclk_mhz.or_zero());
        out += ',';
        append_int_field(out, "mclk_mhz", g.mclk_mhz.or_zero());
        out += ',';
        append_int_field(out, "power_avg_w", g.power_avg_w.or_zero());
        out += ',';
        append_int_field(out, "power_cap_w", g.power_cap_w.or_zero());
        out += ',';
        append_int_field(out, "fan_rpm", g.fan_rpm.or_zero());
        out += ',';
        append_int_field(out, "fan_percent", g.fan_percent.or_zero());
        out += ',';
        append_string_field(out, "name", g.name);
        out += ',';
        append_string_field(out, "power_level", g.power_level);

        // Added fields. Byte-accurate pool figures matter on unified-memory
        // parts, where the megabyte fields above are rounded and the old
        // VRAM-only view was actively misleading.
        out += ',';
        append_string_field(out, "vendor", g.vendor);
        out += ',';
        append_string_field(out, "mem_model",
                            g.mem_model == MemoryModel::Unified ? "unified" : "discrete");
        out += ',';
        append_string_field(out, "mem_label", g.mem_label());
        out += ',';
        append_int_field(out, "pool_used_bytes", g.pool_used_bytes);
        out += ',';
        append_int_field(out, "pool_total_bytes", g.pool_total_bytes);
        out += ',';
        append_int_field(out, "vram_used_bytes", g.carve_used_bytes);
        out += ',';
        append_int_field(out, "vram_total_bytes", g.carve_total_bytes);
        out += ',';
        append_int_field(out, "gtt_used_bytes", g.gtt_used_bytes);
        out += ',';
        append_int_field(out, "gtt_total_bytes", g.gtt_total_bytes);
        out += ',';
        append_key(out, "integrated");
        out += g.integrated ? "true" : "false";

        // Names the sensors this card does not have.
        //
        // The numeric fields above must keep reporting 0 for an absent sensor,
        // because that is what existing readers expect. Without this list a
        // consumer cannot tell "no fan fitted" from "fan stopped", so the
        // distinction is carried alongside rather than encoded into the values.
        out += ",\"absent\":[";
        {
            const struct {
                const char* name;
                const Reading& reading;
            } sensors[] = {
                {"temp_edge", g.temp_edge},       {"temp_junction", g.temp_junction},
                {"temp_mem", g.temp_mem},         {"sclk_mhz", g.sclk_mhz},
                {"mclk_mhz", g.mclk_mhz},         {"power_avg_w", g.power_avg_w},
                {"power_cap_w", g.power_cap_w},   {"fan_rpm", g.fan_rpm},
                {"fan_percent", g.fan_percent},
            };
            bool first_absent = true;
            for (const auto& sensor : sensors) {
                if (sensor.reading.present) continue;
                if (!first_absent) out += ',';
                first_absent = false;
                out += '"';
                out += sensor.name;
                out += '"';
            }
        }
        out += ']';
        out += '}';
    }
    out += ']';

    // ── CPU ─────────────────────────────────────────────────────
    const CpuSummary& cs = cpu.summary();
    out += ",\"cpu\":{";
    append_int_field(out, "avg_busy", cs.avg_busy);
    out += ',';
    append_int_field(out, "avg_mhz", cs.avg_mhz);
    out += ',';
    append_int_field(out, "pkg_temp", cs.pkg_temp);
    // Retained for compatibility. The zone list below is the general form; on
    // AMD parts these two names still map onto the first two CCD sensors.
    out += ',';
    append_int_field(out, "ccd1_temp", zone_by_label(cs, "Tccd1"));
    out += ',';
    append_int_field(out, "ccd2_temp", zone_by_label(cs, "Tccd2"));
    out += ',';
    append_int_field(out, "core_count", cpu.core_count());
    out += ',';
    append_int_field(out, "thread_count", cpu.thread_count());

    out += ",\"zones\":[";
    for (size_t i = 0; i < cs.zones.size(); i++) {
        if (i > 0) out += ',';
        out += '{';
        append_string_field(out, "label", cs.zones[i].label);
        out += ',';
        append_int_field(out, "celsius", cs.zones[i].celsius);
        out += '}';
    }
    out += ']';

    out += ",\"cores\":[";
    const auto& cores = cpu.cores();
    for (size_t i = 0; i < cores.size(); i++) {
        if (i > 0) out += ',';
        out += '{';
        append_int_field(out, "core_id", cores[i].core_id);
        out += ',';
        append_int_field(out, "busy_percent", cores[i].busy_percent);
        out += ',';
        append_int_field(out, "freq_mhz", cores[i].freq_mhz);
        out += '}';
    }
    out += "]}";

    // ── Memory ──────────────────────────────────────────────────
    const MemStats& ms = mem.stats();
    out += ",\"memory\":{";
    append_int_field(out, "total_kb", ms.total_kb);
    out += ',';
    append_int_field(out, "used_kb", ms.used_kb);
    out += ',';
    append_int_field(out, "avail_kb", ms.avail_kb);
    out += ',';
    append_int_field(out, "cached_kb", ms.cached_kb);
    out += ',';
    append_int_field(out, "percent", ms.percent);
    out += ',';
    append_int_field(out, "swap_total_kb", ms.swap_total_kb);
    out += ',';
    append_int_field(out, "swap_used_kb", ms.swap_used_kb);
    out += '}';

    // ── Network ─────────────────────────────────────────────────
    out += ",\"network\":[";
    const auto& ifaces = net.stats();
    for (size_t i = 0; i < ifaces.size(); i++) {
        const IfaceStats& n = ifaces[i];
        if (i > 0) out += ',';
        out += '{';
        append_string_field(out, "name", n.name);
        out += ',';
        append_int_field(out, "link_speed_mbps", n.link_speed_mbps);
        out += ',';
        append_int_field(out, "rx_bps", n.rx_bps);
        out += ',';
        append_int_field(out, "tx_bps", n.tx_bps);
        out += ',';
        append_int_field(out, "rx_pps", n.rx_pps);
        out += ',';
        append_int_field(out, "tx_pps", n.tx_pps);
        out += ',';
        append_int_field(out, "rx_pct", n.rx_pct);
        out += ',';
        append_int_field(out, "tx_pct", n.tx_pct);
        // Historically whole megabits per second; kept so existing readers
        // keep working, with exact bit rates added alongside.
        out += ',';
        append_int_field(out, "rx_max_mbps", n.rx_max_bps / kBitsPerMegabit);
        out += ',';
        append_int_field(out, "rx_min_mbps",
                         n.rx_min_bps < 0 ? 0 : n.rx_min_bps / kBitsPerMegabit);
        out += ',';
        append_int_field(out, "tx_max_mbps", n.tx_max_bps / kBitsPerMegabit);
        out += ',';
        append_int_field(out, "tx_min_mbps",
                         n.tx_min_bps < 0 ? 0 : n.tx_min_bps / kBitsPerMegabit);
        out += ',';
        append_int_field(out, "rx_max_bps", n.rx_max_bps);
        out += ',';
        append_int_field(out, "rx_min_bps", n.rx_min_bps < 0 ? 0 : n.rx_min_bps);
        out += ',';
        append_int_field(out, "tx_max_bps", n.tx_max_bps);
        out += ',';
        append_int_field(out, "tx_min_bps", n.tx_min_bps < 0 ? 0 : n.tx_min_bps);
        out += '}';
    }
    out += ']';

    // ── Power ───────────────────────────────────────────────────
    const PowerStats& ps = power.stats();
    out += ",\"power\":{";
    append_key(out, "available");
    out += ps.available ? "true" : "false";
    out += ',';
    append_key(out, "pkg_watt");
    {
        char buf[32];
        const int n = snprintf(buf, sizeof(buf), "%.1f", ps.pkg_watt);
        if (n > 0) out.append(buf, static_cast<size_t>(n));
    }
    out += ',';
    const char* source = "none";
    if (ps.source == PowerSource::Rapl) source = "rapl";
    else if (ps.source == PowerSource::Turbostat) source = "turbostat";
    append_string_field(out, "source", source);
    out += '}';

    out += "}\n";
}

void SocketApi::update(const GpuMonitor& gpu, const CpuMonitor& cpu,
                       const MemoryMonitor& mem, const NetworkMonitor& net,
                       const PowerMonitor& power) {
    build_json(gpu, cpu, mem, net, power);
}

void SocketApi::note_arrival() {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return;
    arrivals_[arrival_next_] = now;
    arrival_next_ = (arrival_next_ + 1) % kDemandWindow;
    if (arrival_count_ < kDemandWindow) arrival_count_++;
}

double SocketApi::observed_demand_interval() const {
    if (arrival_count_ < 2) return -1.0;

    struct timespec ordered[kDemandWindow];
    const size_t start = (arrival_count_ == kDemandWindow) ? arrival_next_ : 0;
    for (size_t i = 0; i < arrival_count_; i++)
        ordered[i] = arrivals_[(start + i) % kDemandWindow];

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1.0;

    // Nobody has called recently: report no demand so the caller can idle.
    if (seconds_between(ordered[arrival_count_ - 1], now) > kDemandStaleSeconds)
        return -1.0;

    // Median gap rather than mean: a single late or duplicated connection
    // should not drag the inferred rate around.
    double gaps[kDemandWindow];
    size_t n = 0;
    for (size_t i = 1; i < arrival_count_; i++) {
        const double gap = seconds_between(ordered[i - 1], ordered[i]);
        if (gap > 0.0) gaps[n++] = gap;
    }
    if (n == 0) return -1.0;

    for (size_t i = 1; i < n; i++) {
        const double key = gaps[i];
        size_t j = i;
        while (j > 0 && gaps[j - 1] > key) {
            gaps[j] = gaps[j - 1];
            j--;
        }
        gaps[j] = key;
    }
    return gaps[n / 2];
}

void SocketApi::pump_writes() {
    for (size_t i = 0; i < writing_.size();) {
        PendingWrite& w = writing_[i];
        bool finished = false;

        while (w.offset < json_.size()) {
            const ssize_t n =
                write(w.fd, json_.data() + w.offset, json_.size() - w.offset);
            if (n > 0) {
                w.offset += static_cast<size_t>(n);
                w.stalled_rounds = 0;
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                // Peer is not reading. Leave it queued rather than blocking the
                // sampler on it; a blocking write here would let any client
                // stall collection indefinitely.
                if (++w.stalled_rounds >= kMaxStalledRounds) finished = true;
                break;
            }
            finished = true;  // EPIPE, ECONNRESET: the client is gone
            break;
        }

        if (w.offset >= json_.size()) finished = true;

        if (finished) {
            close(w.fd);
            writing_[i] = writing_.back();
            writing_.pop_back();
        } else {
            i++;
        }
    }
}

void SocketApi::serve_pending() {
    if (listen_fd_ < 0) return;

    // Finish clients left partially written from an earlier poll first, so an
    // established reader is not starved by a stream of new connections.
    pump_writes();

    if (json_.empty()) return;

    for (;;) {
        const int client =
            accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (client < 0) break;  // EAGAIN once the backlog is drained

        // Note what is absent here: the client is never read from. No request
        // is parsed and nothing the peer sends reaches any logic, so the socket
        // exposes no operation a caller could invoke.
        //
        // The arrival is timed, which is how the collector infers how fast
        // anything is actually watching. That observes the fact of a call, not
        // its contents, so the read-only guarantee is unaffected.
        note_arrival();

        if (writing_.size() >= kMaxPendingWrites) {
            close(client);
            continue;
        }

        PendingWrite w;
        w.fd = client;
        writing_.push_back(w);
    }

    pump_writes();
}
