// save/settings.ini (frontend_settings.cpp) and its bridge to the command-line
// options (settings_bridge.cpp): what is written reads back the same, the
// [arcade] section keeps its own values, older keys still load, and the
// options carry the settings over and back
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

#include "frontend_settings.h"
#include "settings_bridge.h"

static int g_failed = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("FAILED line %d: %s\n", __LINE__, #cond);            \
            g_failed++;                                                 \
        }                                                               \
    } while (0)

static const char* const FILE_NAME = "settings_test.ini";

static void write(const std::string& text) {
    FILE* f = fopen(FILE_NAME, "w");
    if (!f) return;
    fputs(text.c_str(), f);
    fclose(f);
}

// `text` as a file, read into default settings
static FrontendSettings read(const std::string& text, const char* section = "") {
    write(text);
    FrontendSettings s;
    s.load(FILE_NAME, section);
    return s;
}

// Settings with every value away from its default
static FrontendSettings changed() {
    FrontendSettings s;
    s.display_mode = 2, s.fullscreen = true, s.res_w = 2560, s.res_h = 1440, s.render_scale = 150;
    s.vsync = 2, s.max_fps = 144, s.background_fps = false;
    s.volume = 7, s.music = 3, s.speakers = 2, s.rear_boost = 9, s.cubic_samples = false;
    s.aa = 4, s.dlss_model = 2;
    s.haze = false, s.bloom = 3, s.ao = false, s.sun = false, s.shadows = false, s.ray_tracing = 1;
    s.car_probes = false, s.car_shadows = false;
    s.soft = false, s.hdr = false, s.reflections = false, s.gi = 0, s.dust = false, s.object_distance = 150;
    s.sharpen = false, s.hd_hud = false, s.hd_liveries = false;
    s.speed_blur = 3;
    s.rain = false;
    s.heat_shimmer = true;
    s.difficulty = 3, s.game_mode = 1, s.default_view = 1, s.speed_kmh = 0;
    s.aspect = 2, s.hud_43 = true, s.free_play = false, s.experience = 1;
    s.smooth = false, s.sync_monitor = true, s.saturation = 120, s.gamma = 130, s.vibration = 1, s.trigger_rumble = 40;
    s.button_prompts = 2;
    s.stick_dead = 10, s.steer_sens = 70, s.trigger_dead = 5, s.trigger_sens = 130;
    s.splash = false, s.menu_music = false;
    s.telemetry = true, s.telemetry_port = 5555, s.telemetry_format = 1;
    return s;
}

int main() {
    {   // the defaults, written and read back
        FrontendSettings a;
        FrontendSettings b = read(a.text());
        CHECK(b.text() == a.text());
        CHECK(b.aa_saved && b.display_mode_saved);
    }
    {   // every value changed, written and read back
        FrontendSettings a = changed();
        FrontendSettings b = read(a.text());
        CHECK(b.text() == a.text());
        CHECK(b.display_mode == 2 && b.res_w == 2560 && b.res_h == 1440 && b.max_fps == 144 && b.vsync == 2);
        CHECK(b.aa == 4 && b.dlss_model == 2 && b.bloom == 3 && b.ray_tracing == 1 && b.object_distance == 150);
        CHECK(b.speed_blur == 3);
        CHECK(!b.rain && a.text().find("\nrain = original\n") != std::string::npos);
        CHECK(b.heat_shimmer);
        CHECK(b.difficulty == 3 && b.aspect == 2 && b.hud_43 && b.gamma == 130 && b.telemetry_port == 5555);
        CHECK(b.button_prompts == 2 && b.sync_monitor);
        CHECK(b.stick_dead == 10 && b.steer_sens == 70 && b.trigger_dead == 5 && b.trigger_sens == 130);
    }
    {   // STICK AND TRIGGERS: the defaults as before the options (full lock at 63 %, a whole pedal at 75 %),
        // 60 % the stick's edge, 50 % a trigger's end
        FrontendSettings d;
        CHECK(std::fabs(steer_full_at(d.stick_dead, d.steer_sens) - 0.632f) < 0.002f);
        CHECK(std::fabs(trigger_full_at(d.trigger_dead, d.trigger_sens) - 0.75f) < 0.001f);
        CHECK(steer_full_at(4, 60) == 0.98f && trigger_full_at(19, 50) == 1.0f);
        CHECK(steer_full_at(30, 150) > 0.39f && trigger_full_at(40, 150) >= 0.5f);
        // What the game gets (its steering: min(|ADC - 0x80|, 80); its pedals: ADC - 0x30, 0..143)
        // with the defaults, against the formulas before these options, every 0.1 % of the travel
        auto game_steer = [](float s) { return std::min(127.0f * s, 80.0f); };
        auto game_pedal = [](float v) { return std::clamp(255.0f * v - 48.0f, 0.0f, 143.0f); };
        float worst_steer = 0, worst_pedal = 0;
        for (int i = 0; i <= 1000; i++) {
            float x = float(i) / 1000.0f;
            float old_steer = x < 0.04f ? 0.0f : std::min((x - 0.04f) / 0.94f, 1.0f), old_pedal = x < 0.04f ? 0.0f : x;
            worst_steer = std::max(worst_steer, std::fabs(game_steer(pad_steer(x, d.stick_dead, d.steer_sens)) - game_steer(old_steer)));
            worst_pedal = std::max(worst_pedal, std::fabs(game_pedal(pad_pedal(x, d.trigger_dead, d.trigger_sens)) - game_pedal(old_pedal)));
        }
        CHECK(worst_steer < 0.5f && worst_pedal < 1.0f);   // (under one step of the ADC)
        // Other values: nothing in the dead zone, the whole lock / pedal at the full point, rising in between
        for (int dead : {0, 10, 30})
            for (int sens = 60; sens <= 150; sens += 10) {
                float full = steer_full_at(dead, sens);
                CHECK(pad_steer(dead / 100.0f - 0.001f, dead, sens) == 0.0f || dead == 0);
                CHECK(std::fabs(game_steer(pad_steer(full, dead, sens)) - 80.0f) < 0.01f);
                CHECK(pad_steer(1.0f, dead, sens) >= pad_steer(full, dead, sens));
                float prev = 0;
                for (int i = 0; i <= 100; i++) {
                    float v = pad_steer(float(i) / 100.0f, dead, sens);
                    CHECK(v >= prev);
                    prev = v;
                }
            }
        for (int dead : {0, 19, 40})
            for (int sens = 50; sens <= 150; sens += 10) {
                float full = trigger_full_at(dead, sens);
                CHECK(pad_pedal(dead / 100.0f, dead, sens) == 0.0f);
                CHECK(game_pedal(pad_pedal(dead / 100.0f + 0.0001f, dead, sens)) < 1.0f);   // starts where the game's starts
                CHECK(std::fabs(game_pedal(pad_pedal(full, dead, sens)) - 143.0f) < 0.01f);
                CHECK(pad_pedal(1.0f, dead, sens) <= 1.0f);
            }
        CHECK(game_steer(pad_steer(0.98f, 4, 60)) >= 79.99f && game_steer(pad_steer(0.9f, 4, 60)) < 80.0f);   // 60 %: at the edge
        CHECK(game_pedal(pad_pedal(1.0f, 19, 50)) >= 142.99f && game_pedal(pad_pedal(0.9f, 19, 50)) < 143.0f);   // 50 %: at the end
    }
    {   // STICK AND TRIGGERS read from the file: out of range values kept in range, each experience its own
        const char* path = "settings_test_pad.ini";
        if (FILE* f = fopen(path, "w")) {
            fputs("stick_dead_zone = 12\nsteering_sensitivity = 80\ntrigger_dead_zone = 99\ntrigger_sensitivity = 7\n"
                  "[arcade]\nstick_dead_zone = 6\nsteering_sensitivity = 140\n", f);
            fclose(f);
        }
        FrontendSettings pc, arc;
        pc.load(path);
        arc.load(path, "arcade");
        std::remove(path);
        CHECK(pc.stick_dead == 12 && pc.steer_sens == 80 && pc.trigger_dead == 40 && pc.trigger_sens == 50);
        CHECK(arc.stick_dead == 6 && arc.steer_sens == 140 && arc.trigger_dead == 19 && arc.trigger_sens == 100);
    }
    {   // SYNC TO MONITOR: MOTION ORIGINAL while on; MOTION's own choice kept for when it is off
        FrontendSettings a;
        a.smooth = a.sync_monitor = true;
        Options o;
        options_from_settings(o, a);
        CHECK(!o.interp && o.sync_monitor);
        FrontendSettings b = a;
        settings_from_options(b, o);
        CHECK(b.smooth && b.sync_monitor);
        a.sync_monitor = false;
        options_from_settings(o, a);
        CHECK(o.interp && !o.sync_monitor);
    }
    {   // the [arcade] section: its own values; the keys of the whole game only at the top
        FrontendSettings top = changed(), arcade;
        top.experience = 1;
        arcade.arcade_base();
        arcade.telemetry_port = 1234;   // not written in a section
        const std::string text = top.text() + "[arcade]\n" + arcade.text(true) + "experience = pc\ntelemetry = 0\n";
        FrontendSettings t = read(text), a = read(text, "arcade");
        CHECK(t.experience == 1 && t.telemetry && t.telemetry_port == 5555 && t.volume == 7 && t.aspect == 2);
        CHECK(a.experience == 0 && !a.telemetry && a.telemetry_port == 20777);   // (the defaults: not read from the section)
        CHECK(a.aspect == 4 && a.aa == 2 && !a.hd_hud && a.ray_tracing == 0 && a.object_distance == 100);
    }
    {   // ARCADE ORIGINAL's base leaves the screen, the speakers and the controls alone
        FrontendSettings s = changed();
        s.arcade_base();
        CHECK(s.display_mode == 2 && s.res_w == 2560 && s.max_fps == 144 && s.speakers == 2 && s.vibration == 1);
        CHECK(s.button_prompts == 2);
        CHECK(s.volume == 5 && s.music == 5 && s.aa == 2 && s.aspect == 4 && !s.cubic_samples && s.free_play);
    }
    {   // older keys and values
        FrontendSettings s = read("fullscreen = 1\nhd_text = 0\nframe_rate = half\nglobal_illumination = high\naa = dlss\n");
        CHECK(s.display_mode == 1 && !s.display_mode_saved);   // fullscreen = 1 was the borderless one
        CHECK(!s.hd_hud && s.max_fps == 60 && s.gi == 1 && s.aa == 3);
        FrontendSettings w = read("fullscreen = 0\n");
        CHECK(w.display_mode == 0);
    }
    {   // out of range values are clamped
        FrontendSettings s = read("volume = 40\nrender_scale = 10\nobject_distance = 999\nrear_boost = 7\ngamma = 9\n");
        CHECK(s.volume == 10 && s.render_scale == 50 && s.object_distance == 250 && s.rear_boost == 6 && s.gamma == 150);
    }
    {   // the options: settings -> options -> settings keeps them
        FrontendSettings a = changed();
        a.experience = 0;   // PC EDITION: the race set-up goes through
        Options o;
        options_from_settings(o, a);
        CHECK(o.dlaa && o.dlss == 2 && std::fabs(o.bloom - BLOOM_STRENGTH[3]) < 1e-6f && o.haze == 0.0f);
        CHECK(o.difficulty == 3 && o.free_play == -1 && !o.arcade);
        FrontendSettings b;
        settings_from_options(b, o);
        CHECK(b.aa == a.aa && b.bloom == a.bloom && b.haze == a.haze && b.object_distance == a.object_distance);
        CHECK(b.speed_blur == a.speed_blur);
        CHECK(b.heat_shimmer == a.heat_shimmer);
        CHECK(b.difficulty == a.difficulty && b.saturation == a.saturation && b.gamma == a.gamma && b.render_scale == a.render_scale);
        a.experience = 1;   // ARCADE ORIGINAL: the operator's own settings
        options_from_settings(o, a);
        CHECK(o.arcade && o.difficulty == -1 && o.free_play == 0);
    }
    remove(FILE_NAME);
    if (g_failed) {
        printf("%d check(s) failed\n", g_failed);
        return 1;
    }
    printf("settings: all checks passed\n");
    return 0;
}
