#pragma once

// Player numbers start at 1. A solo duel has a second cabinet without a display.
namespace vs {
constexpr int cabinets(int humans) { return humans == 1 ? 2 : humans; }

struct Tile { int left, top, right, bottom; };
constexpr Tile tile(int humans, int player, int w, int h) {
    const int x = w / 2, y = h / 2;
    if (humans == 1) return {0, 0, w, h};
    if (humans == 2) return player == 1 ? Tile{0, 0, w, y} : Tile{0, y, w, h};
    if (humans == 3 && player == 1) return {0, 0, w, y};
    const bool right = humans == 3 ? player == 3 : player % 2 == 0;
    const bool lower = humans == 3 || player > 2;
    return {right ? x : 0, lower ? y : 0, right ? w : x, lower ? h : y};
}

// When short of pads, keyboard / wheel drives P1 and pads start with P2.
constexpr int pad(int humans, int player, int count) {
    const int i = player - (count >= humans ? 1 : 2);
    return player <= humans && i >= 0 && i < count ? i : -1;
}

constexpr const char* file(int humans) {
    return humans >= 3 ? "save/versus_multi.ini" : humans == 1 ? "save/versus_cpu.ini" : "save/versus.ini";
}

template<class Settings> void limit(Settings& s, int humans) {
    if (humans < 3) return;
    s.gi = s.ray_tracing = 0;
    s.reflections = s.ao = false;
    if (s.object_distance > 150) s.object_distance = 150;
    if (s.render_scale > 100) s.render_scale = 100;
    s.aa = 7; // FXAA, without a separate multi-sample or DLSS history per view
    s.aa_saved = true;
}
} // namespace vs
