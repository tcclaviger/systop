// systop — headless monitoring daemon entry point.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
//
// systopd is the only component that reads the system. It samples sysfs,
// procfs and the RAPL energy counter, publishes a read-only snapshot on a unix
// socket, and optionally appends that snapshot to a metric log. The interactive
// renderer consumes the socket and so needs no privilege of its own.
#include "config.h"
#include "cpu.h"
#include "deps.h"
#include "gpu.h"
#include "memory.h"
#include "metriclog.h"
#include "network.h"
#include "power.h"
#include "socket_api.h"
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <poll.h>
#include <unistd.h>

namespace {

volatile std::sig_atomic_t g_running = 1;

void handle_stop(int) { g_running = 0; }
void handle_hup(int) { g_reopen_log = 1; }

void add_seconds(struct timespec& ts, double seconds) {
    const auto whole = static_cast<time_t>(seconds);
    const auto nsec = static_cast<long>((seconds - static_cast<double>(whole)) * 1e9);
    ts.tv_sec += whole;
    ts.tv_nsec += nsec;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += ts.tv_nsec / 1000000000L;
        ts.tv_nsec %= 1000000000L;
    }
}

// Sleep until the deadline, waking early whenever a client connects.
//
// Serving a client must not advance the sample clock. The previous
// implementation restarted a fixed timeout after each client it served, so a
// peer connecting repeatedly drove sampling far above the configured rate and
// made the daemon poll sysfs continuously.
void wait_until(const struct timespec& deadline, SocketApi& api) {
    for (;;) {
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return;

        const long remaining_ms =
            static_cast<long>((deadline.tv_sec - now.tv_sec) * 1000L +
                              (deadline.tv_nsec - now.tv_nsec) / 1000000L);
        if (remaining_ms <= 0) return;

        if (!api.active()) {
            struct timespec sleep_for {
                remaining_ms / 1000, (remaining_ms % 1000) * 1000000L
            };
            nanosleep(&sleep_for, nullptr);
            return;
        }

        struct pollfd pfd { api.fd(), POLLIN, 0 };
        const int ret = poll(&pfd, 1, static_cast<int>(remaining_ms));
        if (ret < 0) {
            if (errno == EINTR) {
                if (!g_running) return;
                continue;  // a signal, not the deadline
            }
            return;
        }
        if (ret == 0) return;  // deadline reached

        api.serve_pending();
        // Loop rather than return: the interval is not over yet.
    }
}

// Choose the next sample interval from what is actually watching.
//
// The floor is cfg.interval_s and the ceiling cfg.idle_interval_s. Between
// them the rate follows the fastest live demand: connecting clients, and the
// metric log if it is enabled, since the log is a consumer too and must not be
// starved by an idle socket.
double next_interval(const Config& cfg, const SocketApi& api, bool logging) {
    if (!cfg.adaptive_sampling) return cfg.interval_s;

    double wanted = cfg.idle_interval_s;

    const double demand = api.observed_demand_interval();
    if (demand > 0.0 && demand < wanted) wanted = demand;

    if (logging && cfg.log_interval_s < wanted) wanted = cfg.log_interval_s;

    // Never sample faster than the configured floor, and never slower than the
    // idle ceiling.
    if (wanted < cfg.interval_s) wanted = cfg.interval_s;
    if (wanted > cfg.idle_interval_s) wanted = cfg.idle_interval_s;
    return wanted;
}

void report_warnings(const Config& cfg) {
    for (const std::string& w : cfg.warnings)
        fprintf(stderr, "systopd: %s\n", w.c_str());
}

}  // namespace

int main(int argc, char** argv) {
    Config cfg;
    const CliResult cli = config_parse_cli(cfg, argc, argv, /*daemon=*/true);
    if (cli.should_exit) {
        report_warnings(cfg);
        switch (cli.exit_code) {
            case kExitDumpConfig: config_dump(cfg, /*daemon=*/true); return 0;
            case kExitCheckDeps: return deps_report(cfg, /*daemon=*/true) ? 0 : 1;
            default: return cli.exit_code;
        }
    }

    apply_scheduling(cfg);
    report_warnings(cfg);

    struct sigaction sa {};
    sa.sa_handler = handle_stop;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    sa.sa_handler = handle_hup;
    sigaction(SIGHUP, &sa, nullptr);

    const sysfs::Roots roots;
    // Asynchronous: a slow or powered-down GPU must not delay the rest of the
    // sample or push the loop off its schedule.
    GpuMonitor gpu(roots, /*async=*/true);
    gpu.set_intervals(cfg.interval_s, cfg.gpu_rescan_secs);
    CpuMonitor cpu(roots);
    MemoryMonitor mem(roots);
    NetworkMonitor net(roots);
    PowerMonitor power;
    SocketApi api;
    MetricLog log;

    net.set_filter(cfg.net_filter, cfg.net_names);

    gpu.detect();
    cpu.init();
    net.detect();
    power.init(cfg);

    if (power.rapl_status() == RaplStatus::PermissionDenied) {
        fprintf(stderr,
                "systopd: %s is not readable, so CPU package power is unavailable.\n"
                "systopd: the shipped udev rule grants the systop group read access.\n"
                "systopd: see systopd(8) for why that file is root-only by default.\n",
                power.rapl_path().c_str());
    }

    if (cfg.socket_enabled) {
        std::string error;
        if (!api.init(cfg, error)) {
            fprintf(stderr, "systopd: cannot serve on %s: %s\n", cfg.socket_path.c_str(),
                    error.c_str());
            return 1;
        }
        if (!error.empty()) fprintf(stderr, "systopd: %s\n", error.c_str());
        fprintf(stderr, "systopd: listening on %s\n", cfg.socket_path.c_str());
    } else {
        fprintf(stderr, "systopd: socket disabled\n");
    }

    if (cfg.log_enabled) {
        std::string error;
        if (!log.open(cfg, error)) {
            fprintf(stderr, "systopd: logging disabled: %s\n", error.c_str());
        } else {
            fprintf(stderr, "systopd: logging to %s every %.1fs\n", cfg.log_path.c_str(),
                    cfg.log_interval_s);
        }
    }

    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);

    while (g_running) {
        if (g_reopen_log) {
            g_reopen_log = 0;
            std::string error;
            if (log.active() && !log.reopen(error))
                fprintf(stderr, "systopd: log reopen failed: %s\n", error.c_str());
        }

        power.poll();
        // Returns whatever the GPU worker last published; never waits on it.
        gpu.poll();
        cpu.poll();
        mem.poll();
        net.poll();

        api.update(gpu, cpu, mem, net, power);
        api.serve_pending();
        log.maybe_write(api.snapshot());

        // Recomputed every cycle so the collector speeds up as soon as
        // something starts watching and decays once it stops.
        const double interval = next_interval(cfg, api, log.active());
        gpu.set_intervals(interval, cfg.gpu_rescan_secs);

        add_seconds(deadline, interval);
        wait_until(deadline, api);
    }

    log.close();
    api.shutdown();
    power.shutdown();
    fprintf(stderr, "systopd: stopped\n");
    return 0;
}
