// HD liveries (src/video/texture_pack.cpp): read by a thread of their own, a
// texture is drawn as the game's until its picture is handed over, then with
// it, also with mud over it; and ends up the same as read on the spot.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "../src/common/fnv1a.h"
#include "image_io.h"
#include "r3d_state.h"
#include "texture_pack.h"

static int g_failed = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("FAILED line %d: %s\n", __LINE__, #cond);            \
            g_failed++;                                                 \
        }                                                               \
    } while (0)

constexpr int CARS = 6, W = 64, H = 64;

// Texture word of car i's livery: 64x64, ARGB1555, side by side
static uint32_t word(int i) { return uint32_t(i * W) | 1u << 22 | 1u << 25; }

// Car i's livery in texture memory: blocks of its own; muddy: half way to brown
static uint16_t texel(int i, int x, int y, bool muddy) {
    uint32_t r = (uint32_t(x / 4 + 1) * 73856093u) ^ (uint32_t(y / 4 + 1) * 19349663u) ^ (uint32_t(i + 1) * 83492791u);
    r = (r ^ r >> 13) * 0x5BD1E995u;
    int c[3] = {int(r >> 8 & 31), int(r >> 16 & 31), int(r >> 24 & 31)}, mud[3] = {12, 8, 4};
    if (muddy)
        for (int k = 0; k < 3; k++) c[k] = (c[k] * 3 + mud[k] * 2) / 5;
    return uint16_t(c[0] << 10 | c[1] << 5 | c[2]);
}

static void put(R3DTextureRam& ram, int muddy_car) {
    std::vector<uint16_t> t(2048 * 2048, 0);
    for (int i = 0; i < CARS; i++)
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) t[size_t(y) * 2048 + i * W + x] = texel(i, x, y, i == muddy_car);
    ram.load_all(t);
}

static uint64_t hash_of(int i) {
    std::vector<uint8_t> px;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint16_t t = texel(i, x, y, false);
            for (int s : {10, 5, 0}) px.push_back(uint8_t((((t >> s) & 31) * 255 + 15) / 31));
            px.push_back(255);
        }
    uint32_t dims[2] = {W, H};
    return fnv1a_bytes(px.data(), px.size(), fnv1a_bytes(dims, sizeof dims));
}

// Every picture is one plain colour, its car's number: what a slot shows
using Shown = std::map<uint32_t, int>;
static void keep(Shown& shown, const RgbaImage& img) {
    CHECK(img.slot != 0 && !shown.count(img.slot));
    shown[img.slot] = img.w == 128 ? img.rgba[0] : -1;   // (-1: a dirt picture, the texture's own size)
}

template <class F>
static bool wait_for(F ready) {
    for (int i = 0; i < 1000; i++) {
        if (ready()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// A round of the main loop: the pictures that go to the GPU
static void upload(TexturePack& pack, Shown& shown) {
    RgbaImage img;
    if (pack.take_loaded(img)) keep(shown, img);
    for (const RgbaImage& i : pack.take_new_images()) keep(shown, i);
}

int main() {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "sr2_texture_pack_test";
    fs::remove_all(root);
    const std::string dir = (root / "textures").string(), clean = (root / "clean").string();
    fs::create_directories(dir);
    char name[40];
    for (int i = 0; i < CARS; i++) {
        std::vector<uint8_t> png(128 * 128 * 4, uint8_t(i + 1));
        for (size_t k = 3; k < png.size(); k += 4) png[k] = 255;
        snprintf(name, sizeof name, "/%016llx.png", (unsigned long long)hash_of(i));
        CHECK(png_save(dir + name, 128, 128, png.data()));
    }
    R3DTextureRam ram;
    put(ram, -1);

    {   // read on the spot
        TexturePack pack;
        pack.init(dir, "");
        Shown shown;
        for (int i = 0; i < CARS; i++) {
            uint32_t slot = pack.lookup(word(i), ram);
            for (const RgbaImage& img : pack.take_new_images()) keep(shown, img);
            CHECK(slot && shown[slot] == i + 1);
        }
        RgbaImage none;
        CHECK(!pack.take_loaded(none));
    }
    {   // in the background: never waited for, the game's own texture until it is handed over
        TexturePack pack;
        pack.init(dir, "", clean);
        pack.load_in_background();
        Shown shown;
        RgbaImage img;
        CHECK(wait_for([&] {
            for (int i = 0; i < CARS; i++) {
                const uint32_t slot = pack.lookup(word(i), ram);
                upload(pack, shown);
                CHECK(!slot || shown[slot] == i + 1);
            }
            return shown.size() == size_t(CARS);
        }));
        CHECK(!pack.take_loaded(img));   // each one once
        for (int i = 0; i < CARS; i++) {
            uint32_t slot = pack.lookup(word(i), ram);
            CHECK(slot && shown.count(slot) && shown[slot] == i + 1);
        }
        put(ram, 2);   // mud on a car: its livery stays, with a picture of the mud over it
        uint32_t muddy = pack.lookup(word(2), ram);
        for (const RgbaImage& d : pack.take_new_images()) keep(shown, d);
        CHECK(shown.count(muddy & 0xFFFF) && shown[muddy & 0xFFFF] == 3);
        CHECK((muddy >> 16) && shown.count(muddy >> 16) && shown[muddy >> 16] == -1);
        put(ram, -1);
        // the originals are kept, whole, for the next run
        CHECK(wait_for([&] { return list_files(clean, "*.png").size() == size_t(CARS) && list_files(clean, "*.tmp").empty(); }));
    }
    {   // the next run: a car first seen with mud on, its livery not read yet
        TexturePack pack;
        pack.init(dir, "", clean);
        put(ram, 4);
        pack.load_in_background();
        Shown shown;
        uint32_t slot = 0;
        CHECK(wait_for([&] {
            slot = pack.lookup(word(4), ram);
            upload(pack, shown);
            return slot != 0;
        }));
        CHECK(shown[slot & 0xFFFF] == 5 && shown[slot >> 16] == -1);
        put(ram, -1);
    }
    {   // HD LIVERIES off: nothing read until it is turned on
        TexturePack pack;
        pack.init(dir, "", clean);
        pack.set_use_files(false);
        pack.load_in_background();
        RgbaImage img;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(!pack.take_loaded(img) && pack.lookup(word(0), ram) == 0);
        pack.set_use_files(true);
        CHECK(wait_for([&] {
            pack.take_loaded(img);
            return pack.lookup(word(0), ram) != 0;
        }));
    }
    {   // read before it is drawn: not handed over (no room taken on the GPU) until it is, then drawn at once
        TexturePack pack;
        pack.init(dir, "", clean);
        pack.load_in_background();
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        RgbaImage img;
        CHECK(!pack.take_loaded(img) && pack.take_new_images().empty());
        Shown shown;
        const uint32_t slot = pack.lookup(word(3), ram);
        for (const RgbaImage& i : pack.take_new_images()) keep(shown, i);
        CHECK(slot && shown.size() == 1 && shown[slot] == 4 && !pack.take_loaded(img));
        put(ram, 3);   // mud: the dirt has no room on the GPU, the livery stays without it
        const uint32_t muddy = pack.lookup(word(3), ram);
        CHECK((muddy & 0xFFFF) == slot && muddy >> 16);
        pack.take_new_images();
        pack.drop_slot(muddy >> 16);
        CHECK(pack.lookup(word(3), ram) == slot);
        pack.drop_slot(slot);   // nor has the livery: the game's own texture, and not tried again
        CHECK(pack.lookup(word(3), ram) == 0);
        put(ram, -1);
        CHECK(pack.lookup(word(3), ram) == 0 && pack.take_new_images().empty() && !pack.take_loaded(img));
        const uint32_t other = pack.lookup(word(5), ram);   // (the others go on, in slots of their own)
        CHECK(other && other != slot && other != muddy >> 16);
    }
    {   // a file that cannot be read: the game's own texture, and asked for no more
        snprintf(name, sizeof name, "/%016llx.png", (unsigned long long)hash_of(0));
        FILE* f = fopen((dir + name).c_str(), "wb");
        fputs("not a picture", f);
        fclose(f);
        TexturePack pack;
        pack.init(dir, "", clean);
        pack.load_in_background();
        RgbaImage img;
        Shown shown;
        CHECK(wait_for([&] {
            for (int i = 0; i < CARS; i++) pack.lookup(word(i), ram);
            upload(pack, shown);
            return shown.size() == size_t(CARS - 1);
        }));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        CHECK(!pack.take_loaded(img) && pack.lookup(word(0), ram) == 0);
    }
    {   // closed while it reads
        TexturePack pack;
        pack.init(dir, "", clean);
        pack.load_in_background();
    }
    fs::remove_all(root);
    if (g_failed) printf("%d checks failed\n", g_failed);
    else printf("texture pack: ok\n");
    return g_failed ? 1 : 0;
}
