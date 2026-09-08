// systop — optional runtime dependency reporting.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "deps.h"
#include "gpu.h"
#include "power.h"
#include "sysfs.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// How a facility affects the program if it is absent.
enum class Severity {
    Required,  // a stated capability does not work without it
    Optional,  // a cosmetic or secondary field is blank without it
};

struct Finding {
    const char* name;
    bool present;
    Severity severity;
    std::string detail;   // what the absence costs
    std::string remedy;   // the exact command that fixes it
};

// Search PATH for an executable without spawning a shell, so a hostile PATH
// entry cannot get anything executed just by our looking.
bool on_path(const char* tool) {
    const char* path = getenv("PATH");
    if (!path || *path == '\0') return false;

    const char* start = path;
    while (true) {
        const char* colon = strchr(start, ':');
        const size_t len = colon ? static_cast<size_t>(colon - start)
                                 : strlen(start);
        if (len > 0) {
            std::string candidate(start, len);
            candidate += '/';
            candidate += tool;
            if (access(candidate.c_str(), X_OK) == 0) return true;
        }
        if (!colon) break;
        start = colon + 1;
    }
    return false;
}

void print_finding(const Finding& f) {
    const char* mark = f.present ? "yes" : (f.severity == Severity::Required ? "NO " : "no ");
    printf("  [%s] %-12s %s\n", mark, f.name, f.detail.c_str());
    if (!f.present && !f.remedy.empty()) printf("       %s\n", f.remedy.c_str());
}

}  // namespace

bool deps_report(const Config& cfg, bool daemon) {
    printf("systop runtime dependencies\n\n");

    std::vector<Finding> findings;

    // ── CPU package power ───────────────────────────────────────
    // Probed rather than assumed: whether the counter is readable depends on
    // the udev rule having been applied and on which user we are.
    PowerMonitor power;
    power.init(cfg);
    const RaplStatus rapl = power.rapl_status();

    switch (rapl) {
        case RaplStatus::Ok:
            findings.push_back({"RAPL", true, Severity::Required,
                                "CPU package power via " + power.rapl_path(), ""});
            break;
        case RaplStatus::PermissionDenied:
            findings.push_back(
                {"RAPL", false, Severity::Required,
                 power.rapl_path() + " exists but is not readable by this user",
                 "The kernel ships it mode 0400 to mitigate PLATYPUS "
                 "(CVE-2020-8694).\n"
                 "       Install the service, which ships a udev rule granting the "
                 "systop account read access:\n"
                 "         sudo ./tools/install-local.sh\n"
                 "       If the rule is already installed, reapply it with:\n"
                 "         sudo udevadm control --reload && sudo udevadm trigger "
                 "--subsystem-match=powercap"});
            break;
        case RaplStatus::NoPackage:
            findings.push_back({"RAPL", false, Severity::Required,
                                "powercap is present but exposes no package domain",
                                "This CPU may not support RAPL package reporting."});
            break;
        case RaplStatus::NoPowercap:
            findings.push_back(
                {"RAPL", false, Severity::Required,
                 "no RAPL driver loaded, so CPU package power is unavailable",
                 "Try: sudo modprobe intel_rapl_msr   (it also binds AMD Zen)"});
            break;
    }

    // ── turbostat, the legacy fallback ──────────────────────────
    if (rapl != RaplStatus::Ok) {
        const bool have = on_path("turbostat");
        findings.push_back(
            {"turbostat", have, Severity::Optional,
             have ? "present; enable with turbostat = on"
                  : "optional fallback for CPU power when RAPL is unavailable",
             have ? "" : "sudo apt install linux-tools-$(uname -r)"});
    }

    // ── rocm-smi ────────────────────────────────────────────────
    {
        const bool have = on_path("rocm-smi");
        findings.push_back(
            {"rocm-smi", have, Severity::Optional,
             have ? "GPU marketing names and performance level available"
                  : "without it, GPU names and performance level are blank; "
                    "all other GPU metrics still work",
             have ? "" : "sudo apt install rocm-smi-lib"});
    }

    // ── amdgpu ──────────────────────────────────────────────────
    {
        // detect() only enumerates; count() reports the polled set, so one
        // synchronous poll is needed before the figure means anything.
        GpuMonitor gpu;
        gpu.detect();
        gpu.poll();
        const int count = gpu.count();
        findings.push_back(
            {"amdgpu", count > 0, Severity::Optional,
             count > 0 ? std::to_string(count) + " GPU(s) detected via sysfs"
                       : "no GPU exposing gpu_busy_percent was found",
             count > 0 ? "" : "GPU monitoring needs an amdgpu-driven card."});
    }

    // ── KFD, used for unified-memory detection ──────────────────
    {
        const sysfs::Roots roots;
        const bool have = sysfs::exists(roots.kfd_nodes);
        findings.push_back(
            {"amdkfd", have, Severity::Optional,
             have ? "unified-memory detection uses KFD topology"
                  : "KFD absent; unified-memory GPUs report only the firmware "
                    "carve-out, not the pool they can use",
             have ? "" : "Try: sudo modprobe amdkfd"});
    }

    // ── Collector reachability, interactive only ────────────────
    if (!daemon && cfg.source != Source::Direct) {
        struct stat st;
        const bool have =
            !cfg.socket_path.empty() && stat(cfg.socket_path.c_str(), &st) == 0;
        findings.push_back(
            {"systopd", have, Severity::Optional,
             have ? "collector socket present at " + cfg.socket_path
                  : "no collector socket at " + cfg.socket_path +
                        "; falling back to direct reads without CPU power",
             have ? "" : "sudo systemctl enable --now systopd"});
    }

    bool all_ok = true;
    for (const Finding& f : findings) {
        print_finding(f);
        if (!f.present && f.severity == Severity::Required) all_ok = false;
    }

    printf("\n%s\n", all_ok ? "All required facilities are available."
                            : "Some required facilities are missing; see above.");
    return all_ok;
}
