// PHOTO MODE (photo_mode.h)
#include "photo_mode.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <utility>

#include "bindings.h"
#include "game_ram.h"
#include "ppc_rt.h"
#include "runtime.h"
#include "../video/image_io.h"
#include "../video/r3d_renderer.h"
#include "../video/vk_presenter.h"

namespace photo_mode {
namespace {

bool is_on = false, hide_texts = true, take = false, ui_hidden = false, redraw = false;
double msg_until = 0;
wchar_t msg_saved[160] = L"";
// The free camera: where it is (the game camera's axes), where it looks (radians)
float cam_x = 0, cam_y = 0, cam_z = 0, cam_yaw = 0, cam_pitch = 0;
bool cam_moved = false;

void reset_camera() {
    cam_x = cam_y = cam_z = cam_yaw = cam_pitch = 0;
    cam_moved = false;
}

void leave() {
    reset_camera();
    is_on = false;
    redraw = true;
    g_menu_open = g_hold = false;
}

void toggle_texts() {
    hide_texts = !hide_texts;
    redraw = true;
}

void turn_by(float yaw, float pitch) {
    cam_yaw += yaw;
    cam_pitch = std::clamp(cam_pitch + pitch, -1.5f, 1.5f);
    cam_moved = true;
}

void move_by(float forward, float right, float up, float step) {
    const float fx = std::sin(cam_yaw) * std::cos(cam_pitch), fy = std::sin(cam_pitch),
                fz = -std::cos(cam_yaw) * std::cos(cam_pitch);
    cam_x += (fx * forward + std::cos(cam_yaw) * right) * step;
    cam_y += (fy * forward + up) * step;
    cam_z += (fz * forward + std::sin(cam_yaw) * right) * step;
    cam_moved = true;
}

// The BMP the presenter wrote (32 bit, BGRA) as a PNG; false while the file is not whole yet
bool bmp_to_png(const std::string& bmp, const std::string& png) {
    FILE* f = fopen(bmp.c_str(), "rb");
    if (!f) return false;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    bool ok = fread(&fh, sizeof fh, 1, f) == 1 && fread(&ih, sizeof ih, 1, f) == 1 && fh.bfType == 0x4D42 && ih.biBitCount == 32;
    const int w = ok ? int(ih.biWidth) : 0, h = ok ? std::abs(int(ih.biHeight)) : 0;
    std::vector<uint8_t> px;
    ok = ok && w > 0 && h > 0;
    if (ok) {
        px.resize(size_t(w) * h * 4);
        ok = fread(px.data(), 1, px.size(), f) == px.size();
    }
    fclose(f);
    if (!ok) return false;
    for (size_t i = 0; i < px.size(); i += 4) {
        std::swap(px[i], px[i + 2]);
        px[i + 3] = 255;
    }
    return png_save(png, w, h, px.data());
}

// The photo: the notice goes first, then the picture is taken and written as a PNG
void save_photo(VkPresenter& presenter) {
    static int step = 0, wait = 0;
    static double take_at = 0;
    static std::string base;
    const double now = qpc_seconds();
    if (take) {
        take = false;
        if (step == 0) {
            CreateDirectoryA("photos", nullptr);
            const time_t t = time(nullptr);
            tm lt{};
            localtime_s(&lt, &t);
            char name[64];
            strftime(name, sizeof name, "photos/photo_%Y%m%d_%H%M%S", &lt);
            base = name;
            ui_hidden = true;
            take_at = now + 0.9;
            step = 1;
        }
    }
    if (step == 1 && now >= take_at) {
        presenter.capture_next(base + ".bmp");
        step = 2;
        wait = 3;
    } else if (step == 2 && --wait <= 0) {
        const bool done = bmp_to_png(base + ".bmp", base + ".png");
        if (done) {
            DeleteFileA((base + ".bmp").c_str());
            swprintf(msg_saved, 160, L"%hs.png", base.c_str());
            msg_until = now + 3.0;
            printf("[photo] %s.png\n", base.c_str());
        }
        if (done || wait <= -200) ui_hidden = false, step = 0;   // (else: not written yet)
    }
}

}  // namespace

bool allowed() {
    return !g_opt.arcade && !g_opt.player && !g_in_attract && !g_boot_skip && rd32(game_ram::SEQUENCE) == 1 &&
           rd32(game_ram::PHASE) == 1 && rd32(game_ram::SELECT_STEP) == 17;
}

bool on() { return is_on; }
bool hides_texts() { return is_on && hide_texts; }
bool take_redraw() { return std::exchange(redraw, false); }

void enter() {
    if (!allowed()) return;
    reset_camera();
    is_on = hide_texts = redraw = true;
    g_menu_open = g_hold = true;
}

bool window_message(UINT msg, WPARAM wp, LPARAM lp, bool menu_active) {
    const bool repeat = (lp & 0x40000000) != 0;
    if (!is_on) {
        if (menu_active || msg != WM_KEYDOWN || wp != VK_F8 || repeat || !allowed()) return false;
        enter();
        return true;
    }
    if (msg == WM_KEYDOWN && !repeat) {
        if (wp == 'R') reset_camera();   // back to the game's own view
        else if (wp == VK_ESCAPE || wp == VK_F8) leave();
        else if (wp == VK_RETURN || wp == VK_SPACE) take = true;
        else if (wp == 'H') toggle_texts();
    }
    return msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MOUSEWHEEL;
}

// WASD along the view, Q/E down and up, Shift fast, Ctrl slow, the mouse (left button held) or the arrows turn
// it, R puts it back
void update(VkPresenter& presenter, R3DRenderer& renderer, bool menu_active) {
    static double cam_t = 0;
    static POINT last_mouse{};
    static bool mouse_was_down = false, was_on = false;
    const double now = qpc_seconds();
    const float dt = float(std::min(now - cam_t, 0.1));
    cam_t = now;
    // The pad: in the game the right stick's click starts it (if OPTIONS > CONTROLS has nothing on that button); in it
    // the left stick moves, the right one looks, LT / RT down and up, RB fast, LB slow, A photo, X texts, Y reset, B exit
    float pad_f = 0, pad_r = 0, pad_u = 0, pad_yaw = 0, pad_pitch = 0, pad_speed = 1;
    for (int i = 0; i < Gamepads::MAX; i++) {
        const PadState& p = g_pads.pad(i);
        if (!p.connected) continue;
        if (!is_on) {
            bool r3_taken = false;   // (CONTROLS gave the button to the car: it stays the car's)
            for (int act = 0; act < ACT_COUNT && !r3_taken; act++)
                for (int k = 0; k < BIND_SLOTS; k++) r3_taken |= bind_pad(act)[k] == 8;   // (SDL's RIGHT_STICK)
            if (p.photo_toggle && !r3_taken && !g_menu_open && !menu_active) enter();
            continue;
        }
        if (!was_on) continue;   // (the A that chose PHOTO MODE in the pause takes no picture)
        pad_f -= p.ly, pad_r += p.lx, pad_u += p.rt - p.lt, pad_yaw += p.rx, pad_pitch -= p.ry;
        if (p.rb) pad_speed = 4.0f;
        if (p.lb) pad_speed = 0.25f;
        if (p.photo_take) take = true;
        if (p.photo_hud) toggle_texts();
        if (p.photo_reset) reset_camera();
        if (p.photo_exit) leave();
    }
    was_on = is_on;
    if (is_on && !take) {
        if (pad_f || pad_r || pad_u) move_by(pad_f, pad_r, pad_u, 6.0f * pad_speed * dt);
        if (pad_yaw || pad_pitch) turn_by(pad_yaw * 1.8f * dt, pad_pitch * 1.3f * dt);
    }
    if (is_on && !take && GetForegroundWindow() == presenter.hwnd()) {
        auto down = [](int k) { return (GetAsyncKeyState(k) & 0x8000) != 0; };
        auto axis = [&](int plus, int minus) { return (down(plus) ? 1.0f : 0.0f) - (down(minus) ? 1.0f : 0.0f); };
        const float mf = axis('W', 'S'), mr = axis('D', 'A'), mu = axis('E', 'Q');
        if (mf || mr || mu) move_by(mf, mr, mu, (down(VK_SHIFT) ? 30.0f : down(VK_CONTROL) ? 1.0f : 6.0f) * dt);
        const float rate = (down(VK_SHIFT) ? 2.0f : 1.0f) * dt;
        float dyaw = axis(VK_RIGHT, VK_LEFT) * rate, dpitch = axis(VK_UP, VK_DOWN) * rate;
        POINT m{};
        GetCursorPos(&m);
        const bool md = down(VK_LBUTTON);
        if (md && mouse_was_down) {
            dyaw += float(m.x - last_mouse.x) * 0.004f;
            dpitch -= float(m.y - last_mouse.y) * 0.004f;
        }
        mouse_was_down = md;
        last_mouse = m;
        if (dyaw || dpitch) turn_by(dyaw, dpitch);
    }
    renderer.set_free_camera(is_on, cam_moved, hide_texts, cam_x, cam_y, cam_z, cam_yaw, cam_pitch);
    save_photo(presenter);
}

bool notice(bool pad_prompts, const wchar_t*& title, const wchar_t*& text, bool& visible) {
    const bool saved = qpc_seconds() < msg_until;
    if (!is_on && !saved) return false;
    title = saved ? L"PHOTO SAVED" : L"PHOTO MODE";
    text = saved         ? msg_saved
           : pad_prompts ? L"A photo   STICKS move and look   LT RT down up   RB fast   LB slow   X texts   Y reset   B exit"
                         : L"ENTER / SPACE photo   WASD QE move   MOUSE look   H texts   R reset   ESC exit";
    visible = !ui_hidden;
    return true;
}

}  // namespace photo_mode
