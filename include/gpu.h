// systop — GPU monitoring.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "sysfs.h"
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

// How a GPU's memory is physically backed.
//
// This is not cosmetic. On a unified-memory part the amdgpu "VRAM" figure is
// only the firmware carve-out (as little as 512 MB on a Strix Halo / Ryzen AI
// Max 395+), while the pool the GPU can actually use is the much larger GTT
// aperture over system RAM. Reporting the carve-out as the whole pool is badly
// misleading, so the two cases are computed and labelled differently.
enum class MemoryModel {
    Discrete,  // dedicated device memory; the VRAM figures are the whole story
    Unified,   // memory shared with the host; the usable pool is GTT-backed
};

// A reading a backend may be unable to supply. Avoids the ambiguity of
// reporting "0 RPM" for a card that simply has no fan sensor.
struct Reading {
    int value = 0;
    bool present = false;

    void set(int v) { value = v; present = true; }
    int or_zero() const { return present ? value : 0; }
};

struct GpuStats {
    int index = 0;
    std::string vendor;  // "amd"; an NVIDIA backend is planned, not shipped
    std::string name;    // marketing name, may be empty
    std::string power_level;
    bool valid = false;

    int usage = 0;  // percent

    // ── Memory ──────────────────────────────────────────────────
    // pool_* is what should be displayed: on Discrete it is the device's own
    // memory, on Unified the shared pool. carve_* and gtt_* keep the breakdown
    // so a detail line can show both on a unified part.
    MemoryModel mem_model = MemoryModel::Discrete;
    // Built into the CPU package rather than a card with its own memory. Every
    // Unified part is integrated, but a display iGPU is integrated while still
    // reporting only its carve-out (Discrete), and spills into GTT beyond it.
    bool integrated = false;
    int64_t pool_used_bytes = 0;
    int64_t pool_total_bytes = 0;
    int mem_percent = 0;
    int64_t carve_used_bytes = 0;  // firmware carve-out ("VRAM" in sysfs)
    int64_t carve_total_bytes = 0;
    int64_t gtt_used_bytes = 0;    // system memory mapped for the GPU
    int64_t gtt_total_bytes = 0;

    // Derived from the pool figures, kept for the renderer.
    int mem_used_mb = 0;
    int mem_total_mb = 0;

    const char* mem_label() const {
        return mem_model == MemoryModel::Unified ? "UMA" : "VRAM";
    }

    // ── Sensors (any may be absent) ─────────────────────────────
    Reading temp_edge, temp_junction, temp_mem;
    Reading sclk_mhz, mclk_mhz;
    Reading power_avg_w, power_cap_w;
    Reading fan_rpm, fan_percent;
};

struct GpuDevice {
    std::string drm_path;    // /sys/class/drm/cardN
    std::string hwmon_path;  // .../hwmon/hwmonN, may be empty
    std::string pci_bdf;     // 0000:07:00.0
    std::string marketing_name;
    std::string pci_id;      // "1002:7551", lower-case hex, for pci.ids
    MemoryModel mem_model = MemoryModel::Discrete;
    bool integrated = false;
    // Pool size from an authoritative source (KFD) where available; zero means
    // fall back to the sysfs figures.
    int64_t kfd_pool_bytes = 0;

    // Attribute paths, assembled once during detection.
    //
    // Building these per sample meant a string allocation and a hash lookup
    // for every attribute of every GPU on every cycle, which came to dominate
    // collection once the subprocess was removed. They only change when the
    // device set changes, which is exactly when detection re-runs.
    struct Paths {
        std::string busy;
        std::string perf_level;
        std::string vram_used, vram_total;
        std::string gtt_used, gtt_total;
        std::vector<std::string> sensors;  // aligned with the backend's table
        std::string power_draw;            // whichever variant this card has
        std::string fan_max;
    } paths;
};

// A vendor-specific source of GPU data. AMD reads sysfs directly; an NVIDIA
// backend would dlopen libnvidia-ml at runtime. Backends are probed at startup
// and one that finds no hardware simply contributes nothing.
class GpuBackend {
public:
    virtual ~GpuBackend() = default;
    virtual const char* vendor() const = 0;
    virtual void detect(std::vector<GpuDevice>& out) = 0;
    virtual void poll(const std::vector<GpuDevice>& devs, std::vector<GpuStats>& out) = 0;
};

// Roots are injected so a backend can be pointed at a fixture tree.
std::unique_ptr<GpuBackend> make_amd_backend(const sysfs::Roots& roots);

// Collects GPU statistics, optionally on its own thread.
//
// GPU attribute reads are the slowest and least predictable part of a sample:
// amdgpu can stall for milliseconds when a card is busy or in a low power
// state, and the cost scales with the number of cards. Left in the sample
// loop, one slow card delays every other metric and pushes the whole cycle off
// its schedule.
//
// In asynchronous mode a worker thread polls the GPUs at its own pace and
// publishes each completed set. The sample loop takes whatever is current and
// never waits, so GPU figures may be marginally older than the rest of a
// sample -- which is the right trade for a monitor, since a late-but-correct
// GPU reading costs nothing while a stalled sample loop distorts every series.
class GpuMonitor {
public:
    // Synchronous mode is for one-shot callers such as --check-deps, where
    // starting a thread to take a single sample would be pointless.
    explicit GpuMonitor(sysfs::Roots roots = {}, bool async = false);
    ~GpuMonitor();
    GpuMonitor(const GpuMonitor&) = delete;
    GpuMonitor& operator=(const GpuMonitor&) = delete;

    // Enumerate devices. In asynchronous mode this also starts the worker, and
    // subsequent re-enumeration is handled by the worker itself.
    void detect();

    // Refresh the caller's view. Synchronously this reads the hardware; in
    // asynchronous mode it copies the most recently published set and returns
    // immediately.
    void poll();

    // How long ago the visible figures were collected. Zero in synchronous
    // mode, and used by the display to mark GPU data as ageing.
    double age_seconds() const;

    void set_intervals(double poll_interval_s, int rescan_interval_s);

    const std::vector<GpuStats>& stats() const { return stats_; }
    int count() const { return static_cast<int>(stats_.size()); }

private:
    sysfs::Roots roots_;
    bool async_ = false;
    std::vector<std::unique_ptr<GpuBackend>> backends_;

    // Owned by the worker once it is running.
    std::vector<GpuDevice> devices_;

    // The caller's private copy, refreshed by poll().
    std::vector<GpuStats> stats_;

    void collect(std::vector<GpuStats>& out);
    void worker_loop();
    void stop_worker();

    struct Async;
    std::unique_ptr<Async> async_state_;
};
