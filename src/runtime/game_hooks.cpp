// The port's own code in place of single instructions of the game's
// (tools/game_hooks.py, game_hooks.h).
#include "game_hooks.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "link_board.h"
#include "options.h"
#include "ppc_rt.h"
#include "runtime.h"

extern Options g_opt;   // app.cpp
extern std::vector<uint8_t> g_vrom, g_crom;   // runtime.cpp

// ---- SELECT COURSE with a fifth card, FOREST --------------------------------
// The ROM has a fifth stage, FOREST (course id 1, docs/game_ram.md), that no
// select reaches: SELECT COURSE's carousel was written for four cards. With
// FOREST on, its cursor, turns and drawing count five (the hooks in
// game_hooks.py) and the fifth card, after SNOWY, races FOREST. Practice
// only: the championship never shows SELECT COURSE. Never in ARCADE ORIGINAL.
namespace {
constexpr uint32_t CARD_FLAGS = 0x47D424;   // a word per card (the chosen one blinks); room for four
constexpr int FOREST_CARD = 4;
constexpr uint32_t FOREST_COURSE = 1;
uint32_t g_forest_flag = 0;                 // the fifth card's flag, kept here

int card_of(uint32_t ea) { return int(int32_t(ea - CARD_FLAGS) >> 2); }
}  // namespace

int sr2_cards() {
    return g_opt.forest && !g_opt.arcade ? 5 : 4;
}

// The four cards were a quarter turn apart: the side ones at 90 degrees, the
// back one alone. Five at 72 degrees on the same ellipse put the two at the
// back (144) against each other, and the front pair out further than the side
// ones were. Five: the radius times 1 + a (1 - cos) / 2 + b sin^2, 1 at the
// front; a 0.358, b -0.214 put the front pair (72) 7% in and the back pair
// (144) 25% out. SR2_CARD_SPREAD=a,b tries others without a build
double sr2_card_radius(double angle, double radius) {
    if (sr2_cards() == 4) return radius;
    static const double* ab = [] {
        static double v[2] = {0.358, -0.214};
        if (const char* e = getenv("SR2_CARD_SPREAD")) sscanf(e, "%lf,%lf", &v[0], &v[1]);
        return v;
    }();
    double c = std::cos(angle), u = (1 - c) / 2, s2 = 1 - c * c;
    return double(float(radius * (1 + ab[0] * u + ab[1] * s2)));
}

// FOREST's card: the DESERT card's models (708, lit 709, the first of each
// table) with its own pictures. The model number carries a mark (bit 28: the
// model table's offset, number << 4, leaves it out), and the VROM address
// drawn (sr2_model_address) is then a copy of the model in VROM nobody uses
// (from SR2_OWN_VROM: the 64 MB end in zeros from 0xFA6F40), so the renderer
// tells it apart from DESERT's (R3DSceneBuilder::own_texture, app.cpp: the
// picture and name band from res/forest/card.png)
static constexpr uint32_t OWN_MODEL = 0x10000000;   // on the model number

// A model's length in VROM words: its polygons up to the one marked last
// (bit 2 of word 1) or a zero word 6 (real3d_spec.md, as R3DSceneBuilder::model)
static size_t model_words(const uint32_t* v, size_t from, size_t total) {
    size_t p = from;
    for (int guard = 0; guard < 65536 && p + 7 <= total; guard++) {
        const uint32_t* h = v + p;
        if (h[6] == 0) break;
        int n = (h[0] & 0x40) ? 4 : 3, shared = 0;
        for (int i = 0; i < 4; i++) shared += (h[0] >> i) & 1;
        p += 7 + 4 * size_t(n > shared ? n - shared : 0);
        if (h[1] & 4) break;
    }
    return p - from;
}

// The copy of the model at addr in the free VROM (made once), addr itself
// when there is no room
static uint32_t own_copy(uint32_t addr) {
    static std::unordered_map<uint32_t, uint32_t> copies;
    static uint32_t next = SR2_OWN_VROM;
    auto it = copies.find(addr);
    if (it != copies.end()) return it->second;
    uint32_t copy = addr;
    size_t total = g_vrom.size() / 4;
    uint32_t* v = reinterpret_cast<uint32_t*>(g_vrom.data());
    size_t n = addr < total ? model_words(v, addr, total) : 0;
    bool room = n && next + n <= total;
    for (size_t i = 0; room && i < n; i++) room = v[next + i] == 0;
    if (room) {
        memcpy(v + next, v + addr, n * 4);
        copy = next;
        next += uint32_t(n);
        printf("[forest] card model %06x copied to %06x (%zu words)\n", addr, copy, n);
    } else {
        printf("[forest] no room in VROM at %06x for the card model %06x: DESERT's pictures\n", next, addr);
    }
    copies[addr] = copy;
    return copy;
}

uint32_t sr2_card_model(uint32_t table, uint32_t offset, bool) {
    if (offset >> 2 >= uint32_t(FOREST_CARD)) return rd32(table) | OWN_MODEL;
    return rd32(table + offset);
}

uint32_t sr2_model_address(uint32_t ea, uint32_t model) {
    uint32_t addr = rd32(ea);
    return model & OWN_MODEL ? own_copy(addr) : addr;
}

uint32_t sr2_card_flag_load(uint32_t ea) {
    return card_of(ea) == FOREST_CARD && sr2_cards() > FOREST_CARD ? g_forest_flag : rd32(ea);
}

void sr2_card_flag_store(uint32_t ea, uint32_t v) {
    int card = card_of(ea);
    if (card == FOREST_CARD && sr2_cards() > FOREST_CARD) {
        g_forest_flag = v;
        return;
    }
    wr32(ea, v);
}

// The loops that set all the flags on or off count four: the last word they
// write (card 0) goes to FOREST's too
void sr2_card_flag_store_all(uint32_t ea, uint32_t v) {
    wr32(ea, v);
    if (card_of(ea) == 0) g_forest_flag = v;
}

// The palettes are a copy of 0xE97CC (0, 1, 3, 2) on the stack, four words.
// FOREST: DESERT's for now
uint32_t sr2_card_palette(uint32_t table, uint32_t offset) {
    return rd32(offset >> 2 >= uint32_t(FOREST_CARD) ? table : table + offset);
}

// FOREST's practice times were never filled in: 999 s and no extensions
// (the clock filled for 15 s at the start, ticking, and never ran down).
// Written here in their place, in the RAM copy of the tables (pointers per
// mode at 0xE8348; rows per difficulty in the game's numbering: NORMAL,
// HARD, VERY HARD, VERY EASY, EASY): the start time, then the extension each
// checkpoint and lap line gives, the time for the stretch that follows it.
// FOREST drives between DESERT (NOVICE) and MOUNTAIN (INTERMEDIATE), so its
// clock gives the time per km halfway between theirs: practice, on NORMAL,
// DESERT 16.8 s/km and MOUNTAIN 19.3 -> 18 s/km, 230 s for its three 4.25 km
// laps; SPECIAL (10 laps) DESERT 15.6 and MOUNTAIN 18.4 -> 17 s/km, 719 s.
// It starts with 60 s (80 SPECIAL, 90 on VERY EASY) as MOUNTAIN's practice
// does, and the rest is shared out by the stretches' lengths (checkpoints at
// track points 45 and 138, forest_checkpoints(): 747, 1544 and 1959 m). The
// difficulty moves the first extension as the arcade's own rows do
static void forest_practice_times() {
    constexpr uint32_t MODES = 0xE8348;   // per mode: ?, courses, words per row, table
    struct Times {
        int start, to_cp2, to_line, to_cp1;   // s: the start, then after CP1, CP2 and the lap line
        int first[5];                          // the first CP1's by difficulty (NORMAL, HARD, VERY HARD, VERY EASY, EASY)
        int start_very_easy;
    };
    static const Times practice = {60, 22, 28, 10, {22, 20, 15, 37, 27}, 60};
    static const Times special = {80, 24, 30, 11, {24, 20, 14, 46, 40}, 90};
    for (int sp = 0; sp < 2; sp++) {
        const Times& t = sp ? special : practice;
        uint32_t mode = MODES + 16 * uint32_t(2 + sp);   // practice, practice SPECIAL
        uint32_t courses = rd32(mode + 4), words = rd32(mode + 8), table = rd32(mode + 12);
        int laps = sp ? 10 : 3;
        if (words < uint32_t(3 * laps + 1)) continue;   // start + 3 a lap - the goal + the end mark
        for (uint32_t diff = 0; diff < 5; diff++) {
            uint32_t at = table + 4 * words * (diff * courses + FOREST_COURSE);
            auto put = [&](int s) { wr32(at, uint32_t(s * 60)), at += 4; };
            put(diff == 3 ? t.start_very_easy : t.start);
            for (int lap = 0; lap < laps; lap++) {
                if (lap) put(t.to_cp1);                     // the lap line
                put(lap ? t.to_cp2 : t.first[diff]);         // CP1
                put(t.to_line);                              // CP2 (on the last lap, to the goal)
            }
            wr32(at, ~0u);
        }
    }
}

// FOREST's checkpoints were left at the prototype's track points: the
// checkpoint table (0xE5828, 0x14 bytes a course: the count, then the track
// point of each, the lap line last; read by the race set-up 0x2BA30 into the
// game structure +0x5C and passed by 0x3E308) has 43 and 141, but the course's
// two CHECK POINT banners stand on the road at track points 45 and 138 (their
// polygons, in the course's world, found on F9 snapshots of FOREST races). So
// the first checkpoint went off ~33 m before its banner and the second ~50 m
// after it. Moved to the banners, in the RAM copy of the table; FOREST only
static void forest_checkpoints() {
    constexpr uint32_t TABLE = 0xE5828, ROW = 0x14;
    const uint32_t row = TABLE + ROW * FOREST_COURSE;
    if (rd32(row) != 3 || rd32(row + 12) != 256) return;   // not the table this was written for
    wr32(row + 4, 45);
    wr32(row + 8, 138);
}

// FOREST has no co-driver: its pace notes were never written. Each course's
// structure (table 0xE8408, 0x60 bytes a course; the race set-up 0x2BA30 keeps
// a pointer to it at game +0x50) points at +0x5C to a list of notes, 24 bytes
// each: the track point (0..255) where it is called, a condition (-1 always,
// 1 first lap only, 2 not on the final lap, 5 the final lap's goal sound), the
// first word (0..8, sound 168 + n by table 0xF160C), the HUD sign (the 36
// signs in alphabetical order, as their records in the banked CROM), a second
// sign, and the call (a sound command); a negative point ends it. 0x3E5C8
// finds the next note at the start, 0x3E68C calls it when the car's track
// point (+0xA4) reaches it. FOREST's list (0xE5090) holds only the end.
//
// So here are its own, written as the other four courses': each corner told
// 130-150 m before it (the first word 3 or 4, as theirs at that distance), by
// the sign and call they give a corner of that shape (MOUNTAIN, DESERT,
// SNOWY, RIVIERA measured from their track quads; turns of FOREST: 17 easy
// left, 23 an easy right, a kink, 39-68 a long right, 73 +160 deg left in 166 m, 91 a right in two parts,
// 110 a long left, 126 -95 deg right, 145 -223 deg right in 581 m, 182 left,
// 196 a long easy left, 229 -103 deg right, 241 an easy right). Only calls the
// game already pairs with each sign. The list goes in the fixed CROM's zeros
// (0x2BF3F0-0x700000, never read by the game) and FOREST's structure points there
static void forest_pace_notes() {
    constexpr uint32_t STRUCT = 0xE8408 + 0x60 * FOREST_COURSE + 0x5C, OLD = 0xE5090;
    constexpr uint32_t AT = 0x6FF000, GAME_AT = 0xFF800000 + AT;
    enum { EASY_LEFT = 5, EASY_RIGHT = 7, K_RIGHT = 14, LONG_EASY_LEFT = 19, LONG_EASY_RIGHT = 20,
           LONG_K_LEFT = 21, LONG_MID_LEFT = 23, MID_LEFT = 26, MID_RIGHT = 28 };
    struct Note { int point, when, word, sign, sign2, call; };
    static const Note notes[] = {
        {4, 1, 5, EASY_LEFT, -1, 308},          // from the start (first lap): 17 easy left
        {13, -1, 4, EASY_RIGHT, -1, 259},       // 23-31
        {30, -1, 4, LONG_EASY_RIGHT, -1, 270},  // 39-68, after the kink at 36
        {64, -1, 4, LONG_K_LEFT, -1, 257},      // 73
        {83, -1, 3, MID_RIGHT, -1, 276},        // 91-108
        {102, -1, 3, LONG_MID_LEFT, -1, 326},   // 110-124
        {117, -1, 4, K_RIGHT, -1, 299},         // 126
        {129, -1, 5, LONG_EASY_RIGHT, -1, 270}, // 145-180 (said before the second checkpoint, 138)
        {173, -1, 4, MID_LEFT, -1, 325},        // 182
        {187, -1, 4, LONG_EASY_LEFT, -1, 319},  // 196-219
        {220, -1, 4, K_RIGHT, -1, 299},         // 229
        {233, -1, 3, EASY_RIGHT, -1, 259},      // 241
        {247, 5, -1, -1, -1, -1},               // the final lap: the goal's sound (as the others)
        {248, 2, 8, EASY_LEFT, -1, 308},        // the next lap's 17 easy left
        {-1, 0, 0, 0, 0, 0}};
    constexpr size_t BYTES = sizeof(notes) / sizeof(notes[0]) * 24;
    if (rd32(STRUCT) == GAME_AT) return;   // done
    if (rd32(STRUCT) != OLD || rd32(OLD) != ~0u || g_crom.size() < AT + BYTES) return;   // not the ROM this was written for
    uint8_t list[BYTES], *out = list;
    for (const Note& n : notes)
        for (int v : {n.point, n.when, n.word, n.sign, n.sign2, n.call}) {
            uint32_t u = uint32_t(v);
            out[0] = uint8_t(u >> 24), out[1] = uint8_t(u >> 16), out[2] = uint8_t(u >> 8), out[3] = uint8_t(u);
            out += 4;
        }
    uint8_t* rom = &g_crom[AT];
    if (memcmp(rom, list, BYTES)) {   // not there yet: only over zeros
        for (size_t i = 0; i < BYTES; i++)
            if (rom[i]) return;
        memcpy(rom, list, BYTES);
    }
    wr32(STRUCT, GAME_AT);
}

uint32_t sr2_course_id(uint32_t table, uint32_t offset) {
    if (offset >> 2 != uint32_t(FOREST_CARD)) return rd32(table + offset);
    forest_practice_times();
    forest_checkpoints();
    forest_pace_notes();
    return FOREST_COURSE;
}

// The replay after a practice race is five shots of the lap: 0x42990 records
// the cars for 224 frames from each of five track points (table 0x13580C, a
// list per course: point, 60), and 0x28C60 plays each one seen by a camera
// that stands still by the road and turns with the car (table 0x134F90, 0x50
// bytes a camera: +0x18 x, y, z, +0x3C the zoom: 0 none, 1 to 5 keeping
// the car large in the picture, 1 whole and 5 filling it). Both tables have a list for DESERT, MOUNTAIN, SNOWY
// and RIVIERA; FOREST (0x11664 gives it the fifth) took what comes after
// them: a null list of points, so nothing was recorded, and 0x14 for its
// cameras, so the replay was black.
//
// FOREST's own, placed as the other four courses' are (measured on their
// track quads: 20-120 m on from where the recording starts, 1-20 m from the
// middle of the track, 0.1-4.7 m above the ground): 70-120 m on, 9-15 m from
// the middle, on the grass by the road, 1.2-2 m high, with nothing between
// them and the car. The zooms are mixed as in the attract's replays; the two
// shots with the headlights straight at the camera (125, 198) stay at 0 and
// 1, where their glare does not fill the picture. In the fixed CROM's zeros, after the pace notes
constexpr uint32_t FOREST_REPLAY_AT = 0x6FF200;
struct ReplayShot { int point; float x, y, z; int zoom; };
static const ReplayShot FOREST_SHOTS[] = {
    {16, -4.41f, 3.75f, 360.23f, 5},   // the S after the start
    {71, 258.63f, 19.91f, 315.74f, 2},   // the hairpin left (73-80)
    {125, 847.77f, 13.94f, 123.38f, 0},   // right between the rocks
    {198, 405.89f, 0.91f, 198.62f, 1},   // the long easy left
    {228, 234.96f, 3.41f, -188.39f, 3},   // the right before the village
};
static bool forest_replay() {
    constexpr uint32_t POINTS = FOREST_REPLAY_AT, CAMERAS = POINTS + 0x40, CAMERA = 0x50, COUNT = 5;
    static_assert(sizeof FOREST_SHOTS / sizeof *FOREST_SHOTS == COUNT);
    uint8_t lists[0x40 + COUNT * CAMERA] = {};
    auto put = [&](uint32_t at, uint32_t v) {
        for (int i = 0; i < 4; i++) lists[at + i] = uint8_t(v >> (24 - 8 * i));
    };
    auto put_float = [&](uint32_t at, float f) {
        uint32_t v;
        memcpy(&v, &f, 4);
        put(at, v);
    };
    for (uint32_t i = 0; i < COUNT; i++) {
        const ReplayShot& s = FOREST_SHOTS[i];
        put(8 * i, uint32_t(s.point));
        put(8 * i + 4, 60);   // as the others' (not read)
        const uint32_t at = CAMERAS - POINTS + i * CAMERA;
        put_float(at + 0x18, s.x);
        put_float(at + 0x1C, s.y);
        put_float(at + 0x20, s.z);
        put(at + 0x3C, uint32_t(s.zoom));
    }
    if (g_crom.size() < POINTS + sizeof lists) return false;
    uint8_t* rom = &g_crom[POINTS];
    if (!memcmp(rom, lists, sizeof lists)) return true;   // done
    for (size_t i = 0; i < sizeof lists; i++)
        if (rom[i]) return false;   // only over zeros
    memcpy(rom, lists, sizeof lists);
    return true;
}

constexpr uint32_t REPLAY_FOREST = 4;   // FOREST's number in these tables
uint32_t sr2_replay_points(uint32_t table, uint32_t offset) {
    if (offset >> 2 == REPLAY_FOREST && forest_replay()) return 0xFF800000 + FOREST_REPLAY_AT;
    return rd32(table + offset);
}
uint32_t sr2_replay_cameras(uint32_t table, uint32_t offset) {
    if (offset >> 2 == REPLAY_FOREST && forest_replay()) return 0xFF800000 + FOREST_REPLAY_AT + 0x40;
    return rd32(table + offset);
}

// The sounds of a course at the start of the race (table 0xF1674) and at the
// goal (0xF16D4), 12 bytes a course: FOREST's are -1 (never filled in: the
// sound board got 00 00 00 and rang for seconds). It takes MOUNTAIN's
uint32_t sr2_course_sound(uint32_t ea) {
    constexpr uint32_t ROW = 12, MOUNTAIN = 2;
    for (uint32_t table : {0xF1674u, 0xF16D4u})
        if (ea >= table + FOREST_COURSE * ROW && ea < table + (FOREST_COURSE + 1) * ROW)
            return rd32(ea + (MOUNTAIN - FOREST_COURSE) * ROW);
    return rd32(ea);
}

// START!! (tools/game_hooks.py): the 2D layers' A/A' line mask (0xF10F7000,
// a word per line, a bit per 16 pixels, 1 = layer A), as 0x41CB4 fills it
void sr2_start_mask() {
    constexpr uint32_t MASK = 0xF10F7000, WORDS = 0x200;
    for (uint32_t i = 0; i < WORDS; i++) wr32(MASK + 4 * i, ~0u);
}

// ---- OBJECT DISTANCE -------------------------------------------------------
// The course's placed objects (table 0x497CCC, 24 bytes each: spectators,
// cameramen, flashes, cones, signs, tyre barriers, snowmen...) are put in the
// scene each frame by 0x5D9F4 only when 0x5D784 finds them between 20 m
// behind and 100 m ahead of the camera (0xF54CC, 0xF54D0) and inside the view
// with 5 m to spare; out of the race (attract, replay, podium) 0x5D888 takes
// the kind-4 ones (cameramen, moving crowd...) within 100 m (0xF54DC). So the
// crowd popped in 100 m ahead. OBJECT DISTANCE stands in for both 100s (the
// two lfs in game_hooks.py); 100 is the arcade's. At most 400 m: the scene's
// instance list has room for ~4000 nodes a frame, with no check in the game,
// and a start line already takes ~330 at 100 m
double sr2_object_distance() {
    return double(std::clamp(g_opt.object_distance, 100, 400));
}

// ---- The other cars: a wide picture, and their models from further away ----
// Each race frame 0x15FA4 gives every other car (the CPU's, a linked player's:
// the same list, at most 8) a score with 0x4B1BC: 0 when 0x6B840 finds its
// 6.6 m sphere outside the view's four planes (the viewport record at
// [0x1E9500], +0x70...: z a + x b + 6.6 >= 0 for each side), else its size on
// the screen, 4 x 6.6^2 x the view's two scales / z^2. 0x13B90 then picks
// the model by that score: over 0.03 the full one (to some 72 m), 0.006
// (162 m), 0.0018 (296 m), 0.0009 (418 m), and none below (0xEB538...).
//
// Those planes are the game's own 4:3 view (33.75 degrees each way), so in a
// wider picture a car coming in from a side was on the screen but not in the
// scene until it crossed the 4:3 edge: it popped in (a 32:9 half of a versus
// shows 56 degrees each way). For the cars' test only (from the radius' load,
// 0x15FF0, to the test's return, 0x4B22C; 0x6B840 has other callers), the
// two side planes open to the picture's width: the slope x / z of each times
// g_wide_view, the pair kept at its length (the 6.6 m stay metres).
//
// And the scores were chosen for a 496 x 384 picture: on a sharp one the
// simpler models show from 72 m. OBJECT DISTANCE moves the four distances
// with it (250 m: 2.5 times further; 100, ARCADE ORIGINAL's: the arcade's)
namespace {
bool g_car_view_test = false;   // the game thread's: a car's own view test is running
}

double sr2_car_radius(uint32_t ea) {
    g_car_view_test = true;
    return f2d(rd32(ea));
}

void sr2_car_view_done() {
    g_car_view_test = false;
}

// A side plane's coefficient as 0x6B840 loads it: `ea` this one, `other` the
// same plane's second one, `sideways` when this one multiplies x (else z)
double sr2_view_plane(uint32_t ea, uint32_t other, bool sideways) {
    const double mine = f2d(rd32(ea));
    const double wide = double(g_wide_view.load());
    if (!g_car_view_test || !(wide > 1.001)) return mine;
    const double theirs = f2d(rd32(other));
    const double z = sideways ? theirs : mine, x = sideways ? mine : theirs;   // z a + x b
    const double length = std::sqrt(z * z + x * x), opened = std::sqrt(z * z * wide * wide + x * x);
    if (!(opened > 0.0) || !std::isfinite(length / opened)) return mine;
    return rs((sideways ? x : z * wide) * length / opened);
}

// A model's score (0xEB538...): the distances it stands for, OBJECT DISTANCE / 100 times further
double sr2_car_model_score(uint32_t ea) {
    const double further = sr2_object_distance() / 100.0;   // not "far": a macro of windows.h
    return rs(f2d(rd32(ea)) / (further * further));
}

// ---- The Mini Game ---------------------------------------------------------
// On RIVIERA (course id 4), knock down the two cones and a gap opens in the
// wall on the next lap (0x3F62C sets +0x6B8 of the game at 0x22CF14; its
// record is kept in the backup RAM at 0x4B3D1C). The arcade only had it 30
// days after the board's 100th game (0x4BDA8): always available here
uint32_t sr2_mini_game(uint32_t) {
    return 1;
}

// ---- SELECT CAR with all eight cars ----------------------------------------
// SELECT CAR's scene (set up by 0x3C10) has eight cars: the six in a V
// opening towards the camera, three a side, and the two hidden ones, the
// Toyota Celica (6) and the Lancia Delta (7), parked to one side (x -7 / -9)
// for the camera to slide over to. The arcade opened them with VIEW CHANGE +
// HAND BRAKE on SELECT CAR, and only once the cabinet had run 100 games and
// then 30 days (0x4BE60 starts the clock, 0x4BCF0 asks it); the port keeps no
// backup RAM from one launch to the next, so that never came. Here the eight
// stand in one V, four a side: the Delta below the 306, the Celica below the
// Stratos (left and right, where the arcade's wheel picked them), and the wheel picks among
// eight bands. The game's own drawing, lighting and race set-up take any of
// the eight (its tables have eight). SR2_CAR_SLOTS=x,y,z;... (eight, by car)
// tries other places without a build
namespace {
constexpr uint32_t SLOT_POS = 0x47D530, SLOT_ANGLES = 0x47D464, SLOT_BYTES = 12;
constexpr int PLACES = 8;
constexpr int CAR_AT[PLACES] = {7, 0, 1, 2, 3, 4, 5, 6};   // left to right
// The ROM's V (x right, y up on the screen, z the distance; a card is about
// 1.8 x 1.0 at its z of 1.5): 0 (-2.35, -1.15), 1 (-1.65, -0.075), 2 (-1.0,
// 0.95) and the mirror, three rows that fill the height between the title and
// the line at the bottom. Four rows a side only fit with the cards further
// away (z 3.1: about 0.73 of their size, the sizes going as 1 / (z + 2.8)),
// the rows 1.1 apart; the outer ones stay inside the 4:3 picture and above
// the bottom line, the countdown in the middle of the V
struct Place { float x, y, z; };
Place g_places[PLACES] = {{-3.357f, -1.791f, 3.1f}, {-2.571f, -0.686f, 3.1f}, {-1.786f, 0.418f, 3.1f},
                          {-1.0f, 1.523f, 3.1f},    {1.0f, 1.523f, 3.1f},     {1.786f, 0.418f, 3.1f},
                          {2.571f, -0.686f, 3.1f},  {3.357f, -1.791f, 3.1f}};
// The wheel's bands (the ADC, 0x80 the centre), four a side with a gap
// between: up to 0x1C, 0x1E-0x37, 0x39-0x52, 0x54-0x6F | 0x91-0xAC,
// 0xAE-0xC7, 0xC9-0xE2, from 0xE4. The centre keeps the car there is
constexpr int BAND_LO[PLACES] = {0x00, 0x1E, 0x39, 0x54, 0x91, 0xAE, 0xC9, 0xE4};
constexpr int BAND_HI[PLACES] = {0x1C, 0x37, 0x52, 0x6F, 0xAC, 0xC7, 0xE2, 0xFF};

int slot_of(uint32_t ea) { return int(int32_t(ea - SLOT_POS) / int32_t(SLOT_BYTES)); }
}  // namespace

bool sr2_select_eight() {
    return g_opt.hidden_cars;
}

void sr2_car_slots() {
    if (!sr2_select_eight()) return;
    static bool read_env = false;
    if (!read_env) {
        read_env = true;
        if (const char* e = getenv("SR2_CAR_SLOTS")) {   // by car: x,y,z;x,y,z;...
            for (int car = 0; car < PLACES && e && *e; car++) {
                Place p;
                if (sscanf(e, "%f,%f,%f", &p.x, &p.y, &p.z) == 3) g_places[sr2_select_place_of(car)] = p;
                e = strchr(e, ';');
                if (e) e++;
            }
        }
    }
    const uint32_t start_angle = rd32(SLOT_ANGLES);   // the set-up's first angle for all (-45: they turn in)
    for (int place = 0; place < PLACES; place++) {
        uint32_t car = uint32_t(CAR_AT[place]);
        const Place& p = g_places[place];
        wr32(SLOT_POS + SLOT_BYTES * car + 0, d2fbits(p.x));
        wr32(SLOT_POS + SLOT_BYTES * car + 4, d2fbits(p.y));
        wr32(SLOT_POS + SLOT_BYTES * car + 8, d2fbits(p.z));
        wr32(SLOT_ANGLES + SLOT_BYTES * car, start_angle);   // the pair's was 0: they turn in like the others
    }
}

// The pair comes in, turns and is drawn with the others by 0x40D0 (the
// count goes to eight); 0x4224, its own drawing at one side, draws it far off
double sr2_hidden_car_x(double x) {
    return sr2_select_eight() ? x + 1000.0 : x;
}

uint32_t sr2_select_band(uint32_t adc, uint32_t car) {
    if (!sr2_select_eight()) return 0;
    int v = int(adc & 0xFF);
    for (int place = 0; place < PLACES; place++)
        if (v >= BAND_LO[place] && v <= BAND_HI[place]) return uint32_t(CAR_AT[place]);
    return car;
}

int32_t sr2_car_goes_right(uint32_t ea, uint32_t slot2) {
    if (!sr2_select_eight()) return int32_t(ea) > int32_t(slot2) ? 1 : 0;
    return sr2_select_place_of(slot_of(ea)) >= PLACES / 2 ? 1 : 0;
}

int sr2_select_places() {
    return sr2_select_eight() ? PLACES : 6;
}

int sr2_select_car_at(int place) {
    return sr2_select_eight() ? CAR_AT[std::clamp(place, 0, PLACES - 1)] : std::clamp(place, 0, 5);
}

int sr2_select_place_of(int car) {
    if (!sr2_select_eight()) return car;
    for (int place = 0; place < PLACES; place++)
        if (CAR_AT[place] == car) return place;
    return 0;
}

int sr2_select_band_centre(int place) {
    static constexpr int SIX[6] = {0x20, 0x50, 0x65, 0x9A, 0xAF, 0xE0};   // the ROM's six bands (0x3F30)
    if (!sr2_select_eight()) return SIX[std::clamp(place, 0, 5)];
    place = std::clamp(place, 0, PLACES - 1);
    return (BAND_LO[place] + BAND_HI[place]) / 2;
}

// ---- The arcade's timer features ----------------------------------------------
// Once the board had run 100 games (0x4B21C0, in the backup RAM the port now
// keeps) 0x4BE60 set "Timer Start" (bit 0x40 of 0x4A9D18) and dated it
// (0x1D13DC); 30 days later the hidden "Use Command" (0x4BCF0: the hidden cars,
// VIEW CHANGE + HAND BRAKE on SELECT CAR) and the "Mini Game" (0x4BDA8) came,
// 120 days later the "Disp Command" (0x4BC38). The hidden cars stand in
// SELECT CAR from the first game here, and the arcade's own hidden view
// would slide its camera away from them, so the timer never starts: the
// count it waits for is never reached (the RTC follows the PC's clock and
// would open the 30 and 120 days at once)
int32_t sr2_timer_games() {
    return INT32_MAX;
}

// The music of a linked race: each round (course id + 6 x kind: championship,
// practice, attract; fn_0002BB08) has a row in the table at 0xE8714, 0x7C bytes,
// whose +8 is the sound the race starts with (fn_00001788; each sound is three
// MIDI bytes at 0xE2C4C + 3 x id, and 0x184 + n is "ae 10 n", the music board's
// tune n). A linked game is a practice, and the practice rows have tunes of
// their own (DESERT 0x190, the one that sounds like the car select's; its stage
// in the championship has 0x18E). Linked, each course gets its championship
// tune, in the RAM copy of the table
static void link_race_music() {
    constexpr uint32_t ROUNDS = 0xE8714, ROW = 0x7C, MUSIC = 8, DESERT = 3;
    if (rd32(ROUNDS + ROW * DESERT + MUSIC) != 0x18E || rd32(ROUNDS + ROW * (6 + DESERT) + MUSIC) != 0x190)
        return;   // not the table this was written for (or done already)
    for (uint32_t course = 0; course < 6; course++)
        wr32(ROUNDS + ROW * (6 + course) + MUSIC, rd32(ROUNDS + ROW * course + MUSIC));
    printf("[link] the races with each course's own music (the championship's)\n");
}

// Linked cabinets (--link): the program looks for the communication board
// right as it starts (0x79CA8, called from 0x3C) when the operator's LINK
// TYPE (bits 22-25 of the settings word, the EEPROM's copy in RAM) is not
// STAND ALONE. The EEPROM keeps the operator's own; a linked copy of the
// program gets its place on the link there before the check reads it
// (runtime.cpp keeps it so every frame, as DIFFICULTY)
void sr2_link_boot() {
    if (!g_link.active()) return;
    constexpr uint32_t kSettings = 0x4A9D18;
    wr32(kSettings, (rd32(kSettings) & ~0x03C00000u) | (uint32_t(g_link.link_type()) << 22));
    link_race_music();
}
