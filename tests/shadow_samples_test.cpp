#include "shadow_samples.h"
#include <cstdio>

int main() {
    ShadowSamples s;
    auto frames = [&](int count, double ms, int expected) {
        for (int i = 0; i < count; ++i) s.update(ms, 10.0);
        if (s.rays == expected) return true;
        std::printf("Expected %d sun rays, got %d\n", expected, s.rays);
        return false;
    };
    // Short spikes and a stable frame within budget should not change quality.
    if (!frames(2, 11, 24) || !frames(1, 8, 24) || !frames(2, 11, 24)) return 1;
    if (!frames(1, 11, 16) || !frames(3, 11, 12) || !frames(60, 13, 12)) return 1;
    // A brief recovery or a timing outlier cannot raise the sample count.
    if (!frames(29, 6, 12) || !frames(1, 8, 12) || !frames(40, 0, 12)) return 1;
    if (!frames(30, 6, 16) || !frames(30, 6, 24) || !frames(5, 300, 24)) return 1;
    if (!frames(6, 10, 12)) return 1;
    s.update(10, 0);
    return s.rays == 24 && s.pressure == 0 ? 0 : 1;
}
