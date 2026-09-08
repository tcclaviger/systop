// systop — interactive terminal monitor entry point.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
//
// systop renders; systopd collects. In the default mode this process reads
// nothing from the system at all -- it fetches a snapshot from the collector's
// unix socket and draws it, so it needs no privilege of any kind.
//
// Direct mode remains for machines with no collector installed. It reads sysfs
// in-process and is labelled as such in the status bar, because CPU package
// power is not readable by an unprivileged process.
#include "config.h"
#include "cpu.h"
#include "deps.h"
#include "gpu.h"
#include "memory.h"
#include "metriclog.h"
#include "network.h"
#include "power.h"
#include "renderer.h"
#include "snapshot.h"
#include "themes.h"
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <memory>
#include <poll.h>
#include <unistd.h>

namespace {

volatile std::sig_atomic_t g_running = 1;

void handle_stop(int) { g_running = 0; }

// Selectable refresh periods. 0.1s is the floor: below that the sysfs counters
// themselves do not update meaningfully, so a faster rate would add load
// without adding information.
struct SpeedStep {
    double seconds;
    const char* label;
};

constexpr SpeedStep kSpeeds[] = {
    {0.1, "0.1 second"}, {0.25, "0.25 second"}, {0.5, "0.5 second"},
    {1.0, "1 second"},   {2.0, "2 second"},     {5.0, "5 second"},
    {10.0, "10 second"},
};
constexpr int kSpeedCount = static_cast<int>(sizeof(kSpeeds) / sizeof(kSpeeds[0]));
constexpr int kDefaultSpeedIndex = 3;  // 1 second

// Escape-sequence sentinels, outside the byte range so they cannot collide
// with a literal keypress.
constexpr int kKeyUp = 256;
constexpr int kKeyDown = 257;
constexpr int kKeyNone = -1;
constexpr int kEscape = 27;

class DirectSource {
public:
    explicit DirectSource(const Config& cfg)
        : gpu_(roots_, /*async=*/true), cpu_(roots_), mem_(roots_), net_(roots_) {
        net_.set_filter(cfg.net_filter, cfg.net_names);
        gpu_.set_intervals(cfg.interval_s, cfg.gpu_rescan_secs);
        gpu_.detect();
        cpu_.init();
        net_.detect();
        power_.init(cfg);
    }

    void sample(Snapshot& out, int /*rescan_secs*/) {
        const time_t now = time(nullptr);

        power_.poll();
        // Non-blocking: the GPU worker publishes on its own schedule.
        gpu_.poll();
        cpu_.poll();
        mem_.poll();
        net_.poll();

        out.gpus = gpu_.stats();
        out.cpu = cpu_.summary();
        out.cores = cpu_.cores();
        out.core_count = cpu_.core_count();
        out.thread_count = cpu_.thread_count();
        out.memory = mem_.stats();
        out.network = net_.stats();
        out.power = power_.stats();
        out.timestamp = static_cast<int64_t>(now);
    }

private:
    sysfs::Roots roots_;
    GpuMonitor gpu_;
    CpuMonitor cpu_;
    MemoryMonitor mem_;
    NetworkMonitor net_;
    PowerMonitor power_;
};

bool wait_for_key(int timeout_ms, bool have_tty) {
    if (!have_tty) {
        if (timeout_ms > 0) {
            struct timespec ts {
                timeout_ms / 1000, (timeout_ms % 1000) * 1000000L
            };
            nanosleep(&ts, nullptr);
        }
        return false;
    }

    struct pollfd pfd { STDIN_FILENO, POLLIN, 0 };
    const int ret = poll(&pfd, 1, timeout_ms);
    // A SIGWINCH interrupts the wait so the frame is redrawn at once. Without
    // this the terminal stays visibly broken until the next refresh, which at
    // the slowest setting is ten seconds.
    if (ret < 0 && errno == EINTR) return false;
    return ret > 0 && (pfd.revents & POLLIN) != 0;
}

int read_key(Renderer& r) {
    const int first = r.poll_key();
    if (first != kEscape) return first;
    if (r.poll_key() != '[') return kEscape;
    switch (r.poll_key()) {
        case 'A': return kKeyUp;
        case 'B': return kKeyDown;
        default: return kEscape;
    }
}

void gpu_selector(Renderer& renderer, const Snapshot& snap, std::vector<bool>& visible,
                  const Theme& theme) {
    const int count = static_cast<int>(snap.gpus.size());
    if (count <= 0) return;

    visible.resize(static_cast<size_t>(count), true);
    int cursor = 0;
    renderer.clear_screen();

    while (g_running) {
        renderer.begin_frame();
        renderer.draw_gpu_selector(snap.gpus, visible, cursor, theme);
        renderer.end_frame();

        if (!wait_for_key(100, renderer.is_tty())) continue;

        const int key = read_key(renderer);
        if (key == kKeyNone) continue;

        switch (key) {
            case kKeyUp: case 'k': case 'K':
                cursor = (cursor - 1 + count) % count;
                break;
            case kKeyDown: case 'j': case 'J':
                cursor = (cursor + 1) % count;
                break;
            case ' ': case '\r': case '\n':
                visible[static_cast<size_t>(cursor)] =
                    !visible[static_cast<size_t>(cursor)];
                break;
            case 'a': case 'A':
                visible.assign(visible.size(), true);
                break;
            case 'n': case 'N':
                visible.assign(visible.size(), false);
                break;
            case 'v': case 'V': case kEscape:
                renderer.clear_screen();
                return;
            default:
                break;
        }
    }
}

void list_themes() {
    ThemeManager themes;
    printf("Available themes:\n");
    for (const Theme& t : themes.all()) printf("  %s\n", t.name.c_str());
}

void report_warnings(const Config& cfg) {
    for (const std::string& w : cfg.warnings) fprintf(stderr, "systop: %s\n", w.c_str());
}

}  // namespace

int main(int argc, char** argv) {
    Config cfg;
    const CliResult cli = config_parse_cli(cfg, argc, argv, /*daemon=*/false);
    if (cli.should_exit) {
        report_warnings(cfg);
        switch (cli.exit_code) {
            case kExitListThemes: list_themes(); return 0;
            case kExitDumpConfig: config_dump(cfg, /*daemon=*/false); return 0;
            case kExitCheckDeps: return deps_report(cfg, /*daemon=*/false) ? 0 : 1;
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

    ThemeManager themes;
    if (!cfg.theme.empty() && !themes.select(cfg.theme))
        fprintf(stderr, "systop: unknown theme '%s'; using %s\n", cfg.theme.c_str(),
                themes.current().name.c_str());

    Renderer renderer;
    renderer.configure(cfg);

    // Establish the feed before touching the terminal, so any diagnostic is
    // readable rather than being wiped by the first frame.
    SnapshotClient client;
    std::unique_ptr<DirectSource> direct;
    Snapshot snap;
    std::string error;

    bool use_collector = cfg.source != Source::Direct;
    if (use_collector) {
        if (!client.fetch(cfg.socket_path, snap, error)) {
            if (cfg.source == Source::Socket) {
                fprintf(stderr, "systop: %s\n", error.c_str());
                fprintf(stderr,
                        "systop: is systopd running? (systemctl status systopd)\n");
                return 1;
            }
            fprintf(stderr, "systop: %s\n", error.c_str());
            fprintf(stderr, "systop: falling back to direct reads; CPU package power "
                            "will be unavailable\n");
            use_collector = false;
        }
    }
    if (!use_collector) direct.reset(new DirectSource(cfg));

    int speed_index = kDefaultSpeedIndex;
    // An explicit interval overrides the default step; the nearest step is
    // selected so the S key still cycles sensibly from there.
    if (cfg.cli.interval) {
        double best = -1.0;
        for (int i = 0; i < kSpeedCount; i++) {
            const double diff = kSpeeds[i].seconds > cfg.interval_s
                                    ? kSpeeds[i].seconds - cfg.interval_s
                                    : cfg.interval_s - kSpeeds[i].seconds;
            if (best < 0.0 || diff < best) {
                best = diff;
                speed_index = i;
            }
        }
    }

    MetricLog log;
    if (cfg.log_enabled && !log.open(cfg, error))
        fprintf(stderr, "systop: logging disabled: %s\n", error.c_str());

    renderer.init();
    Renderer::install_resize_handler();

    bool show_gpu = cfg.show_gpu, show_cpu = cfg.show_cpu;
    bool show_ram = cfg.show_ram, show_net = cfg.show_net;
    std::vector<bool> gpu_visible(snap.gpus.size(), true);
    FeedState feed = use_collector ? FeedState::Collector : FeedState::Direct;

    while (g_running) {
        if (use_collector) {
            Snapshot fresh;
            if (client.fetch(cfg.socket_path, fresh, error)) {
                snap = std::move(fresh);
                feed = FeedState::Collector;
            } else {
                // Keep drawing the last good data, but label it, rather than
                // presenting stale numbers as current.
                feed = FeedState::Stale;
            }
        } else {
            direct->sample(snap, cfg.gpu_rescan_secs);
            feed = FeedState::Direct;
        }

        gpu_visible.resize(snap.gpus.size(), true);

        renderer.begin_frame();

        // The minimum is computed from the panels actually enabled, so a
        // reduced layout is not refused for space the full one would need.
        const Renderer::MinSize need = renderer.min_size(
            show_gpu, show_cpu, show_ram, show_net, static_cast<int>(snap.gpus.size()),
            static_cast<int>(snap.cores.size()), static_cast<int>(snap.network.size()));
        if (!renderer.fits(need)) {
            renderer.draw_too_small(renderer.width(), renderer.height());
            renderer.end_frame();
            wait_for_key(1000, renderer.is_tty());
            continue;
        }

        if (show_gpu) renderer.draw_gpu(snap.gpus, themes.current(), gpu_visible);
        if (show_cpu)
            renderer.draw_cpu(snap.cpu, snap.cores, snap.power, themes.current());
        if (show_ram) renderer.draw_ram(snap.memory, themes.current());
        if (show_net) renderer.draw_net(snap.network, themes.current());

        renderer.draw_status(show_gpu, show_cpu, show_ram, show_net, themes,
                             kSpeeds[speed_index].label, feed);
        renderer.end_frame();

        const int timeout_ms = static_cast<int>(kSpeeds[speed_index].seconds * 1000.0);
        if (!wait_for_key(timeout_ms, renderer.is_tty())) continue;

        int key;
        while ((key = renderer.poll_key()) != kKeyNone) {
            switch (key) {
                case 'g': case 'G': show_gpu = !show_gpu; renderer.clear_screen(); break;
                case 'c': case 'C': show_cpu = !show_cpu; renderer.clear_screen(); break;
                case 'r': case 'R': show_ram = !show_ram; renderer.clear_screen(); break;
                case 'n': case 'N': show_net = !show_net; renderer.clear_screen(); break;
                case 't': case 'T': themes.next(); renderer.clear_screen(); break;
                case 's': case 'S':
                    speed_index = (speed_index + 1) % kSpeedCount;
                    break;
                case 'v': case 'V':
                    gpu_selector(renderer, snap, gpu_visible, themes.current());
                    break;
                case 'q': case 'Q': g_running = 0; break;
                default: break;
            }
        }
    }

    renderer.shutdown();
    return 0;
}
