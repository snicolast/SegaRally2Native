// ENHANCED force feedback (ffb_model.cpp): the model driven by made-up cars, checking which way
// the wheel is pushed. + pushes the wheel right; in the game's axes the car's forward is
// (sin h, cos h) in (x, z) and steering right turns h up.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "ffb_model.h"
#include "ppc_rt.h"

static int g_failed = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("FAILED line %d: %s\n", __LINE__, #cond);            \
            g_failed++;                                                 \
        }                                                               \
    } while (0)

// (ffb_model_frame reads the game's RAM: not used here)
static std::vector<uint8_t> g_memory(RAM_SIZE);
uint8_t* g_ram = g_memory.data();
uint8_t rt_rd8_slow(uint32_t) { return 0; }
uint16_t rt_rd16_slow(uint32_t) { return 0; }
uint32_t rt_rd32_slow(uint32_t) { return 0; }
void rt_wr8_slow(uint32_t, uint8_t) {}
void rt_wr16_slow(uint32_t, uint16_t) {}
void rt_wr32_slow(uint32_t, uint32_t) {}

// A car going at `speed` with the body slip `beta` (its path minus its heading) and turning at
// `yaw` rad/s, for `frames` frames; the mean force of the last half
struct Drive {
    FfbModel m;
    FfbTuning t;
    FfbCar c;
    float heading = 0.3f;
    float mean = 0;
    void run(float speed, float beta, float yaw, float steer, int frames) {
        double sum = 0;
        for (int i = 0; i < frames; i++) {
            heading += yaw / 60.0f;
            c.heading = heading;
            c.vx = speed * std::sin(heading + beta);
            c.vz = speed * std::cos(heading + beta);
            c.steer = steer;
            for (float& w : c.wheel) w = speed;
            FfbOut o = m.step(c, t);
            if (i >= frames / 2) sum += o.force;
        }
        mean = float(sum / (frames - frames / 2));
    }
};

int main() {
    {   // A right-hander with grip: the wheel turned right is pushed back left, harder in a
        // tighter bend (more G, the front tyres still under their peak)
        Drive d;
        d.run(25.0f, 0.0f, 0.25f, 0.2f, 60);   // 0.64 G
        float light = d.mean;
        Drive e;
        e.run(25.0f, 0.0f, 0.5f, 0.25f, 60);   // 1.27 G
        printf("grip right: %.3f, tighter: %.3f\n", light, e.mean);
        CHECK(light < -0.05f);
        CHECK(e.mean < light);
    }
    {   // Oversteer to the right, hands off: the nose is right of the path, the wheel goes left
        // (into the counter-steer)
        Drive d;
        d.run(20.0f, -0.4f, 0.5f, 0.0f, 60);
        float hands_off = d.mean;
        Drive e;   // ... and held in the counter-steer the front wheels follow the path: little left
        e.run(20.0f, -0.4f, 0.5f, -0.95f, 60);
        printf("oversteer right: hands off %.3f, counter-steered %.3f\n", hands_off, e.mean);
        CHECK(hands_off < -0.15f);
        CHECK(std::fabs(e.mean) < 0.5f * std::fabs(hands_off));
        Drive l;   // and to the left, the other way
        l.run(20.0f, 0.4f, -0.5f, 0.0f, 60);
        CHECK(l.mean > 0.15f);
    }
    {   // Understeer: the wheel at full lock with the car going nearly straight, past the tyre's
        // peak: lighter than at the peak
        Drive peak, past;
        peak.run(20.0f, 0.0f, 0.0f, 0.25f, 60);   // 0.1 rad of front slip: the peak on asphalt
        past.run(20.0f, 0.0f, 0.0f, 1.0f, 60);    // 0.4 rad
        printf("understeer: at the peak %.3f, past it %.3f\n", peak.mean, past.mean);
        CHECK(peak.mean < 0 && past.mean < 0);
        CHECK(std::fabs(past.mean) < std::fabs(peak.mean));
    }
    {   // In the air the tyres pull nothing
        Drive d;
        d.run(25.0f, 0.0f, 25.0f / 60.0f, 0.3f, 30);
        d.c.in_air = true;
        d.run(25.0f, 0.0f, 25.0f / 60.0f, 0.3f, 30);
        printf("in the air: %.3f\n", d.mean);
        CHECK(std::fabs(d.mean) < 0.03f);
    }
    {   // Standing still: only the centring
        Drive d;
        d.run(0.0f, 0.0f, 0.0f, 0.5f, 30);
        printf("standing, wheel right: %.3f\n", d.mean);
        CHECK(d.mean < -0.05f);
    }
    {   // An impact from the left: the car shoved right, the wheel pulled right, and held
        Drive d;
        d.heading = 0;
        d.run(25.0f, 0.0f, 0.0f, 0.0f, 30);
        float most = 0, at15 = 0, least = 1;
        for (int i = 0; i < 16; i++) {
            // (heading 0: + x is the car's right; over two frames, as no crash changes 15 m/s in one)
            d.c.vx = i == 0 ? 9.0f : 18.0f, d.c.vz = 25.0f;
            d.m.step(d.c, d.t);
            const float im = d.m.parts.impact;
            most = std::max(most, im);
            if (i >= 2) least = std::min(least, im);
            if (i == 15) at15 = im;
        }
        printf("impact from the left: strongest %.3f, after 0.25 s %.3f, weakest %.3f\n", most, at15, least);
        CHECK(most > 0.3f);
        CHECK(at15 > 0.15f);   // still pulling a quarter of a second on
        CHECK(least > 0.0f);   // and always to the right
    }
    // A soft crash: 1 m/s lost every frame (60 m/s2), the velocity turning little, as the
    // Desert run's; with the brake off it is a hit, with the brake down it is braking
    for (float brake : {0.0f, 1.0f}) {
        Drive d;
        d.heading = 0;
        d.run(60.0f, 0.0f, 0.0f, 0.0f, 30);
        float most = 0, hit = 0;
        for (int i = 0; i < 30; i++) {
            float v = 60.0f - float(i + 1);
            d.c.vx = 0.0f, d.c.vz = v, d.c.brake = brake;
            for (float& w : d.c.wheel) w = v;
            d.m.step(d.c, d.t);
            most = std::max(most, std::fabs(d.m.parts.impact));
            hit = std::max(hit, d.m.parts.hit);
        }
        printf("soft crash, brake %.0f: hit %.2f, impact %.3f\n", brake, hit, most);
        // (60 m/s2 is more than the brakes can do: with the brake down it is still a wall)
        CHECK(hit > 0.5f && most > 0.4f);
    }
    // Hard braking (37 m/s2, as the game's brakes reached, the brake down): no hit; the same with
    // the game's wall hit sound and a little more (25 m/s2 on top for a moment): a hit
    for (bool wall : {false, true}) {
        Drive d;
        d.heading = 0;
        d.run(60.0f, 0.0f, 0.0f, 0.0f, 30);
        float hit = 0, v = 60.0f;
        for (int i = 0; i < 40; i++) {
            v -= 0.62f + (wall && i >= 20 && i < 24 ? 0.4f : 0.0f);
            d.c.vx = 0.0f, d.c.vz = v, d.c.brake = 1.0f, d.c.wall_sound = wall && i == 21;
            for (float& w : d.c.wheel) w = v;
            d.m.step(d.c, d.t);
            hit = std::max(hit, d.m.parts.hit);
        }
        printf("hard braking%s: hit %.2f\n", wall ? " into a wall" : "", hit);
        CHECK(wall ? hit > 0.3f : hit == 0);
    }
    {   // Sliding sideways on ice through a hairpin, gas down, scrubbing 23 m/s2 for over a second
        // (the Snowy hairpin's log), no sound from the game: no crash; a wall's sound: one
        for (bool wall : {false, true}) {
            Drive d;
            d.c.ground = 0xAAAA, d.c.gas = 1.0f;
            d.run(45.0f, -0.4f, 0.8f, 0.2f, 30);
            float hit = 0, v = 45.0f;
            for (int i = 0; i < 70; i++) {
                v -= i < 6 ? 0.06f * i : 0.38f;
                d.c.wall_sound = wall && i == 4;
                d.run(v, -0.4f, 0.8f, 0.2f, 1);
                hit = std::max(hit, d.m.parts.hit);
            }
            printf("ice slide scrubbing%s: hit %.2f\n", wall ? ", a wall heard" : "", hit);
            CHECK(wall ? hit > 0.3f : hit == 0);
        }
    }
    {   // Braking hard, then back to the accelerator while the car still slows: no jolt
        Drive d;
        d.heading = 0;
        d.run(60.0f, 0.0f, 0.0f, 0.0f, 30);
        float most = 0;
        float v = 60.0f;
        for (int i = 0; i < 40; i++) {
            v -= i < 25 ? 0.4f : 0.05f;   // 24 m/s2 braking, then 3 rolling on
            d.c.vx = 0.0f, d.c.vz = v, d.c.brake = i < 25 ? 1.0f : 0.0f, d.c.gas = i < 25 ? 0.0f : 1.0f;
            for (float& w : d.c.wheel) w = v;
            d.m.step(d.c, d.t);
            if (i >= 25 && i < 37) most = std::max(most, d.m.parts.hit);
        }
        printf("brake let go while slowing: hit %.2f\n", most);
        CHECK(most == 0);
    }
    {   // Another car coming inside on the right: the wheel pulled left, and held
        Drive d;
        d.run(25.0f, 0.0f, 0.0f, 0.0f, 30);
        float most = 0, at15 = 0, worst = -1;
        for (int i = 0; i < 16; i++) {
            d.c.contact = i == 0 ? 8.0f : 0.0f, d.c.contact_side = i == 0 ? 1.0f : 0.0f;
            d.m.step(d.c, d.t);
            const float im = d.m.parts.impact;
            most = std::min(most, im);
            if (i >= 2) worst = std::max(worst, im);
            if (i == 15) at15 = im;
        }
        printf("car on the right: strongest %.3f, after 0.25 s %.3f\n", most, at15);
        CHECK(most < -0.3f);
        CHECK(at15 < -0.15f);
        CHECK(worst < 0.0f);
    }
    {   // A landing after 0.4 s in the air: a thump, felt for some frames
        Drive d;
        d.run(40.0f, 0.0f, 0.0f, 0.0f, 30);
        d.c.in_air = true;
        d.run(40.0f, 0.0f, 0.0f, 0.0f, 24);
        d.c.in_air = false;
        int felt = 0;
        float most = 0;
        for (int i = 0; i < 10; i++) {
            d.m.step(d.c, d.t);
            most = std::max(most, std::fabs(d.m.parts.impact));
            felt += std::fabs(d.m.parts.impact) > 0.1f;
        }
        printf("landing: strongest %.3f, %d frames over 0.1\n", most, felt);
        CHECK(most > 0.5f && felt >= 4);
    }
    {   // Surfaces, from the game's own grip and noise: gravel rougher than asphalt (how much the
        // force moves, driving straight), ice lighter in a bend
        auto roughness = [](uint16_t ground) {
            Drive d;
            d.c.ground = ground;
            double sum = 0, sum2 = 0;
            for (int i = 0; i < 120; i++) {
                d.run(30.0f, 0.0f, 0.0f, 0.0f, 1);
                sum += d.mean, sum2 += d.mean * d.mean;
            }
            return float(std::sqrt(sum2 / 120 - (sum / 120) * (sum / 120)));
        };
        auto bend = [](uint16_t ground) {
            Drive d;
            d.c.ground = ground;
            d.run(25.0f, 0.0f, 0.25f, 0.2f, 60);
            return d.mean;
        };
        const float asphalt = roughness(0x0000), gravel = roughness(0x2222), sand = roughness(0x6666);
        const float bend_asphalt = bend(0x0000), bend_ice = bend(0xAAAA);
        printf("surfaces: asphalt %.3f, gravel %.3f, sand %.3f; in a bend asphalt %.3f, ice %.3f\n", asphalt, gravel,
               sand, bend_asphalt, bend_ice);
        CHECK(gravel > 3.0f * asphalt && sand >= gravel);
        CHECK(gravel > 0.06f);
        CHECK(std::fabs(bend_ice) < 0.7f * std::fabs(bend_asphalt));
    }
    {   // The left wheels in the mud, the right ones on asphalt: a tug to the left
        Drive d;
        d.c.ground = 0x0606;   // nibbles 0 and 2: the left
        d.run(20.0f, 0.0f, 0.0f, 0.0f, 120);
        printf("left wheels in the mud: %.3f\n", d.mean);
        CHECK(d.mean < -0.02f);
    }
    {   // Braking with the front wheels locked: lock read, the wheel lighter
        Drive d;
        d.run(25.0f, 0.0f, 25.0f / 60.0f, 0.3f, 30);
        float grip = d.mean;
        double sum = 0;
        for (int i = 0; i < 30; i++) {
            d.heading += 25.0f / 60.0f / 60.0f;
            d.c.heading = d.heading;
            d.c.vx = 25.0f * std::sin(d.heading), d.c.vz = 25.0f * std::cos(d.heading);
            d.c.wheel[0] = d.c.wheel[1] = 0.0f;
            d.c.brake = 1.0f;
            sum += d.m.step(d.c, d.t).force;
        }
        printf("fronts locked: lock %.2f, force %.3f (grip %.3f)\n", d.m.parts.lock, sum / 30, grip);
        CHECK(d.m.parts.lock > 0.9f);
        CHECK(std::fabs(sum / 30) < std::fabs(grip));
    }
    {   // ENHANCED PLUS: a slide on tarmac judders, left and right in turn; not on gravel, not with grip,
        // not in ENHANCED, and it stops when PLUS is switched off in the slide
        auto judder = [](bool plus, uint32_t ground, float beta, Drive& d) {
            d.t.plus = plus;
            d.c.ground = ground;
            d.run(25.0f, beta, 0.3f, 0.0f, 60);
            return d.m.parts.slide;
        };
        Drive a, b, c, e;
        const float tarmac = judder(true, 0x0000, -0.35f, a), gravel = judder(true, 0x2222, -0.35f, b);
        const float grip = judder(true, 0x0000, 0.0f, c), enhanced = judder(false, 0x0000, -0.35f, e);
        a.run(25.0f, -0.35f, 0.3f, 0.0f, 1);
        const float next = a.m.parts.slide;
        printf("tarmac slide judder: %.3f then %.3f, gravel %.3f, grip %.3f, ENHANCED %.3f\n", tarmac, next, gravel, grip, enhanced);
        CHECK(std::fabs(tarmac) > 0.05f && tarmac * next < 0.0f);
        CHECK(gravel == 0.0f && grip == 0.0f && enhanced == 0.0f);
        a.t.plus = e.t.plus = false;
        const float off = a.m.step(a.c, a.t).shake, never = e.m.step(e.c, e.t).shake;
        CHECK(a.m.parts.slide == 0.0f && std::fabs(off - never) < 0.02f);
    }
    if (g_failed) printf("%d FAILED\n", g_failed);
    else printf("ffb_model: all passed\n");
    return g_failed ? 1 : 0;
}
