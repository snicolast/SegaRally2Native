// The drops on the glass (RAIN: ENHANCED, the driver's view): they run down at
// a stand and to the sides, a little up, at speed, never too many, dry when it stops, and cost little
#include <chrono>
#include <cstdio>
#include <vector>

#include "../src/video/rain_lens.h"

static int failures = 0;
#define CHECK(x) do { if (!(x)) printf("FAILED line %d: %s\n", __LINE__, #x), failures++; } while (0)

int main() {
    std::vector<uint8_t> picture(size_t(RainLens::W) * RainLens::H * 4);
    for (float speed : {0.0f, 20.0f, 28.0f, 36.0f, 47.0f, 55.0f}) {
        RainLens lens;
        size_t most = 0;
        int pairs = 0, apart = 0;
        float drift = 0, ran = 0, still = 0;
        double ms = 0, worst = 0;
        for (int i = 0; i < 57 * 60; i++) {   // a minute of the hardest rain, 21:9
            auto t = std::chrono::steady_clock::now();
            lens.update(1.0f / 57.5f, 21.0f / 9.0f, 1.0f, speed);
            if (i % 20 == 0) {
                lens.neighbours(pairs, apart);
                t = std::chrono::steady_clock::now();
                lens.draw(picture.data());
                double d = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
                ms += d, worst = d > worst ? d : worst;
            }
            float down;
            ran += float(lens.running(down));
            drift += down;
            still += float(lens.big_still());
            most = lens.count() > most ? lens.count() : most;
        }
        size_t wet = 0;
        for (size_t k = 2; k < picture.size(); k += 4) wet += picture[k] > 80;
        double share = double(wet) / (RainLens::W * RainLens::H);
        printf("%.0f m/s: up to %zu drops, %.1f running (%+.3f down each), %.2f big ones still, covering %.1f%%, %.2f ms an image (worst %.2f)\n", speed, most,
               ran / (57 * 60), drift / ran, still / (57 * 60), share * 100, ms / 171, worst);
        CHECK(most > 60 && most <= 900);
        printf("    close pairs going different ways: %.1f%% of %d\n", 100.0 * apart / (pairs ? pairs : 1), pairs);
        CHECK(apart * 20 < pairs);   // neighbours go together
        CHECK(ran > 57 * 60);
        CHECK(share > 0.004 && share < 0.12);   // seen, and the road still too
        if (speed == 0.0f) CHECK(drift > 0);
        if (speed > 27.0f) CHECK(still / (57 * 60) < 1.0f);   // no speed at which the big ones hang there
        if (speed > 50.0f) CHECK(drift < 0);
        for (int i = 0; i < 57 * 60 && !lens.empty(); i++) lens.update(1.0f / 57.5f, 21.0f / 9.0f, 0.0f, 0.0f);
        CHECK(lens.count() < 40);
    }
    return failures != 0;
}
