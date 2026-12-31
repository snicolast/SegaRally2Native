// Sega Rally 2, RAIN: ENHANCED (not in the original): in the driver's view the
// rain lands on the glass in front of the eye. Each drop is followed: the small
// ones sit and dry, the bigger ones run, stop and go, take in what they meet
// and leave a string of beads behind. At speed the air drives them out to the sides.
// They are drawn into a small picture (which way each pixel bends, how much
// water) that compose.frag looks through.
#pragma once
#include <cstdint>
#include <vector>

class RainLens {
public:
    static constexpr int W = 1024, H = 432;

    // dt: seconds (0: the game stands still); aspect: the picture's width over
    // its height; rain: 0..1; speed: the car's, m/s
    void update(float dt, float aspect, float rain, float speed);
    void clear() { drops_.clear(); }
    bool empty() const { return drops_.empty(); }
    size_t count() const { return drops_.size(); }
    // How many run, and which way on the whole (down: > 0); for the test
    // (and of the big ones, how many do not)
    int big_still() const {
        int n = 0;
        for (const Drop& d : drops_) n += d.r > 0.0085f && !d.runs;
        return n;
    }
    // Of the pairs that run close to each other, how many go different ways (over 45 degrees)
    void neighbours(int& pairs, int& apart) const {
        for (size_t i = 0; i < drops_.size(); i++)
            for (size_t k = 0; k < i; k++) {
                const Drop &a = drops_[i], &b = drops_[k];
                const float dx = a.x - b.x, dy = a.y - b.y, va = a.vx * a.vx + a.vy * a.vy, vb = b.vx * b.vx + b.vy * b.vy;
                if (!a.runs || !b.runs || dx * dx + dy * dy > 0.01f || va < 1e-4f || vb < 1e-4f) continue;
                const float along = a.vx * b.vx + a.vy * b.vy;
                pairs++, apart += along <= 0 || along * along < 0.5f * va * vb;
            }
    }
    int running(float& down) const {
        int n = 0;
        down = 0;
        for (const Drop& d : drops_)
            if (d.runs) n++, down += d.vy;
        return n;
    }
    // RGBA: the way across the drop (128: none), its thickness, unused
    void draw(uint8_t* rgba) const;

private:
    struct Drop {
        float x, y, r;         // in heights of the picture, y down
        float vx = 0, vy = 0;
        float life = 1;        // seconds left before it dries (the small ones)
        float hold = 1;        // how well it clings
        float pace = 1, turn = 0, next = 0;   // its stop and go, and when that changes
        float owed = 0;        // way since the last bead it left
        float wide = 1, bent = 0, lop = 0;    // its shape
        bool runs = false;
    };
    void step(float dt, float rain, float speed);
    float dice() {
        seed_ ^= seed_ << 13, seed_ ^= seed_ >> 17, seed_ ^= seed_ << 5;
        return float(seed_ >> 8) * (1.0f / 16777216.0f);
    }
    std::vector<Drop> drops_;
    float aspect_ = 16.0f / 9.0f, landing_ = 0, time_ = 0;
    uint32_t seed_ = 0x9E3779B9u;
};
