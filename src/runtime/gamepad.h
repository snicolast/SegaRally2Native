// Gamepads through SDL3's gamepad subsystem (no SDL window): Xbox,
// DualSense / DualShock 4, Switch Pro, Joy-Con and the rest SDL knows.
// The window thread polls them. In the game a pad drives the car and
// vibrates with the wheel's force feedback; in the menus it sends PadKeys.
// app_input.cpp decides which pad drives.
//
// Buttons (positions, so the same on every pad), the car's by default
// (OPTIONS > CONTROLS changes them, bindings.h):
//   steering  left stick, d-pad      accelerator / brake  RT / LT, or A / B
//   shifter   RB up, LB down         VIEW CHANGE  Y       hand brake  X
//   BACK      coin (Share, View, -)  START  start after a coin, else pause (these two always)
//   menus     d-pad or left stick, A to accept and B to go back (on Nintendo
//             pads the A and B they print), LB / RB change the settings tab
#pragma once
#include <cstdint>
#include <string>
#include <vector>

struct SDL_Gamepad;

// Seconds spent in the calls that drive the motors (a pad's vibration, the
// wheel's force), added up until the window loop takes them: those calls wait
// for the device on the thread that shows the picture (out/slow.log)
extern double g_vibration_seconds;

// What the pads send to the menus (any pad)
enum class PadKey { Up, Down, Left, Right, Accept, Back, TabPrev, TabNext, Page, Start };   // Page: Y (G, a game's GitHub page)

struct PadState {
    bool connected = false;
    std::string name;
    std::string path;   // where the system has it (the same in every program: a versus shares the pads out by it)
    bool start = false, back = false;   // pressed since the last poll
    // The car: left stick x or the d-pad steers (-1..1), RT / LT are the accelerator and
    // the brake (0..1, A and B too), RB / LB shift up and down (pressed
    // since the last poll), Y is VIEW CHANGE and X the hand brake
    float steer = 0, gas = 0, brake = 0;
    // Left / right on the d-pad or the stick (-1, 0, 1): SELECT CAR steps a
    // car a press with it, NAME ENTRY a letter (app_input.cpp), instead of
    // the stick's angle
    int select_dir = 0;
    // The left stick's x (-1..1) and the further pressed trigger (0..1) as they
    // are, menus or not: OPTIONS > CONTROLS > STICK AND TRIGGERS' rows show them
    float raw_stick = 0, raw_trigger = 0;
    bool shift_up = false, shift_down = false, view = false, handbrake = false;
    // PHOTO MODE's (app.cpp), read menus or not: the sticks (dead zone taken out; y down) and triggers, the shoulders held,
    // and what was pressed since the last poll (A / B as the menus take them, X, Y, START, the right stick's click)
    float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
    bool lb = false, rb = false;
    bool photo_take = false, photo_exit = false, photo_reset = false, photo_hud = false, photo_toggle = false;
};

class Gamepads {
public:
    static constexpr int MAX = 4;

    bool init();   // false: no gamepads this run (the game works without them)
    void shutdown();
    // Trigger rumble asks SDL to open Xbox pads through raw input (with
    // Windows.Gaming.Input, which drives the trigger motors) instead of
    // XInput, which cannot: init() reads it (--no-trigger-rumble: off)
    bool trigger_rumble = true;
    // OPTIONS > CONTROLS > STICK AND TRIGGERS (frontend_settings.h): the steering
    // stick's dead zone and sensitivity, the pedal triggers' (%; app.cpp sets them)
    int stick_dead = 4, steer_sens = 100, trigger_dead = 19, trigger_sens = 100;
    // Reads the pads. `rumble`: vibration strength, 0 off .. 3 high;
    // `focused`: the window is in front (otherwise the pads are idle);
    // `menu`: a menu has the controls, so the d-pad, the left stick and the
    // buttons become PadKeys
    void poll(int rumble, bool focused, bool menu);
    const PadState& pad(int i) const { return state_[i]; }
    bool changed() { bool c = changed_; changed_ = false; return c; }   // a pad came or went
    std::vector<PadKey> take_keys();
    // The last pad a button or the stick was used on in the menus (the first
    // one plugged in until then) prints PlayStation's symbols (cross, circle...):
    // a DualShock or a DualSense as SDL sees it. Through Steam Input or
    // DS4Windows it is an Xbox pad to the game: false (OPTIONS > CONTROLS >
    // BUTTON PROMPTS PLAYSTATION then)
    bool menu_pad_playstation() const;
    // Vibration, 0..1 per motor, scaled by the settings' strength
    void rumble(int i, float low, float high, int ms);
    // The motors in the triggers (Xbox One / Series pads), 0..1 each, scaled
    // the same; nothing on pads without them
    void rumble_triggers(int i, float left, float right, int ms);

private:
    struct Slot {
        SDL_Gamepad* pad = nullptr;
        uint32_t id = 0;
        bool nintendo = false;   // A on the right: accept and back swap
        bool playstation = false;   // cross, circle, square, triangle on its buttons
        bool trigger_motors = false;   // SDL can drive motors in its triggers
        bool buttons[32] = {}, left_trigger = false, right_trigger = false;
        bool menu_held[32] = {};
        bool act_was[16] = {};     // the car's actions held at the last poll (bindings.h's BindAct): shifting on a press   // held when the menu closed: nothing in the game until let go (gamepad.cpp)
        // Menu direction held, for the key repeat
        int dir = -1;
        double next_repeat = 0;
        int stick_dir = 0;   // the stick's left / right for SELECT CAR (gamepad.cpp)
        float button_steer = 0;   // the steering from its buttons (the d-pad), turned over time
        double steer_at = 0;      // ... last worked out (seconds)
    };
    void open(uint32_t id);
    void close(uint32_t id);
    int slot_of(uint32_t id) const;

    bool ok_ = false, changed_ = false;
    Slot slot_[MAX];
    PadState state_[MAX];
    std::vector<PadKey> keys_;
    int rumble_ = 2;
    int menu_pad_ = -1;   // menu_pad_playstation()'s pad (a slot, -1: none yet)
};
