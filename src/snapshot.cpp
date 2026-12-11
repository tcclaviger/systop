// systop — snapshot decoding and collector client.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "snapshot.h"
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

// Bounds on what will be accepted. The collector's own output is far below
// each of these; they exist so that a corrupted or hostile peer cannot cause
// unbounded work or memory use in the renderer.
constexpr size_t kMaxDocumentBytes = 8u * 1024 * 1024;
constexpr int kMaxDepth = 8;
constexpr size_t kMaxArrayElements = 4096;
constexpr size_t kMaxStringBytes = 4096;

// How long to wait for the collector to deliver a snapshot.
constexpr int kFetchTimeoutMs = 1000;

// A minimal recursive-descent JSON reader covering exactly what the collector
// emits. Written by hand rather than pulled from a library so the project
// keeps its no-dependency property.
class Parser {
public:
    Parser(const std::string& text, std::string& error) : s_(text), error_(error) {}

    bool parse_document(Snapshot& out) {
        skip_ws();
        if (!expect('{')) return false;
        if (!parse_root(out)) return false;
        skip_ws();
        return true;
    }

private:
    const std::string& s_;
    std::string& error_;
    size_t i_ = 0;
    int depth_ = 0;

    bool fail(const char* what) {
        if (error_.empty())
            error_ = std::string(what) + " at offset " + std::to_string(i_);
        return false;
    }

    void skip_ws() {
        while (i_ < s_.size() &&
               (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r'))
            i_++;
    }

    bool at(char c) const { return i_ < s_.size() && s_[i_] == c; }

    bool expect(char c) {
        skip_ws();
        if (!at(c)) return fail("expected a different character");
        i_++;
        return true;
    }

    bool parse_string(std::string& out) {
        skip_ws();
        if (!expect('"')) return false;
        out.clear();
        while (i_ < s_.size()) {
            const char c = s_[i_++];
            if (c == '"') return true;
            if (out.size() >= kMaxStringBytes) return fail("string too long");
            if (c != '\\') {
                out += c;
                continue;
            }
            if (i_ >= s_.size()) return fail("truncated escape");
            const char esc = s_[i_++];
            switch (esc) {
                case '"':  out += '"';  break;
                case '\\': out += '\\'; break;
                case '/':  out += '/';  break;
                case 'b':  out += '\b'; break;
                case 'f':  out += '\f'; break;
                case 'n':  out += '\n'; break;
                case 'r':  out += '\r'; break;
                case 't':  out += '\t'; break;
                case 'u': {
                    if (i_ + 4 > s_.size()) return fail("truncated \\u escape");
                    char hex[5] = {s_[i_], s_[i_ + 1], s_[i_ + 2], s_[i_ + 3], '\0'};
                    i_ += 4;
                    const long cp = strtol(hex, nullptr, 16);
                    // The collector only ever emits \u for control characters;
                    // anything else is encoded as UTF-8 directly. Non-ASCII
                    // escapes are replaced rather than half-decoded, since this
                    // text only ever reaches a terminal.
                    out += (cp > 0 && cp < 0x80) ? static_cast<char>(cp) : '?';
                    break;
                }
                default: return fail("unknown escape");
            }
        }
        return fail("unterminated string");
    }

    bool parse_number(double& out) {
        skip_ws();
        const char* begin = s_.c_str() + i_;
        char* end = nullptr;
        errno = 0;
        const double v = strtod(begin, &end);
        if (end == begin) return fail("expected a number");
        if (errno == ERANGE || !std::isfinite(v)) return fail("number out of range");
        i_ += static_cast<size_t>(end - begin);
        out = v;
        return true;
    }

    bool parse_bool(bool& out) {
        skip_ws();
        if (s_.compare(i_, 4, "true") == 0) { i_ += 4; out = true; return true; }
        if (s_.compare(i_, 5, "false") == 0) { i_ += 5; out = false; return true; }
        return fail("expected true or false");
    }

    // Consume any value without interpreting it, so an unknown key added by a
    // newer collector does not break an older renderer.
    bool skip_value() {
        skip_ws();
        if (i_ >= s_.size()) return fail("unexpected end of input");

        const char c = s_[i_];
        if (c == '"') {
            std::string ignored;
            return parse_string(ignored);
        }
        if (c == '{' || c == '[') {
            if (++depth_ > kMaxDepth) return fail("nesting too deep");
            const char close = (c == '{') ? '}' : ']';
            i_++;
            skip_ws();
            if (at(close)) { i_++; depth_--; return true; }
            for (;;) {
                if (c == '{') {
                    std::string key;
                    if (!parse_string(key)) return false;
                    if (!expect(':')) return false;
                }
                if (!skip_value()) return false;
                skip_ws();
                if (at(',')) { i_++; continue; }
                if (at(close)) { i_++; depth_--; return true; }
                return fail("expected , or closing bracket");
            }
        }
        if (c == 't' || c == 'f') {
            bool ignored;
            return parse_bool(ignored);
        }
        if (s_.compare(i_, 4, "null") == 0) { i_ += 4; return true; }

        double ignored;
        return parse_number(ignored);
    }

    // Iterate an object's members, handing each key to `handler`. The handler
    // returns false if it did not consume the key, in which case the value is
    // skipped.
    template <typename Handler>
    bool parse_object(Handler handler) {
        if (++depth_ > kMaxDepth) return fail("nesting too deep");
        skip_ws();
        if (at('}')) { i_++; depth_--; return true; }

        for (;;) {
            std::string key;
            if (!parse_string(key)) return false;
            if (!expect(':')) return false;

            bool handled = false;
            if (!handler(key, handled)) return false;
            if (!handled && !skip_value()) return false;

            skip_ws();
            if (at(',')) { i_++; continue; }
            if (at('}')) { i_++; depth_--; return true; }
            return fail("expected , or }");
        }
    }

    template <typename Handler>
    bool parse_array(Handler handler) {
        if (++depth_ > kMaxDepth) return fail("nesting too deep");
        if (!expect('[')) return false;
        skip_ws();
        if (at(']')) { i_++; depth_--; return true; }

        size_t count = 0;
        for (;;) {
            if (++count > kMaxArrayElements) return fail("array too long");
            if (!handler()) return false;
            skip_ws();
            if (at(',')) { i_++; continue; }
            if (at(']')) { i_++; depth_--; return true; }
            return fail("expected , or ]");
        }
    }

    // Read an integer-valued member into `target`, clamped to int range.
    bool read_int(int& target) {
        double v;
        if (!parse_number(v)) return false;
        if (v < -2147483648.0) v = -2147483648.0;
        if (v > 2147483647.0) v = 2147483647.0;
        target = static_cast<int>(v);
        return true;
    }

    bool read_int64(int64_t& target) {
        double v;
        if (!parse_number(v)) return false;
        target = static_cast<int64_t>(v);
        return true;
    }

    bool read_reading(Reading& target) {
        int value = 0;
        if (!read_int(value)) return false;
        target.set(value);
        return true;
    }

    bool parse_gpu_entry(Snapshot& out) {
        GpuStats g;
        std::string model;
        std::vector<std::string> absent;
        if (!expect('{')) return false;
        const bool ok = parse_object([&](const std::string& k, bool& handled) {
            handled = true;
            if (k == "index") return read_int(g.index);
            if (k == "usage") return read_int(g.usage);
            if (k == "mem_used_mb") return read_int(g.mem_used_mb);
            if (k == "mem_total_mb") return read_int(g.mem_total_mb);
            if (k == "mem_percent") return read_int(g.mem_percent);
            if (k == "temp_edge") return read_reading(g.temp_edge);
            if (k == "temp_junction") return read_reading(g.temp_junction);
            if (k == "temp_mem") return read_reading(g.temp_mem);
            if (k == "sclk_mhz") return read_reading(g.sclk_mhz);
            if (k == "mclk_mhz") return read_reading(g.mclk_mhz);
            if (k == "power_avg_w") return read_reading(g.power_avg_w);
            if (k == "power_cap_w") return read_reading(g.power_cap_w);
            if (k == "fan_rpm") return read_reading(g.fan_rpm);
            if (k == "fan_percent") return read_reading(g.fan_percent);
            if (k == "name") return parse_string(g.name);
            if (k == "power_level") return parse_string(g.power_level);
            if (k == "vendor") return parse_string(g.vendor);
            if (k == "mem_model") return parse_string(model);
            if (k == "pool_used_bytes") return read_int64(g.pool_used_bytes);
            if (k == "pool_total_bytes") return read_int64(g.pool_total_bytes);
            if (k == "vram_used_bytes") return read_int64(g.carve_used_bytes);
            if (k == "vram_total_bytes") return read_int64(g.carve_total_bytes);
            if (k == "gtt_used_bytes") return read_int64(g.gtt_used_bytes);
            if (k == "gtt_total_bytes") return read_int64(g.gtt_total_bytes);
            if (k == "integrated") return parse_bool(g.integrated);
            if (k == "absent") {
                return parse_array([&]() {
                    std::string name;
                    if (!parse_string(name)) return false;
                    absent.push_back(std::move(name));
                    return true;
                });
            }
            handled = false;
            return true;
        });
        if (!ok) return false;

        // Clear the readings the collector reported as unavailable, so a card
        // with no fan shows as having none rather than as a stopped fan.
        for (const std::string& name : absent) {
            if (name == "temp_edge") g.temp_edge = Reading{};
            else if (name == "temp_junction") g.temp_junction = Reading{};
            else if (name == "temp_mem") g.temp_mem = Reading{};
            else if (name == "sclk_mhz") g.sclk_mhz = Reading{};
            else if (name == "mclk_mhz") g.mclk_mhz = Reading{};
            else if (name == "power_avg_w") g.power_avg_w = Reading{};
            else if (name == "power_cap_w") g.power_cap_w = Reading{};
            else if (name == "fan_rpm") g.fan_rpm = Reading{};
            else if (name == "fan_percent") g.fan_percent = Reading{};
        }

        g.mem_model = (model == "unified") ? MemoryModel::Unified : MemoryModel::Discrete;
        g.valid = true;
        out.gpus.push_back(std::move(g));
        return true;
    }

    bool parse_cpu(Snapshot& out) {
        if (!expect('{')) return false;
        return parse_object([&](const std::string& k, bool& handled) {
            handled = true;
            if (k == "avg_busy") return read_int(out.cpu.avg_busy);
            if (k == "avg_mhz") return read_int(out.cpu.avg_mhz);
            if (k == "pkg_temp") {
                if (!read_int(out.cpu.pkg_temp)) return false;
                out.cpu.pkg_temp_present = out.cpu.pkg_temp != 0;
                return true;
            }
            if (k == "core_count") return read_int(out.core_count);
            if (k == "thread_count") return read_int(out.thread_count);
            if (k == "zones") {
                return parse_array([&]() {
                    CpuTempZone zone;
                    if (!expect('{')) return false;
                    if (!parse_object([&](const std::string& zk, bool& zh) {
                            zh = true;
                            if (zk == "label") return parse_string(zone.label);
                            if (zk == "celsius") return read_int(zone.celsius);
                            zh = false;
                            return true;
                        }))
                        return false;
                    out.cpu.zones.push_back(std::move(zone));
                    return true;
                });
            }
            if (k == "cores") {
                return parse_array([&]() {
                    CoreStats core;
                    if (!expect('{')) return false;
                    if (!parse_object([&](const std::string& ck, bool& ch) {
                            ch = true;
                            if (ck == "core_id") return read_int(core.core_id);
                            if (ck == "busy_percent") return read_int(core.busy_percent);
                            if (ck == "freq_mhz") {
                                if (!read_int(core.freq_mhz)) return false;
                                core.freq_present = true;
                                return true;
                            }
                            ch = false;
                            return true;
                        }))
                        return false;
                    out.cores.push_back(core);
                    return true;
                });
            }
            handled = false;
            return true;
        });
    }

    bool parse_memory(Snapshot& out) {
        if (!expect('{')) return false;
        return parse_object([&](const std::string& k, bool& handled) {
            handled = true;
            if (k == "total_kb") return read_int64(out.memory.total_kb);
            if (k == "used_kb") return read_int64(out.memory.used_kb);
            if (k == "avail_kb") return read_int64(out.memory.avail_kb);
            if (k == "cached_kb") return read_int64(out.memory.cached_kb);
            if (k == "swap_total_kb") return read_int64(out.memory.swap_total_kb);
            if (k == "swap_used_kb") return read_int64(out.memory.swap_used_kb);
            if (k == "percent") return read_int(out.memory.percent);
            handled = false;
            return true;
        });
    }

    bool parse_iface(Snapshot& out) {
        IfaceStats n;
        if (!expect('{')) return false;
        const bool ok = parse_object([&](const std::string& k, bool& handled) {
            handled = true;
            if (k == "name") return parse_string(n.name);
            if (k == "link_speed_mbps") {
                if (!read_int(n.link_speed_mbps)) return false;
                n.link_speed_present = n.link_speed_mbps > 0;
                return true;
            }
            if (k == "rx_bps") return read_int64(n.rx_bps);
            if (k == "tx_bps") return read_int64(n.tx_bps);
            if (k == "rx_pps") return read_int64(n.rx_pps);
            if (k == "tx_pps") return read_int64(n.tx_pps);
            if (k == "rx_pct") return read_int(n.rx_pct);
            if (k == "tx_pct") return read_int(n.tx_pct);
            if (k == "rx_max_bps") return read_int64(n.rx_max_bps);
            if (k == "rx_min_bps") return read_int64(n.rx_min_bps);
            if (k == "tx_max_bps") return read_int64(n.tx_max_bps);
            if (k == "tx_min_bps") return read_int64(n.tx_min_bps);
            handled = false;
            return true;
        });
        if (!ok) return false;
        out.network.push_back(std::move(n));
        return true;
    }

    bool parse_power(Snapshot& out) {
        if (!expect('{')) return false;
        std::string source;
        const bool ok = parse_object([&](const std::string& k, bool& handled) {
            handled = true;
            if (k == "available") return parse_bool(out.power.available);
            if (k == "pkg_watt") return parse_number(out.power.pkg_watt);
            if (k == "source") return parse_string(source);
            handled = false;
            return true;
        });
        if (!ok) return false;
        if (source == "rapl") out.power.source = PowerSource::Rapl;
        else if (source == "turbostat") out.power.source = PowerSource::Turbostat;
        else out.power.source = PowerSource::None;
        return true;
    }

    bool parse_root(Snapshot& out) {
        return parse_object([&](const std::string& k, bool& handled) {
            handled = true;
            if (k == "timestamp") return read_int64(out.timestamp);
            if (k == "gpu") return parse_array([&]() { return parse_gpu_entry(out); });
            if (k == "cpu") return parse_cpu(out);
            if (k == "memory") return parse_memory(out);
            if (k == "network") return parse_array([&]() { return parse_iface(out); });
            if (k == "power") return parse_power(out);
            handled = false;
            return true;
        });
    }
};

}  // namespace

bool snapshot_parse(const std::string& text, Snapshot& out, std::string& error) {
    error.clear();
    if (text.empty()) {
        error = "empty response";
        return false;
    }
    if (text.size() > kMaxDocumentBytes) {
        error = "response exceeds " + std::to_string(kMaxDocumentBytes) + " bytes";
        return false;
    }

    Snapshot parsed;
    Parser parser(text, error);
    if (!parser.parse_document(parsed)) {
        if (error.empty()) error = "malformed snapshot";
        return false;
    }

    out = std::move(parsed);
    return true;
}

bool SnapshotClient::fetch(const std::string& socket_path, Snapshot& out,
                           std::string& error) {
    error.clear();
    if (socket_path.empty()) {
        error = "no collector socket configured";
        return false;
    }

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (socket_path.size() >= sizeof(addr.sun_path)) {
        error = "socket path too long";
        return false;
    }
    memcpy(addr.sun_path, socket_path.c_str(), socket_path.size());

    const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        error = std::string("socket: ") + strerror(errno);
        return false;
    }

    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        error = std::string("cannot reach collector: ") + strerror(errno);
        close(fd);
        return false;
    }

    buffer_.clear();
    char chunk[8192];
    bool timed_out = false;

    for (;;) {
        struct pollfd pfd { fd, POLLIN, 0 };
        const int ready = poll(&pfd, 1, kFetchTimeoutMs);
        if (ready < 0) {
            if (errno == EINTR) continue;
            error = std::string("poll: ") + strerror(errno);
            break;
        }
        if (ready == 0) {
            timed_out = true;
            break;
        }

        const ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n == 0) break;  // collector finished and closed
        if (n < 0) {
            if (errno == EINTR) continue;
            error = std::string("read: ") + strerror(errno);
            break;
        }

        if (buffer_.size() + static_cast<size_t>(n) > kMaxDocumentBytes) {
            error = "collector sent more than the accepted maximum";
            break;
        }
        buffer_.append(chunk, static_cast<size_t>(n));
    }
    close(fd);

    if (timed_out && buffer_.empty()) {
        error = "collector did not respond within " + std::to_string(kFetchTimeoutMs) + "ms";
        return false;
    }
    if (!error.empty()) return false;

    return snapshot_parse(buffer_, out, error);
}
