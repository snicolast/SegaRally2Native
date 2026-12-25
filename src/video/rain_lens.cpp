#include "rain_lens.h"

#include <algorithm>
#include <cmath>

namespace {
constexpr size_t MAX_DROPS = 900;
constexpr float RUNS_FROM = 0.0078f;   // the radius from which a drop's weight wins
}

void RainLens::update(float dt, float aspect, float rain, float speed) {
    aspect_ = std::clamp(aspect, 1.0f, 6.0f);
    dt = std::min(dt, 0.1f);
    while (dt > 1e-5f) {   // (a slow picture in several steps)
        const float part = std::min(dt, 1.0f / 50.0f);
        step(part, rain, speed);
        dt -= part;
    }
}

void RainLens::step(float dt, float rain, float speed) {
    const float air = std::pow(std::clamp((speed - 12.0f) / 40.0f, 0.0f, 1.0f), 1.3f);
    // What lands: mostly specks, now and then a big one; more of it the faster the car runs into the rain
    landing_ += dt * rain * (48.0f + 0.4f * std::clamp(speed, 0.0f, 60.0f)) * aspect_ / 1.78f;
    for (; landing_ >= 1.0f; landing_ -= 1.0f) {
        if (drops_.size() >= MAX_DROPS) continue;
        Drop d{};
        d.x = dice() * aspect_, d.y = dice();
        const float u = dice();
        d.r = dice() < 0.13f ? 0.0075f + 0.0075f * u * u : 0.0026f + 0.0050f * u * u;
        d.bent = 0.55f * (dice() - 0.5f), d.lop = 0.5f * (dice() - 0.5f);
        d.life = 3.0f + 5.0f * dice();
        d.hold = 0.75f + 0.5f * dice();
        d.wide = 0.86f + 0.28f * dice();
        d.pace = 1.0f;
        drops_.push_back(d);
    }
    // Where the air parts, left and right: it wanders, as the wind does
    time_ += dt;
    const float middle = 0.5f + 0.06f * std::sin(time_ * 0.37f) + 0.04f * std::sin(time_ * 0.83f + 1.0f);
    const size_t before = drops_.size();
    for (size_t i = 0; i < before; i++) {
        Drop& d = drops_[i];
        if (d.r <= 0) continue;
        // Its weight, and the air: one stream for all of them, so that neighbours go
        // together: out to the sides, a little up, more so in the middle
        const float side = std::clamp(2.6f * (d.x / aspect_ - middle), -1.0f, 1.0f);
        float fx = 2.4f * air * side, fy = 1.0f - air * (1.35f + 0.9f * (1.0f - side * side));
        // Its size says whether it runs (sooner as the car shakes it at speed), these how fast and where to
        const float force = std::sqrt(fx * fx + fy * fy), cling = RUNS_FROM * d.hold * (1.0f - 0.35f * air);
        d.runs = d.r > (d.runs ? 0.62f : 1.0f) * cling;
        if ((d.next -= dt) <= 0) {
            d.next = 0.08f + 0.5f * dice();
            d.pace = dice() < 0.22f ? 0.12f : 0.5f + 1.2f * dice();
            d.turn = (dice() - 0.5f) * 0.18f;
        }
        float tx = 0, ty = 0;
        if (d.runs) {
            const float v = std::min((d.r - 0.55f * cling) * 34.0f * std::max(force, 0.8f) * d.pace, 1.6f);
            fx /= std::max(force, 1e-4f), fy /= std::max(force, 1e-4f);
            tx = (fx - fy * d.turn) * v, ty = (fy + fx * d.turn) * v;
        }
        const float ease = 1.0f - std::exp(-dt * 9.0f);
        d.vx += (tx - d.vx) * ease, d.vy += (ty - d.vy) * ease;
        const float way = std::sqrt(d.vx * d.vx + d.vy * d.vy) * dt;
        const float lx = d.x, ly = d.y;
        d.x += d.vx * dt, d.y += d.vy * dt;
        if (!d.runs) {
            // Too small for the air to carry off: it trembles, and dries sooner
            d.x += (dice() - 0.5f) * 0.0011f * air, d.y += (dice() - 0.5f) * 0.0011f * air;
            if (d.r > 0.0055f && rain > 0.02f) d.r += 0.00045f * rain * dt;   // (fed by the rain until it runs)
            else if ((d.life -= dt * (1.0f + 2.0f * air)) < 1.0f) d.r -= 0.0035f * (1.0f + 2.0f * air) * dt;
        } else {
            d.owed += way;
            d.r -= 0.010f * way;
            if (d.owed > d.r * (1.2f + 1.9f * dice()) && drops_.size() < MAX_DROPS) {
                Drop bead{};
                bead.r = d.r * (0.20f + 0.28f * dice());
                bead.x = lx + (dice() - 0.5f) * d.r * 0.35f, bead.y = ly;
                const float back = d.r * 0.9f / std::max(way / dt, 1e-3f);   // (behind it, not under it)
                bead.x -= d.vx * back, bead.y -= d.vy * back;
                bead.life = 1.1f + 1.9f * dice();
                bead.hold = 1.2f, bead.wide = 0.9f + 0.2f * dice(), bead.pace = 1.0f;
                d.owed = 0;
                drops_.push_back(bead);   // (d is not used after this: it may have moved)
            }
        }
    }
    // The running ones take in what they touch
    for (size_t i = 0; i < drops_.size(); i++) {
        if (!drops_[i].runs || drops_[i].r <= 0) continue;
        Drop& a = drops_[i];
        for (size_t k = 0; k < drops_.size(); k++) {
            Drop& b = drops_[k];
            if (k == i || b.r <= 0 || b.r > a.r) continue;
            const float dx = b.x - a.x, dy = b.y - a.y, near_ = a.r + 0.5f * b.r;
            if (dx * dx + dy * dy > near_ * near_) continue;
            if (dx * a.vx + dy * a.vy < 0) continue;   // (its own beads, behind)
            a.r = std::min(std::cbrt(a.r * a.r * a.r + b.r * b.r * b.r), 0.021f);
            b.r = 0;
        }
    }
    drops_.erase(std::remove_if(drops_.begin(), drops_.end(), [&](const Drop& d) {
        return d.r < 0.0011f || d.x < -0.05f || d.x > aspect_ + 0.05f || d.y < -0.05f || d.y > 1.05f;
    }), drops_.end());
}

void RainLens::draw(uint8_t* rgba) const {
    // (in ordinary memory first: the mapped one is slow to read back)
    static thread_local std::vector<uint32_t> px;
    px.assign(size_t(W) * H, 0x00008080u);
    const float sx = float(W) / aspect_, sy = float(H);
    for (const Drop& d : drops_) {
        const float speed = std::sqrt(d.vx * d.vx + d.vy * d.vy);
        const float ux = speed > 0.01f ? d.vx / speed : 0.0f, uy = speed > 0.01f ? d.vy / speed : 1.0f;
        const float tail = 1.0f + std::min(speed * 4.0f, 1.5f), wide = d.wide * (1.0f - 0.12f * std::min(speed * 4.0f, 1.0f));
        const float reach = 1.2f * d.r * tail;
        const int x0 = std::max(int((d.x - reach) * sx), 0), x1 = std::min(int((d.x + reach) * sx) + 1, W - 1);
        const int y0 = std::max(int((d.y - reach) * sy), 0), y1 = std::min(int((d.y + reach) * sy) + 1, H - 1);
        const float inv = 1.0f / d.r;
        for (int y = y0; y <= y1; y++) {
            for (int x = x0; x <= x1; x++) {
                const float px_ = ((float(x) + 0.5f) / sx - d.x) * inv, py = ((float(y) + 0.5f) / sy - d.y) * inv;
                float along = px_ * ux + py * uy, across = (px_ * -uy + py * ux) / wide;
                if (along < 0) {   // the tail: longer, narrowing
                    along /= tail;
                    across /= 1.0f - 0.45f * std::min(-along, 1.0f) * std::min(tail - 1.0f, 1.0f);
                }
                float dd = along * along + across * across;
                if (dd >= 2.2f) continue;
                dd *= 1.0f + d.bent * along * across + d.lop * across * (1.0f - 0.4f * dd);   // (no drop on a glass is round)
                if (dd >= 1.44f) continue;
                const float h = 1.0f - dd / 1.44f;
                const float nx = std::clamp(along * ux - across * uy, -1.0f, 1.0f), ny = std::clamp(along * uy + across * ux, -1.0f, 1.0f);
                uint32_t& t = px[size_t(y) * W + size_t(x)];
                const float was = float(t >> 16 & 0xFF) / 255.0f, k = h / (h + was);
                const float r = float(t & 0xFF) + (128.0f + 127.0f * nx - float(t & 0xFF)) * k;
                const float g = float(t >> 8 & 0xFF) + (128.0f + 127.0f * ny - float(t >> 8 & 0xFF)) * k;
                t = uint32_t(r + 0.5f) | uint32_t(g + 0.5f) << 8 | uint32_t(std::min(was + h, 1.0f) * 255.0f + 0.5f) << 16;
            }
        }
    }
    std::copy(px.begin(), px.end(), reinterpret_cast<uint32_t*>(rgba));
}
