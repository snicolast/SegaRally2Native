// The sound of RAIN: ENHANCED (r3d_rain.h), made here from noise (no samples):
// the hiss of the rain, and thunder, a sharp crack and a roll when it struck
// near, a long dull rumble when far, heard as late as sound takes from there.
// Mixed into the game's output by its thread (AudioOut::set_extra).
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

class StormSound {
public:
    // Any one thread. rain: 0..1 (0 also while the game is paused); volume: 0..1
    void update(float rain, float volume, bool running) {
        rain_ = rain;
        volume_ = volume;
        running_ = running;
    }
    void thunder(float distance, float pan);
    // Audio thread: adds to `frames` frames of `channels` floats at `rate` Hz
    void mix(float* out, size_t frames, int channels, int rate);

private:
    static constexpr int VOICES = 4, CLAPS = 14;
    struct Request {
        std::atomic<bool> set{false};
        float distance = 0, pan = 0;
    } requests_[VOICES];
    struct Voice {
        bool on = false;
        float wait = 0, t = 0, closeness = 0, pan = 0;
        float at[CLAPS] = {}, size[CLAPS] = {}, fall[CLAPS] = {};
        float low[2][2] = {}, crack[2] = {}, rumble = 0;
    } voices_[VOICES];
    float noise();
    void start(Voice& v, float distance, float pan);

    std::atomic<float> rain_{0}, volume_{0};
    std::atomic<bool> running_{false};
    float level_ = 0, open_ = 0;          // eased: the rain, and 0 while paused
    float hiss_[2][3] = {}, gust_ = 0, gust_to_ = 0;
    uint32_t seed_ = 0x1234567u;
};
