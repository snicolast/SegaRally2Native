// ENHANCED force feedback (ffb_model.h).
//
// The game's RAM (docs/game_ram.md; the same car object as pad_rumble.cpp
// and the telemetry):
//   [0x2242B0]  the player's car object
//      +0x00 float x3  position, metres (y up)
//      +0x0C float x3  velocity, metres per game frame (y stays 0)
//      +0x18 s16 x3    pitch, yaw (minus the heading), roll; 65536 = 360 deg
//      +0x24 float x4  each wheel's suspension compression, m (about 0.125 at rest; 0 front left,
//                      1 front right, 2 rear left, 3 rear right) (ENHANCED PLUS)
//      +0x34 float x4  the ground's height under each wheel, m (ENHANCED PLUS)
//      +0x46 u16       the ground under each wheel, a nibble a wheel (0, 1 the front)
//      +0x48 u32       track section
//      +0x64 float x4  wheel speeds, metres per game frame (one speed, the same four times)
//   0x22F394  1 while the car is in the air
//
// The steering. The car is seen as a bicycle: its body slip angle (beta,
// where it goes against where it points), its yaw rate r, and the front axle
// a = 1.25 m ahead of the centre. The front axle goes in the direction
// beta + a r / v; the front wheels point at the steering angle, delta (the
// wheel's -1..1 times LOCK). The difference is the front slip angle, alpha,
// and the tyres' aligning torque turns the wheel to close it: it grows with
// alpha up to the tyre's peak (about 6 degrees on asphalt, more on gravel and
// snow), then falls away as the pneumatic trail goes (the wheel goes light at
// the limit), down to a part that remains, so in a big slide the wheel still
// turns itself into the counter-steer. The weight of the bend (the lateral G
// of the path) stiffens that pull, also lightened past the peak: the wheel
// rests where the front wheels point down their path, and turning it away
// from there is heavier the harder the car corners.
//
// The game's axes (measured in a scripted headless race, SR2_FFB_LOG): the
// car's forward is (sin h, cos h) in (x, z), h the heading (minus the yaw
// word): the velocity's direction matched the heading on every straight
// with x that way round, never with it mirrored. Steering right turns h up
// (+0.49 of the wheel: +1.2..2.0 rad/s), with the path bending right (+G).
// So angles in h's sense are already in the steering's: + is right.
// SR2_FFB_LOG prints the parts every frame of a race.
#include "ffb_model.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "game_ram.h"
#include "inputs.h"
#include "ppc_rt.h"

namespace {

constexpr float HZ = 60.0f;   // the game's frames a second (its m/frame)
constexpr float G = 9.81f;
constexpr float PI = 3.14159265f;
constexpr float LOCK = 0.40f;     // the front wheels' angle at full lock, rad (about 23 degrees)
constexpr float A_FRONT = 1.25f;  // centre of the car to the front axle, m
// Which nibble of the ground word is the left wheel: 0 and 2 (+1) or 1 and 3 (-1).
// A reading of the code, not checked in a race
constexpr int LEFT_EVEN = 1;

float wrap(float a) {
    while (a > PI) a -= 2 * PI;
    while (a < -PI) a += 2 * PI;
    return a;
}
float smooth(float lo, float hi, float x) {
    float t = std::clamp((x - lo) / (hi - lo), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}
float sgn(float x) { return x < 0 ? -1.0f : 1.0f; }

// The ground under each wheel (car +0x46, a nibble a wheel), with the game's own two tables
// for it, read from the ROM: the grip it gives the tyres (0x135504) and the noise it puts
// into the arcade wheel's force (0x1354CC). Seen in races (SR2_FFB_LOG): Mountain 0 (54%),
// 2 and 3; Desert 2 (54%) and 6 (31%); Snowy C and D (64%), A and B (35%)
struct Ground {
    float mu;      // the game's grip
    float noise;   // the game's wheel noise
};
const Ground GROUND[16] = {
    {1.0f, 500},   {0.9f, 500},     // 0, 1 asphalt
    {0.7f, 10000}, {0.7f, 10000},   // 2, 3 gravel, dirt
    {0.8f, 80},    {0.8f, 80},      // 4, 5 smooth
    {0.6f, 12000}, {0.6f, 12000},   // 6, 7 the roughest (Desert's sand and ruts)
    {1.0f, 400},   {1.0f, 400},     // 8, 9 hard (concrete, the bridge's planks)
    {0.3f, 2000},  {0.5f, 2000},    // A, B ice, snow
    // C, D: Snowy's dirt and gravel (the game's noise 3000; given gravel's, as they should
    // feel like the Desert's gravel)
    {0.8f, 10000}, {0.7f, 10000},
    {1.0f, 500},   {1.0f, 500}};    // (not in the tables)
// From them: how rough (0..1; the noise's square root, so asphalt is a fifth of gravel),
// where the tyre's pull peaks (later on slippery ground: it feels floaty), and the drag
float rough(const Ground& g) { return std::sqrt(g.noise / 12000.0f); }
// Snow and ice (A, B): lighter and duller (no sharp vibration, a soft wander)
bool snow(int type) { return type == 10 || type == 11; }
float peak_of(const Ground& g) { return 0.08f + 0.14f * (1.0f - g.mu); }

}  // namespace

FfbOut FfbModel::step(const FfbCar& car, const FfbTuning& t) {
    FfbOut out;
    parts = Parts{};
    const float speed = std::sqrt(car.vx * car.vx + car.vz * car.vz);
    parts.speed = speed;
    if (!have_) {
        have_ = true;
        heading_ = car.heading, y_ = car.y, pitch_ = car.pitch, roll_ = car.roll;
        path_ = std::atan2(car.vx, car.vz);
        for (int i = 0; i < 8; i++) hvx_[i] = car.vx, hvz_[i] = car.vz;
        load_ = car.in_air ? 0.0f : 1.0f;
        return out;
    }
    frames_++;

    // Rates, rad/s, smoothed (the game's velocity jitters from frame to frame)
    const float yaw_raw = wrap(car.heading - heading_) * HZ;
    yaw_rate_ += 0.5f * (yaw_raw - yaw_rate_);
    const float path = std::atan2(car.vx, car.vz);   // the direction the car goes
    if (speed > 2.0f) path_rate_ += 0.3f * (std::clamp(wrap(path - path_) * HZ, -6.0f, 6.0f) - path_rate_);
    else path_rate_ = 0;

    const float vy = (car.y - y_) * HZ;
    const float pitch_rate = wrap(car.pitch - pitch_) * HZ, roll_rate = wrap(car.roll - roll_) * HZ;
    const float jolt_v = frames_ >= 2 ? vy - vy_ : 0.0f;               // m/s per frame
    const float jolt_roll = frames_ >= 2 ? roll_rate - roll_rate_ : 0.0f;   // rad/s per frame
    const float jolt_pitch = frames_ >= 2 ? pitch_rate - pitch_rate_ : 0.0f;
    heading_ = car.heading, path_ = path, y_ = car.y, vy_ = vy;
    pitch_ = car.pitch, roll_ = car.roll, pitch_rate_ = pitch_rate, roll_rate_ = roll_rate;

    seed_ = seed_ * 1664525u + 1013904223u;
    const float rnd = float(seed_ >> 8) / float(1 << 24) * 2.0f - 1.0f;   // -1..1
    const float road = 2.0f * t.road;   // (ROAD FEEL's 50% as the parts are written)
    const float pace = std::min(1.0f, speed / 20.0f);

    // The ground under each wheel
    const Ground* gw[4];
    for (int w = 0; w < 4; w++) gw[w] = &GROUND[(car.ground >> (4 * w)) & 15];
    int snowy = 0;
    for (int w = 0; w < 4; w++) snowy += snow((car.ground >> (4 * w)) & 15);
    const float snow_part = float(snowy) / 4.0f;
    const float mu = 0.5f * (gw[0]->mu + gw[1]->mu) * (1.0f - 0.35f * snow_part);
    const float peak = 0.5f * (peak_of(*gw[0]) + peak_of(*gw[1]));

    // The front wheels' load: gone in the air, back over a few frames on landing
    if (car.in_air) load_ *= 0.6f;
    else load_ += 0.15f * (1.0f - load_);

    // ENHANCED PLUS: the suspension and the ground under each wheel (the car object's +0x24 and +0x34,
    // measured in Supermodel's agent mode: the four wheel speeds are one speed, the same four times, but
    // these are each wheel's own; 0 and 2 the left, from where the ground heights fall on the course).
    // The game moves no weight under braking (its body does not pitch): what they give is the ground's
    const float susp_front = 0.5f * (car.susp[0] + car.susp[1]);
    if (t.plus && !plus_have_) {
        plus_have_ = true, susp_avg_ = susp_front, camber_ = 0;
        for (int w = 0; w < 4; w++) susp_[w] = car.susp[w];
    }

    // The front wheels against the car's speed: locked (braking), spinning
    const float front = 0.5f * (std::fabs(car.wheel[0]) + std::fabs(car.wheel[1]));
    float fastest = 0;
    for (float w : car.wheel) fastest = std::max(fastest, std::fabs(w));
    const float lock = speed > 5.0f && !car.in_air ? std::clamp((0.85f - front / speed) / 0.5f, 0.0f, 1.0f) : 0.0f;
    const float spin = !car.in_air && car.gas > 0.3f ? std::clamp((fastest - speed - 2.0f) / 10.0f, 0.0f, 1.0f) : 0.0f;
    parts.lock = lock, parts.spin = spin;

    float force = 0;
    float sat_force = 0;   // the aligning part as it goes into the force (ENHANCED PLUS: with the front's load)
    {
        const float beta = speed > 3.0f ? wrap(path - car.heading) : 0.0f;
        const float r = yaw_rate_;
        const float lat_g = std::clamp(speed * path_rate_ / G, -2.5f, 2.5f);
        const float front_dir = std::clamp(beta + A_FRONT * r / std::max(speed, 3.0f), -1.2f, 1.2f);
        const float alpha = car.steer * LOCK - front_dir;
        parts.beta = beta, parts.yaw_rate = r, parts.lat_g = lat_g, parts.alpha_front = alpha;

        // The tyre: aligning torque against the front slip angle, and the trail left
        const float a = std::fabs(alpha);
        const float f = a < peak ? std::sin(0.5f * PI * a / peak) : 0.4f + 0.6f * std::exp(-(a - peak) / 0.25f);
        const float trail = a < peak ? 1.0f : 0.35f + 0.65f * std::exp(-(a - peak) / 0.15f);
        const float sat = -sgn(alpha) * f * 0.55f;
        // (the bend's weight stiffens the same pull: none when the front wheels
        // point down their path, as with the counter-steer just right in a drift)
        const float corner = -sgn(alpha) * std::min(1.0f, std::fabs(lat_g) / 1.3f) * std::min(1.0f, a / peak) * trail * 0.45f;
        // Strength: none standing, growing with speed; lighter on loose ground,
        // with the fronts locked, and when the car is going sideways or backwards
        const float sf = smooth(1.0f, 14.0f, speed) * (0.75f + 0.25f * std::min(1.0f, speed / 40.0f));
        const float spinning = 1.0f - smooth(1.2f, 1.6f, std::fabs(beta));
        // (the steering's weight as the game's grip: ice half of asphalt)
        const float scale = (0.3f + 0.7f * mu) * sf * load_ * spinning * (1.0f - 0.6f * lock) * t.sat;
        sat_ += 0.6f * ((sat + corner) * scale - sat_);
        parts.sat = sat * scale, parts.corner = corner * scale;
        sat_force = sat_;
        if (t.plus) {
            // ENHANCED PLUS: the front's load, its suspension against its last second's: heavier into
            // a dip or a compression, lighter over a crest (1.7 cm a typical change in a Desert run, 3.7
            // a strong one: 14 and 30 %)
            const float front_load = std::clamp(1.0f + 16.0f * t.plus_load * (susp_front - susp_avg_), 0.65f, 1.45f);
            susp_avg_ += (susp_front - susp_avg_) / 60.0f;
            parts.front_load = front_load;
            sat_force = sat_ * front_load;
        }
        force += sat_force;
    }

    // Centring at low speed, where the tyres align nothing
    // (none in the air either, as the road's force below: the wheel light as a feather)
    parts.centre = -car.steer * t.centre * 0.9f * (1.0f - smooth(2.0f, 12.0f, speed)) * load_;
    force += parts.centre;

    // The surface, from the four wheels, in two layers as strong as the game's own noise for
    // it: a wander about 5 times a second (stones and ruts nudging the wheel), and a vibration
    // quicker with the speed (4 to 15 a second)
    float texture = 0;
    for (int w = 0; w < 4; w++) texture += 0.25f * rough(*gw[w]);
    if (frames_ % 6 == 0) wander_to_ = rnd;
    wander_ += 0.25f * (wander_to_ - wander_);
    phase_ += std::clamp(speed * 0.4f, 4.0f, 15.0f) / HZ;
    if (phase_ >= 1.0f) phase_ -= 1.0f;
    const float vib = phase_ < 0.5f ? 1.0f : -1.0f;
    float surface = (0.12f * (1.0f + 0.3f * snow_part) * wander_ + 0.07f * (1.0f - 0.8f * snow_part) * vib) * texture * pace;
    const uint32_t s = car.section;
    const int g0 = car.ground & 15, g1 = (car.ground >> 4) & 15;
    const bool bridge = (g0 == 2 || g1 == 2) && ((s >= 0x1C && s <= 0x21) || (s >= 0x94 && s <= 0x98));
    if (bridge) {   // a knock on 2 frames of 5, every other one to the other side
        surface += ((plank_ % 5) < 2 ? 0.12f : 0.0f) * ((plank_ / 5) % 2 ? 1.0f : -1.0f) * pace;
        plank_++;
    }
    else plank_ = 0;
    parts.surface = surface * road * load_;   // (gone in the air, the wheels off the ground)
    force += parts.surface;

    // The tug of the draggier side (one side's wheels on gravel or in the mud)
    // (drag: what grip a wheel's ground lacks)
    const float left = 2.0f - gw[LEFT_EVEN > 0 ? 0 : 1]->mu - gw[LEFT_EVEN > 0 ? 2 : 3]->mu;
    const float right = 2.0f - gw[LEFT_EVEN > 0 ? 1 : 0]->mu - gw[LEFT_EVEN > 0 ? 3 : 2]->mu;
    parts.drag = 0.5f * (right - left) * 0.15f * pace * load_ * road;
    force += parts.drag;

    if (t.plus) {
        // ENHANCED PLUS: the side slope (the left wheels' ground less the right's over the track, 1.5 m;
        // + falls to the right): the car runs downhill and the wheel drifts that way (+ the right).
        // A wheel over no ground (off the course's mesh, past a ditch's edge) has its ground about 10 m
        // under the car: that axle is left out. In a bend banked towards its inside, the banking carries
        // the car round: as much of it as the bend's lateral G uses pulls half (an off-camber bend,
        // falling to the outside, all of it). Smoothed, so a bump under one wheel is the kick below.
        // About 0.1 a typical straight in the four courses' runs, 0.3 (the most) a ditch
        auto ground_ok = [&](int w) { return car.ground_y[w] > car.y - 3.0f; };
        float across = 0;
        int axles = 0;
        for (int a = 0; a < 4; a += 2)
            if (ground_ok(a) && ground_ok(a + 1)) across += car.ground_y[a] - car.ground_y[a + 1], axles++;
        float slope = axles ? across / float(axles) / 1.5f : camber_ / 1.8f;
        if (slope * parts.lat_g > 0) slope -= 0.5f * sgn(slope) * std::min(std::fabs(slope), std::fabs(parts.lat_g));
        camber_ += 0.15f * (std::clamp(slope * 1.8f, -0.3f, 0.3f) - camber_);
        parts.camber = camber_ * pace * load_ * 2.0f * t.plus_slope;
        force += parts.camber;
        // A bump under one front wheel: its suspension compressing faster than the other's kicks the
        // wheel to its side (7 mm a frame more typical, 13 strong: 0.11 and 0.2)
        const float dl = car.susp[0] - susp_[0], dr = car.susp[1] - susp_[1];
        parts.kick = std::clamp(-15.0f * (dl - dr), -0.35f, 0.35f) * std::min(1.0f, 0.3f + speed / 15.0f) * 2.0f * t.plus_kicks * load_;
        force += parts.kick;
        // A landing (the frames of ENHANCED's thump): the wheels come down one after the other, their
        // suspension compressing again over a few frames (measured on Desert's and Mountain's jumps: a
        // left front first, 1-2 cm a frame ahead of the right; a rear first). A front wheel down first kicks
        // the wheel to its side; the fronts down ahead of the rears (nose first) make the thump harder
        if (landed_ >= 0 && landed_ <= 8) {
            const float drear = (car.susp[2] - susp_[2]) + (car.susp[3] - susp_[3]);
            nose_ = std::max(nose_, std::clamp(((dl + dr) - drear) / 0.02f, 0.0f, 1.0f));
            parts.land = (std::clamp(-20.0f * (dl - dr), -0.4f, 0.4f) + nose_ * thump_ * ((landed_ / 3) & 1 ? -1.0f : 1.0f)) * t.impacts;
            force += parts.land;
        } else nose_ = 0;
        for (int w = 0; w < 4; w++) susp_[w] = car.susp[w];
    }

    // Bumps: the roll's jolts kick the wheel to their side, the vertical ones shake it
    bump_ = 0.6f * bump_ + std::clamp(jolt_roll / 0.6f, -1.0f, 1.0f) * 0.5f;
    const float vertical = std::min(1.0f, std::fabs(jolt_v) / 0.6f + std::fabs(jolt_pitch) / 1.2f);
    // (gone in the air: the body still rolls and pitches there, with nothing on the ground to kick the wheel)
    parts.bump = (0.22f * bump_ + 0.12f * vertical * (frames_ & 1 ? 1.0f : -1.0f)) * std::min(1.0f, 0.3f + speed / 15.0f) * road * load_;
    force += parts.bump;

    // The wheels: a judder with the fronts locked, a squirm with them spinning
    parts.wheels = (0.06f * lock * ((frames_ >> 1) & 1 ? 1.0f : -1.0f) + 0.05f * spin * rnd) * road;
    force += parts.wheels;

    // Impacts, read as the OGS telemetry reads them (telemetry_ogs.cpp, checked on
    // recordings): the game's crashes are soft, so two ways over the last 6 frames.
    //  - the velocity changing by more than driving does (its jitter alone faked 14 m/s in a
    //    steering flick at 62 m/s; walls 28-33)
    //  - the speed dropping with the brake off: suddenly from 4 m/s2, whatever came before
    //    from 15 (driving loses at most 2-3). A Desert run (SR2_FFB_LOG): a landing on the
    //    rough sideways lost 61 -> 38 m/s at about 60 m/s2 with the velocity never changing
    //    more than 7 m/s in 0.1 s
    //  - another car coming inside the player's (ffb_model_frame)
    // (more than 15 m/s changed in ONE frame is the game resetting the car, as at the finish
    // or on quitting, not a crash: the history starts again)
    {
        const int last = (frames_ - 1) & 7;
        if (frames_ >= 2 && std::hypot(car.vx - hvx_[last], car.vz - hvz_[last]) > 15.0f) {
            for (int i = 0; i < 8; i++) hvx_[i] = car.vx, hvz_[i] = car.vz;
            for (float& v : hsp_) v = speed;
        }
    }
    const int old = (frames_ + 2) & 7;
    const float dx = car.vx - hvx_[old], dz = car.vz - hvz_[old];
    hvx_[frames_ & 7] = car.vx, hvz_[frames_ & 7] = car.vz;
    const float dv6 = frames_ >= 8 ? std::sqrt(dx * dx + dz * dz) : 0.0f;
    hsp_[frames_ & 15] = speed;
    float slow = 0, lost = 0, lost_before = 0, slow_then = 0;
    if (frames_ >= 13) {
        lost = hsp_[(frames_ - 6) & 15] - speed;
        lost_before = hsp_[(frames_ - 12) & 15] - hsp_[(frames_ - 6) & 15];
        slow = lost * HZ / 6.0f;   // m/s2 of speed lost
        slow_then = (hsp_[(frames_ - 9) & 15] - hsp_[(frames_ - 3) & 15]) * HZ / 6.0f;   // the same, 3 frames ago
    }
    const bool sudden = lost > 2.0f * std::max(lost_before, 0.0f) + 0.15f;
    // (the sudden ones from 6 m/s2 and 15 m/s here: a wheel kick is felt more than a telemetry
    // event, and wiggling through the mud slowly made 4-5 m/s2 dips)
    // (the brake let go for 0.2 s: the 6 frames looked back over still held the braking, and going
    // from the brake back to the accelerator gave a jolt)
    brake_off_ = car.brake < 0.3f ? brake_off_ + 1 : 0;
    // With the brake down, the braking itself is no hit: the brakes alone reached 37 m/s2, steady
    // (straight or in a bend). A wall met braking adds a sudden slowing on top (37 -> 42-68 within
    // a few frames, the game playing its wall hit sound): that rise, with the sound, or past
    // anything the brakes do
    wall_ago_ = car.wall_sound ? 0 : std::min(wall_ago_ + 1, 1000);
    const float rise = slow - slow_then;
    const bool braking = brake_off_ < 12;
    // And with the brake off too, the game's sound decides: sliding sideways on ice through a
    // hairpin, gas down, scrubbed 20-34 m/s2 for over a second with no sound, and was felt as a
    // crash all the way round. With no sound only what nothing but a crash does (over 48, rising)
    const bool heard = wall_ago_ <= 8;
    const bool past = rise > 4.0f && slow > 48.0f;
    const bool slowing = !car.in_air && (braking ? (rise > 4.0f && slow > 20.0f && heard) || past
                                                 : ((slow > 15.0f || (slow > 6.0f && sudden && speed > 15.0f)) && heard) || past);
    const float l_vec = dv6 > 14.0f ? std::clamp((dv6 - 14.0f) / 14.0f, 0.2f, 1.0f) : 0.0f;
    // (braking, as hard as the slowing past the brakes' own)
    const float l_slow = !slowing ? 0.0f
                         : braking ? std::clamp((slow - 25.0f) / 40.0f, 0.3f, 1.0f)
                                   : std::clamp((slow - 4.0f) / 31.0f, 0.2f, 1.0f);
    const float l_car = car.contact > 0 ? std::clamp(0.2f + 0.8f * car.contact / 20.0f, 0.2f, 1.0f) : 0.0f;
    // The game's own wall contact: a touch that neither slows the car much nor plays a sound (a
    // scrape, a tap, the tail clipping a wall out of a bend: in a Riviera race 10 of 36 touches were
    // felt little or not at all). Its push is 0.005-0.015 m a frame scraping, 0.02-0.035 a tap, up
    // to 0.1 a crash; across the car (+ the right) it is the side the wall shoves it, away from the
    // wall. A touch's first frames (after 0.2 s with none) are a hit, as hard as the push
    const float wall = std::hypot(car.wall_px, car.wall_pz);
    const float wall_across = car.wall_px * std::cos(car.heading) - car.wall_pz * std::sin(car.heading);
    const bool walled = wall > 0.002f;
    if (walled && wall_free_ >= 12) wall_free_ = -4;   // (a touch's first 4 frames: its push builds)
    const float l_wall = walled && wall_free_ < 0 ? std::clamp(0.3f + 10.0f * wall, 0.3f, 1.0f) : 0.0f;
    wall_free_ = walled ? std::min(wall_free_ + 1, 0) : std::min(wall_free_ + 1, 1000);
    const float hit = std::max({l_vec, l_slow, l_car, l_wall});
    parts.dv6 = dv6, parts.slow = slow, parts.hit = hit, parts.wall = wall;
    // (the yaw rate 6 frames ago: a hit swings the nose)
    const float dr = yaw_rate_ - hr_[old];
    hr_[frames_ & 7] = yaw_rate_;
    if (cool_ > 0) cool_--;
    else last_hit_ = 0;
    if (hit > 0 && (cool_ == 0 || hit > last_hit_ + 0.25f)) {
        // A pull away from what hit the car (+ the right). Another car: away from its side.
        // Else the way the car was pushed (the change of velocity across it); a wall met nearly
        // head on or glancing pushes it little sideways, but swings its nose, and the front
        // wheels go the same way; straight on, either way
        const float h = car.heading;
        const float across = dx * std::cos(h) - dz * std::sin(h);
        // (a wall pushing the car: its push, the surest side)
        const float side = l_car >= hit && car.contact_side != 0 ? -car.contact_side
                           : walled && std::fabs(wall_across) > 0.3f * wall ? sgn(wall_across)
                           : std::fabs(across) > 1.5f         ? sgn(across)
                           : std::fabs(dr) > 0.2f             ? sgn(dr)
                                                              : ((frames_ & 1) ? 1.0f : -1.0f);
        impact_side_ = side;
        impact_target_ = side * (0.45f + 0.85f * hit);
        // (another car: half again as strong, felt short of what the hit looked)
        if (l_car >= hit) impact_target_ *= 1.5f;
        impact_hold_ = 18 + int(24.0f * hit);   // held 0.3..0.7 s
        jolt_frames_ = 3;
        rattle_ = std::max(rattle_, hit);
        last_hit_ = hit;
        cool_ = 60;   // (one crash is one pull for 1 s, unless it gets much harder)
    }
    // The pull: in over 2-3 frames, held, then let go over about 0.5 s
    if (impact_hold_ > 0) {
        impact_ += 0.5f * (impact_target_ - impact_);
        impact_hold_--;
    } else {
        impact_ *= 0.92f;
    }
    // ... and while the car keeps losing speed (ploughing on) or the wall keeps pushing it
    // (scraping along it), a pull to the same side with a judder (a wall's: less slow, leant on
    // at 11 m/s it pulled 0.5 all along)
    const float l_scrape = walled ? std::clamp(0.35f + 10.0f * wall, 0.35f, 0.8f) * std::clamp(speed / 30.0f, 0.3f, 1.0f) : 0.0f;
    scrape_ = std::max({scrape_ * 0.85f, l_slow, l_scrape});
    if (walled && std::fabs(wall_across) > 0.3f * wall) impact_side_ = sgn(wall_across);
    if (scrape_ < 0.01f) impact_side_ = 0;
    // A landing: a thump that rings down at about 10 Hz (3 frames each way) over about a
    // quarter of a second, as hard as the flight was long
    if (car.in_air) air_++;
    else {
        if (air_ >= 6) thump_ = std::max(thump_, std::clamp(float(air_) / 25.0f, 0.5f, 1.0f)), landed_ = 0;
        air_ = 0;
    }
    float thump = 0;
    if (landed_ >= 0) {
        thump = thump_ * ((landed_ / 3) & 1 ? -1.0f : 1.0f);
        thump_ *= 0.88f;
        if (++landed_ > 18 || thump_ < 0.02f) landed_ = -1, thump_ = 0;
    }
    const float alt2 = (frames_ >> 1) & 1 ? 1.0f : -1.0f;
    // The jolt: a hit landing, sharp, before the pull has built (the pull alone, in under the
    // steering's own force, was not felt in a practice run: -0.6 against +0.25 of aligning)
    float jolt = 0;
    if (jolt_frames_ > 0) {
        jolt = impact_target_ * (jolt_frames_ == 3 ? 0.8f : 0.5f);
        jolt_frames_--;
    }
    // ... and while it pulls, the steering's own force halved: the car shoved, its tyres scrubbing
    if (impact_hold_ > 0) force -= 0.5f * sat_force;
    parts.impact = (jolt + impact_ + 0.25f * rattle_ * alt2 + scrape_ * (0.45f * impact_side_ + 0.2f * alt2) + 1.6f * thump) * t.impacts;
    force += parts.impact;
    rattle_ *= 0.85f;
    if (std::fabs(impact_) < 0.01f && impact_hold_ == 0) impact_ = 0;
    if (rattle_ < 0.01f) rattle_ = 0;
    if (scrape_ < 0.01f) scrape_ = 0;

    // ENHANCED PLUS: the tyres sliding on tarmac judder (as the Sega Rally 1 FFB mod's, there a 35 Hz square
    // wave: here the force goes once a frame, so every other frame, 30 Hz): from a 5 degree slide, full from 16,
    // fading out as the car turns backwards; the wheels on asphalt or concrete only, growing with speed; none in
    // the air. It goes on through hits (cut while a wall's pull faded, it was gone for up to 1.7 s), and fades
    // only from 90 degrees (rotating a hairpin at full lock it went)
    if (t.plus) {
        int tarmac = 0;
        for (int w = 0; w < 4; w++) {
            const int g = (car.ground >> (4 * w)) & 15;
            tarmac += g == 0 || g == 1 || g == 8 || g == 9;
        }
        const float deg = std::fabs(parts.beta) * 180.0f / PI;
        const float spinning = 1.0f - smooth(1.6f, 2.4f, std::fabs(parts.beta));
        const float target = car.in_air ? 0.0f
            : 0.5f * t.plus_slide * std::clamp((deg - 5.0f) / 11.0f, 0.0f, 1.0f) * spinning * (0.5f + 0.5f * pace) * (tarmac / 4.0f) * load_;
        slide_ += 0.15f * (target - slide_);
        if (slide_ < 0.002f && target == 0.0f) slide_ = 0;
        parts.slide = slide_ * (frames_ & 1 ? 1.0f : -1.0f);
        // (room left for it: a wall's pull past full force clipped both halves to 1, and it went in the hit;
        // the pull still reaches full force every other frame)
        force = std::clamp(force, slide_ - 1.0f, 1.0f - slide_) + parts.slide;
    } else {
        slide_ = 0;   // (PLUS switched off in a slide: its rumble must not stay)
    }

    out.force = std::clamp(force, -1.0f, 1.0f);
    out.load = load_;
    out.shake = std::clamp(std::max({hit, rattle_, scrape_, thump_, texture * pace * t.road, 0.5f * lock, 0.3f * spin, slide_}), 0.0f, 1.0f);
    return out;
}

// ---- on the game's RAM ----

namespace {

float rdf(uint32_t a) {
    uint32_t u = rd32(a);
    float f;
    memcpy(&f, &u, 4);
    return std::isfinite(f) ? f : 0.0f;
}

FfbModel g_model;
// The game's collision sounds since the last frame: 1 another car, 2 a wall or the scenery
int g_sounds = 0;
bool g_model_fresh = true;   // the model was reset: a new race
bool g_model_fresh_delay = true;

}  // namespace

void ffb_game_sound(uint8_t status, uint8_t d1, uint8_t d2) {
    if (status != 0xA0 || d1 != 0x14) return;
    // (04..07 another car, by the side 0x2242E0 gives; 00..03 a wall, by the corners: fn_0003239C, fn_0002FBFC;
    // 08 a sign knocked, played by its task fn_000635C0 alone: no hit)
    if (d2 == 0x08) return;
    g_sounds |= d2 >= 0x04 && d2 <= 0x07 ? 1 : 2;
}

bool ffb_model_frame(const FfbTuning& t, FfbOut& out, unsigned long long frame_no, bool attract) {
    using namespace game_ram;
    static const bool log = getenv("SR2_FFB_LOG") != nullptr;
    const uint32_t car = rd32(PLAYER_CAR);
    const bool racing = !attract && rd32(SEQUENCE) == 1 && rd32(PHASE) == 1 && car != 0 && car < 0x800000 &&
                        int32_t(rd32(G_CAR_STATUS)) == 1;
    const int sounds = g_sounds;
    g_sounds = 0;
    if (!racing) {
        g_model.reset();
        g_model_fresh = true;
        g_model_fresh_delay = true;
        return false;
    }
    constexpr float ANGLE = 2.0f * PI / 65536.0f;
    FfbCar c;
    c.racing = true;
    c.vx = rdf(car + 0x0C) * HZ;
    c.vz = rdf(car + 0x14) * HZ;
    c.y = rdf(car + 0x04);
    c.pitch = float(int16_t(rd16(car + 0x18))) * ANGLE;
    c.heading = -float(int16_t(rd16(car + 0x1A))) * ANGLE;
    c.roll = float(int16_t(rd16(car + 0x1C))) * ANGLE;
    for (int w = 0; w < 4; w++) {
        float v = rdf(car + 0x64 + 4 * w) * HZ;
        c.wheel[w] = std::fabs(v) < 200.0f ? v : 0.0f;
    }
    c.ground = rd16(car + 0x46);
    c.section = rd32(car + 0x48);
    for (int w = 0; w < 4; w++) c.susp[w] = rdf(car + 0x24 + 4 * w), c.ground_y[w] = rdf(car + 0x34 + 4 * w);
    c.in_air = rd32(IN_AIR) == 1;
    c.steer = std::clamp((float(g_inputs.steer) - 128.0f) / 127.0f, -1.0f, 1.0f);
    c.gas = std::clamp(float(g_inputs.accel) / 255.0f, 0.0f, 1.0f);
    c.brake = std::clamp(float(g_inputs.brake) / 255.0f, 0.0f, 1.0f);
    c.wall_sound = (sounds & 2) != 0;
    // (the push the road's edges give the car this frame: fn_0002F378, its four corners against them)
    constexpr uint32_t WALL_PUSH_X = 0x2242FC, WALL_PUSH_Z = 0x224310;
    c.wall_px = rdf(WALL_PUSH_X), c.wall_pz = rdf(WALL_PUSH_Z);
    // Another car hitting the player's. The cars in view (0x225A30, the OGS telemetry's list:
    // position +0, velocity +0x0C / +0x14) near the player's are followed frame by frame, and a
    // hit is the frame the game's collision pushes the two apart: their closing speed (along the
    // line between them) falling by 2.5 m/s or more in one frame. Firing as soon as a car came
    // within a box (2 m across, 4.5 along) felt early on the wheel: in a Desert championship
    // (SR2_TELEMETRY_LOG traces) a car rear-ended at 22 m/s entered it at 4.4 m and was met at
    // about 3.2; one cutting in from the left entered at 2.6 m across and bounced off at 1.2-1.7
    {
        struct Near {
            uint32_t car = 0;
            float closing = 0;   // last frame's, m/s (+ coming together)
            int cool = 0;        // frames before it can hit again
            bool inside = false; // inside the contact box
        };
        static Near near[16];
        if (g_model_fresh) for (Near& n : near) n = Near{};
        Near next[16];
        int n_next = 0;
        float near_d = 1e9f, near_closing = 0;   // the nearest car, should the sound come with no candidate
        const float px = rdf(car), py = rdf(car + 4), pz = rdf(car + 8);
        const float pvx = rdf(car + 0x0C) * HZ, pvz = rdf(car + 0x14) * HZ;
        const float ch = std::cos(c.heading), sh = std::sin(c.heading);
        const uint32_t count = std::min(rd32(VISIBLE_COUNT), 16u);
        for (uint32_t i = 0; i < count && n_next < 16; i++) {
            const uint32_t r = rd32(VISIBLE_CARS + 4 * i);
            if (r == 0 || r == car || (r & 3) != 0 || r >= RAM_SIZE - 0x40) continue;
            const float rx = rdf(r) - px, ry = rdf(r + 4) - py, rz = rdf(r + 8) - pz;
            const float across = rx * ch - rz * sh, along = rx * sh + rz * ch;   // (+ the right, + ahead)
            // (near enough to touch: a margin past the closest contacts seen, 2.0 across and 3.3 along)
            if (std::fabs(across) >= 2.8f || std::fabs(ry) >= 2.5f || std::fabs(along) >= 5.0f) continue;
            const float d = std::max(0.3f, std::sqrt(rx * rx + rz * rz));
            const float rvx = rdf(r + 0x0C) * HZ - pvx, rvz = rdf(r + 0x14) * HZ - pvz;
            const float closing = -(rx * rvx + rz * rvz) / d;
            if (d < near_d) near_d = d, near_closing = closing;
            // (and, should the velocities not show the bump, coming inside a box the size of the
            // contacts seen: 3.2-3.4 along nose to tail, 1.2-2.0 across)
            Near now{r, closing, 0, std::fabs(across) < 2.1f && std::fabs(along) < 3.5f};
            bool known = false;
            for (const Near& o : near) {
                if (o.car != r) continue;
                known = true;
                now.cool = std::max(0, o.cool - 1);
                const float drop = o.closing - closing;
                const bool pushed = o.closing > 0.5f && drop > 2.5f;
                const bool entered = now.inside && !o.inside;
                if ((pushed || entered) && now.cool == 0) {
                    // how hard: the speed they met at, and how much of it the bump took
                    const float hard = std::max({o.closing, drop, 1.0f});
                    if (hard > c.contact) c.contact = hard, c.contact_side = across >= 0 ? 1.0f : -1.0f, c.contact_pushed = pushed;
                    now.cool = 20;
                    if (log)
                        printf("[ffb] frame %llu car %08X hit on the %s at %.1f across %.1f along, closing %.1f -> %.1f m/s (%s)\n", frame_no, r,
                               across >= 0 ? "right" : "left", across, along, o.closing, closing, pushed ? "pushed apart" : "box");
                }
            }
            // (a car already inside on the race's first frame, or seen first inside, is not a hit)
            if (!known) now.cool = now.inside ? 20 : 0;
            next[n_next++] = now;
        }
        for (int i = 0; i < 16; i++) near[i] = i < n_next ? next[i] : Near{};
        // The game's own car-to-car collision decides (docs/game_ram.md, Collisions). Every frame
        // the player's car touches another, fn_0003239C adds the push the other gives it (from the
        // other car to the player's, x / z) to a pair it decays every frame: 0x22F3B8 / 0x22F3BC
        // = pair * decay (the double at 0xEE0E8) + push * k. What the decay does not explain is
        // this frame's contact, and its direction the side of the other car. (The contact count
        // itself, 0x224908, is cleared again before this runs.) Light touches and cars rubbing side
        // by side included, where the game's car hit sound (A0 14 04) has a threshold and comes
        // once a second at most. The push is the same size whatever the speed: how hard comes from
        // the tracker above (the hit it saw up to 6 frames before, or the nearest car's closing
        // speed), at least a light 1.5 m/s. While the cars stay in contact, a hit again every 20
        // frames (rubbing)
        constexpr uint32_t CAR_PUSH_X = 0x22F3B8, CAR_PUSH_Z = 0x22F3BC, CAR_PUSH_DECAY = 0xEE0E8;
        struct Candidate {
            float contact = 0, side = 0;
            int age = -1;   // -1 none
        };
        static Candidate cand;
        static int contact_cool = 0;
        static float pair_x = 0, pair_z = 0;
        const float now_x = rdf(CAR_PUSH_X), now_z = rdf(CAR_PUSH_Z);
        uint64_t decay_bits = (uint64_t(rd32(CAR_PUSH_DECAY)) << 32) | rd32(CAR_PUSH_DECAY + 4);
        double decay;
        memcpy(&decay, &decay_bits, 8);
        if (!(decay > 0.0 && decay < 1.0)) decay = 0.0;
        const float push_x = now_x - float(pair_x * decay), push_z = now_z - float(pair_z * decay);
        const bool touched = !g_model_fresh && std::fabs(push_x) + std::fabs(push_z) > 2e-4f;
        pair_x = now_x, pair_z = now_z;
        if (g_model_fresh) cand = Candidate{}, contact_cool = 0;
        if (c.contact > 0 && (cand.age < 0 || c.contact > cand.contact)) cand = {c.contact, c.contact_side, 0};
        else if (cand.age >= 0 && ++cand.age > 6) cand = Candidate{};
        c.contact = 0, c.contact_side = 0;
        if (contact_cool > 0) contact_cool--;
        // Not every push is a car's: the course's cones, signs and tyre barriers are in the same
        // collision list (0x225560) as the rival cars (the cones of the start lines and of RIVIERA's
        // mini game among them), the cones and signs with the cars' own type word (0x4005). Told
        // apart by the task each belongs to: a cone's (0x60AC0, its collision object at +0x54), a
        // sign's (0x635C0, +0x50), a tyre barrier's (0x64204, +0x50); a rival car's is 0x33FE8
        // (+0x58). Each of this frame's contacts (0x224908, entries of 32 bytes from 0x22490C, the
        // other's position at +8 / +0x10) is matched to the nearest object of the list: only these,
        // none of it felt (docs/game_ram.md, Collisions)
        auto course_object = []() {
            constexpr uint32_t CONTACTS = 0x224908, CONTACT_ENTRIES = 0x22490C, COLLISION_LIST = 0x225560;
            const uint32_t n = std::min(rd32(CONTACTS), 8u);
            if (n == 0) return false;
            for (uint32_t e = 0; e < n; e++) {
                const float x = rdf(CONTACT_ENTRIES + 32 * e + 8), z = rdf(CONTACT_ENTRIES + 32 * e + 0x10);
                float best = 1e9f;
                bool object = false;
                for (uint32_t i = 0; i < 256; i++) {
                    const uint32_t o = rd32(COLLISION_LIST + 4 * i);
                    if (o < 0x100 || o >= RAM_SIZE - 0x20 || (o & 3) != 0) break;
                    const float dx = rdf(o + 8) - x, dz = rdf(o + 0x10) - z, d = dx * dx + dz * dz;
                    if (d < best)
                        best = d, object = rd32(o - 0x54) == 0x60AC0 || rd32(o - 0x50) == 0x635C0 || rd32(o - 0x50) == 0x64204;
                }
                // (a knocked cone flies on with the car: its object is a frame on, 0.4-1 m away at 30-45 m/s and
                // more faster; a car's contact is nearest its own object anyway)
                if (!object || best > 9.0f) return false;   // a car, or not known: a hit
            }
            return true;
        };
        if (touched && contact_cool == 0 && course_object()) {
            if (log) printf("[ffb] frame %llu contact with a cone, sign or tyre barrier: not felt\n", frame_no);
        } else if (touched && contact_cool == 0) {
            // the other car is on the side the push comes from
            const float push_across = push_x * ch - push_z * sh;   // (+ to the right)
            c.contact = std::max({cand.age >= 0 ? cand.contact : 0.0f, near_d < 6.0f ? near_closing : 0.0f, 1.5f});
            c.contact_side = push_across > 0 ? -1.0f : 1.0f;
            contact_cool = 20;
            if (log)
                printf("[ffb] frame %llu car contact: push %+.4f %+.4f -> on the %s, %.1f m/s (%s)\n", frame_no, push_x, push_z,
                       c.contact_side > 0 ? "right" : "left", c.contact, cand.age >= 0 ? "tracked hit" : near_d < 6.0f ? "nearest car" : "light");
            cand = Candidate{};
        }
        // (fired the frame of contact: the sound it replaces came a frame later, contact_delay is tuned on that)
        const int waited = -1;
        g_model_fresh = false;
        // The hit felt contact_delay frames on, with what the picture shows then
        struct Pending {
            float contact, side;
            int at;
        };
        static Pending pending[8];
        static int frame = 0;
        static int n_pending = 0;
        if (g_model_fresh_delay) n_pending = 0, g_model_fresh_delay = false;
        frame++;
        if (c.contact > 0 && n_pending < 8)
            pending[n_pending++] = {c.contact, c.contact_side, frame + std::max(0, std::clamp(t.contact_delay, 0, 15) - waited)};
        c.contact = 0, c.contact_side = 0;
        for (int i = 0; i < n_pending;) {
            if (pending[i].at <= frame) {
                if (pending[i].contact > c.contact) c.contact = pending[i].contact, c.contact_side = pending[i].side;
                pending[i] = pending[--n_pending];
            } else {
                i++;
            }
        }
    }
    out = g_model.step(c, t);
    if (log) {
        const FfbModel::Parts& p = g_model.parts;
        printf("[ffb+] %llu v %5.1f gas %.2f brake %.2f steer %+.2f beta %+.3f r %+.2f latG %+.2f alpha %+.3f | sat %+.2f corner %+.2f centre %+.2f "
               "surf %+.2f drag %+.2f bump %+.2f wheels %+.2f impact %+.2f (dv6 %.1f slow %.0f hit %.2f lock %.2f spin %.2f ground %04X%s) "
               "-> %+.2f shake %.2f\n",
               frame_no, p.speed, c.gas, c.brake, c.steer, p.beta, p.yaw_rate, p.lat_g, p.alpha_front, p.sat, p.corner, p.centre, p.surface, p.drag,
               p.bump, p.wheels, p.impact, p.dv6, p.slow, p.hit, p.lock, p.spin, c.ground, c.in_air ? " AIR" : "", out.force, out.shake);
        if (t.plus)
            printf("[ffb+] %llu plus: camber %+.2f kick %+.2f front load %.2f land %+.2f slide %+.3f\n", frame_no, p.camber, p.kick, p.front_load, p.land, p.slide);
    }
    return true;
}
