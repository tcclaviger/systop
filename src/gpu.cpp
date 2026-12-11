// systop — GPU monitoring.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <unordered_map>

// Prefer the kernel's own definitions over transcribing values here. The header
// comes from linux-libc-dev, present on any machine able to build against the
// kernel UAPI; the fallback keeps the build working where it is absent.
#if __has_include(<linux/kfd_sysfs.h>)
#include <linux/kfd_sysfs.h>
#endif

namespace {

using namespace sysfs::units;

#ifdef HSA_MEM_HEAP_TYPE_FB_PUBLIC
constexpr int kHeapTypeFramebufferPublic = HSA_MEM_HEAP_TYPE_FB_PUBLIC;
#else
// Value from include/uapi/linux/kfd_sysfs.h.
constexpr int kHeapTypeFramebufferPublic = 1;
#endif

// The attribute whose presence identifies a card as amdgpu-driven.
constexpr char kBusyAttr[] = "gpu_busy_percent";

// KFD and amdgpu count as agreeing when they differ by less than this fraction
// of the reported VRAM, absorbing benign rounding without masking the
// order-of-magnitude gap a carve-out produces.
constexpr int64_t kPoolAgreementDivisor = 16;

// Compute units, expressed as SIMDs, above which a shared-memory GPU is
// treated as an APU rather than a display iGPU.
//
// Both kinds lack dedicated memory and KFD credits both with the whole GTT
// aperture, but only one can meaningfully use it. An APU genuinely lives in
// system memory; a display iGPU cannot, and its firmware carve-out is the
// honest figure.
//
// The line sits between the desktop display adapters and the smallest real
// APU iGPU. SIMD count is twice the compute-unit count:
//
//     Raphael 610M       2 CU    4 SIMDs   display output only
//     ---- threshold ----
//     Radeon 840M        4 CU    8 SIMDs   APU, lives in system memory
//     Cezanne Vega 6     6 CU   12 SIMDs   smallest APU AMD ever shipped
//     Radeon 860M/760M   8 CU   16 SIMDs
//     Renoir Vega 8      8 CU   16 SIMDs
//     Radeon 780M/880M  12 CU   24 SIMDs
//     Raven Ridge Vega 11 11 CU 22 SIMDs
//     Radeon 890M       16 CU   32 SIMDs
//     Radeon 8060S      40 CU   80 SIMDs   Strix Halo
//
// Every part from the 840M upward relies on GTT, so the cut has to sit below
// 8 rather than at some midpoint: a threshold of 16 would have reported an
// 860M laptop as having 512 MB of graphics memory. The range above holds from
// Zen 1 through Strix Halo.
//
// Known limitation: Mendocino (Ryzen 7020) ships a 2 CU Radeon 610M, the same
// name and width as the Raphael desktop display adapter, but as a laptop APU
// whose only GPU does depend on shared memory. Nothing measurable separates
// them, so it is reported from the carve-out. That matches what every other
// tool does today, so it is no worse than the status quo rather than a new
// error.
//
// This measures capability rather than identity on purpose. Keying on device
// IDs or marketing names would mean maintaining a list of every AMD APU ever
// released and silently misreporting anything not yet on it, which is very
// likely why this has gone unfixed elsewhere.
constexpr long long kApuSimdThreshold = 7;

// "card3" -> 3, or -1 if the name is not exactly card<digits>.
//
// Replaces a std::regex match. The regex engine costs a great deal of binary
// size for this one pattern, and comparing names as strings would also sort
// card10 ahead of card2.
int parse_card_index(const char* name) {
    constexpr char kPrefix[] = "card";
    constexpr size_t kPrefixLen = sizeof(kPrefix) - 1;
    if (strncmp(name, kPrefix, kPrefixLen) != 0) return -1;

    const char* p = name + kPrefixLen;
    if (*p == '\0') return -1;
    int index = 0;
    for (; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return -1;
        if (index > INT_MAX / 10) return -1;
        index = index * 10 + (*p - '0');
    }
    return index;
}

// KFD encodes a GPU's PCI address as (bus << 8) | (device << 3) | function.
// Verified on this machine: 0000:07:00.0 -> 1792, 0000:89:00.0 -> 35072.
bool bdf_to_location_id(const std::string& bdf, unsigned& out) {
    constexpr unsigned kBusShift = 8;
    constexpr unsigned kDeviceShift = 3;
    unsigned domain, bus, device, function;
    if (sscanf(bdf.c_str(), "%x:%x:%x.%x", &domain, &bus, &device, &function) != 4)
        return false;
    out = (bus << kBusShift) | (device << kDeviceShift) | function;
    return true;
}

bool read_property(const std::string& path, const char* key, long long& out) {
    FILE* f = fopen(path.c_str(), "re");
    if (!f) return false;

    const size_t key_len = strlen(key);
    bool found = false;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, key_len) != 0) continue;
        if (line[key_len] != ' ' && line[key_len] != '\t') continue;
        errno = 0;
        char* end = nullptr;
        const long long v = strtoll(line + key_len, &end, 10);
        if (end != line + key_len && errno != ERANGE) {
            out = v;
            found = true;
        }
        break;
    }
    fclose(f);
    return found;
}

struct KfdInfo {
    int64_t pool_bytes = 0;   // framebuffer heaps, 0 when unknown
    long long simd_count = 0; // compute units, 0 when unknown
    bool found = false;
};

// Look up a device in the KFD topology.
//
// KFD is the authority on what a GPU can address. On the integrated part of
// the development machine it reports 117.8 GiB where amdgpu's
// mem_info_vram_total claims 16 GiB; on each discrete card the two agree
// exactly. That disagreement is what identifies shared memory.
//
// simd_count comes from the same node, and is what separates a compute APU
// from a display iGPU -- KFD credits both with the entire GTT aperture, so the
// pool size alone cannot tell them apart.
KfdInfo kfd_lookup(const std::string& kfd_nodes, const std::string& bdf) {
    KfdInfo info;
    unsigned wanted = 0;
    if (!bdf_to_location_id(bdf, wanted)) return info;

    DIR* nodes = opendir(kfd_nodes.c_str());
    if (!nodes) return info;  // amdkfd not loaded; caller falls back

    for (struct dirent* node = readdir(nodes); node != nullptr; node = readdir(nodes)) {
        if (node->d_name[0] == '.') continue;
        const std::string node_dir = kfd_nodes + "/" + node->d_name;

        long long location = -1;
        if (!read_property(node_dir + "/properties", "location_id", location)) continue;
        if (location < 0 || static_cast<unsigned>(location) != wanted) continue;

        info.found = true;
        read_property(node_dir + "/properties", "simd_count", info.simd_count);

        const std::string banks_dir = node_dir + "/mem_banks";
        DIR* banks = opendir(banks_dir.c_str());
        if (!banks) break;
        for (struct dirent* bank = readdir(banks); bank != nullptr; bank = readdir(banks)) {
            if (bank->d_name[0] == '.') continue;
            const std::string props = banks_dir + "/" + bank->d_name + "/properties";
            long long heap_type = -1, size = 0;
            if (!read_property(props, "heap_type", heap_type)) continue;
            if (heap_type != kHeapTypeFramebufferPublic) continue;
            if (read_property(props, "size_in_bytes", size) && size > 0)
                info.pool_bytes += size;
        }
        closedir(banks);
        break;
    }
    closedir(nodes);
    return info;
}

// One hwmon-backed reading, so the sensor set is a table rather than a run of
// near-identical statements.
struct SensorSpec {
    Reading GpuStats::*field;
    const char* file;
    int64_t divisor;
};

constexpr SensorSpec kSensors[] = {
    {&GpuStats::temp_edge,     "temp1_input", kMilliCelsiusPerCelsius},
    {&GpuStats::temp_junction, "temp2_input", kMilliCelsiusPerCelsius},
    {&GpuStats::temp_mem,      "temp3_input", kMilliCelsiusPerCelsius},
    {&GpuStats::sclk_mhz,      "freq1_input", kHertzPerMegahertz},
    {&GpuStats::mclk_mhz,      "freq2_input", kHertzPerMegahertz},
    {&GpuStats::power_cap_w,   "power1_cap",  kMicrowattPerWatt},
    {&GpuStats::fan_rpm,       "fan1_input",  kIdentity},
};

// Discrete cards expose power1_average; integrated parts expose power1_input.
// Listed in preference order.
constexpr const char* kPowerDrawFiles[] = {"power1_average", "power1_input"};

// The DPM performance level, which rocm-smi reports as "Performance Level".
// Reading it from sysfs avoids running rocm-smi on every cycle: that is a
// Python program costing around 70 ms of CPU per invocation, which dwarfed the
// entire rest of a sample.
constexpr char kPerfLevelAttr[] = "power_dpm_force_performance_level";

class AmdSysfsBackend final : public GpuBackend {
public:
    explicit AmdSysfsBackend(sysfs::Roots roots) : roots_(std::move(roots)) {}

    const char* vendor() const override { return "amd"; }

    void detect(std::vector<GpuDevice>& out) override {
        cache_.invalidate();

        // Kept with their numeric index so cards sort numerically.
        std::vector<std::pair<int, GpuDevice>> found;

        DIR* dir = opendir(roots_.drm.c_str());
        if (!dir) return;
        for (struct dirent* entry = readdir(dir); entry != nullptr; entry = readdir(dir)) {
            const int index = parse_card_index(entry->d_name);
            if (index < 0) continue;

            GpuDevice device;
            device.drm_path = roots_.drm + "/" + entry->d_name;
            const std::string device_dir = device.drm_path + "/device";
            if (!sysfs::exists(device_dir + "/" + kBusyAttr)) continue;

            device.hwmon_path = find_hwmon(device_dir);
            device.pci_bdf = resolve_bdf(device_dir);
            device.pci_id = read_pci_id(device_dir);
            classify_memory(device, device_dir);
            build_paths(device, device_dir);
            found.emplace_back(index, std::move(device));
        }
        closedir(dir);

        std::sort(found.begin(), found.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        for (auto& entry : found) out.push_back(std::move(entry.second));

        load_marketing_names(out);
    }

    void poll(const std::vector<GpuDevice>& devices, std::vector<GpuStats>& out) override {
        for (size_t i = 0; i < devices.size(); i++) {
            const GpuDevice& device = devices[i];
            GpuStats s;
            s.index = static_cast<int>(i);
            s.vendor = vendor();
            s.name = device.marketing_name;
            s.valid = !device.hwmon_path.empty();
            s.mem_model = device.mem_model;
            s.integrated = device.integrated;

            const GpuDevice::Paths& p = device.paths;
            s.usage = static_cast<int>(cache_.read_int(p.busy, 0));
            s.power_level = sysfs::read_file(p.perf_level);

            s.carve_used_bytes = cache_.read_int(p.vram_used, 0);
            s.carve_total_bytes = cache_.read_int(p.vram_total, 0);
            s.gtt_used_bytes = cache_.read_int(p.gtt_used, 0);
            s.gtt_total_bytes = cache_.read_int(p.gtt_total, 0);

            compute_pool(s, device);
            if (!device.hwmon_path.empty()) read_sensors(s, p);

            out.push_back(std::move(s));
        }
    }

private:
    sysfs::Roots roots_;
    sysfs::CachedReader cache_;
    bool names_loaded_ = false;
    // Keyed by lower-case PCI address. Kept for the life of the backend so
    // names survive re-detection, which rebuilds every GpuDevice.
    std::unordered_map<std::string, std::string> name_by_bus_;
    std::unordered_map<std::string, std::string> pci_name_by_id_;

    // The device's PCI address, used to correlate against KFD topology and
    // rocm-smi.
    //
    // uevent is preferred over resolving the .../device symlink: it is a plain
    // file, so it survives being copied into a captured fixture tree, and it
    // states the address outright rather than requiring it to be parsed out of
    // a path. The symlink is kept as a fallback for the rare driver that omits
    // PCI_SLOT_NAME.
    static std::string resolve_bdf(const std::string& device_dir) {
        constexpr char kSlotKey[] = "PCI_SLOT_NAME=";
        constexpr size_t kSlotKeyLen = sizeof(kSlotKey) - 1;

        FILE* f = fopen((device_dir + "/uevent").c_str(), "re");
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, kSlotKey, kSlotKeyLen) != 0) continue;
                std::string bdf(line + kSlotKeyLen);
                while (!bdf.empty() && (bdf.back() == '\n' || bdf.back() == '\r'))
                    bdf.pop_back();
                fclose(f);
                return bdf;
            }
            fclose(f);
        }

        char buf[PATH_MAX];
        const ssize_t n = readlink(device_dir.c_str(), buf, sizeof(buf) - 1);
        if (n <= 0) return {};
        buf[n] = '\0';
        const char* slash = strrchr(buf, '/');
        return slash ? slash + 1 : buf;
    }

    // Pick the amdgpu hwmon node rather than whichever readdir yields first: a
    // device may expose several, and directory order is unspecified.
    static std::string find_hwmon(const std::string& device_dir) {
        const std::string base = device_dir + "/hwmon";
        DIR* dir = opendir(base.c_str());
        if (!dir) return {};

        std::string first, preferred;
        for (struct dirent* entry = readdir(dir); entry != nullptr; entry = readdir(dir)) {
            if (strncmp(entry->d_name, "hwmon", 5) != 0) continue;
            const std::string path = base + "/" + entry->d_name;
            if (first.empty()) first = path;
            if (sysfs::read_file(path + "/name") == "amdgpu") {
                preferred = path;
                break;
            }
        }
        closedir(dir);
        return preferred.empty() ? first : preferred;
    }

    void classify_memory(GpuDevice& device, const std::string& device_dir) const {
        const int64_t vram_total = sysfs::read_int(device_dir + "/mem_info_vram_total", 0);
        const KfdInfo kfd = kfd_lookup(roots_.kfd_nodes, device.pci_bdf);
        device.kfd_pool_bytes = kfd.pool_bytes;

        if (kfd.found && kfd.pool_bytes > 0 && vram_total > 0) {
            // KFD agreeing with the driver means real dedicated memory.
            const int64_t difference = std::abs(kfd.pool_bytes - vram_total);
            const bool shared = difference > vram_total / kPoolAgreementDivisor;

            // Shared memory alone is not enough: a display iGPU also has none,
            // and reporting the whole host pool for one would overstate it by
            // orders of magnitude. Only a GPU with the compute width to use
            // that pool is treated as unified.
            device.mem_model = (shared && kfd.simd_count > kApuSimdThreshold)
                                   ? MemoryModel::Unified
                                   : MemoryModel::Discrete;
            // The disagreement itself says the GPU has no memory of its own,
            // whatever its compute width.
            device.integrated = shared;
            return;
        }

        // Without KFD: amdgpu publishes mem_info_vram_vendor only when the
        // firmware names a memory vendor, which a card with its own VRAM
        // chips does and an integrated part has no reason to.
        device.integrated = vram_total > 0 &&
                            !sysfs::exists(device_dir + "/mem_info_vram_vendor");

        // KFD unavailable, so compute width is unknown and an APU cannot be
        // told from a display iGPU. The carve-out is reported, which is what
        // every other tool does; overstating a display adapter's memory by two
        // orders of magnitude would be the worse failure.
        device.mem_model = MemoryModel::Discrete;
    }

    static void compute_pool(GpuStats& s, const GpuDevice& device) {
        if (s.mem_model == MemoryModel::Unified) {
            // Prefer KFD's figure; it is what the GPU can actually address.
            // Otherwise take the larger of the carve-out and the GTT aperture.
            //
            // These are deliberately not summed. KFD reports the integrated
            // GPU's pool as exactly the GTT total, indicating the carve-out is
            // drawn from the same host memory rather than being additional to
            // it, so adding them would double count.
            s.pool_total_bytes = device.kfd_pool_bytes > 0
                                     ? device.kfd_pool_bytes
                                     : std::max(s.carve_total_bytes, s.gtt_total_bytes);
            // The two allocations are live and distinct, so usage does add.
            s.pool_used_bytes = s.carve_used_bytes + s.gtt_used_bytes;
        } else {
            s.pool_total_bytes = s.carve_total_bytes;
            s.pool_used_bytes = s.carve_used_bytes;
        }

        if (s.pool_total_bytes > 0 && s.pool_used_bytes > s.pool_total_bytes)
            s.pool_used_bytes = s.pool_total_bytes;

        s.mem_used_mb = static_cast<int>(s.pool_used_bytes / kBytesPerMebibyte);
        s.mem_total_mb = static_cast<int>(s.pool_total_bytes / kBytesPerMebibyte);
        s.mem_percent =
            s.pool_total_bytes > 0
                ? static_cast<int>(s.pool_used_bytes * 100 / s.pool_total_bytes)
                : 0;
        if (s.mem_percent > 100) s.mem_percent = 100;
    }

    static void build_paths(GpuDevice& device, const std::string& device_dir) {
        GpuDevice::Paths& p = device.paths;
        const std::string base = device_dir + "/";

        p.busy = base + kBusyAttr;
        p.perf_level = base + kPerfLevelAttr;
        p.vram_used = base + "mem_info_vram_used";
        p.vram_total = base + "mem_info_vram_total";
        p.gtt_used = base + "mem_info_gtt_used";
        p.gtt_total = base + "mem_info_gtt_total";

        if (device.hwmon_path.empty()) return;
        const std::string hwmon = device.hwmon_path + "/";

        p.sensors.reserve(sizeof(kSensors) / sizeof(kSensors[0]));
        for (const SensorSpec& spec : kSensors) p.sensors.push_back(hwmon + spec.file);

        // Resolve which power attribute this card publishes now, rather than
        // probing both variants on every sample.
        for (const char* file : kPowerDrawFiles) {
            if (sysfs::exists(hwmon + file)) {
                p.power_draw = hwmon + file;
                break;
            }
        }
        p.fan_max = hwmon + "fan1_max";
    }

    // Reads through the cached-descriptor reader using the precomputed paths.
    // Reopening each attribute, or rebuilding its path, meant dozens of
    // syscalls and allocations per sample once five GPUs were present.
    void read_sensors(GpuStats& s, const GpuDevice::Paths& p) {
        const size_t count = sizeof(kSensors) / sizeof(kSensors[0]);
        for (size_t i = 0; i < count && i < p.sensors.size(); i++) {
            int value = 0;
            if (cache_.read_scaled(p.sensors[i], kSensors[i].divisor, value))
                (s.*kSensors[i].field).set(value);
        }

        if (!p.power_draw.empty()) {
            int value = 0;
            if (cache_.read_scaled(p.power_draw, kMicrowattPerWatt, value))
                s.power_avg_w.set(value);
        }

        // Fan percentage is derived, so it exists only when both readings do.
        if (s.fan_rpm.present && !p.fan_max.empty()) {
            const int64_t fan_max = cache_.read_int(p.fan_max, 0);
            if (fan_max > 0)
                s.fan_percent.set(static_cast<int>(s.fan_rpm.value * 100 / fan_max));
        }
    }

    // Marketing names come from rocm-smi, which is optional. Run once: the
    // names never change and the subprocess is not free.
    //
    // rocm-smi's GPU[N] ordinals must NOT be used to index our device list.
    // rocm-smi enumerates only the GPUs it supports, in its own order, so on a
    // machine with both discrete cards and an integrated part the two
    // orderings disagree and every name lands on the wrong card. Both the bus
    // address and the name are requested in one invocation so they can be
    // correlated by PCI address, which is stable and unambiguous.
    //
    // detect() re-runs on every rescan and rebuilds the device list, so the
    // names are cached here and re-applied each time. Applying them only on
    // the first call left every card nameless after the first rescan.
    //
    // rocm-smi cannot work inside the shipped unit: PrivateDevices hides
    // /dev/kfd and /dev/dri, so under systopd it returns nothing. Any card it
    // did not name falls back to the PCI ID database, a plain file read that
    // needs no device access and no subprocess.
    void load_marketing_names(std::vector<GpuDevice>& devices) {
        if (!names_loaded_) {
            names_loaded_ = true;
            query_marketing_names();
        }
        for (GpuDevice& device : devices) {
            auto it = name_by_bus_.find(to_lower(device.pci_bdf));
            if (it != name_by_bus_.end()) {
                device.marketing_name = it->second;
                continue;
            }
            device.marketing_name = pci_ids_name(device.pci_id);
        }
    }

    // "0x1002" + "0x7551" -> "1002:7551"; empty if either is unreadable.
    static std::string read_pci_id(const std::string& device_dir) {
        std::string vendor = to_lower(sysfs::read_file(device_dir + "/vendor"));
        std::string device = to_lower(sysfs::read_file(device_dir + "/device"));
        if (vendor.rfind("0x", 0) == 0) vendor.erase(0, 2);
        if (device.rfind("0x", 0) == 0) device.erase(0, 2);
        if (vendor.size() != 4 || device.size() != 4) return {};
        return vendor + ":" + device;
    }

    // Device name from pci.ids, cached per ID. Entries read like
    // "Navi 48 [Radeon AI PRO R9700]"; the bracketed part is the product name
    // and the rest a silicon code name, so the bracket is preferred.
    std::string pci_ids_name(const std::string& pci_id) {
        if (pci_id.empty()) return {};
        auto cached = pci_name_by_id_.find(pci_id);
        if (cached != pci_name_by_id_.end()) return cached->second;

        std::string name = lookup_pci_ids(pci_id);
        const size_t open = name.rfind('[');
        const size_t close = name.rfind(']');
        if (open != std::string::npos && close != std::string::npos && close > open + 1)
            name = name.substr(open + 1, close - open - 1);
        pci_name_by_id_[pci_id] = name;
        return name;
    }

    static std::string lookup_pci_ids(const std::string& pci_id) {
        static constexpr const char* kPciIds[] = {
            "/usr/share/hwdata/pci.ids",
            "/usr/share/misc/pci.ids",
            "/usr/share/pci.ids",
        };
        const std::string vendor = pci_id.substr(0, 4);
        const std::string device = pci_id.substr(5, 4);

        for (const char* path : kPciIds) {
            FILE* f = fopen(path, "re");
            if (!f) continue;
            char line[512];
            bool in_vendor = false;
            std::string found;
            while (fgets(line, sizeof(line), f)) {
                if (line[0] == '#' || line[0] == '\n') continue;
                if (line[0] != '\t') {
                    // A new top-level vendor (or class) line ends the section.
                    if (in_vendor) break;
                    in_vendor = strncmp(line, vendor.c_str(), 4) == 0 && line[4] == ' ';
                    continue;
                }
                if (!in_vendor || line[1] == '\t') continue;  // skip subsystems
                if (strncmp(line + 1, device.c_str(), 4) == 0 && line[5] == ' ') {
                    found = trim_value(line + 6);
                    break;
                }
            }
            fclose(f);
            if (!found.empty()) return found;
        }
        return {};
    }

    void query_marketing_names() {

        FILE* pipe = popen("rocm-smi --showbus --showproductname 2>/dev/null", "r");
        if (!pipe) return;

        constexpr char kIndexTag[] = "GPU[";
        constexpr char kBusTag[] = "PCI Bus:";
        constexpr char kNameTag[] = "Card Series:";

        // Keyed by rocm-smi ordinal purely to join its own two output lines.
        std::unordered_map<int, std::string> bus_by_ordinal;
        std::unordered_map<int, std::string> name_by_ordinal;

        char line[256];
        while (fgets(line, sizeof(line), pipe)) {
            const char* index_tag = strstr(line, kIndexTag);
            if (!index_tag) continue;
            const int ordinal = atoi(index_tag + sizeof(kIndexTag) - 1);
            if (ordinal < 0) continue;

            if (const char* bus_tag = strstr(line, kBusTag))
                bus_by_ordinal[ordinal] = trim_value(bus_tag + sizeof(kBusTag) - 1);
            else if (const char* name_tag = strstr(line, kNameTag))
                name_by_ordinal[ordinal] = trim_value(name_tag + sizeof(kNameTag) - 1);
        }
        pclose(pipe);

        // rocm-smi prints the bus address upper case; sysfs uses lower case.
        for (const auto& [ordinal, bus] : bus_by_ordinal) {
            auto it = name_by_ordinal.find(ordinal);
            if (it != name_by_ordinal.end() && !it->second.empty())
                name_by_bus_[to_lower(bus)] = it->second;
        }
    }

    static std::string trim_value(const char* text) {
        while (*text == ' ' || *text == '\t') text++;
        std::string out(text);
        while (!out.empty() && (out.back() == '\n' || out.back() == '\r' ||
                                out.back() == ' ' || out.back() == '\t'))
            out.pop_back();
        return out;
    }

    static std::string to_lower(std::string s) {
        for (char& c : s)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return s;
    }
};

}  // namespace

std::unique_ptr<GpuBackend> make_amd_backend(const sysfs::Roots& roots) {
    return std::unique_ptr<GpuBackend>(new AmdSysfsBackend(roots));
}

// ── GpuMonitor ──────────────────────────────────────────────────

// State that exists only when the worker thread is running, kept out of the
// header so <thread> and <mutex> are not forced on every translation unit.
struct GpuMonitor::Async {
    std::thread thread;
    mutable std::mutex mutex;
    std::condition_variable wake;
    bool stopping = false;
    bool started = false;

    std::vector<GpuStats> published;
    struct timespec published_at {};
    bool have_published = false;

    double poll_interval_s = 1.0;
    int rescan_interval_s = 30;
};

GpuMonitor::GpuMonitor(sysfs::Roots roots, bool async)
    : roots_(std::move(roots)), async_(async) {
    // An NVIDIA backend would be registered here alongside the AMD one; the
    // monitor itself holds nothing vendor specific.
    backends_.push_back(make_amd_backend(roots_));
    if (async_) async_state_.reset(new Async());
}

GpuMonitor::~GpuMonitor() { stop_worker(); }

void GpuMonitor::set_intervals(double poll_interval_s, int rescan_interval_s) {
    if (!async_state_) return;
    std::lock_guard<std::mutex> lock(async_state_->mutex);
    async_state_->poll_interval_s = poll_interval_s;
    async_state_->rescan_interval_s = rescan_interval_s;
}

void GpuMonitor::collect(std::vector<GpuStats>& out) {
    out.clear();
    out.reserve(devices_.size());
    for (auto& backend : backends_) backend->poll(devices_, out);
}

void GpuMonitor::detect() {
    if (!async_) {
        devices_.clear();
        for (auto& backend : backends_) backend->detect(devices_);
        return;
    }

    if (async_state_->started) return;  // the worker owns re-enumeration
    async_state_->started = true;
    async_state_->thread = std::thread([this] { worker_loop(); });
}

void GpuMonitor::worker_loop() {
    Async& st = *async_state_;

    devices_.clear();
    for (auto& backend : backends_) backend->detect(devices_);

    struct timespec last_rescan {};
    clock_gettime(CLOCK_MONOTONIC, &last_rescan);

    std::vector<GpuStats> local;
    for (;;) {
        collect(local);

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);

        {
            std::lock_guard<std::mutex> lock(st.mutex);
            st.published = local;
            st.published_at = now;
            st.have_published = true;
        }

        double interval;
        int rescan;
        {
            std::unique_lock<std::mutex> lock(st.mutex);
            interval = st.poll_interval_s;
            rescan = st.rescan_interval_s;
            // Waiting on the condition variable rather than sleeping means
            // shutdown is immediate instead of taking up to a full interval.
            st.wake.wait_for(lock, std::chrono::duration<double>(interval),
                             [&st] { return st.stopping; });
            if (st.stopping) return;
        }

        if (now.tv_sec - last_rescan.tv_sec >= rescan) {
            devices_.clear();
            for (auto& backend : backends_) backend->detect(devices_);
            last_rescan = now;
        }
    }
}

void GpuMonitor::stop_worker() {
    if (!async_state_ || !async_state_->started) return;
    {
        std::lock_guard<std::mutex> lock(async_state_->mutex);
        async_state_->stopping = true;
    }
    async_state_->wake.notify_all();
    if (async_state_->thread.joinable()) async_state_->thread.join();
    async_state_->started = false;
}

void GpuMonitor::poll() {
    if (!async_) {
        collect(stats_);
        return;
    }

    // Never blocks on the hardware: takes whatever the worker last published.
    std::lock_guard<std::mutex> lock(async_state_->mutex);
    if (async_state_->have_published) stats_ = async_state_->published;
}

double GpuMonitor::age_seconds() const {
    if (!async_state_) return 0.0;

    std::lock_guard<std::mutex> lock(async_state_->mutex);
    if (!async_state_->have_published) return 0.0;

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0.0;
    return static_cast<double>(now.tv_sec - async_state_->published_at.tv_sec) +
           static_cast<double>(now.tv_nsec - async_state_->published_at.tv_nsec) / 1e9;
}

