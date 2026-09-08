// systop — ANSI frame-buffered terminal rendering.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "renderer.h"
#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <clocale>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace {

// ANSI sequences, named so the draw code reads as intent rather than escapes.
constexpr char kReset[] = "\033[0m";
constexpr char kBold[] = "\033[1m";
constexpr char kDim[] = "\033[2m";
constexpr char kRed[] = "\033[0;31m";
constexpr char kYellow[] = "\033[1;33m";
constexpr char kGreen[] = "\033[0;32m";
constexpr char kHideCursor[] = "\033[?25l";
constexpr char kShowCursor[] = "\033[?25h";
constexpr char kClearScreen[] = "\033[2J";
constexpr char kCursorHome[] = "\033[H";
constexpr char kClearToEnd[] = "\033[J";

constexpr int64_t kBytesPerGibibyte = 1073741824;
constexpr int64_t kKibibytesPerGibibyte = 1048576;

// Fallback terminal width when the size cannot be determined, as when output
// is redirected.
constexpr int kFallbackWidth = 120;
constexpr int kFallbackHeight = 40;

// Set by the SIGWINCH handler. Only a flag is touched from signal context;
// the terminal is re-measured on the next frame, where it is safe to do so.
volatile std::sig_atomic_t g_resize_pending = 0;

void handle_winch(int) { g_resize_pending = 1; }

// Rows each panel needs beyond its variable content: borders, title and the
// separators between entries.
constexpr int kPanelChrome = 4;
constexpr int kGpuRowsPerCard = 2;
constexpr int kNetRowsPerIface = 3;
constexpr int kCpuSummaryRows = 2;
constexpr int kStatusRows = 1;

// Narrowest each panel can be drawn without its columns colliding.
constexpr int kGpuMinWidth = 80;
constexpr int kCpuMinWidth = 60;
constexpr int kRamMinWidth = 60;
constexpr int kNetMinWidth = 70;

// Render one sensor reading right-aligned, or a dash when the sensor does not
// exist. Keeps column alignment identical either way.
void format_reading(char* buf, size_t size, const Reading& r, int width = 3) {
    if (r.present)
        snprintf(buf, size, "%*d", width, r.value);
    else
        snprintf(buf, size, "%*s", width, "-");
}

}  // namespace

std::string format_bps(int64_t bps) {
    char buf[32];
    // PRId64 throughout: long is 32 bits on armhf and i386.
    if (bps >= 1000000000)
        snprintf(buf, sizeof(buf), "%" PRId64 ".%" PRId64 " Gbps", bps / 1000000000,
                 (bps / 100000000) % 10);
    else if (bps >= 1000000)
        snprintf(buf, sizeof(buf), "%" PRId64 ".%" PRId64 " Mbps", bps / 1000000,
                 (bps / 100000) % 10);
    else if (bps >= 1000)
        snprintf(buf, sizeof(buf), "%" PRId64 ".%" PRId64 " Kbps", bps / 1000,
                 (bps / 100) % 10);
    else
        snprintf(buf, sizeof(buf), "%" PRId64 " bps", bps);
    return buf;
}

void Renderer::install_resize_handler() {
    struct sigaction sa {};
    sa.sa_handler = handle_winch;
    sigemptyset(&sa.sa_mask);
    // No SA_RESTART: the flag exists so a blocked poll() returns EINTR and the
    // frame is redrawn at once. With restart, a resize would go unnoticed until
    // the next refresh, which at a ten second interval is a long time to sit
    // looking at a corrupted layout.
    sa.sa_flags = 0;
    sigaction(SIGWINCH, &sa, nullptr);
}

bool Renderer::resize_pending() { return g_resize_pending != 0; }

Renderer::MinSize Renderer::min_size(bool gpu, bool cpu, bool ram, bool net,
                                     int gpu_count, int core_count,
                                     int iface_count) const {
    MinSize need{0, kStatusRows};

    // Width is the widest enabled panel, not a fixed constant: a CPU-only view
    // fits in far less than the full layout, and refusing to draw it because
    // the minimum assumed four panels would be wrong.
    if (gpu) {
        need.width = std::max(need.width, kGpuMinWidth);
        need.height += kPanelChrome + std::max(1, gpu_count) * kGpuRowsPerCard;
    }
    if (cpu) {
        need.width = std::max(need.width, kCpuMinWidth);
        // Cores are drawn in two columns, so height grows at half the count.
        need.height += kPanelChrome + kCpuSummaryRows + (std::max(1, core_count) + 1) / 2;
    }
    if (ram) {
        need.width = std::max(need.width, kRamMinWidth);
        need.height += kPanelChrome + 1;
    }
    if (net) {
        need.width = std::max(need.width, kNetMinWidth);
        const int shown = net_max_rows_ > 0 ? std::min(std::max(1, iface_count), net_max_rows_)
                                            : std::max(1, iface_count);
        need.height += kPanelChrome + shown * kNetRowsPerIface;
    }

    // An explicit configured minimum still wins, so the setting keeps meaning.
    need.width = std::max(need.width, min_width_);
    need.height = std::max(need.height, min_height_);
    return need;
}

void Renderer::configure(const Config& cfg) {
    busy_warn_ = cfg.busy_warn;
    busy_crit_ = cfg.busy_crit;
    temp_warn_ = cfg.temp_warn;
    temp_crit_ = cfg.temp_crit;
    min_width_ = cfg.min_width;
    min_height_ = cfg.min_height;
    net_max_rows_ = cfg.net_max_rows;
}

void Renderer::emit(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char stack_buf[2048];
    const int n = vsnprintf(stack_buf, sizeof(stack_buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;

    if (static_cast<size_t>(n) < sizeof(stack_buf)) {
        frame_.append(stack_buf, static_cast<size_t>(n));
        return;
    }

    // Too long for the stack buffer: format again into an exactly sized one
    // rather than truncating, which would corrupt the frame.
    std::string large(static_cast<size_t>(n) + 1, '\0');
    va_start(ap, fmt);
    vsnprintf(&large[0], large.size(), fmt, ap);
    va_end(ap);
    large.resize(static_cast<size_t>(n));
    frame_ += large;
}

void Renderer::flush_frame() {
    size_t offset = 0;
    while (offset < frame_.size()) {
        const ssize_t n = write(STDOUT_FILENO, frame_.data() + offset,
                                frame_.size() - offset);
        if (n > 0) {
            offset += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;  // the terminal has gone away; nothing useful to do
    }
    frame_.clear();
}

const char* Renderer::color_for_busy(int pct) const {
    if (pct > busy_crit_) return kRed;
    if (pct > busy_warn_) return kYellow;
    return kGreen;
}

const char* Renderer::color_for_temp(int temp) const {
    if (temp > temp_crit_) return kRed;
    if (temp > temp_warn_) return kYellow;
    return kGreen;
}

void Renderer::init() {
    setlocale(LC_ALL, "");

    // Only put the terminal into raw mode when there is a terminal. Calling
    // tcsetattr on a pipe fails, and restoring uninitialised settings at exit
    // would corrupt the caller's terminal.
    is_tty_ = isatty(STDIN_FILENO) != 0;
    if (is_tty_ && tcgetattr(STDIN_FILENO, &orig_termios_) == 0) {
        termios_saved_ = true;
        struct termios raw = orig_termios_;
        raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO);
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }

    struct winsize ws {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        width_ = ws.ws_col;
        height_ = ws.ws_row > 0 ? ws.ws_row : kFallbackHeight;
    } else {
        width_ = kFallbackWidth;
        height_ = kFallbackHeight;
    }
    prev_width_ = 0;

    emit("%s%s", kHideCursor, kClearScreen);
    flush_frame();
    rebuild_borders();
}

void Renderer::shutdown() {
    emit("%s%s%s", kShowCursor, kClearScreen, kCursorHome);
    flush_frame();
    if (termios_saved_) tcsetattr(STDIN_FILENO, TCSANOW, &orig_termios_);
}

int Renderer::poll_key() {
    char ch;
    return read(STDIN_FILENO, &ch, 1) == 1 ? static_cast<unsigned char>(ch) : -1;
}

void Renderer::clear_screen() {
    emit("%s%s", kClearScreen, kCursorHome);
    flush_frame();
}

void Renderer::rebuild_borders() {
    const int w = box_w() - 2;
    border_str_.clear();
    divider_str_.clear();
    if (w <= 0) return;
    for (int i = 0; i < w; i++) border_str_ += "═";
    for (int i = 0; i < w; i++) divider_str_ += "─";
}

void Renderer::begin_frame() {
    struct winsize ws {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        width_ = ws.ws_col;
        if (ws.ws_row > 0) height_ = ws.ws_row;
    }
    // Both dimensions matter. Only comparing width meant a vertical resize
    // never cleared the screen, leaving rows from the taller layout behind.
    resized_ = (width_ != prev_width_ || height_ != prev_height_);
    g_resize_pending = false;

    frame_.clear();
    if (resized_) {
        emit("%s", kClearScreen);
        prev_width_ = width_;
        prev_height_ = height_;
        rebuild_borders();
    }
    emit("%s", kCursorHome);
}

void Renderer::end_frame() {
    emit("%s", kClearToEnd);
    flush_frame();
}

void Renderer::draw_too_small(int cols, int rows) {
    emit("%s%sTerminal too small: %dx%d. Need at least %dx%d.%s\n", kBold, kRed, cols,
         rows, min_width_, min_height_, kReset);
    emit("%sResize to continue.%s", kDim, kReset);
}

std::string Renderer::make_bar(int pct, int width) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    const int filled = pct * width / 100;

    std::string bar = color_for_busy(pct);
    for (int i = 0; i < filled; i++) bar += "█";
    bar += kDim;
    for (int i = filled; i < width; i++) bar += "░";
    bar += kReset;
    return bar;
}

int Renderer::net_bar_w() const {
    const int w = inner() - 53;
    return w < 10 ? 10 : w;
}

void Renderer::draw_border_top(int color) {
    emit("%s\033[38;5;%dm╔%s╗%s\n", kBold, color, border_str_.c_str(), kReset);
}

void Renderer::draw_border_mid(int color) {
    emit("%s\033[38;5;%dm╠%s╣%s\n", kBold, color, border_str_.c_str(), kReset);
}

void Renderer::draw_border_bot(int color) {
    emit("%s\033[38;5;%dm╚%s╝%s\n", kBold, color, border_str_.c_str(), kReset);
}

void Renderer::draw_divider(int color) {
    emit("\033[38;5;%dm╟%s╢%s\n", color, divider_str_.c_str(), kReset);
}

void Renderer::draw_title(const char* title, int color) {
    const int pad = (inner() + static_cast<int>(strlen(title))) / 2;
    emit("%s\033[38;5;%dm║%s%s\033[38;5;%dm%*s\033[%dG║%s\n", kBold, color, kReset, kBold,
         color, pad, title, box_w(), kReset);
}

// ── GPU ─────────────────────────────────────────────────────────

void Renderer::draw_gpu(const std::vector<GpuStats>& gpus, const Theme& theme,
                        const std::vector<bool>& visible) {
    const int c = theme.gpu_color;
    const int rb = box_w();
    const int bar_w = gpu_bar_w();

    draw_border_top(c);
    draw_title("GPU System Monitor", c);
    draw_border_mid(c);

    bool first = true;
    for (size_t i = 0; i < gpus.size(); i++) {
        if (i < visible.size() && !visible[i]) continue;
        const GpuStats& g = gpus[i];

        if (!first) draw_divider(c);
        first = false;

        const std::string bar = make_bar(g.usage, bar_w);
        const char* usage_color = color_for_busy(g.usage);
        const char* temp_color = color_for_temp(g.temp_junction.present
                                                    ? g.temp_junction.value
                                                    : g.temp_edge.or_zero());

        // Each absent sensor prints as a dash rather than a fabricated zero, so
        // "no sensor fitted" is never shown as a reading of zero.
        char edge[8], junction[8], mem_temp[8];
        format_reading(edge, sizeof(edge), g.temp_edge);
        format_reading(junction, sizeof(junction), g.temp_junction);
        format_reading(mem_temp, sizeof(mem_temp), g.temp_mem);
        char temps[32];
        snprintf(temps, sizeof(temps), "%s/%s/%s", edge, junction, mem_temp);

        char draw[8], cap[8];
        format_reading(draw, sizeof(draw), g.power_avg_w);
        format_reading(cap, sizeof(cap), g.power_cap_w);
        char power[24];
        snprintf(power, sizeof(power), "%s/%sW", draw, cap);

        char rpm[8], fan_pct[8];
        format_reading(rpm, sizeof(rpm), g.fan_rpm, 4);
        format_reading(fan_pct, sizeof(fan_pct), g.fan_percent);
        char fan[24];
        snprintf(fan, sizeof(fan), "%s/%s%%", rpm, fan_pct);

        emit("\033[38;5;%dm║%s GPU%-2d %s%3d%%%s %4d MHz %s  %s%s%s°C  %s  %s"
             "\033[%dG\033[38;5;%dm║%s\n",
             c, kReset, g.index, usage_color, g.usage, kReset, g.sclk_mhz.or_zero(),
             bar.c_str(), temp_color, temps, kReset, power, fan, rb, c, kReset);

        const std::string mem_bar = make_bar(g.mem_percent, bar_w);
        const char* mem_color = color_for_busy(g.mem_percent);

        // The label distinguishes dedicated memory from a shared pool, so a
        // unified part is never mistaken for one with a tiny framebuffer.
        emit("\033[38;5;%dm║%s  %-4s %s%3d%%%s %4d MHz %s", c, kReset, g.mem_label(),
             mem_color, g.mem_percent, kReset, g.mclk_mhz.or_zero(), mem_bar.c_str());

        if (!g.name.empty() || !g.power_level.empty()) {
            emit("  %s%s", kDim, g.name.c_str());
            if (!g.power_level.empty()) {
                const int width = static_cast<int>(g.power_level.size()) + 2;
                emit("\033[%dG[%s]", rb - width, g.power_level.c_str());
            }
            emit("%s", kReset);
        }

        emit("\033[%dG\033[38;5;%dm║%s\n", rb, c, kReset);
    }

    draw_border_bot(c);
}

void Renderer::draw_gpu_selector(const std::vector<GpuStats>& gpus,
                                 const std::vector<bool>& visible, int cursor,
                                 const Theme& theme) {
    const int c = theme.gpu_color;
    const int rb = box_w();

    draw_border_top(c);
    draw_title("GPU Display Selection", c);
    draw_border_mid(c);

    for (size_t i = 0; i < gpus.size(); i++) {
        const GpuStats& g = gpus[i];
        const bool shown = i < visible.size() ? visible[i] : true;
        const char* mark = shown ? "X" : " ";
        const bool at_cursor = static_cast<int>(i) == cursor;

        emit("\033[38;5;%dm║%s %s %s[%s]%s GPU%-2d  %-5s %8.1f GiB"
             "\033[%dG\033[38;5;%dm║%s\n",
             c, kReset, at_cursor ? "\033[1m>\033[0m" : " ", kBold, mark, kReset, g.index,
             g.mem_label(),
             static_cast<double>(g.pool_total_bytes) / static_cast<double>(kBytesPerGibibyte),
             rb, c, kReset);
    }

    draw_border_mid(c);
    emit("\033[38;5;%dm║%s %s\xe2\x86\x91\xe2\x86\x93 Navigate  Space Toggle  A All  "
         "N None  V Exit%s\033[%dG\033[38;5;%dm║%s\n",
         c, kReset, kDim, kReset, rb, c, kReset);
    draw_border_bot(c);
}

// ── CPU ─────────────────────────────────────────────────────────

void Renderer::draw_cpu(const CpuSummary& summary, const std::vector<CoreStats>& cores,
                        const PowerStats& power, const Theme& theme) {
    const int c = theme.cpu_color;
    const int rb = box_w();

    draw_border_top(c);
    draw_title("CPU System Monitor", c);
    draw_border_mid(c);

    // Temperature zones are rendered from the list the driver published rather
    // than from fixed CCD1/CCD2 fields, so parts with more or fewer sensors,
    // and non-AMD parts, all display correctly.
    std::string zones;
    for (const CpuTempZone& zone : summary.zones) {
        char buf[64];
        snprintf(buf, sizeof(buf), "  %s%s:%s %s%d°C%s", kBold, zone.label.c_str(), kReset,
                 color_for_temp(zone.celsius), zone.celsius, kReset);
        zones += buf;
    }

    char power_text[48];
    if (power.available)
        snprintf(power_text, sizeof(power_text), "%.1fW", power.pkg_watt);
    else
        snprintf(power_text, sizeof(power_text), "N/A");

    char pkg_text[48];
    if (summary.pkg_temp_present)
        snprintf(pkg_text, sizeof(pkg_text), "%s%d°C%s", color_for_temp(summary.pkg_temp),
                 summary.pkg_temp, kReset);
    else
        snprintf(pkg_text, sizeof(pkg_text), "-");

    emit("\033[38;5;%dm║%s %sLoad:%s %s%3d%%%s  %sAvg:%s %4d MHz  %sPkg:%s %s%s"
         "  %sPower:%s %s\033[%dG\033[38;5;%dm║%s\n",
         c, kReset, kBold, kReset, color_for_busy(summary.avg_busy), summary.avg_busy,
         kReset, kBold, kReset, summary.avg_mhz, kBold, kReset, pkg_text, zones.c_str(),
         kBold, kReset, power_text, rb, c, kReset);

    draw_border_mid(c);

    const int count = static_cast<int>(cores.size());
    const int half = (count + 1) / 2;
    const int bar_w = core_bar_w();

    for (int row = 0; row < half; row++) {
        const CoreStats& left = cores[static_cast<size_t>(row)];
        const std::string left_bar = make_bar(left.busy_percent, bar_w);
        const int right_index = row + half;

        if (right_index < count) {
            const CoreStats& right = cores[static_cast<size_t>(right_index)];
            const std::string right_bar = make_bar(right.busy_percent, bar_w);
            emit("\033[38;5;%dm║%s  C%-2d %s%3d%%%s %4d MHz %s  │  C%-2d %s%3d%%%s %4d MHz %s"
                 "\033[%dG\033[38;5;%dm║%s\n",
                 c, kReset, left.core_id, color_for_busy(left.busy_percent),
                 left.busy_percent, kReset, left.freq_mhz, left_bar.c_str(),
                 right.core_id, color_for_busy(right.busy_percent), right.busy_percent,
                 kReset, right.freq_mhz, right_bar.c_str(), rb, c, kReset);
        } else {
            emit("\033[38;5;%dm║%s  C%-2d %s%3d%%%s %4d MHz %s  │"
                 "\033[%dG\033[38;5;%dm║%s\n",
                 c, kReset, left.core_id, color_for_busy(left.busy_percent),
                 left.busy_percent, kReset, left.freq_mhz, left_bar.c_str(), rb, c,
                 kReset);
        }
    }

    draw_border_bot(c);
}

// ── RAM ─────────────────────────────────────────────────────────

void Renderer::draw_ram(const MemStats& mem, const Theme& theme) {
    const int c = theme.ram_color;
    const int rb = box_w();

    draw_border_top(c);
    draw_title("RAM System Monitor", c);
    draw_border_mid(c);

    const auto to_gib = [](int64_t kb) {
        return static_cast<double>(kb) / static_cast<double>(kKibibytesPerGibibyte);
    };

    char swap_text[64] = "";
    if (mem.swap_total_kb > 0) {
        snprintf(swap_text, sizeof(swap_text), "   %sSwap:%s %.1f/%.1f GiB", kBold, kReset,
                 to_gib(mem.swap_used_kb), to_gib(mem.swap_total_kb));
    }

    emit("\033[38;5;%dm║%s %sPhysical:%s %.1f GiB   %sUsed:%s %s%.1f GiB%s   "
         "%sAvailable:%s %.1f GiB   %sCached:%s %.1f GiB%s"
         "\033[%dG\033[38;5;%dm║%s\n",
         c, kReset, kBold, kReset, to_gib(mem.total_kb), kBold, kReset,
         color_for_busy(mem.percent), to_gib(mem.used_kb), kReset, kBold, kReset,
         to_gib(mem.avail_kb), kBold, kReset, to_gib(mem.cached_kb), swap_text, rb, c,
         kReset);

    draw_border_mid(c);

    const std::string bar = make_bar(mem.percent, ram_bar_w());
    emit("\033[38;5;%dm║%s %s%3d%%%s %s\033[%dG\033[38;5;%dm║%s\n", c, kReset,
         color_for_busy(mem.percent), mem.percent, kReset, bar.c_str(), rb, c, kReset);

    draw_border_bot(c);
}

// ── NET ─────────────────────────────────────────────────────────

void Renderer::draw_net(const std::vector<IfaceStats>& ifaces, const Theme& theme) {
    const int c = theme.net_color;
    const int rb = box_w();
    const int bar_w = net_bar_w();

    draw_border_top(c);
    draw_title("NET System Monitor", c);
    draw_border_mid(c);

    // Each interface costs three rows, so an unbounded list would push every
    // other panel off a normal terminal on a host with many veth pairs or
    // bridges. The excess is folded into one summary row rather than dropped,
    // so their traffic is still accounted for.
    const size_t limit = net_max_rows_ > 0
                             ? std::min(ifaces.size(), static_cast<size_t>(net_max_rows_))
                             : ifaces.size();

    for (size_t i = 0; i < limit; i++) {
        const IfaceStats& n = ifaces[i];
        const std::string rx_bar = make_bar(n.rx_pct, bar_w);
        const std::string tx_bar = make_bar(n.tx_pct, bar_w);

        char link[32];
        if (n.link_speed_present)
            snprintf(link, sizeof(link), "%d Mbps", n.link_speed_mbps);
        else
            snprintf(link, sizeof(link), "unknown");

        emit("\033[38;5;%dm║%s %s%-10s%s Link: %-9s Pkts: RX %" PRId64 "/s  TX %" PRId64
             "/s\033[%dG\033[38;5;%dm║%s\n",
             c, kReset, kBold, n.name.c_str(), kReset, link, n.rx_pps, n.tx_pps, rb, c,
             kReset);

        const std::string rx_text = format_bps(n.rx_bps);
        const std::string tx_text = format_bps(n.tx_bps);
        const std::string rx_peak = format_bps(n.rx_max_bps);
        const std::string tx_peak = format_bps(n.tx_max_bps);

        emit("\033[38;5;%dm║%s   %sRX%s %3d%% %s %-14s Peak: %-12s"
             "\033[%dG\033[38;5;%dm║%s\n",
             c, kReset, kBold, kReset, n.rx_pct, rx_bar.c_str(), rx_text.c_str(),
             rx_peak.c_str(), rb, c, kReset);
        emit("\033[38;5;%dm║%s   %sTX%s %3d%% %s %-14s Peak: %-12s"
             "\033[%dG\033[38;5;%dm║%s\n",
             c, kReset, kBold, kReset, n.tx_pct, tx_bar.c_str(), tx_text.c_str(),
             tx_peak.c_str(), rb, c, kReset);

        if (i + 1 < limit) draw_divider(c);
    }

    // Account for anything not shown individually, rather than leaving the
    // reader to assume the listed interfaces are all of them.
    if (limit < ifaces.size()) {
        int64_t rx = 0, tx = 0;
        for (size_t i = limit; i < ifaces.size(); i++) {
            rx += ifaces[i].rx_bps;
            tx += ifaces[i].tx_bps;
        }
        const std::string rx_text = format_bps(rx);
        const std::string tx_text = format_bps(tx);

        draw_divider(c);
        emit("\033[38;5;%dm║%s %s+%zu more interface%s%s  RX %-14s TX %-14s"
             "\033[%dG\033[38;5;%dm║%s\n",
             c, kReset, kDim, ifaces.size() - limit,
             (ifaces.size() - limit) == 1 ? "" : "s", kReset, rx_text.c_str(),
             tx_text.c_str(), rb, c, kReset);
    }

    draw_border_bot(c);
}

// ── Status bar ──────────────────────────────────────────────────

void Renderer::draw_status(bool show_gpu, bool show_cpu, bool show_ram, bool show_net,
                           const ThemeManager& themes, const char* speed_label,
                           FeedState feed) {
    const char* on = kGreen;
    const char* off = kDim;

    // The feed indicator makes it explicit whether these numbers are live, and
    // where they came from; showing stale data unlabelled would be misleading.
    const char* feed_text = "direct";
    const char* feed_color = kYellow;
    if (feed == FeedState::Collector) {
        feed_text = "systopd";
        feed_color = kGreen;
    } else if (feed == FeedState::Stale) {
        feed_text = "STALE";
        feed_color = kRed;
    }

    emit(" %s[G]GPU%s  %s[C]CPU%s  %s[R]RAM%s  %s[N]NET%s  %s[T]%s%s  %s[S]%s%s  "
         "%s%s%s  %s[Q]Quit%s\n",
         show_gpu ? on : off, kReset, show_cpu ? on : off, kReset, show_ram ? on : off,
         kReset, show_net ? on : off, kReset, kYellow, themes.current().name.c_str(),
         kReset, "\033[0;36m", speed_label, kReset, feed_color, feed_text, kReset, kDim,
         kReset);
}
