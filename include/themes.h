#pragma once
#include <string>
#include <array>

struct Theme {
    std::string name;
    int gpu_color;      // 256-color index
    int cpu_color;
    int ram_color;
    int net_color;
};

class ThemeManager {
public:
    ThemeManager();
    void next();
    const Theme& current() const { return themes_[index_]; }

private:
    std::array<Theme, 10> themes_;
    int index_ = 2; // Mono default
};
