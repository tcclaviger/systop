// systop — cached sysfs and procfs readers.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>

namespace sysfs {

// Conversion factors for the units the kernel reports in. Named so call sites
// read as a conversion rather than as an unexplained integer literal.
namespace units {
constexpr int64_t kMilliCelsiusPerCelsius = 1000;
constexpr int64_t kHertzPerMegahertz = 1000000;
constexpr int64_t kMicrowattPerWatt = 1000000;
constexpr int64_t kMicrojoulePerJoule = 1000000;
constexpr int64_t kKilohertzPerMegahertz = 1000;
constexpr int64_t kBytesPerMebibyte = 1048576;
constexpr int64_t kBytesPerGibibyte = 1073741824;
constexpr int64_t kKibibytesPerGibibyte = 1048576;
constexpr int64_t kIdentity = 1;
}  // namespace units

// Filesystem roots every collector reads from.
//
// These are injected rather than hardcoded so the collection logic can be
// pointed at a captured fixture tree and exercised without the corresponding
// hardware present -- there is otherwise no way to test the unified-memory or
// multi-GPU paths on a machine that lacks those parts.
struct Roots {
    std::string drm = "/sys/class/drm";
    std::string kfd_nodes = "/sys/class/kfd/kfd/topology/nodes";
    std::string powercap = "/sys/class/powercap";
    std::string hwmon = "/sys/class/hwmon";
    std::string cpu = "/sys/devices/system/cpu";
    std::string net = "/sys/class/net";
    std::string proc = "/proc";

    std::string proc_file(const std::string& name) const { return proc + "/" + name; }
};

std::string read_file(const std::string& path);
int64_t read_int(const std::string& path, int64_t fallback = 0);
bool exists(const std::string& path);

// Reads a value and scales it into display units, reporting whether the source
// file existed at all. Distinguishes "sensor absent" from "sensor reads zero".
bool read_scaled(const std::string& path, int64_t divisor, int& out);

// Keeps file descriptors open and re-reads with lseek+read rather than
// open+read+close on every poll cycle.
class CachedReader {
public:
    CachedReader() = default;
    ~CachedReader();
    CachedReader(const CachedReader&) = delete;
    CachedReader& operator=(const CachedReader&) = delete;

    int64_t read_int(const std::string& path, int64_t fallback = 0);

    // Reads and scales through the cached descriptor, reporting whether the
    // attribute exists at all. Distinguishes "sensor absent" from "reads zero"
    // without paying an open and close on every poll.
    bool read_scaled(const std::string& path, int64_t divisor, int& out);

    void invalidate();  // close every cached descriptor (call on re-detect)

private:
    std::unordered_map<std::string, int> fds_;
    int get_fd(const std::string& path);
    bool read_raw(const std::string& path, int64_t& out);
};

}  // namespace sysfs
