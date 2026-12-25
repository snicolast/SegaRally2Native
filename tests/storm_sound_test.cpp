// StormSound: the rain is a quiet hiss, the thunder comes as late as its
// distance says, near ones louder than far ones, and all of it goes silent.
// With a file name: writes what it made there (16-bit stereo WAV) to listen to.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "../src/audio/storm_sound.h"

static int failures = 0;
#define CHECK(x) \
    if (!(x)) printf("FAILED line %d: %s\n", __LINE__, #x), failures++

constexpr int RATE = 48000;
static std::vector<float> g_all;

static void run(StormSound& s, float seconds) {
    for (int n = int(seconds * RATE); n > 0; n -= 480) {
        float block[960] = {};
        s.mix(block, 480, 2, RATE);
        g_all.insert(g_all.end(), block, block + 960);
    }
}
static float rms(float from, float to) {
    double sum = 0;
    size_t a = size_t(from * RATE) * 2, b = std::min(size_t(to * RATE) * 2, g_all.size());
    for (size_t i = a; i < b; i++) sum += double(g_all[i]) * g_all[i];
    return float(std::sqrt(sum / double(std::max<size_t>(b - a, 1))));
}

int main(int argc, char** argv) {
    StormSound s;
    s.update(0, 1, true);
    run(s, 1);
    CHECK(rms(0, 1) == 0.0f);   // no storm: nothing added
    s.update(1, 1, true);
    run(s, 4);                  // 1..5: rain
    float rain = rms(4, 5);
    CHECK(rain > 0.003f && rain < 0.08f);
    s.thunder(686, 0.5f);       // two seconds away
    run(s, 12);                 // 5..17
    CHECK(rms(5.2f, 6.9f) < rain * 1.6f);
    float near_ = rms(7.0f, 8.5f);
    CHECK(near_ > rain * 3);
    s.thunder(2744, 0);         // eight seconds
    run(s, 18);                 // 17..35
    float far_ = rms(25, 27);
    CHECK(far_ > rain * 1.2f && far_ < near_);
    s.update(0, 1, true);
    run(s, 20);
    CHECK(rms(54, 55) < 0.0005f);
    for (float v : g_all)
        if (!(std::fabs(v) <= 1.0f)) {
            CHECK(!"out of range");
            break;
        }
    printf("rain %.4f, near thunder %.4f, far thunder %.4f\n", rain, near_, far_);
    if (argc > 1)
        if (FILE* f = fopen(argv[1], "wb")) {
            uint32_t bytes = uint32_t(g_all.size() * 2), head[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746D66, 16, 2u << 16 | 1u,
                                                                     RATE, RATE * 4, 16u << 16 | 4u, 0x61746164, bytes};
            fwrite(head, 4, 11, f);
            for (float v : g_all) {
                int16_t i = int16_t(v * 32767);
                fwrite(&i, 2, 1, f);
            }
            fclose(f);
        }
    return failures != 0;
}
