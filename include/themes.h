// systop — colour themes.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstddef>
#include <string>
#include <vector>

struct Theme {
    std::string name;
    int gpu_color;  // 256-colour palette index
    int cpu_color;
    int ram_color;
    int net_color;
};

class ThemeManager {
public:
    ThemeManager();

    void next();

    // Select by name, case-insensitively. Returns false and leaves the current
    // theme unchanged when no theme matches.
    bool select(const std::string& name);

    const Theme& current() const { return themes_[index_]; }
    const std::vector<Theme>& all() const { return themes_; }

private:
    std::vector<Theme> themes_;
    size_t index_ = 0;
};
