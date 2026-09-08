// systop — ANSI frame-buffered terminal rendering.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "config.h"
#include "snapshot.h"
#include "themes.h"
#include <cstdint>
#include <string>
#include <termios.h>
#include <vector>

// Where the displayed data came from, shown in the status bar so it is never
// ambiguous whether the figures are live, second-hand, or stale.
enum class FeedState {
    Collector,  // read from systopd over the socket
    Direct,     // read from sysfs by this process
    Stale,      // last fetch failed; showing the previous snapshot
};

class Renderer {
public:
    // Thresholds come from configuration rather than being compiled in, so the
    // colour bands can be matched to the hardware being watched.
    void configure(const Config& cfg);

    void init();
    void shutdown();
    void begin_frame();
    void end_frame();
    void clear_screen();

    int poll_key();  // returns the character, or -1 when none is pending

    void draw_gpu(const std::vector<GpuStats>& gpus, const Theme& theme,
                  const std::vector<bool>& visible);
    void draw_gpu_selector(const std::vector<GpuStats>& gpus,
                           const std::vector<bool>& visible, int cursor,
                           const Theme& theme);
    void draw_cpu(const CpuSummary& summary, const std::vector<CoreStats>& cores,
                  const PowerStats& power, const Theme& theme);
    void draw_ram(const MemStats& mem, const Theme& theme);
    void draw_net(const std::vector<IfaceStats>& ifaces, const Theme& theme);
    void draw_status(bool show_gpu, bool show_cpu, bool show_ram, bool show_net,
                     const ThemeManager& themes, const char* speed_label,
                     FeedState feed);
    void draw_too_small(int cols, int rows);

    int width() const { return width_; }
    int height() const { return height_; }
    int min_width() const { return min_width_; }
    int min_height() const { return min_height_; }
    bool is_tty() const { return is_tty_; }

    // Smallest terminal that can show the requested panels.
    //
    // Derived from what is actually enabled rather than being a single
    // constant: a CPU-only view fits in far less than the full four-panel
    // layout, and refusing to draw it because the fixed minimum assumed every
    // panel would be wrong.
    struct MinSize {
        int width;
        int height;
    };
    MinSize min_size(bool gpu, bool cpu, bool ram, bool net, int gpu_count,
                     int core_count, int iface_count) const;

    bool fits(const MinSize& need) const {
        return width_ >= need.width && height_ >= need.height;
    }

    bool resized() const { return resized_; }

    // Install the SIGWINCH handler. Without it a resize is only noticed at the
    // next frame, which at a ten second refresh leaves the display visibly
    // broken for that long.
    static void install_resize_handler();

    // Set from the signal handler; cleared when the resize has been applied.
    static bool resize_pending();

private:
    int width_ = 0;
    int height_ = 0;
    int prev_width_ = 0;
    // Tracked so a vertical resize triggers a repaint. Comparing width alone
    // left stale rows on screen whenever only the height changed.
    int prev_height_ = 0;
    bool resized_ = false;
    bool is_tty_ = false;
    bool termios_saved_ = false;
    struct termios orig_termios_ {};

    int busy_warn_ = 60, busy_crit_ = 90;
    int temp_warn_ = 70, temp_crit_ = 85;
    int min_width_ = 100, min_height_ = 8;
    int net_max_rows_ = 8;

    // Frame buffer: every draw call appends here and end_frame issues a single
    // write, so a frame never tears.
    //
    // Grown as needed rather than fixed: a wide terminal showing many cores and
    // GPUs can exceed any modest constant, and silently truncating the frame
    // would corrupt the display.
    std::string frame_;

    void emit(const char* fmt, ...) __attribute__((format(printf, 2, 3)));
    void flush_frame();

    void draw_border_top(int color);
    void draw_border_mid(int color);
    void draw_border_bot(int color);
    void draw_divider(int color);
    void draw_title(const char* title, int color);
    std::string make_bar(int pct, int width);
    const char* color_for_busy(int pct) const;
    const char* color_for_temp(int temp) const;

    int box_w() const { return width_; }
    int inner() const { return box_w() - 2; }

    std::string border_str_;
    std::string divider_str_;
    void rebuild_borders();

    int core_bar_w() const { const int w = (inner() - 44) / 2; return w < 5 ? 5 : w; }
    int gpu_bar_w() const { const int w = inner() - 57; return w < 10 ? 10 : w; }
    int ram_bar_w() const { const int w = inner() - 7; return w < 5 ? 5 : w; }
    int net_bar_w() const;
};

std::string format_bps(int64_t bps);
