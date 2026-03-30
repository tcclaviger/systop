#pragma once
#include "gpu.h"
#include "cpu.h"
#include "memory.h"
#include "network.h"
#include "power.h"
#include "themes.h"
#include <termios.h>
#include <vector>

class Renderer {
public:
    void init();
    void shutdown();
    void begin_frame();
    void end_frame();
    void clear_screen();

    int poll_key(); // returns char or -1 if none available

    void draw_gpu(const GpuMonitor& gpu, const Theme& theme, const std::vector<bool>& visible);
    void draw_gpu_selector(const GpuMonitor& gpu, const std::vector<bool>& visible, int cursor, const Theme& theme);
    void draw_cpu(const CpuMonitor& cpu, const PowerStats& power, const Theme& theme);
    void draw_ram(const MemoryMonitor& mem, const Theme& theme);
    void draw_net(const NetworkMonitor& net, const Theme& theme);
    void draw_status(bool show_gpu, bool show_cpu, bool show_ram, bool show_net,
                     const ThemeManager& themes, const char* speed_label);
    void draw_too_narrow(int cols);

    int width() const { return width_; }

private:
    int width_ = 0;
    int prev_width_ = 0;
    bool resized_ = false;
    struct termios orig_termios_;

    // Frame buffer: accumulate all output, single write() per frame
    static constexpr int FRAME_BUF_SIZE = 65536;
    char frame_buf_[FRAME_BUF_SIZE];
    int frame_off_ = 0;
    void emit(const char* fmt, ...) __attribute__((format(printf, 2, 3)));
    void flush_frame();

    // Drawing helpers
    void draw_border_top(int color);
    void draw_border_mid(int color);
    void draw_border_bot(int color);
    void draw_divider(int color);
    void draw_title(const char* title, int color);
    std::string make_bar_str(int pct, int width);
    const char* color_for_busy(int pct);
    const char* color_for_temp(int temp);

    int box_w() const { return width_; }
    int inner() const { return box_w() - 2; }

    // Cached border strings (rebuilt on resize)
    std::string border_str_;
    std::string divider_str_;
    void rebuild_borders();

    int core_bar_w() const { int w = (inner() - 44) / 2; return w < 5 ? 5 : w; }
    int gpu_bar_w() const { int w = inner() - 57; return w < 10 ? 10 : w; }
    int ram_bar_w() const { int w = inner() - 7; return w < 5 ? 5 : w; }
    int net_bar_w() const;
};

std::string format_bps(int64_t bps);
