// systop — configuration model, file parser and command-line parser.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "config.h"
#include "version.h"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/resource.h>
#include <unistd.h>

namespace {

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t comma = s.find(',', start);
        size_t end = (comma == std::string::npos) ? s.size() : comma;
        auto t = trim(s.substr(start, end - start));
        if (!t.empty()) out.push_back(t);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

// strtod/strtol wrappers that reject trailing garbage. Returns false on any
// malformed input so the caller can warn instead of silently taking a 0.
bool parse_double(const std::string& s, double& out) {
    if (s.empty()) return false;
    errno = 0;
    char* end = nullptr;
    double v = strtod(s.c_str(), &end);
    if (errno == ERANGE || end == s.c_str() || *end != '\0') return false;
    out = v;
    return true;
}

bool parse_int(const std::string& s, int& out) {
    if (s.empty()) return false;
    errno = 0;
    char* end = nullptr;
    long v = strtol(s.c_str(), &end, 10);
    if (errno == ERANGE || end == s.c_str() || *end != '\0') return false;
    if (v < INT32_MIN || v > INT32_MAX) return false;
    out = static_cast<int>(v);
    return true;
}

bool parse_octal(const std::string& s, unsigned& out) {
    if (s.empty()) return false;
    errno = 0;
    char* end = nullptr;
    unsigned long v = strtoul(s.c_str(), &end, 8);
    if (errno == ERANGE || end == s.c_str() || *end != '\0') return false;
    if (v > 07777) return false;
    out = static_cast<unsigned>(v);
    return true;
}

bool parse_bool(const std::string& s, bool& out) {
    auto v = lower(s);
    if (v == "1" || v == "true" || v == "yes" || v == "on") { out = true; return true; }
    if (v == "0" || v == "false" || v == "no" || v == "off") { out = false; return true; }
    return false;
}

bool parse_source(const std::string& s, Source& out) {
    auto v = lower(trim(s));
    if (v == "auto")   { out = Source::Auto;   return true; }
    if (v == "socket") { out = Source::Socket; return true; }
    if (v == "direct") { out = Source::Direct; return true; }
    return false;
}

bool parse_tristate(const std::string& s, Tristate& out) {
    auto v = lower(s);
    if (v == "auto") { out = Tristate::Auto; return true; }
    bool b;
    if (!parse_bool(v, b)) return false;
    out = b ? Tristate::On : Tristate::Off;
    return true;
}

// panels = gpu,cpu,ram,net  (an empty list turns everything off)
bool parse_panels(Config& cfg, const std::string& v) {
    cfg.show_gpu = cfg.show_cpu = cfg.show_ram = cfg.show_net = false;
    if (lower(trim(v)) == "none") return true;
    for (auto& p : split_csv(v)) {
        auto n = lower(p);
        if (n == "gpu") cfg.show_gpu = true;
        else if (n == "cpu") cfg.show_cpu = true;
        else if (n == "ram" || n == "mem" || n == "memory") cfg.show_ram = true;
        else if (n == "net" || n == "network") cfg.show_net = true;
        else if (n == "all") cfg.show_gpu = cfg.show_cpu = cfg.show_ram = cfg.show_net = true;
        else return false;
    }
    return true;
}

bool parse_net_filter(Config& cfg, const std::string& v) {
    auto n = lower(trim(v));
    if (n == "physical") { cfg.net_filter = NetFilter::Physical; cfg.net_names.clear(); return true; }
    if (n == "all")      { cfg.net_filter = NetFilter::All;      cfg.net_names.clear(); return true; }
    auto names = split_csv(v);
    if (names.empty()) return false;
    cfg.net_filter = NetFilter::List;
    cfg.net_names = names;
    return true;
}

void warn(Config& cfg, const std::string& where, const std::string& msg) {
    cfg.warnings.push_back(where.empty() ? msg : where + ": " + msg);
}

// Apply one key=value pair. `where` is a "file:line" tag for warnings, or empty
// when the value came from the command line.
bool apply_kv(Config& cfg, const std::string& key, const std::string& val,
              const std::string& where, bool from_cli) {
    auto k = lower(key);
    auto bad = [&](const char* what) {
        warn(cfg, where, "invalid value for '" + k + "' (expected " + what + "): " + val);
        return false;
    };

    if (k == "interval") {
        if (from_cli) cfg.cli.interval = true;
        else if (cfg.cli.interval) return true;
        double d;
        if (!parse_double(val, d)) return bad("seconds, e.g. 1.0");
        cfg.interval_s = d;
    } else if (k == "adaptive_sampling") {
        bool b;
        if (!parse_bool(val, b)) return bad("yes or no");
        cfg.adaptive_sampling = b;
    } else if (k == "idle_interval") {
        double d;
        if (!parse_double(val, d)) return bad("seconds");
        cfg.idle_interval_s = d;
    } else if (k == "nice") {
        if (from_cli) cfg.cli.nice_level = true;
        else if (cfg.cli.nice_level) return true;
        int i;
        if (!parse_int(val, i)) return bad("-20 to 19");
        cfg.nice_level = i;
    } else if (k == "gpu_rescan") {
        int i;
        if (!parse_int(val, i)) return bad("whole seconds");
        cfg.gpu_rescan_secs = i;
    } else if (k == "theme") {
        if (from_cli) cfg.cli.theme = true;
        else if (cfg.cli.theme) return true;
        cfg.theme = trim(val);
    } else if (k == "min_width") {
        if (from_cli) cfg.cli.min_width = true;
        else if (cfg.cli.min_width) return true;
        int i;
        if (!parse_int(val, i)) return bad("columns");
        cfg.min_width = i;
    } else if (k == "min_height") {
        int i;
        if (!parse_int(val, i)) return bad("rows");
        cfg.min_height = i;
    } else if (k == "panels") {
        if (from_cli) cfg.cli.panels = true;
        else if (cfg.cli.panels) return true;
        if (!parse_panels(cfg, val)) return bad("any of gpu,cpu,ram,net,all,none");
    } else if (k == "busy_warn") {
        int i; if (!parse_int(val, i)) return bad("percent"); cfg.busy_warn = i;
    } else if (k == "busy_crit") {
        int i; if (!parse_int(val, i)) return bad("percent"); cfg.busy_crit = i;
    } else if (k == "temp_warn") {
        int i; if (!parse_int(val, i)) return bad("degrees C"); cfg.temp_warn = i;
    } else if (k == "temp_crit") {
        int i; if (!parse_int(val, i)) return bad("degrees C"); cfg.temp_crit = i;
    } else if (k == "socket") {
        if (from_cli) cfg.cli.socket_path = true;
        else if (cfg.cli.socket_path) return true;
        cfg.socket_path = trim(val);
    } else if (k == "socket_enabled") {
        if (from_cli) cfg.cli.socket_enabled = true;
        else if (cfg.cli.socket_enabled) return true;
        bool b; if (!parse_bool(val, b)) return bad("yes or no"); cfg.socket_enabled = b;
    } else if (k == "socket_mode") {
        if (from_cli) cfg.cli.socket_mode = true;
        else if (cfg.cli.socket_mode) return true;
        unsigned m; if (!parse_octal(val, m)) return bad("octal mode, e.g. 0660");
        cfg.socket_mode = m;
    } else if (k == "socket_group") {
        if (from_cli) cfg.cli.socket_group = true;
        else if (cfg.cli.socket_group) return true;
        cfg.socket_group = trim(val);
    } else if (k == "turbostat") {
        if (from_cli) cfg.cli.turbostat = true;
        else if (cfg.cli.turbostat) return true;
        Tristate t; if (!parse_tristate(val, t)) return bad("auto, on or off"); cfg.turbostat = t;
    } else if (k == "source") {
        if (from_cli) cfg.cli.source = true;
        else if (cfg.cli.source) return true;
        Source s;
        if (!parse_source(val, s)) return bad("auto, socket or direct");
        cfg.source = s;
    } else if (k == "log") {
        if (from_cli) cfg.cli.log_enabled = true;
        else if (cfg.cli.log_enabled) return true;
        bool b;
        if (!parse_bool(val, b)) return bad("yes or no");
        cfg.log_enabled = b;
    } else if (k == "log_path") {
        if (from_cli) cfg.cli.log_path = true;
        else if (cfg.cli.log_path) return true;
        cfg.log_path = trim(val);
    } else if (k == "log_interval") {
        if (from_cli) cfg.cli.log_interval = true;
        else if (cfg.cli.log_interval) return true;
        double d;
        if (!parse_double(val, d)) return bad("seconds, 0.1 to 60");
        cfg.log_interval_s = d;
    } else if (k == "net_max_rows") {
        int i;
        if (!parse_int(val, i)) return bad("row count, 0 for unlimited");
        cfg.net_max_rows = i;
    } else if (k == "interfaces" || k == "net_filter") {
        if (from_cli) cfg.cli.net_filter = true;
        else if (cfg.cli.net_filter) return true;
        if (!parse_net_filter(cfg, val)) return bad("physical, all, or a comma-separated list");
    } else {
        warn(cfg, where, "unknown setting '" + key + "'");
        return false;
    }
    return true;
}

}  // namespace

const char* tristate_name(Tristate t) {
    switch (t) {
        case Tristate::On:  return "on";
        case Tristate::Off: return "off";
        default:            return "auto";
    }
}

std::string resolve_socket_path(bool daemon) {
    if (daemon) return std::string(SYSTOP_RUNSTATEDIR) + "/systop/systop.sock";
    // Interactive: keep the socket inside the caller's own runtime directory.
    // Falling back to /tmp would mean a predictable, shared-directory path, so
    // if XDG_RUNTIME_DIR is absent we return "" and the socket stays off.
    const char* xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg == '/') return std::string(xdg) + "/systop.sock";
    return {};
}

void apply_scheduling(Config& cfg) {
    if (cfg.nice_level == 0) return;

    // getpriority legitimately returns -1, so errno must be cleared first to
    // tell a real error from a valid priority of -1.
    errno = 0;
    const int current = getpriority(PRIO_PROCESS, 0);
    if (errno == 0 && cfg.nice_level < current) {
        // Raising priority needs CAP_SYS_NICE. Say so plainly rather than
        // letting setpriority fail with a bare EACCES.
        warn(cfg, "", "cannot raise priority from " + std::to_string(current) + " to " +
                          std::to_string(cfg.nice_level) +
                          " without CAP_SYS_NICE; leaving it unchanged");
        return;
    }

    if (setpriority(PRIO_PROCESS, 0, cfg.nice_level) != 0) {
        warn(cfg, "", std::string("could not set nice level: ") + strerror(errno));
    }
}

std::string resolve_log_path(bool daemon) {
    if (daemon) return "/var/log/systop/metrics.log";
    // XDG Base Directory Specification: $XDG_STATE_HOME holds state that
    // should persist between restarts but is not important enough for
    // $XDG_DATA_HOME -- the spec names logs explicitly as an example.
    const char* state = getenv("XDG_STATE_HOME");
    if (state && *state == '/') return std::string(state) + "/systop/metrics.log";
    if (const char* home = getenv("HOME"); home && *home == '/')
        return std::string(home) + "/.local/state/systop/metrics.log";
    return {};
}

std::vector<std::string> config_search_paths() {
    std::vector<std::string> paths;
    paths.push_back(std::string(SYSTOP_SYSCONFDIR) + "/systop/systop.conf");

    std::string user;
    const char* xdg_cfg = getenv("XDG_CONFIG_HOME");
    if (xdg_cfg && *xdg_cfg == '/') {
        user = std::string(xdg_cfg) + "/systop/systop.conf";
    } else if (const char* home = getenv("HOME"); home && *home == '/') {
        user = std::string(home) + "/.config/systop/systop.conf";
    }
    if (!user.empty()) paths.push_back(user);
    return paths;
}

bool config_load_file(Config& cfg, const std::string& path) {
    FILE* in = fopen(path.c_str(), "re");
    if (!in) return false;  // absent or unreadable: not an error

    // Bounded line buffer: a config file is not a place that needs unbounded
    // lines, and this keeps the daemon free of iostream and of any allocation
    // driven by file contents.
    char buf[1024];
    int lineno = 0;
    while (fgets(buf, sizeof(buf), in)) {
        lineno++;
        std::string line(buf);
        if (!line.empty() && line.back() != '\n' && !feof(in)) {
            warn(cfg, path + ":" + std::to_string(lineno), "line too long, truncated");
            int c;
            while ((c = fgetc(in)) != EOF && c != '\n') {}
        }
        // Strip comments. '#' only starts a comment at the beginning of a token,
        // so a value such as a colour name containing '#' is still usable when
        // it is not preceded by whitespace.
        size_t hash = line.find('#');
        if (hash != std::string::npos && (hash == 0 || isspace(static_cast<unsigned char>(line[hash - 1]))))
            line.erase(hash);

        auto t = trim(line);
        if (t.empty()) continue;

        size_t eq = t.find('=');
        if (eq == std::string::npos) {
            warn(cfg, path + ":" + std::to_string(lineno), "expected key = value");
            continue;
        }
        apply_kv(cfg, trim(t.substr(0, eq)), trim(t.substr(eq + 1)),
                 path + ":" + std::to_string(lineno), false);
    }
    fclose(in);

    cfg.config_path_used = cfg.config_path_used.empty()
                               ? path
                               : cfg.config_path_used + ", " + path;
    return true;
}

void config_load(Config& cfg, const std::string& explicit_path) {
    if (!explicit_path.empty()) {
        if (!config_load_file(cfg, explicit_path))
            warn(cfg, "", "cannot read config file: " + explicit_path);
        return;
    }
    for (auto& p : config_search_paths()) config_load_file(cfg, p);
}

void config_validate(Config& cfg) {
    auto clamp_int = [&](const char* name, int& v, int lo, int hi) {
        if (v < lo || v > hi) {
            warn(cfg, "", std::string(name) + " out of range [" + std::to_string(lo) + ".." +
                              std::to_string(hi) + "], clamped");
            v = v < lo ? lo : hi;
        }
    };

    if (!(cfg.interval_s >= 0.05 && cfg.interval_s <= 3600.0)) {
        warn(cfg, "", "interval out of range [0.05..3600], reset to 1.0");
        cfg.interval_s = 1.0;
    }
    // The logging rate is deliberately bounded at both ends: below 0.1s the
    // log outruns the sampler, and above 60s logrotate's daily granularity
    // makes finer control pointless.
    if (!(cfg.log_interval_s >= 0.1 && cfg.log_interval_s <= 60.0)) {
        warn(cfg, "", "log_interval out of range [0.1..60], reset to 1.0");
        cfg.log_interval_s = 1.0;
    }
    if (!(cfg.idle_interval_s >= cfg.interval_s && cfg.idle_interval_s <= 3600.0)) {
        // The idle rate is a ceiling, so it cannot be faster than the floor.
        warn(cfg, "", "idle_interval must be between interval and 3600, adjusted");
        cfg.idle_interval_s = cfg.interval_s > 2.0 ? cfg.interval_s : 2.0;
    }
    clamp_int("nice", cfg.nice_level, -20, 19);
    clamp_int("net_max_rows", cfg.net_max_rows, 0, 1000);
    clamp_int("gpu_rescan", cfg.gpu_rescan_secs, 1, 86400);
    clamp_int("min_width", cfg.min_width, 40, 1000);
    clamp_int("min_height", cfg.min_height, 4, 1000);
    clamp_int("busy_warn", cfg.busy_warn, 0, 100);
    clamp_int("busy_crit", cfg.busy_crit, 0, 100);
    clamp_int("temp_warn", cfg.temp_warn, 0, 200);
    clamp_int("temp_crit", cfg.temp_crit, 0, 200);

    // A warn threshold above the crit threshold would make the crit colour
    // unreachable; swap rather than silently painting everything amber.
    if (cfg.busy_warn > cfg.busy_crit) {
        warn(cfg, "", "busy_warn above busy_crit, swapping");
        std::swap(cfg.busy_warn, cfg.busy_crit);
    }
    if (cfg.temp_warn > cfg.temp_crit) {
        warn(cfg, "", "temp_warn above temp_crit, swapping");
        std::swap(cfg.temp_warn, cfg.temp_crit);
    }

    if (cfg.socket_mode & ~07777u) cfg.socket_mode &= 07777u;

    // sockaddr_un::sun_path is 108 bytes on Linux including the NUL.
    if (cfg.socket_path.size() >= 108) {
        warn(cfg, "", "socket path longer than 107 bytes, socket disabled: " + cfg.socket_path);
        cfg.socket_enabled = false;
    }
}

// ── Command line ────────────────────────────────────────────────

namespace {

void print_version() {
    printf("%s %s\n", SYSTOP_NAME, SYSTOP_VERSION);
    printf("Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>\n");
    printf("License GPL-2.0-or-later: GNU GPL version 2 or later.\n");
    printf("This is free software: you are free to change and redistribute it.\n");
    printf("There is NO WARRANTY, to the extent permitted by law.\n");
}

void print_usage_tui(const char* argv0) {
    printf("Usage: %s [OPTION]...\n", argv0);
    printf("Interactive terminal monitor for GPU, CPU, RAM and network.\n\n");
    printf("  -c, --config FILE      read settings from FILE instead of the default files\n");
    printf("  -i, --interval SEC     refresh period in seconds (default 1.0)\n");
    printf("  -t, --theme NAME       colour theme (see --list-themes)\n");
    printf("  -p, --panels LIST      panels to show: gpu,cpu,ram,net, or all/none\n");
    printf("  -n, --interfaces SPEC  network interfaces: physical, all, or a name list\n");
    printf("      --source MODE      where to read data: auto, socket, direct\n");
    printf("                           socket: from systopd, needs no privilege\n");
    printf("                           direct: read sysfs here (no CPU power)\n");
    printf("      --min-width COLS   minimum terminal width (default 100)\n");
    printf("      --log              write one JSON line per sample to a log file\n");
    printf("      --log-path FILE    log destination (implies --log)\n");
    printf("      --log-interval SEC how often to log, 0.1 to 60 (default 1.0)\n");
    printf("  -s, --socket PATH      serve JSON on this unix socket\n");
    printf("      --socket-mode MODE octal permissions for the socket (default 0660)\n");
    printf("      --socket-group GRP group to own the socket\n");
    printf("      --no-socket        do not create a socket\n");
    printf("      --list-themes      list available themes and exit\n");
    printf("      --check-deps       report optional runtime dependencies and exit\n");
    printf("      --dump-config      print the effective configuration and exit\n");
    printf("  -h, --help             show this help and exit\n");
    printf("  -V, --version          show version information and exit\n\n");
    printf("Config files, later overriding earlier:\n");
    for (auto& p : config_search_paths()) printf("  %s\n", p.c_str());
    printf("\nKeys: G/C/R/N toggle panels, V select GPUs, T theme, S speed, Q quit.\n");
    printf("Report bugs at <https://github.com/tcclaviger/systop/issues>.\n");
}

void print_usage_daemon(const char* argv0) {
    printf("Usage: %s [OPTION]...\n", argv0);
    printf("Headless system monitor serving JSON over a unix socket.\n\n");
    printf("  -c, --config FILE      read settings from FILE instead of the default files\n");
    printf("  -i, --interval SEC     sample period in seconds (default 1.0)\n");
    printf("  -s, --socket PATH      unix socket to listen on\n");
    printf("      --socket-mode MODE octal permissions for the socket (default 0660)\n");
    printf("      --socket-group GRP group to own the socket\n");
    printf("  -n, --interfaces SPEC  network interfaces: physical, all, or a name list\n");
    printf("      --log              write one JSON line per sample to a log file\n");
    printf("      --log-path FILE    log destination (implies --log)\n");
    printf("      --log-interval SEC how often to log, 0.1 to 60 (default 1.0)\n");
    printf("      --turbostat MODE   legacy CPU power fallback: auto, on, off\n");
    printf("      --check-deps       report optional runtime dependencies and exit\n");
    printf("      --dump-config      print the effective configuration and exit\n");
    printf("  -h, --help             show this help and exit\n");
    printf("  -V, --version          show version information and exit\n\n");
    printf("Config files, later overriding earlier:\n");
    for (auto& p : config_search_paths()) printf("  %s\n", p.c_str());
    printf("\nReport bugs at <https://github.com/tcclaviger/systop/issues>.\n");
}

}  // namespace

CliResult config_parse_cli(Config& cfg, int argc, char** argv, bool daemon) {
    const char* argv0 = (argc > 0 && argv[0]) ? argv[0] : (daemon ? "systopd" : "systop");
    CliResult res;

    // Pass 1: --config and --help/--version must be honoured before anything
    // else, because --help prints the search paths and --config replaces them.
    std::string explicit_config;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            daemon ? print_usage_daemon(argv0) : print_usage_tui(argv0);
            return {true, 0};
        }
        if (a == "-V" || a == "--version") {
            print_version();
            return {true, 0};
        }
        if (a == "-c" || a == "--config") {
            if (i + 1 >= argc) {
                fprintf(stderr, "%s: option '%s' requires an argument\n", argv0, a.c_str());
                return {true, 2};
            }
            explicit_config = argv[++i];
        } else if (a.rfind("--config=", 0) == 0) {
            explicit_config = a.substr(9);
        }
    }

    config_load(cfg, explicit_config);

    bool want_deps = false, want_dump = false, want_themes = false;

    // Pass 2: everything else, overriding whatever the files set.
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        std::string inline_val;
        bool has_inline = false;
        if (a.rfind("--", 0) == 0) {
            size_t eq = a.find('=');
            if (eq != std::string::npos) {
                inline_val = a.substr(eq + 1);
                a = a.substr(0, eq);
                has_inline = true;
            }
        }

        auto value =[&](const char* name) -> const char* {
            if (has_inline) return inline_val.c_str();
            if (i + 1 < argc) return argv[++i];
            fprintf(stderr, "%s: option '%s' requires an argument\n", argv0, name);
            res = {true, 2};
            return nullptr;
        };

        if (a == "-c" || a == "--config") {
            if (!has_inline && i + 1 < argc) i++;  // already consumed in pass 1
            continue;
        }
        if (a == "--check-deps")  { want_deps = true;  continue; }
        if (a == "--dump-config") { want_dump = true;  continue; }
        if (a == "--list-themes" && !daemon) { want_themes = true; continue; }
        if (a == "--no-socket") {
            cfg.socket_enabled = false;
            cfg.cli.socket_enabled = true;
            continue;
        }

        const char* v = nullptr;
        if (a == "-i" || a == "--interval")          { if (!(v = value("--interval"))) return res;      apply_kv(cfg, "interval", v, "", true); }
        else if (a == "-t" || a == "--theme")        { if (!(v = value("--theme"))) return res;          apply_kv(cfg, "theme", v, "", true); }
        else if (a == "-p" || a == "--panels")       { if (!(v = value("--panels"))) return res;         apply_kv(cfg, "panels", v, "", true); }
        else if (a == "-n" || a == "--interfaces")   { if (!(v = value("--interfaces"))) return res;     apply_kv(cfg, "interfaces", v, "", true); }
        else if (a == "-s" || a == "--socket")       { if (!(v = value("--socket"))) return res;         apply_kv(cfg, "socket", v, "", true); cfg.socket_enabled = true; cfg.cli.socket_enabled = true; }
        else if (a == "--socket-mode")               { if (!(v = value("--socket-mode"))) return res;    apply_kv(cfg, "socket_mode", v, "", true); }
        else if (a == "--socket-group")              { if (!(v = value("--socket-group"))) return res;   apply_kv(cfg, "socket_group", v, "", true); }
        else if (a == "--turbostat")                 { if (!(v = value("--turbostat"))) return res;      apply_kv(cfg, "turbostat", v, "", true); }
        else if (a == "--min-width" && !daemon)      { if (!(v = value("--min-width"))) return res;      apply_kv(cfg, "min_width", v, "", true); }
        else if (a == "--source" && !daemon)         { if (!(v = value("--source"))) return res;         apply_kv(cfg, "source", v, "", true); }
        else if (a == "--log-path")                  { if (!(v = value("--log-path"))) return res;       apply_kv(cfg, "log_path", v, "", true); cfg.log_enabled = true; cfg.cli.log_enabled = true; }
        else if (a == "--log-interval")              { if (!(v = value("--log-interval"))) return res;   apply_kv(cfg, "log_interval", v, "", true); }
        else if (a == "--nice")                      { if (!(v = value("--nice"))) return res;           apply_kv(cfg, "nice", v, "", true); }
        else if (a == "--log")                       { cfg.log_enabled = true;  cfg.cli.log_enabled = true; }
        else if (a == "--no-log")                    { cfg.log_enabled = false; cfg.cli.log_enabled = true; }
        else {
            fprintf(stderr, "%s: unrecognised option '%s'\n", argv0, a.c_str());
            fprintf(stderr, "Try '%s --help' for more information.\n", argv0);
            return {true, 2};
        }
    }

    config_validate(cfg);

    if (cfg.socket_enabled && cfg.socket_path.empty()) {
        cfg.socket_path = resolve_socket_path(daemon);
        if (cfg.socket_path.empty()) {
            warn(cfg, "", "XDG_RUNTIME_DIR is not set, socket disabled "
                          "(pass --socket PATH to choose one explicitly)");
            cfg.socket_enabled = false;
        }
    }

    if (cfg.log_enabled && cfg.log_path.empty()) {
        cfg.log_path = resolve_log_path(daemon);
        if (cfg.log_path.empty()) {
            warn(cfg, "", "no writable state directory found, logging disabled "
                          "(pass --log-path FILE to choose one explicitly)");
            cfg.log_enabled = false;
        }
    }

    // These flags are terminal, but only after the config is fully resolved so
    // that they report the values the program would actually have used.
    if (want_themes) { res.should_exit = true; res.exit_code = kExitListThemes; }
    if (want_dump)   { res.should_exit = true; res.exit_code = kExitDumpConfig; }
    if (want_deps)   { res.should_exit = true; res.exit_code = kExitCheckDeps; }
    return res;
}

void config_dump(const Config& cfg, bool daemon) {
    const char* net_filter = "physical";
    std::string net_list;
    if (cfg.net_filter == NetFilter::All) {
        net_filter = "all";
    } else if (cfg.net_filter == NetFilter::List) {
        for (size_t i = 0; i < cfg.net_names.size(); i++) {
            if (i > 0) net_list += ',';
            net_list += cfg.net_names[i];
        }
        net_filter = net_list.c_str();
    }

    printf("# Effective %s configuration.\n", daemon ? "systopd" : "systop");
    if (!cfg.config_path_used.empty())
        printf("# Loaded from: %s\n", cfg.config_path_used.c_str());
    else
        printf("# No config file was read; these are built-in defaults.\n");
    printf("\n");

    printf("interval = %g\n", cfg.interval_s);
    if (daemon) {
        printf("adaptive_sampling = %s\n", cfg.adaptive_sampling ? "yes" : "no");
        printf("idle_interval = %g\n", cfg.idle_interval_s);
    }
    printf("nice = %d\n", cfg.nice_level);
    printf("gpu_rescan = %d\n", cfg.gpu_rescan_secs);
    printf("interfaces = %s\n", net_filter);
    printf("turbostat = %s\n", tristate_name(cfg.turbostat));

    printf("socket_enabled = %s\n", cfg.socket_enabled ? "yes" : "no");
    printf("socket = %s\n", cfg.socket_path.c_str());
    printf("socket_mode = %04o\n", cfg.socket_mode);
    printf("socket_group = %s\n", cfg.socket_group.c_str());

    printf("log = %s\n", cfg.log_enabled ? "yes" : "no");
    printf("log_path = %s\n", cfg.log_path.c_str());
    printf("log_interval = %g\n", cfg.log_interval_s);

    if (!daemon) {
        const char* source = "auto";
        if (cfg.source == Source::Socket) source = "socket";
        else if (cfg.source == Source::Direct) source = "direct";

        std::string panels;
        if (cfg.show_gpu) panels += panels.empty() ? "gpu" : ",gpu";
        if (cfg.show_cpu) panels += panels.empty() ? "cpu" : ",cpu";
        if (cfg.show_ram) panels += panels.empty() ? "ram" : ",ram";
        if (cfg.show_net) panels += panels.empty() ? "net" : ",net";
        if (panels.empty()) panels = "none";

        printf("source = %s\n", source);
        printf("theme = %s\n", cfg.theme.c_str());
        printf("panels = %s\n", panels.c_str());
        printf("min_width = %d\n", cfg.min_width);
        printf("min_height = %d\n", cfg.min_height);
    }

    printf("busy_warn = %d\n", cfg.busy_warn);
    printf("busy_crit = %d\n", cfg.busy_crit);
    printf("temp_warn = %d\n", cfg.temp_warn);
    printf("temp_crit = %d\n", cfg.temp_crit);
}
