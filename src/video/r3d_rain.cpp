#include "r3d_rain.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {

std::atomic<bool> g_enhanced{true};
std::atomic<float> g_level{0.0f}, g_wet_now{0.0f};
std::mutex g_thunder_mutex;
std::vector<R3DThunder> g_thunder;

constexpr float FRAME_S = 1.0f / 57.524f;
constexpr uint32_t DROPS_MODEL = 0x714567;   // the game's: nine drops, 3 to 15 copies about the camera
constexpr float FULL_COPIES = 13.0f;
constexpr float TAU = 6.2831853f;

struct V3 {
    float x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float length(V3 a) { return std::sqrt(dot(a, a)); }
V3 load(const float* p) { return {p[0], p[1], p[2]}; }
void store(float* p, V3 a) { p[0] = a.x, p[1] = a.y, p[2] = a.z; }

uint32_t hash32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}
float hash01(uint32_t x) { return float(hash32(x) >> 8) * (1.0f / 16777216.0f); }

// The camera in the world (R3DViewport::camera, world_axes)
struct Pose {
    V3 cam, x, y, z;
    bool ok = false;
    V3 dir(V3 w) const { return x * w.x + y * w.y + z * w.z; }
    V3 view(V3 w) const { return dir(w - cam); }
    V3 world_dir(V3 v) const { return {dot(v, x), dot(v, y), dot(v, z)}; }
};

// All of it belongs to the thread building the scene (one at a time, in order)
Pose g_before;
uint64_t g_last_frame = 0, g_world_frame = 0, g_dry_until = 0;
float g_rain = 0, g_wet = 0, g_time = 0;
// The storm: seconds since the game's first drop of this race (< 0: none yet). The
// clouds come up from one side and close over the sky, the rain starts under the
// first of them and grows; it then lasts until the next race
float g_storm_age = -1, g_front[2] = {0, 1};
std::atomic<bool> g_new_race{false};
constexpr float CLOUDS_S = 32.0f, RAIN_FROM_S = 9.0f, RAIN_FULL_S = 36.0f;
V3 g_eye_vel;
float g_next_strike = 6.0f;   // seconds of rain until the next lightning
float g_strike_age = 1e9f, g_strike_power = 0, g_strike_azimuth = 0, g_strike_seed = 0, g_strike_near = 0;
uint32_t g_strikes = 0;
bool g_drop_spray = false;   // what the tyres threw up goes with the rain

void reset() {
    g_rain = g_wet = 0;
    g_storm_age = -1;
    g_strike_age = 1e9f;
    g_before.ok = false;
    g_eye_vel = {};
    g_level = 0.0f, g_wet_now = 0.0f;
    g_drop_spray = true;
}

// Takes the game's drops out; how many copies of them there were
int take_out_drops(R3DScene& out, const std::vector<std::vector<R3DInstance>>& instances) {
    int copies = 0;
    std::vector<bool> seen(instances.size(), false);
    for (const R3DViewport& v : out.viewports) {
        if (v.build_index >= instances.size() || seen[v.build_index]) continue;   // (the dust's own copies the world's)
        seen[v.build_index] = true;
        for (const R3DInstance& in : instances[v.build_index]) {
            if ((in.start & 0xFFFFFF) != DROPS_MODEL) continue;
            copies++;
            for (int pass = 0; pass < 2; pass++) {
                const uint32_t* r = pass ? in.trans : in.opaque;
                uint32_t first = pass ? v.trans_first : v.opaque_first;
                for (uint32_t k = first + r[0]; k < first + r[1] && k < out.vertices.size(); k++) {
                    R3DVertex& x = out.vertices[k];
                    x.pos[0] = x.pos[1] = x.prev[0] = x.prev[1] = 0;   // (all corners in one place: nothing drawn)
                    x.pos[2] = x.prev[2] = 1.0f;
                }
            }
        }
    }
    return copies;
}

// The brightness of a lightning this long after it struck: a stroke and the
// return stroke. (No more than that: a flickering one is hard on the eyes)
float flash_at(float age) {
    if (age < 0 || age > 2.0f) return 0;
    float f = std::exp(-age * 11.0f);
    if (age > 0.16f) f += 0.75f * std::exp(-(age - 0.16f) * 5.0f);
    return std::min(f, 1.0f);
}

void strike(const Pose& p) {
    uint32_t s = hash32(++g_strikes * 7919u + uint32_t(g_last_frame));
    // Mostly somewhere ahead, where it is seen
    V3 ahead = p.world_dir({0, 0, -1});
    float turn = hash01(s + 2) < 0.7f ? (hash01(s) - 0.5f) * 1.5f : (hash01(s) - 0.5f) * TAU;
    g_strike_azimuth = std::atan2(ahead.x, ahead.z) + turn;
    float distance = 350.0f + 2600.0f * hash01(s + 1) * hash01(s + 5);
    g_strike_near = std::clamp(1.0f - (distance - 350.0f) / 2300.0f, 0.0f, 1.0f);
    g_strike_power = 0.45f + 0.55f * g_strike_near;
    g_strike_seed = hash01(s + 3) * 100.0f;
    g_strike_age = 0;
    g_next_strike = 7.0f + 15.0f * hash01(s + 4);
    std::lock_guard<std::mutex> lock(g_thunder_mutex);
    if (g_thunder.size() < 4) g_thunder.push_back({distance, std::clamp(-std::sin(turn), -1.0f, 1.0f)});
}

struct Layer {
    uint32_t drops;
    V3 box;         // the drops fill this box, over and over, about a place ahead of the eye
    float ahead;
    float width;
    float alpha;
};
constexpr Layer LAYERS[] = {{3600, {18, 11, 18}, 7.0f, 0.0050f, 0.85f}, {6000, {60, 24, 60}, 28.0f, 0.011f, 0.62f}};

void draw(const Pose& now, const Pose& before, const R3DViewport& world, std::vector<R3DVertex>& add) {
    const V3 wind{1.9f, 0, 1.1f};
    // What the eye sees at the picture's sides, in slopes (generous: the picture may be wider than the game's)
    const float side = 2.6f / std::max(std::fabs(world.proj[0]), 0.1f), tall = 1.3f / std::max(std::fabs(world.proj[5]), 0.1f);
    V3 ahead = now.world_dir({0, 0, -1});
    ahead.y = 0;
    float al = length(ahead);
    ahead = al > 1e-3f ? ahead * (1.0f / al) : V3{0, 0, 1};
    // Each drop's own numbers, made once
    struct Drop {
        V3 at;   // in the box, 0..1
        float speed, shade;
    };
    static const std::vector<Drop> drops = [] {
        std::vector<Drop> d(LAYERS[0].drops + LAYERS[1].drops);
        for (uint32_t i = 0; i < d.size(); i++) {
            uint32_t h = (i + 1) * 5u;
            d[i] = {{hash01(h), hash01(h + 1), hash01(h + 2)}, 8.5f + 3.0f * hash01(h + 3), 0.6f + 0.4f * hash01(h + 4)};
        }
        return d;
    }();
    const Drop* first = drops.data();
    for (const Layer& l : LAYERS) {
        const Drop* mine = first;
        first += l.drops;
        V3 centre = now.cam + ahead * l.ahead + V3{0, l.box.y * 0.18f, 0};
        uint32_t n = uint32_t(float(l.drops) * g_rain);
        for (uint32_t i = 0; i < n; i++) {
            const Drop& own = mine[i];
            V3 vel = wind + V3{0, -own.speed, 0};
            // Its place in the box, falling and starting again at the top
            V3 p{own.at.x * l.box.x, own.at.y * l.box.y, own.at.z * l.box.z};
            p = p + vel * g_time - centre;
            auto wrap = [](float v, float size) { return v - size * std::floor(v / size + 0.5f); };
            p = centre + V3{wrap(p.x, l.box.x), wrap(p.y, l.box.y), wrap(p.z, l.box.z)};
            V3 c = now.view(p);
            if (c.z > -0.7f || std::fabs(c.x) > -c.z * side + 0.5f || std::fabs(c.y) > -c.z * tall + 0.5f) continue;
            // Drawn out along its way as the eye rushing through the rain sees it
            V3 along = now.dir(vel - g_eye_vel) * 0.016f;
            float len = length(along);
            const float longest = 0.9f;
            if (len > longest) along = along * (longest / len), len = longest;
            V3 tail = c - along;
            if (tail.z > -0.4f) continue;
            V3 a = along * (1.0f / std::max(len, 1e-5f));
            V3 s = cross(a, c);
            float sl = length(s);
            if (sl < 1e-5f) continue;
            // At least about a pixel wide, and the paler for it
            float w = std::max(l.width, -c.z * 0.0009f);
            s = s * (w / sl);
            float edge = std::min(std::min(1.0f, (-c.z - 0.7f) / 1.2f), 1.0f);
            float alpha = l.alpha * edge * (0.45f + 0.55f * l.width / w) * own.shade;
            // Its place a frame ago is its own fall's (not across the box, when it starts again)
            V3 was = before.ok ? before.view(p - vel * FRAME_S) : c;
            V3 delta = c - was;
            if (length(delta) > 6.0f) delta = {};
            V3 corner[4] = {tail - s, c - s, c + s, tail + s};
            const float uv[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
            V3 d = c * (-1.0f / std::max(length(c), 1e-5f));
            uint32_t color = 0x00FFFFFFu | uint32_t(std::clamp(alpha, 0.0f, 1.0f) * 255.0f + 0.5f) << 24;
            for (int k : {0, 1, 2, 0, 2, 3}) {
                R3DVertex o{};
                store(o.pos, corner[k]);
                store(o.prev, corner[k] - delta);
                store(o.nrm, d);
                o.uv[0] = uv[k][0], o.uv[1] = uv[k][1];
                o.color = color;
                o.tex = 2u;   // r3d.frag: a streak of rain
                o.flags = R3D_DUST | R3D_WORLD | R3D_NO_SHADOW;
                o.fog = 1.0f;
                add.push_back(o);
            }
        }
    }
}

// ---- The cars in the rain ----------------------------------------------------

// A car as drawn this frame: the model of its bodywork, x across, y up, z to the front (metres)
struct Car {
    V3 o, x, y, z;             // view space
    V3 at, wx, wy, wz;         // the world
    bool near_view = false;    // in a viewport of its own (R3D_CAR)
    // Followed from frame to frame
    V3 vel;                    // units per second
    float climb = 0, air = 0;  // its speed upwards; seconds since its wheels left the ground
    V3 old_o, old_x, old_y;    // view space, the frame before
    bool known = false;
    float owed[4][3] = {};     // each wheel's drops, sheets and mist (fractions carried over)
};
std::vector<Car> g_cars;

std::vector<Car> find_cars(const R3DScene& out, const std::vector<std::vector<R3DInstance>>& instances, const Pose& now) {
    std::vector<Car> cars;
    std::vector<bool> seen(instances.size(), false);
    for (const R3DViewport& v : out.viewports) {
        if (v.build_index >= instances.size() || seen[v.build_index] || !v.opaque_count || v.opaque_first >= out.vertices.size()) continue;
        seen[v.build_index] = true;
        const bool own = !v.world && (out.vertices[v.opaque_first].flags & R3D_CAR);
        if (!own && !v.world) continue;
        for (const R3DInstance& in : instances[v.build_index]) {
            const uint32_t from = v.opaque_first + in.opaque[0], end = v.opaque_first + in.opaque[1];
            if (in.opaque[1] < in.opaque[0] + 300 || end > out.vertices.size() || length(load(in.origin)) > 160.0f) continue;
            const uint32_t kind = out.vertices[from].flags;
            if (!(kind & R3D_SPECULAR) || !(kind & (R3D_CAR | R3D_ACTOR))) continue;
            // The size of a car's bodywork, and lying as one does
            V3 o = load(in.origin), ax[3] = {load(in.axes), load(in.axes + 3), load(in.axes + 6)};
            float low[3] = {1e9f, 1e9f, 1e9f}, high[3] = {-1e9f, -1e9f, -1e9f};
            for (uint32_t k = from; k < end; k++) {
                V3 d = load(out.vertices[k].pos) - o;
                for (int c = 0; c < 3; c++) low[c] = std::min(low[c], dot(d, ax[c])), high[c] = std::max(high[c], dot(d, ax[c]));
            }
            float wide = high[0] - low[0], tall = high[1] - low[1], lengthways = high[2] - low[2];
            if (wide < 1.3f || wide > 2.4f || lengthways < 3.2f || lengthways > 5.2f || tall < 0.6f || tall > 2.2f) continue;
            Car c;
            c.o = o, c.x = ax[0], c.y = ax[1], c.z = ax[2];
            c.at = now.cam + now.world_dir(o);
            c.wx = now.world_dir(c.x), c.wy = now.world_dir(c.y), c.wz = now.world_dir(c.z);
            c.near_view = own;
            if (cars.size() < 24) cars.push_back(c);
        }
    }
    return cars;
}

// Each car to the one it was last frame, for its speed
void follow_cars(std::vector<Car>& cars, float dt) {
    for (Car& c : cars) {
        Car* was = nullptr;
        float best = 3.0f;
        for (Car& p : g_cars) {
            float d = length(p.at + p.vel * dt - c.at);
            if (d < best && dot(p.wz, c.wz) > 0.7f) best = d, was = &p;
        }
        if (!was) continue;
        c.known = true;
        c.old_o = was->o, c.old_x = was->x, c.old_y = was->y;
        std::copy(&was->owed[0][0], &was->owed[0][0] + 12, &c.owed[0][0]);
        c.vel = was->vel, c.climb = was->climb, c.air = was->air;
        if (dt <= 0) {   // the same frame again
            c.old_o = was->old_o, c.old_x = was->old_x, c.old_y = was->old_y, c.known = was->known;
            continue;
        }
        V3 v = (c.at - was->at) * (1.0f / dt);
        if (length(v) > 110.0f) v = {};
        c.vel = c.vel + (v - c.vel) * 0.6f;
        float fall = (c.vel.y - c.climb) / dt;   // near free fall: nothing under its wheels
        c.climb = c.vel.y;
        c.air = fall < -5.0f ? c.air + dt : std::max(c.air - 3.0f * dt, 0.0f);
        c.air = std::min(c.air, 0.3f);
    }
}

// The same hollows of the ground as r3d.frag's wet_surface (atm_noise): where the puddles are
float ground_noise(float x, float y, float z) {
    auto fract = [](float v) { return v - std::floor(v); };
    auto cell = [&](float a, float b, float c) {
        a = fract(a * 0.3183099f + 0.1f) * 17.0f, b = fract(b * 0.3183099f + 0.1f) * 17.0f, c = fract(c * 0.3183099f + 0.1f) * 17.0f;
        return fract(a * b * c * (a + b + c));
    };
    float ix = std::floor(x), iy = std::floor(y), iz = std::floor(z), f[3] = {x - ix, y - iy, z - iz};
    for (float& t : f) t = t * t * (3.0f - 2.0f * t);
    float sum = 0;
    for (int k = 0; k < 8; k++)
        sum += cell(ix + float(k & 1), iy + float(k >> 1 & 1), iz + float(k >> 2)) * (k & 1 ? f[0] : 1 - f[0]) * (k & 2 ? f[1] : 1 - f[1]) *
               (k & 4 ? f[2] : 1 - f[2]);
    return sum;
}
float smooth(float a, float b, float x) {
    x = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}
float puddle_at(V3 p, float wet) {
    float hollow = 0.65f * ground_noise(p.x * 0.22f, p.z * 0.22f, 0.5f) + 0.35f * ground_noise(p.x * 0.9f, p.z * 0.9f, 3.5f);
    return smooth(0.68f - 0.16f * wet, 0.74f - 0.15f * wet, hollow) * wet;
}

// The water the tyres throw up: drops, ragged sheets of it torn off the
// tread, and the mist left hanging behind the car
enum SprayKind : uint32_t { DROP, SHEET, MIST };
struct Spray {
    SprayKind kind = DROP;
    V3 p, v, before;
    float age = 0, life = 1, size = 0.1f, grow = 0, drag = 0, fall = 0, alpha = 1, ground = 0;
    uint32_t seed = 0;
    bool own = false;
};
std::vector<Spray> g_spray;
constexpr size_t MAX_SPRAY = 5200, MAX_MIST = 320;
uint32_t g_dice = 1;
float dice() { return hash01(g_dice += 0x9E3779B9u); }
float dice(float a, float b) { return a + (b - a) * dice(); }

void step_spray(Spray& s, float dt) {
    s.age += dt;
    s.v = s.v * std::exp(-s.drag * dt);
    s.v.y -= s.fall * dt;
    s.p = s.p + s.v * dt;
    if (s.kind == DROP) {
        if (s.p.y < s.ground) s.life = 0;
    } else {
        s.p.y = std::max(s.p.y, s.ground + 0.25f * (s.size + s.grow * s.age));
    }
}

void throw_spray(Car& c, float dt, float wet) {
    V3 level{c.vel.x, 0, c.vel.z};
    const float speed = length(level), eye = length(c.o);
    const float fast = smooth(3.0f, 32.0f, speed);
    if (!c.known || c.air > 0.10f || speed < 2.5f || wet < 0.05f) return;
    const float lod = eye < 25.0f ? 1.0f : std::max(25.0f / eye, 0.2f);   // far away, fewer and bigger ones
    const float bigger = 1.0f / std::sqrt(lod);
    const V3 fwd = level * (1.0f / speed);
    const bool own = c.near_view && eye < 12.0f;
    size_t mist = 0;
    for (const Spray& s : g_spray) mist += s.kind == MIST;
    for (int w = 0; w < 4; w++) {
        const float out = w & 1 ? 1.0f : -1.0f;
        const bool front = w >= 2;
        // (the wheels of all the cars are about there: 1.5 m across, 2.55 m apart)
        const V3 hub = c.at + c.wx * (0.76f * out) + c.wz * (front ? 1.26f : -1.28f) - c.wy * 0.36f;
        const float pool = puddle_at(hub, wet);
        const V3 side = c.wx * out;
        // A film of water on the road all along, much more of it in a puddle
        const float water = wet * fast * (0.55f + 1.7f * pool) * (front ? 0.7f : 1.0f);
        const float rate[3] = {950.0f * water * lod, 130.0f * water * lod, 34.0f * water * lod};
        for (int kind = 0; kind < 3; kind++) {
            if (kind == DROP && eye > 60.0f) continue;
            float& owed = c.owed[w][kind];
            for (owed += rate[kind] * dt; owed >= 1.0f; owed -= 1.0f) {
                if (g_spray.size() >= MAX_SPRAY || (kind == MIST && mist >= MAX_MIST)) continue;
                Spray s;
                s.kind = SprayKind(kind);
                s.own = own;
                s.ground = hub.y;
                s.seed = hash32(g_dice);
                // Off the back of the tread: carried along with the car a while, up, and out to its side
                const float back = dice(0.0f, dt), splash = pool * dice();
                s.p = hub + c.wx * dice(-0.10f, 0.10f) - fwd * dice(0.10f, 0.34f) + V3{0, dice(0.02f, 0.16f), 0};
                const float up = (front ? dice(0.4f, 2.2f) : dice(0.8f, 4.2f)) * (0.45f + 0.55f * fast) + 2.6f * splash;
                const float away = (front ? dice(0.8f, 3.6f) : dice(-0.9f, 2.4f)) * (0.5f + 0.5f * fast) + 4.5f * splash;
                s.v = c.vel * dice(0.45f, 0.95f) + side * away + V3{0, up, 0};
                if (kind == DROP) {
                    s.size = dice(0.0025f, 0.0060f) * bigger;
                    s.drag = 0.8f, s.fall = 9.8f;
                    s.life = dice(0.4f, 1.0f);
                    s.alpha = dice(0.45f, 0.95f);
                } else if (kind == SHEET) {
                    s.size = dice(0.10f, 0.24f) * bigger;
                    s.grow = dice(0.5f, 1.1f);
                    s.drag = 1.6f, s.fall = 6.5f;
                    s.life = dice(0.25f, 0.55f);
                    s.alpha = dice(0.22f, 0.46f) * (0.55f + 0.45f * fast);
                } else {
                    mist++;
                    s.size = dice(0.22f, 0.40f) * bigger;
                    s.grow = dice(0.7f, 1.3f) * (0.5f + 0.5f * fast);
                    s.v = c.vel * dice(0.45f, 0.85f) + side * (0.5f * away) + V3{0, 0.45f * up, 0};
                    s.drag = 1.5f, s.fall = 0.25f;
                    s.life = dice(0.7f, 1.5f);
                    // (the chase camera drives through its own car's: thinner)
                    s.alpha = dice(0.26f, 0.44f) * fast * (own ? 0.75f : 1.0f);
                }
                s.p = s.p + c.vel * -back;
                step_spray(s, back);
                s.before = s.p - s.v * FRAME_S;
                g_spray.push_back(s);
            }
        }
    }
}

void draw_spray(const Pose& now, const Pose& before, std::vector<R3DVertex>& add) {
    struct Order {
        float z;
        uint32_t i;
    };
    static std::vector<Order> order;   // (one thread at a time)
    order.clear();
    for (uint32_t i = 0; i < g_spray.size(); i++) {
        float z = now.view(g_spray[i].p).z;
        if (z < (g_spray[i].kind == MIST ? -1.0f : -0.8f) && z > -200.0f) order.push_back({z, i});
    }
    std::sort(order.begin(), order.end(), [](const Order& a, const Order& b) { return a.z < b.z; });
    const V3 up = now.dir({0, 1, 0});
    for (const Order& o : order) {
        const Spray& s = g_spray[o.i];
        const V3 c = now.view(s.p);
        V3 delta = before.ok ? c - before.view(s.before) : V3{};
        if (length(delta) > 6.0f) delta = {};
        const V3 d = c * (-1.0f / std::max(length(c), 1e-5f));
        const float t = std::clamp(s.age / s.life, 0.0f, 1.0f);
        V3 a, b;   // half its length, half its width
        float alpha = s.alpha, extra = 1.0f;
        uint32_t tex, tint = 0x00FFFFFFu;
        if (s.kind == MIST) {
            float r = s.size + s.grow * (1.0f - std::exp(-2.5f * s.age));
            a = cross(up, d);
            a = a * (r / std::max(length(a), 1e-5f));
            b = cross(d, a) * 0.75f;
            alpha *= std::min(s.age / 0.10f, 1.0f) * smooth(0.8f, 4.0f, -c.z);
            extra = r;
            tex = 0u | 4u | 32u | (s.own ? 16u : 0u);
            tint = 0x00F2ECE6u;
        } else {
            // Drawn out along its way as the eye sees it
            const bool sheet = s.kind == SHEET;
            V3 along = now.dir(s.v - g_eye_vel * (sheet ? 0.6f : 1.0f)) * (sheet ? 0.030f : 0.011f);
            float len = length(along), longest = sheet ? 0.55f : 0.22f, r = sheet ? s.size + s.grow * s.age : std::max(s.size, -c.z * 0.0007f);
            if (len < 1e-4f) continue;
            float half = std::clamp(len, r * (sheet ? 1.3f : 1.0f), longest + r);
            a = along * (half / len);
            b = cross(a, d);
            float bl = length(b);
            if (bl < 1e-5f) continue;
            b = b * (r / bl);
            extra = half / r;
            if (sheet) {
                alpha *= std::min(s.age / 0.04f, 1.0f);
                tex = 3u | 32u;
                tint = 0x00F6F1ECu;
            } else {
                alpha *= (1.0f - smooth(0.7f, 1.0f, t)) * (0.4f + 0.6f * s.size / r) * smooth(0.8f, 1.8f, -c.z);
                tex = 2u;
            }
        }
        if (alpha < 0.012f) continue;
        const V3 corner[4] = {c - a - b, c + a - b, c + a + b, c - a + b};
        const float uv[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        const uint32_t color = tint | uint32_t(std::clamp(alpha, 0.0f, 1.0f) * 255.0f + 0.5f) << 24;
        for (int k : {0, 1, 2, 0, 2, 3}) {
            R3DVertex v{};
            store(v.pos, corner[k]);
            store(v.prev, corner[k] - delta);
            store(v.nrm, d);
            v.uv[0] = uv[k][0], v.uv[1] = uv[k][1];
            v.color = color;
            v.tex = tex | (s.seed & 0xFFFFu) << 8;
            v.flags = R3D_DUST | R3D_WORLD | R3D_NO_SHADOW;
            v.shade = t;
            v.fog = 1.0f;
            v.spec = extra;
            add.push_back(v);
        }
    }
}

// The nearest cars' places, for the drops on their bodywork (r3d.frag, atm.wet_car)
void tell_cars(R3DScene& out) {
    std::vector<const Car*> by;
    for (const Car& c : g_cars)
        if (c.near_view) by.push_back(&c);
    std::sort(by.begin(), by.end(), [](const Car* a, const Car* b) { return length(a->o) < length(b->o); });
    for (size_t i = 0; i < 4 && i < by.size(); i++) {
        const Car& c = *by[i];
        for (int k = 0; k < 2; k++) {
            float* to = out.wet_car[k] + 12 * i;
            const bool old = k == 0 && c.known;
            store(to, old ? c.old_o : c.o), to[3] = 1.0f;
            store(to + 4, old ? c.old_x : c.x);
            store(to + 8, old ? c.old_y : c.y);
        }
    }
}

}  // namespace

void r3d_set_sr2_rain(bool enhanced) { g_enhanced = enhanced; }
void r3d_sr2_rain_new_race() { g_new_race = true; }
float r3d_sr2_rain_level() { return g_level; }
float r3d_sr2_wetness() { return g_wet_now; }

bool r3d_sr2_take_thunder(R3DThunder& out) {
    std::lock_guard<std::mutex> lock(g_thunder_mutex);
    if (g_thunder.empty()) return false;
    out = g_thunder.front();
    g_thunder.erase(g_thunder.begin());
    return true;
}

void r3d_sr2_rain(R3DScene& out, const std::vector<std::vector<R3DInstance>>& instances) {
    std::fill(std::begin(out.rain), std::end(out.rain), 0.0f);
    std::fill(std::begin(out.storm), std::end(out.storm), 0.0f);
    std::fill(std::begin(out.bolt), std::end(out.bolt), 0.0f);   // (the scenes are used again: a lightning's glow would stay)
    for (auto& cars : out.wet_car) std::fill(std::begin(cars), std::end(cars), 0.0f);
    if (!g_enhanced) {
        reset();
        return;
    }
    int steps = g_last_frame ? int(std::clamp<int64_t>(int64_t(out.frame) - int64_t(g_last_frame), 0, 8)) : 1;
    g_last_frame = out.frame;
    const float dt = FRAME_S * float(steps);
    int copies = take_out_drops(out, instances);
    // SR2_RAIN=0..1[,S]: debugging aid, raining this hard whatever the game does, a near lightning every S seconds
    static const char* force = getenv("SR2_RAIN");
    static const float every = force && strchr(force, ',') ? float(atof(strchr(force, ',') + 1)) : 0.0f;
    if (force) copies = int(atof(force) * FULL_COPIES + 0.5);

    int world = -1;
    for (size_t i = 0; i < out.viewports.size(); i++)
        if (out.viewports[i].world) world = int(i);
    if (world >= 0) g_world_frame = out.frame;
    const bool new_race = g_new_race.exchange(false);
    if (new_race) g_dry_until = out.frame + 30;   // (the last race's drops may still be on their way here)
    if (new_race || out.frame - g_world_frame > 60) reset();   // (... or another screen)
    if (world < 0) return;
    if (g_storm_age < 0 && copies && out.frame >= g_dry_until) {
        g_storm_age = 0;
        g_next_strike = 5.0f;
        // From ahead, a little to the side: where it is seen coming
        const float* ax = out.viewports[size_t(world)].world_axes;
        float x = -ax[2] + 0.45f * ax[0], z = -ax[8] + 0.45f * ax[6], l = std::max(std::sqrt(x * x + z * z), 1e-4f);
        g_front[0] = x / l, g_front[1] = z / l;
    } else if (g_storm_age >= 0) {
        g_storm_age += dt;
    }
    auto smooth = [](float t) { t = std::clamp(t, 0.0f, 1.0f); return t * t * (3.0f - 2.0f * t); };
    float cover = std::clamp(g_storm_age / CLOUDS_S, 0.0f, 1.0f);
    float target = g_storm_age < RAIN_FROM_S ? 0.0f : 0.06f + 0.94f * smooth((g_storm_age - RAIN_FROM_S) / (RAIN_FULL_S - RAIN_FROM_S));
    if (force) cover = copies ? 1.0f : 0.0f, target = std::min(float(copies) / FULL_COPIES, 1.0f);
    const float shade = smooth(cover);   // how much of the sun is behind them
    auto ease = [&](float& v, float to, float seconds) { v += (to - v) * (1.0f - std::exp(-dt / seconds)); };
    ease(g_rain, target, 1.5f);
    ease(g_wet, target > 0 ? std::min(0.15f + 1.1f * target, 1.0f) : 0.0f, target > 0 ? 4.0f : 12.0f);
    if (force && g_time < 1.0f) g_rain = target, g_wet = 1.0f;
    if (target == 0 && g_rain < 0.003f) g_rain = 0;
    g_time += dt;   // (float: hours of rain before it shows)
    g_level = g_rain, g_wet_now = g_wet;
    if (g_drop_spray) g_spray.clear(), g_cars.clear(), g_drop_spray = false;

    Pose now;
    {
        const R3DViewport& w = out.viewports[size_t(world)];
        now.cam = load(w.camera), now.x = load(w.world_axes), now.y = load(w.world_axes + 3), now.z = load(w.world_axes + 6);
        now.ok = true;
    }
    if (g_before.ok && steps > 0) {
        V3 v = (now.cam - g_before.cam) * (1.0f / dt);
        if (length(v) < 120.0f) g_eye_vel = g_eye_vel + (v - g_eye_vel) * 0.5f;
        else g_before.ok = false, g_eye_vel = {};   // a cut
    }
    g_strike_age += dt;
    if (g_rain > 0.35f && steps > 0) {
        g_next_strike -= dt;
        if (g_next_strike <= 0) {
            strike(now);
            if (every > 0) g_strike_near = g_strike_power = 1.0f, g_next_strike = every;
        }
    }
    const float flash = flash_at(g_strike_age) * g_strike_power;

    out.rain[0] = g_rain, out.rain[1] = g_wet, out.rain[2] = flash, out.rain[3] = std::fmod(g_time, 1000.0f);
    out.storm[0] = cover, out.storm[1] = shade, out.storm[2] = g_front[0], out.storm[3] = g_front[1];
    out.bolt[0] = std::sin(g_strike_azimuth), out.bolt[1] = std::cos(g_strike_azimuth);
    out.bolt[2] = g_strike_near * flash_at(g_strike_age), out.bolt[3] = g_strike_seed;
    // Under the clouds: much less sun, a little more light from the sky, white all over; and the lightning's
    for (R3DViewport& v : out.viewports) {
        bool car = v.opaque_count && v.opaque_first < out.vertices.size() && (out.vertices[v.opaque_first].flags & R3D_CAR);
        bool ours = v.build_index == out.viewports[size_t(world)].build_index;   // (the world and the dust)
        if (!car && !ours) continue;
        v.sun_intensity *= 1.0f - 0.62f * shade;
        v.ambient = v.ambient * (1.0f + 0.12f * shade) + 0.75f * flash;
    }

    {
        std::vector<Car> cars = find_cars(out, instances, now);
        follow_cars(cars, dt);
        g_cars.swap(cars);
        tell_cars(out);
        if (steps > 0) {
            for (Spray& s : g_spray) {
                s.before = s.p;
                for (int k = 0; k < steps; k++) step_spray(s, FRAME_S);
            }
            g_spray.erase(std::remove_if(g_spray.begin(), g_spray.end(), [](const Spray& s) { return s.age >= s.life; }), g_spray.end());
            for (Car& c : g_cars) throw_spray(c, dt, g_wet);
        }
    }
    if (g_rain > 0 || !g_spray.empty()) {
        const size_t from = out.vertices.size();
        draw_spray(now, g_before, out.vertices);
        draw(now, g_before, out.viewports[size_t(world)], out.vertices);
        if (out.vertices.size() > from) {
            // Drawn after all of the world's priority, as the dust is (r3d_dust.cpp)
            R3DViewport own = out.viewports[size_t(world)];
            own.world = false;
            own.opaque_first = own.trans_first = uint32_t(from);
            own.opaque_count = 0;
            own.trans_count = uint32_t(out.vertices.size() - from);
            own.back_first = own.back_count = 0;
            own.scroll_fog = 0;
            size_t at = size_t(world) + 1;
            while (at < out.viewports.size() && out.viewports[at].priority == own.priority) at++;
            out.viewports.insert(out.viewports.begin() + ptrdiff_t(at), own);
        }
    }
    g_before = now;
}
