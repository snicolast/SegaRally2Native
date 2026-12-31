#include "storm_sound.h"

#include <algorithm>
#include <cmath>

#include "audio_stream.h"

float StormSound::noise() {
    seed_ ^= seed_ << 13;
    seed_ ^= seed_ >> 17;
    seed_ ^= seed_ << 5;
    return float(int32_t(seed_)) * (1.0f / 2147483648.0f);
}

void StormSound::thunder(float distance, float pan) {
    for (Request& r : requests_)
        if (!r.set.load(std::memory_order_acquire)) {
            r.distance = distance, r.pan = pan;
            r.set.store(true, std::memory_order_release);
            return;
        }
}

void StormSound::start(Voice& v, float distance, float pan) {
    v = Voice{};
    v.on = true;
    v.wait = distance / 343.0f;   // the speed of sound
    v.closeness = std::clamp(1.0f - (distance - 350.0f) / 2300.0f, 0.0f, 1.0f);
    v.pan = std::clamp(pan, -1.0f, 1.0f) * 0.6f;
    // The roll: the sound of each stretch of the channel reaches us in its turn
    float at = 0;
    for (int i = 0; i < CLAPS; i++) {
        float a = 0.5f + 0.5f * noise(), b = 0.5f + 0.5f * noise(), c = 0.5f + 0.5f * noise();
        v.at[i] = at;
        v.size[i] = (i ? 0.25f + 0.75f * a : 1.0f) * std::exp(-at * (0.45f + 0.25f * v.closeness));
        v.fall[i] = 0.18f + 0.7f * b;
        at += 0.06f + (0.25f + 0.5f * (1 - v.closeness)) * c;
    }
}

void StormSound::mix(float* out, size_t frames, int channels, int rate) {
    for (Request& r : requests_) {
        if (!r.set.load(std::memory_order_acquire)) continue;
        for (Voice& v : voices_)
            if (!v.on) {
                start(v, r.distance, r.pan);
                break;
            }
        r.set.store(false, std::memory_order_release);
    }
    const float volume = volume_, rain = rain_;
    const bool running = running_;
    bool any = level_ > 1e-4f || rain > 0;
    for (const Voice& v : voices_) any |= v.on;
    if (!any || rate <= 0 || channels < 2) return;

    const float dt = 1.0f / float(rate);
    auto pole = [&](float hz) { return 1.0f - std::exp(-6.2831853f * hz * dt); };
    const float slow = pole(0.5f), quick = pole(5.0f), k_low = pole(700), k_high = pole(6500), k_gust = pole(0.25f);
    float k_roll[VOICES], k_crack = pole(1600);
    for (int i = 0; i < VOICES; i++) {
        // Air takes the high notes away: from a sharp crack down to a rumble, dull from the first when far
        const Voice& v = voices_[i];
        k_roll[i] = pole(95.0f + (180.0f + 900.0f * std::exp(-v.t * 1.6f)) * v.closeness + 60.0f * std::exp(-v.t));
    }
    for (size_t f = 0; f < frames; f++) {
        level_ += (rain - level_) * slow;
        open_ += ((running ? 1.0f : 0.0f) - open_) * quick;
        float mix[2] = {0, 0};
        // The rain: noise between two filters, the wind swelling it a little
        if ((seed_ & 0x7FFF) == 0) gust_to_ = noise();
        gust_ += (gust_to_ - gust_) * k_gust;
        const float hiss = 0.085f * level_ * (1.0f + 0.35f * gust_);
        for (int c = 0; c < 2; c++) {
            float n = noise();
            float* h = hiss_[c];
            h[0] += (n - h[0]) * k_high;
            h[1] += (h[0] - h[1]) * k_low;
            mix[c] += (h[0] - 0.8f * h[1]) * hiss;
        }
        for (int i = 0; i < VOICES; i++) {
            Voice& v = voices_[i];
            if (!v.on || !running) continue;   // (paused with the game)
            if (v.wait > 0) {
                v.wait -= dt;
                continue;
            }
            float env = 0;
            for (int k = 0; k < CLAPS; k++) {
                float t = v.t - v.at[k];
                if (t <= 0) break;
                float rise = 0.008f + 0.09f * (1 - v.closeness);
                env += v.size[k] * std::min(t / rise, 1.0f) * std::exp(-t / v.fall[k]);
            }
            float bang = v.closeness * v.closeness * std::exp(-v.t * 9.0f) * std::min(v.t / 0.002f, 1.0f);
            float common = noise();
            for (int c = 0; c < 2; c++) {
                float n = 0.75f * common + 0.45f * noise();
                v.low[c][0] += (n - v.low[c][0]) * k_roll[i];
                v.low[c][1] += (v.low[c][0] - v.low[c][1]) * k_roll[i];
                v.crack[c] += (n - v.crack[c]) * k_crack;
                float s = v.low[c][1] * env * (3.4f - 1.9f * v.closeness) + (n - v.crack[c]) * bang * 0.45f;
                s = std::tanh(s * 1.6f) * (0.42f + 0.38f * v.closeness);
                mix[c] += s * (1.0f + (c ? v.pan : -v.pan));
            }
            v.t += dt;
            if (v.t > 9.0f) v.on = false;
        }
        float* o = out + f * size_t(channels);
        for (int c = 0; c < channels; c++) o[c] = soft_limit(o[c] + mix[c & 1] * volume * open_ * (c < 2 ? 1.0f : 0.7f));
    }
}
