// systop — configuration model, file parser and command-line parser.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <string>
#include <vector>

enum class Tristate { Auto, On, Off };

// Where the interactive renderer gets its data.
//
// The collector daemon is the only component that reads sysfs, procfs and the
// RAPL counter, so a TUI in Socket mode needs no privilege at all. Direct mode
// exists so systop is still usable with no daemon installed, at the cost of
// losing CPU package power (the energy counter is not readable by a normal
// user) and of doing its own system reads.
enum class Source { Auto, Socket, Direct };

enum class NetFilter {
    Physical,  // only interfaces backed by a real device (has a /device link)
    All,       // everything except loopback
    List,      // explicit names in Config::net_names
};

struct Config {
    // ── Sampling ────────────────────────────────────────────────
    double interval_s = 1.0;   // TUI refresh period / daemon sample floor
    int gpu_rescan_secs = 30;  // how often to re-enumerate GPUs

    // ── Adaptive sampling (daemon only) ─────────────────────────
    // The collector follows demand rather than sampling at a fixed rate.
    //
    // A static rate has to be set to the fastest any client might ever want,
    // and is then paid for permanently: supporting a 0.1s display meant
    // sampling ten times a second forever, including with nothing watching.
    //
    // With this on, interval_s becomes the floor (the fastest it will go) and
    // idle_interval_s the ceiling (used when nothing is watching). The rate in
    // between is inferred from how often clients connect.
    bool adaptive_sampling = true;
    double idle_interval_s = 2.0;

    // ── Scheduling ──────────────────────────────────────────────
    // A monitor must never compete with the work it is measuring, so both
    // binaries drop to the lowest priority at startup. Lowering priority needs
    // no privilege; raising it again requires CAP_SYS_NICE, so values below
    // the inherited priority are honoured only when the process has it.
    int nice_level = 19;

    // ── Presentation (TUI only) ─────────────────────────────────
    std::string theme = "Mono";
    int min_width = 100;
    int min_height = 8;
    bool show_gpu = true;
    bool show_cpu = true;
    bool show_ram = true;
    bool show_net = true;

    // ── Colour thresholds (percent / degrees C) ─────────────────
    int busy_warn = 60;
    int busy_crit = 90;
    int temp_warn = 70;
    int temp_crit = 85;

    // ── Socket API ──────────────────────────────────────────────
    bool socket_enabled = true;
    std::string socket_path;      // resolved by resolve_socket_path() if empty
    unsigned socket_mode = 0660;  // octal
    std::string socket_group;     // empty: leave group as-is

    // ── Data sources ────────────────────────────────────────────
    Source source = Source::Auto;      // interactive only
    Tristate turbostat = Tristate::Off;  // legacy fallback; RAPL is preferred
    NetFilter net_filter = NetFilter::Physical;
    std::vector<std::string> net_names;

    // Most interfaces the NET panel will list individually.
    //
    // Each interface costs three rows plus a divider, so an unbounded list is
    // a display hazard rather than a nicety: a container host can easily have
    // dozens of veth pairs and bridges, which would push every other panel off
    // the screen. Interfaces beyond this are folded into one summary row that
    // still accounts for their traffic. Zero means no limit.
    int net_max_rows = 8;

    // ── Metric logging ──────────────────────────────────────────
    // One minified JSON object per line (JSON Lines). The interval is
    // independent of the sample interval: logging every 60s while sampling at
    // 1s is a normal configuration.
    bool log_enabled = false;
    std::string log_path;            // resolved by resolve_log_path() if empty
    double log_interval_s = 1.0;     // 0.1 .. 60

    // ── Diagnostics (not settable) ──────────────────────────────
    std::string config_path_used;
    std::vector<std::string> warnings;

    // Tracks which fields were set on the command line.
    struct Seen {
        bool interval = false, theme = false, socket_path = false;
        bool socket_mode = false, socket_group = false, panels = false;
        bool net_filter = false, turbostat = false, min_width = false;
        bool socket_enabled = false, source = false;
        bool log_enabled = false, log_path = false, log_interval = false;
        bool nice_level = false;
    } cli;
};

// Sentinel exit codes meaning "the caller should run this action and exit".
// Negative so they can never collide with a real process exit status.
constexpr int kExitListThemes = -1;
constexpr int kExitDumpConfig = -2;
constexpr int kExitCheckDeps = -3;

// Exit status for a malformed command line, matching common CLI convention.
constexpr int kExitUsage = 2;

struct CliResult {
    bool should_exit = false;  // a terminal flag such as --help was given
    int exit_code = 0;
};

// Default per-binary socket path.
//   daemon    -> <runstatedir>/systop/systop.sock  (system-wide, group readable)
//   interactive -> $XDG_RUNTIME_DIR/systop.sock    (per user, private)
// Returns an empty string when no safe location exists; the caller should then
// disable the socket rather than fall back to a world-writable /tmp path.
std::string resolve_socket_path(bool daemon);

// Default metric log path.
//   daemon      -> /var/log/systop/metrics.log
//   interactive -> $XDG_STATE_HOME/systop/metrics.log, per the XDG Base
//                  Directory Specification, which places logs under state
//                  data (not cache: these are meant to persist).
// Empty when no suitable location exists.
std::string resolve_log_path(bool daemon);

// Search order for the config file, lowest precedence first. Later files
// override earlier ones. An explicit --config replaces the whole list.
std::vector<std::string> config_search_paths();

// Parse one config file. Missing file is not an error (returns true, sets
// nothing). Syntax problems are appended to cfg.warnings, never fatal, so a
// bad line in /etc never stops the monitor from starting.
bool config_load_file(Config& cfg, const std::string& path);

void config_load(Config& cfg, const std::string& explicit_path);

// Parse argv. `daemon` selects which flags are accepted and which usage text
// --help prints. Unknown flags are a hard error (exit 2).
CliResult config_parse_cli(Config& cfg, int argc, char** argv, bool daemon);

// Clamp every field into its valid range, appending a warning for each value
// that had to be adjusted. Always call after loading files and argv.
void config_validate(Config& cfg);

const char* tristate_name(Tristate t);

// Apply cfg.nice_level to this process. Failing to lower priority is not worth
// aborting over, so a refusal is recorded as a warning and execution continues.
void apply_scheduling(Config& cfg);

// Print the effective configuration in the same key = value syntax the config
// file uses, so the output can be saved directly as a config file.
void config_dump(const Config& cfg, bool daemon);
