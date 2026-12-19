// A local opponent drives the second linked cabinet through its wheel and pedals.
// Read the progress gates from the same course descriptor as the player's race.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace vs {
struct Point {
    float x, z;
    Point operator+(Point b) const { return {x+b.x, z+b.z}; }
    Point operator-(Point b) const { return {x-b.x, z-b.z}; }
    Point operator*(float k) const { return {x*k, z*k}; }
    float dot(Point b) const { return x*b.x + z*b.z; }
    float length() const { return std::sqrt(dot(*this)); }
};

struct Controls { int wheel = 128, gas = 0, brake = 0; };

class Driver {
    Point road[256]{};
    float wheel = 0, drift = 0;
    int course = -1;
    static uint32_t word(const std::vector<uint8_t>& b, size_t i) {
        return uint32_t(b[i]) << 24 | uint32_t(b[i+1]) << 16 | uint32_t(b[i+2]) << 8 | b[i+3];
    }
    float metres[257]{};
    int level;
public:
    explicit Driver(int difficulty = 1) : level(std::clamp(difficulty, 0, 2)) {}
    void reset() { wheel = drift = 0; }

    // Unwrap the local gate against the game's total progress so the gap
    // remains continuous over the finish line and on laps with a rolling start.
    int distance(int progress, int gate, Point pos) const {
        const Point line = road[(gate + 1) & 255] - road[gate];
        const float t = std::clamp((pos - road[gate]).dot(line) / std::max(.01f, line.dot(line)), 0.f, 1.f);
        const int lap = int(std::floor((progress - gate + 128) / 256.f));
        return int(std::round(metres[256] * lap + metres[gate] + t * line.length()));
    }

    bool load(int id, const std::vector<uint8_t>& fixed, const std::vector<uint8_t>& banks) {
        if (id < 1 || id > 5) return false;
        if (course == id) return true;
        course = -1;
        const size_t at = 0xE845C + 96 * id;
        if (at + 4 > fixed.size()) return false;
        const size_t bank = size_t(word(fixed, at - 4) & 15) * 0x800000;
        const size_t head = bank + (word(fixed, at) & 0x7fffff);
        if (head + 12 > banks.size() || word(banks, head) != 256) return false;
        const size_t grid = bank + (word(banks, head + 4) & 0x7fffff);
        if (grid + 44 * 256 > banks.size()) return false;
        auto number = [&](size_t i) {
            uint32_t bits = word(banks, i);
            float f;
            std::memcpy(&f, &bits, sizeof f);
            return f;
        };
        for (int i = 0; i < 256; ++i) {
            const size_t p = grid + i * 44;
            road[i] = {(number(p) + number(p+24)) * .5f, (number(p+4) + number(p+28)) * .5f};
            if (!(std::abs(road[i].x) < 8192 && std::abs(road[i].z) < 8192)) return false;
        }
        // On Riviera the four oversized search quadrilaterals by the harbour
        // reach far outside the road. Follow the straight between their neighbours.
        if (id == 4)
            for (int i = 123; i < 130; ++i)
                road[i] = road[122] + (road[130] - road[122]) * ((i - 122) / 8.f);
        // Smooth the Desert gate centres without overshooting local bends.
        // Always use the previous pass, including across the finish line.
        if (id == 3) {
            Point raw[256];
            for (int pass = 0; pass < 4; ++pass) {
                std::memcpy(raw, road, sizeof road);
                for (int i = 0; i < 256; ++i) {
                    // Never bridge a discontinuity in the gate data.
                    const Point mid = (raw[(i+255)&255] + raw[(i+1)&255]) * .5f;
                    if ((mid - raw[i]).length() < 10.f) road[i] = (raw[i] + mid) * .5f;
                }
            }
        }
        for (int i = 0; i < 256; ++i)
            metres[i+1] = metres[i] + (road[(i+1)&255] - road[i]).length();
        course = id;
        reset();
        return true;
    }

    Controls drive(int gate, Point car, float yaw, float speed, Point velocity = {}) {
        if (course < 0 || !std::isfinite(speed) || !std::isfinite(yaw)) return {};
        // Project onto a nearby segment, so a hairpin never jumps to the return lane.
        float best = 1e9f;
        int next = 0;
        Point origin{};
        for (int k = -3; k <= 3; ++k) {
            const Point p = road[(gate+k)&255], d = road[(gate+k+1)&255]-p;
            const Point foot = p + d * std::clamp((car-p).dot(d) / std::max(.01f, d.dot(d)), 0.f, 1.f);
            float dist = (foot-car).length();
            if (dist < best) best = dist, origin = foot, next = gate+k+1;
        }
        if (best > 150) return {};
        auto ahead = [&](float metres) {
            Point p = origin;
            for (int i = 0; i < 32; ++i) {
                Point d = road[(next+i)&255] - p;
                float len = d.length();
                if (len >= metres) return p + d * (metres / len);
                metres -= len;
                p = p + d;
            }
            return p;
        };
        // Look farther down the road as speed rises. Reduce speed in advance of
        // tight corners, then open the throttle again as the bend straightens.
        const bool desert = course == 3;
        const float look = std::clamp(9.f + (desert ? .40f : .38f) * speed, 11.f, 36.f);
        const float steer = desert ? 3.25f : 1.75f, steerRate = desert ? .16f : .08f;
        Point target = ahead(look) - car;
        float angle = std::atan2(target.x, target.z) - yaw;
        angle = std::atan2(std::sin(angle), std::cos(angle));
        // On loose dirt the car points into the bend while still sliding
        // outwards. Steer partly by travel direction. Ignore spins and resets.
        if (desert) {
            if (speed >= 15.f && velocity.dot(velocity) > .0001f) {
                float slip = std::atan2(velocity.x, velocity.z) - yaw;
                slip = std::atan2(std::sin(slip), std::cos(slip));
                if (std::abs(slip) <= 1.1f) drift += .15f * (slip - drift);
                else drift = 0;
            } else drift = 0;
            static constexpr float slipCorrection[] = {.65f, .67f, .73f};
            angle -= slipCorrection[level] * drift;
        }
        float desired = std::clamp(angle * steer, -1.f, 1.f);
        wheel += std::clamp(desired-wheel, -steerRate, steerRate);
        // These are pedal targets in m/s. No changes to engine power, grip or time.
        static constexpr float speedCap[] = {45.f, 52.f, 72.f};
        static constexpr float lateral[] = {17.f, 26.f, 32.f};
        float limit = desert && level == 1 ? 59.f : speedCap[level];
        const float grip = desert ? lateral[level] : (course == 5 ? 20.f : course == 4 ? 23.f : 28.f) * (.8f + .1f * level);
        const float stopping = desert ? 52.f : 32.f;
        Point a = origin, b = ahead(16);
        for (int i = 1; i <= 7; ++i) {
            Point c = ahead(16.f * (i+1)), u = b-a, v = c-b;
            float bend = std::abs(std::atan2(u.z*v.x-u.x*v.z, u.dot(v)));
            float radius = 16.f / std::max(.02f, bend);
            limit = std::min(limit, std::sqrt(radius * grip + stopping * (i-1) * 16.f));
            a = b;
            b = c;
        }
        if (desert) {
            if (std::abs(angle) > 1.4f || best > 22.f) limit = std::min(limit, 28.f);
        } else if (std::abs(angle) > 1.1f || best > 11.f) limit = std::min(limit, 25.f);
        return {128 + int(120 * wheel), speed < limit ? 255 : 0, speed > limit + 3.f ? 195 : 0};
    }
};
} // namespace vs
