#include "versus.h"
// Keyboard, gamepads and steering wheels: the car's controls (moved from app.cpp)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "app_internal.h"
#include "bindings.h"
#include "game_hooks.h"
#include "inputs.h"
#include "link_board.h"
#include "pad_rumble.h"
#include "runtime.h"
#include "wheel.h"

bool g_menu_open = false;   // a menu has the controls
Gamepads g_pads;
int g_pad_rumble = 2;
float g_trigger_share = 1.0f;

static int adc(float v) { return std::clamp(int(std::lround(v)), 0, 255); }

// SELECT CAR picks the car from where the wheel is (the game, 0x00003F30):
// six bands of the steering ADC (up to 0x44 the first car, 0x46-0x59,
// 0x5B-0x6F, 0x91-0xA4, 0xA6-0xB9, from 0xBB the sixth), the centre keeping
// the car there is; with the hidden cars, eight bands (game_hooks.cpp). The
// arrows, turning the wheel over 0.3 s and back, went through the middle
// bands in a frame or two and only ever stopped on the outer cars (issue
// #105); a pad's stick had to be held in a narrow part of its travel for a
// middle car and, let go, sprang back through the bands of the others. There
// each press steps one car: the wheel is put in the next car's band for a
// moment, then straight back to the centre (no sweep back over the others);
// held, it repeats. One for the keyboard, one for the pads
struct CarSelectSteer {
    int last_dir = 0, held = 0x80, held_car = 0;
    double held_until = 0, repeat_at = 0;
    int operator()(int car, int dir, double now) {
        if (dir != 0 && (dir != last_dir || now >= repeat_at)) {
            if (now < held_until) car = held_car;   // pressed again before the game took the last one
            int place = std::clamp(sr2_select_place_of(car) + dir, 0, sr2_select_places() - 1);
            held_car = sr2_select_car_at(place);
            held = sr2_select_band_centre(place);
            held_until = now + 0.1;   // the game reads the ADC at 57.5 Hz: a few frames
            repeat_at = now + (dir != last_dir ? 0.45 : 0.25);
        }
        last_dir = dir;
        return now < held_until ? held : 0x80;
    }
};

// NAME ENTRY turns a wheel of 29 letters (A-Z, '.', the rub out and END)
// with the steering (the game, 0x00037BD4): up to 20 from the centre
// nothing, 21-33 a letter every half or quarter second, beyond that it spins
// freely, faster the further, and once let go it settles on the next letter
// that way. The pedals pick (accelerator) and rub out (brake). The wheel's
// small angles were a narrow part of a stick's travel and the arrows went
// past them in a few frames: the letters spun by. There each press is a short
// push past the free spin, about two thirds of a letter's turn (the game
// settles the rest at 0.01 rad a frame, slow), and it stops on the next
// letter; held, it repeats
struct NameEntrySteer {
    int last_dir = 0, held = 0x80;
    double held_until = 0, repeat_at = 0;
    int operator()(int dir, double now) {
        if (dir != 0 && (dir != last_dir || now >= repeat_at)) {
            held = 0x80 + 55 * dir;   // 0.033 rad a frame for 4 frames (6 at most: 0.198, a letter is 0.217)
            held_until = now + 0.067;
            repeat_at = now + (dir != last_dir ? 0.35 : 0.22);
        }
        last_dir = dir;
        return now < held_until ? held : 0x80;
    }
};

// The car on the keyboard, with the keys OPTIONS > CONTROLS gives it
// (bindings.h; by default the arrows steer, Up / Down are the accelerator and
// the brake, A / Z shift up / down, V is VIEW CHANGE and Space the hand
// brake). The steering turns the wheel over ~0.3 s and it comes back by
// itself. The pads and wheels add theirs after this (poll_gamepads)
template <class Down>
static void poll_car_keys(Inputs& in, Down key_down) {
    auto down = [&](int act) {   // any of the action's keys held
        const int* k = bind_keys(act);
        for (int s = 0; s < BIND_SLOTS; s++)
            if (k[s] > 0 && key_down(k[s])) return true;
        return false;
    };
    static double last = qpc_seconds();
    static float steer = 0;
    static bool up_was = false, down_was = false;
    double now = qpc_seconds();
    float dt = std::clamp(float(now - last), 0.0f, 0.05f);
    last = now;
    int dir = int(down(ACT_STEER_RIGHT)) - int(down(ACT_STEER_LEFT));
    if (int car = g_car_select; car >= 0) {   // SELECT CAR: a car a press
        static CarSelectSteer select;
        in.steer = select(car, dir, now);
        steer = 0;
    } else if (g_name_entry) {   // NAME ENTRY: a letter a press
        static NameEntrySteer name;
        in.steer = name(dir, now);
        steer = 0;
    } else {
        float target = float(dir);
        float rate = dir == 0 || (target > 0) != (steer > 0) ? 6.0f : 3.5f;   // back to the centre faster
        steer += std::clamp(target - steer, -rate * dt, rate * dt);
        in.steer = adc(128.0f + 127.0f * steer);
    }
    in.accel = down(ACT_GAS) ? 0xFF : 0;
    in.brake = down(ACT_BRAKE) ? 0xFF : 0;
    bool up = down(ACT_SHIFT_UP), dn = down(ACT_SHIFT_DOWN);
    if (up && !up_was) in.gear = std::min(int(in.gear) + 1, 4);
    if (dn && !down_was) in.gear = std::max(int(in.gear) - 1, 1);
    up_was = up, down_was = dn;
    in.view = down(ACT_VIEW);
    in.handbrake = down(ACT_HANDBRAKE);
}

// The window has the controls: it is in front or, in a versus on one PC
// (--versus: a copy of the program and a window a player), the other
// player's is. There the keyboard is player 1's and the pads are shared out
// (versus_pad_slot below)
static bool has_focus(HWND hwnd) {
    HWND front = GetForegroundWindow();
    if (front == hwnd) return true;
    if (!g_opt.player || !front) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(front, &pid);
    return g_link.cabinet_process(pid);
}

// The pad that drives that player's car in a versus: its slot, -1 none. The pads in the order of their
// paths (the same in every copy of the program). See vs::pad.
static int versus_pad_slot(int player) {
    int order[Gamepads::MAX], n = 0;
    for (int i = 0; i < Gamepads::MAX; i++)
        if (g_pads.pad(i).connected) order[n++] = i;
    std::stable_sort(order, order + n, [](int a, int b) { return g_pads.pad(a).path < g_pads.pad(b).path; });
    const int place = vs::pad(g_opt.vs_players, player, n);
    return place >= 0 && place < n ? order[place] : -1;
}

static bool no_ffb_rumble() {   // debugging aid: SR2_NO_FFB_RUMBLE, no rumble from the car
    static const bool no = getenv("SR2_NO_FFB_RUMBLE") != nullptr;
    return no;
}

// A versus on one PC: player 1's copy alone drives every pad's motors (it is the one in front, which
// Windows lets drive them, and so no two programs ever send a pad orders: SDL skips an order equal to
// its own last one, so another program's motors could stay on). Each guest leaves its car's
// rumble in the link (poll_gamepads) and the host sends it to the right pad. In the pause: all off
static void versus_rumble() {
    if (g_opt.player != 1) return;
    static bool was_paused = false;
    static double said = 0;
    const bool paused = g_menu_open || g_link.paused();
    float motors[4][4]{};
    for (int p = 2; p <= g_opt.vs_players; ++p) g_link.take_rumble(p - 1, motors[p - 1]);   // (taken in the pause too: nothing old comes after it)
    if (paused) {
        g_pad_motor[0] = g_pad_motor[1] = 0.0f;
        g_trigger_rumble[0] = g_trigger_rumble[1] = 0.0f;
        const double now = qpc_seconds();
        if (!was_paused || now - said > 0.5) {   // (said again now and then)
            said = now;
            for (int i = 0; i < Gamepads::MAX; i++)
                if (g_pads.pad(i).connected) {
                    g_pads.rumble(i, 0.0f, 0.0f, 0);
                    g_pads.rumble_triggers(i, 0.0f, 0.0f, 0);
                }
            if (!was_paused) printf("[versus] the pause: every pad's motors off\n");
        }
    } else if (!no_ffb_rumble()) {
        for (int p = 2; p <= g_opt.vs_players; ++p) {
            const int other = versus_pad_slot(p);
            if (other < 0) continue;
            const float* theirs = motors[p - 1];
            if (theirs[0] > 0.08f || theirs[1] > 0.08f) g_pads.rumble(other, theirs[0], theirs[1], 60);
            if (theirs[2] > 0.05f || theirs[3] > 0.05f) g_pads.rumble_triggers(other, theirs[2], theirs[3], 60);
        }
    }
    was_paused = paused;
}

// Keyboard (only while the window is active): 5 = coin, 1 = start (6 / 2 the
// second pair), F2 = test, F3 = service, and the car's keys
void poll_keyboard(HWND hwnd) {
    Inputs& in = g_inputs;
    // Scripted input (--auto) and the unseen run to SELECT GAME take over the controls
    bool scripted = !g_auto.events.empty() || g_arcade_entry;
    if (!has_focus(hwnd) || scripted) {
        if (!scripted) in.release_car();   // in the background: nothing stays held
        return;
    }
    auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    if (g_opt.player >= 2) {   // a VS guest: no keyboard, the pad adds its own after this
        in.test = in.service = false;
        in.coin[0] = in.coin[1] = in.start[0] = in.start[1] = false;
        poll_car_keys(in, [](int) { return false; });
        return;
    }
    if (g_menu_open) {
        in.test = in.service = false;
        in.coin[0] = in.coin[1] = in.start[0] = in.start[1] = false;
        in.release_car();
        return;
    }
    in.coin[0] = down('5');
    in.start[0] = down('1');
    in.coin[1] = down('6');
    in.start[1] = down('2');
    in.test = down(VK_F2);
    in.service = down(VK_F3);
    poll_car_keys(in, down);
}

// Gamepads (gamepad.h) and steering wheels (wheel.h), after the keyboard:
// what they press is added to it, the stronger steering of the two. The first
// pad connected drives; on any pad BACK is the coin, and START starts the
// game after a coin (within 30 s, once per coin) and otherwise asks for the
// pause menu; the wheel's coin and start buttons do the same. Returns true
// when a pad or the wheel asks for it
bool poll_gamepads(HWND hwnd) {
    bool focused = has_focus(hwnd);
    g_pads.poll(g_pad_rumble, focused, g_menu_open);
    versus_rumble();
    if (!focused || g_menu_open || !g_auto.events.empty()) return false;
    Inputs& in = g_inputs;
    auto keyboard_steer = [&] { return (float(in.steer) - 128.0f) / 127.0f; };
    bool pause = false;
    static double coin_at = -1;   // START after a coin (any pad or the wheel) starts the game, else pauses
    auto coin = [&] {
        press_coin();
        coin_at = qpc_seconds();
    };
    // ARCADE ORIGINAL: START is the cabinet's while the game waits for it (the
    // attract, the credit screen), with a coin put in first when it takes coins
    // (START a moment after it, as a player would); in a game it pauses
    static double start_due = -1;
    if (start_due >= 0 && qpc_seconds() >= start_due) {
        press_start();
        start_due = -1;
    }
    auto start = [&] {
        if (g_opt.player) {
            // A versus: in the attract START is the entry for both players (a coin first, and the
            // other copy of the program told to do the same). In a game it is the pause where
            // player 1's copy has the menus (asked of it from player 2's); else the cabinet's START
            if (g_in_attract) {
                g_link.request_entry();
                if (g_opt.free_play != 1) press_coin();
                start_due = qpc_seconds() + 0.5;
            } else if (g_opt.menu) pause = true;
            else if (g_link.host_menu()) {
                if (!g_link.paused()) g_link.request_pause();
            } else press_start();
            return;
        }
        if (g_opt.arcade) {
            if (!g_wants_start) pause = true;
            else if (g_opt.free_play != 1 && g_in_attract) {
                press_coin();
                start_due = qpc_seconds() + 0.5;
            } else press_start();
            return;
        }
        if (coin_at >= 0 && qpc_seconds() - coin_at < 30) {
            press_start();
            coin_at = -1;
        } else {
            pause = true;
        }
    };
    if (g_opt.player && g_link.take_entry_request() && g_in_attract) {   // the other player's START in the attract
        if (g_opt.free_play != 1) press_coin();
        start_due = qpc_seconds() + 0.5;
    }
    if (const WheelState& w = wheel_state(); w.connected && g_opt.player < 2) {   // (a versus: the wheel is player 1's)
        if (std::fabs(w.steer) >= std::fabs(keyboard_steer())) in.steer = adc(128.0f + 127.0f * w.steer);
        in.accel = std::max(int(in.accel), adc(255.0f * w.gas));
        in.brake = std::max(int(in.brake), adc(255.0f * w.brake));
        if (w.gear >= 0) in.gear = w.gear;   // H shifter: where the stick is (0 = neutral)
        if (w.shift_up) in.gear = std::min(std::max(int(in.gear), 1) + 1, 4);
        if (w.shift_down) in.gear = std::max(int(in.gear) - 1, 1);
        if (w.view) in.view = true;
        if (w.handbrake) in.handbrake = true;
        if (w.coin) coin();
        if (w.start) start();
    }
    bool driver = true;   // the first connected pad is the driver's
    int versus_slot = -1;   // a versus: this player's pad, the only one this copy of the program listens to
    if (g_opt.player) {
        versus_slot = versus_pad_slot(g_opt.player);
        static int said = -2;
        if (versus_slot != said) {
            said = versus_slot;
            if (versus_slot >= 0) printf("[versus] player %d drives with pad %d (%s)\n", g_opt.player, versus_slot + 1, g_pads.pad(versus_slot).name.c_str());
            else if (g_opt.player == 1) printf("[versus] player 1 drives with the keyboard (no pad for it)\n");
            else printf("[versus] player %d has no pad: connect one\n", g_opt.player);
        }
    }
    for (int i = 0; i < Gamepads::MAX; i++) {
        const PadState& pad = g_pads.pad(i);
        if (!pad.connected) continue;
        if (g_opt.player && i != versus_slot) continue;
        if (driver) {
            if (int car = g_car_select; car >= 0) {   // SELECT CAR: a car a press (d-pad or stick)
                static CarSelectSteer select;
                if (int held = select(car, pad.select_dir, qpc_seconds()); held != 0x80) in.steer = held;
            } else if (g_name_entry) {   // NAME ENTRY: a letter a press (d-pad or stick)
                static NameEntrySteer name;
                if (int held = name(pad.select_dir, qpc_seconds()); held != 0x80) in.steer = held;
            } else if (std::fabs(pad.steer) > std::fabs(keyboard_steer())) {
                in.steer = adc(128.0f + 127.0f * pad.steer);
            }
            in.accel = std::max(int(in.accel), adc(255.0f * pad.gas));
            in.brake = std::max(int(in.brake), adc(255.0f * pad.brake));
            if (pad.shift_up) in.gear = std::min(int(in.gear) + 1, 4);
            if (pad.shift_down) in.gear = std::max(int(in.gear) - 1, 1);
            if (pad.view) in.view = true;
            if (pad.handbrake) in.handbrake = true;
            if (!no_ffb_rumble() && !(g_opt.player && g_link.paused())) {   // the rumble from the player's car (pad_rumble.cpp)
                float lo = g_pad_motor[0].exchange(0.0f), hi = g_pad_motor[1].exchange(0.0f);
                // and the triggers' own
                float tl = g_trigger_rumble[0].exchange(0.0f), tr = g_trigger_rumble[1].exchange(0.0f);
                tl *= g_trigger_share, tr *= g_trigger_share;
                if (g_opt.player > 1) {   // a VS guest: player 1's copy sends it (versus_rumble)
                    const float v[4] = {lo, hi, tl, tr};
                    g_link.add_rumble(v);
                } else {
                    if (lo > 0.08f || hi > 0.08f) g_pads.rumble(i, lo, hi, 60);
                    if (tl > 0.05f || tr > 0.05f) g_pads.rumble_triggers(i, tl, tr, 60);
                }
            }
            driver = false;
        }
        if (pad.back) coin();
        if (pad.start) start();
    }
    return pause;
}
