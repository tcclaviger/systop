// systop — colour themes.
//
// Copyright (C) 2026 Robert P. Smith <tcclaviger@gmail.com>
// SPDX-License-Identifier: GPL-2.0-or-later
#include "themes.h"
#include <cctype>

namespace {

constexpr char kDefaultTheme[] = "Mono";

std::string fold_case(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace

ThemeManager::ThemeManager() {
    themes_ = {
        {"Default", 36,  213, 208, 114},  // cyan / pink / orange / green
        {"Vivid",   39,  196, 226, 46},   // blue / red / yellow / green
        {"Mono",    245, 250, 240, 255},  // greys
        {"Ocean",   51,  49,  43,  87},   // teals / aquas
        {"Lava",    202, 196, 220, 214},  // reds / oranges
        {"Pastel",  141, 183, 219, 147},  // soft purples / pinks
        {"Matrix",  46,  34,  118, 82},   // greens
        {"Indigo",  69,  105, 63,  99},   // purples / blues
        {"Warm",    216, 180, 223, 174},  // peach / tan
        {"Neon",    197, 171, 207, 163},  // hot pinks
    };
    select(kDefaultTheme);
}

void ThemeManager::next() {
    if (themes_.empty()) return;
    index_ = (index_ + 1) % themes_.size();
}

bool ThemeManager::select(const std::string& name) {
    const std::string wanted = fold_case(name);
    for (size_t i = 0; i < themes_.size(); i++) {
        if (fold_case(themes_[i].name) == wanted) {
            index_ = i;
            return true;
        }
    }
    return false;
}
