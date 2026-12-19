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

struct Traffic { int gap = INT32_MAX; float across = 0; };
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
    // Drive by the car's normal inputs. Lookahead and corner speed depend
    // on the surface and how sharply the turns follow one another.
    struct Setup {
        int smooth;
        float base, lead, steer, rate, slip;
        float lateral, hairpin, stopping, recovery;
    };
    static constexpr Setup routes[] = {
        {}, // unused route 0
        {2, 8, .38f, 3.50f, .18f, .70f, 37, 37, 45, 17}, // Forest
        {2, 7, .38f, 3.60f, .18f, .70f, 42, 42, 39, 15}, // Mountain
        {4,11, .45f, 3.30f, .16f, .68f, 40, 40, 48, 22}, // Desert
        {3, 8, .40f, 3.25f, .16f, .70f, 34, 23, 46, 14}, // Riviera
        {3, 9, .40f, 3.25f, .16f, .70f, 28, 28, 39, 16}, // Snowy
    };
    float passing = 0;
    int side = 0;

    // Leave room for a pass if a rival occupies the racing line. Hold the
    // chosen side until clear, then merge gradually. A positive gap means
    // the human is ahead, a positive lateral offset is to the right.
    void pass(Point& target, Point forward, float speed, float look, float offset, Traffic other) {
        const float range = std::clamp(.65f * speed, 12.f, 35.f);
        const float len = forward.length();
        if (level > 0 && speed > 5.f && len > .01f && other.gap >= -7 && other.gap <= range) {
            if (!side) {
                if (std::abs(other.across) > .5f) side = other.across > 0.f ? -1 : 1;
                else side = offset > other.across ? 1 : -1;
            }
        } else side = 0;
        // At the apex the road may be narrow. Stay closer to the normal
        // line there and leave the full car width for open sections.
        const float room = std::clamp((len / look - .88f) * 10.f, 0.f, 1.f);
        const float aim = side ? side * std::clamp(3.1f + side * other.across, 0.f, 3.2f) * room : 0.f;
        passing += std::clamp(aim - passing, -.12f, .12f);
        if (len > .01f) target = target + Point{forward.z, -forward.x} * (passing / len);
    }
public:
    explicit Driver(int difficulty = 1) : level(std::clamp(difficulty, 0, 2)) {}
    void reset() { wheel = drift = passing = 0; side = 0; }

    float across(int gate, Point pos) const {
        const Point forward = road[(gate + 1) & 255] - road[(gate + 255) & 255];
        return (pos - road[gate]).dot({forward.z, -forward.x}) / std::max(.01f, forward.length());
    }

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
            // The two arms of Snowy's hairpin share a search boundary.
            // The narrower gates there pull the midpoint away from the
            // drivable line. Ease it back towards the inside of the bend.
            if (id == 5 && i >= 153 && i <= 172) {
                const Point span{number(p+24) - number(p), number(p+28) - number(p+4)};
                const float width = span.length();
                if (width > 1.f && width < 80.f)
                    road[i] = road[i] + span * (.42f * (40.f / width - .5f));
            }
            if (!(std::abs(road[i].x) < 8192 && std::abs(road[i].z) < 8192)) return false;
        }
        // On Riviera the four oversized search quadrilaterals by the harbour
        // reach far outside the road. Follow the straight between their neighbours.
        if (id == 4)
            for (int i = 123; i < 130; ++i)
                road[i] = road[122] + (road[130] - road[122]) * ((i - 122) / 8.f);
        // Smooth the gate centres without overshooting local bends.
        // Always use the previous pass, including across the finish line.
        {
            Point raw[256];
            for (int iteration = 0; iteration < routes[id].smooth; ++iteration) {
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

    Controls drive(int gate, Point car, float yaw, float speed, Point velocity = {}, Traffic other = {}) {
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
        const Setup& cfg = routes[course];
        const float look = std::clamp(cfg.base + cfg.lead * speed, 11.f, 36.f);
        const Point aim = ahead(look);
        Point target = aim - car;
        pass(target, aim - origin, speed, look, across(gate, car), other);
        float angle = std::atan2(target.x, target.z) - yaw;
        angle = std::atan2(std::sin(angle), std::cos(angle));
        // Account for the difference between heading and travel direction
        // on every course. Ignore spins and resets.
        if (speed >= 15.f && velocity.dot(velocity) > .0001f) {
            float slip = std::atan2(velocity.x, velocity.z) - yaw;
            slip = std::atan2(std::sin(slip), std::cos(slip));
            if (std::abs(slip) <= 1.1f) drift += .15f * (slip - drift);
            else drift = 0;
        } else drift = 0;
        angle -= cfg.slip * drift;
        const float desired = std::clamp(angle * cfg.steer, -1.f, 1.f);
        wheel += std::clamp(desired-wheel, -cfg.rate, cfg.rate);
        // These are pedal targets in m/s. No changes to engine power, grip or time.
        static constexpr float speedCap[] = {45.f, 62.f, 72.f};
        static constexpr float pace[] = {.54f, .82f, 1.f};
        float limit = speedCap[level];
        Point a = origin, b = ahead(16);
        for (int i = 1; i <= 7; ++i) {
            Point c = ahead(16.f * (i+1)), u = b-a, v = c-b;
            float bend = std::abs(std::atan2(u.z*v.x-u.x*v.z, u.dot(v)));
            float radius = 16.f / std::max(.02f, bend);
            const float lateral = radius < 40.f ? cfg.hairpin : cfg.lateral;
            limit = std::min(limit, std::sqrt(radius * lateral * pace[level] + cfg.stopping * (i-1) * 16.f));
            a = b;
            b = c;
        }
        if (std::abs(angle) > 1.4f || best > cfg.recovery) limit = std::min(limit, 28.f);
        return {128 + int(120 * wheel), speed < limit ? 255 : 0, speed > limit + 3.f ? 195 : 0};
    }
};
} // namespace vs
