// Walks the Real3D scene graph of one frame and produces GPU-ready geometry:
// vertices already transformed to view space (GL convention: camera looks
// down -Z, Y up), grouped by viewport and pass. See docs/real3d_spec.md
// sections 2-5.
#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "r3d_state.h"
#include "r3d_world.h"
#include "texture_pack.h"

struct R3DVertex {
    float pos[3];     // view space
    float nrm[3];     // view space (divided by model scale)
    float uv[2];      // normalised over the texture rectangle
    uint32_t color;   // RGBA8 (R in the low byte), alpha includes LOD fade
    uint32_t tex;     // x:11 | y:11 (page folded in) | wcode:3 | hcode:3 | format:4
    uint32_t flags;   // R3D_* below
    float shade;      // fixed shading value
    float fog;        // per-polygon fog intensity
    float spec;       // specular coefficient
    uint32_t replace; // texture pack slot (0 = original texture)
    float prev[3];    // view-space position in the previous frame (interpolation)
};
static_assert(sizeof(R3DVertex) == 72, "vertex layout is shared with the shaders");

enum : uint32_t {
    R3D_TEXTURED = 1 << 0,
    R3D_ALPHA_TEST = 1 << 1,
    R3D_MIRROR_U = 1 << 2,
    R3D_MIRROR_V = 1 << 3,
    R3D_SMOOTH_U = 1 << 4,
    R3D_SMOOTH_V = 1 << 5,
    R3D_LUMINOUS = 1 << 6,
    R3D_FIXED_SHADE = 1 << 7,
    R3D_SPECULAR = 1 << 8,
    R3D_TEX_ALPHA = 1 << 9,
    R3D_SHININESS_SHIFT = 10,   // 2 bits
    R3D_INVERT_RGB = 1 << 12,
    R3D_TRANSLATOR = 1 << 13,
    R3D_WORLD = 1 << 16,       // part of the game world (the atmosphere applies)
    R3D_CAR = 1 << 17,         // a car drawn in a viewport of its own: the player's, the rivals near it (clear coat, glass)
    R3D_ACTOR = 1 << 18,       // a model of the world turned its own way: the other cars, people (r3d_world.cpp)
    R3D_NO_SHADOW = 1 << 20,   // receives no sun shadows (the dust's particles)
    R3D_DUST = 1 << 23,        // DUST: ENHANCED: a particle drawn by r3d.frag's dust() (r3d_dust.cpp)
    R3D_OWN_TEXTURE = 1 << 24, // replace is a picture of the port's own (R3DSceneBuilder::own_texture), not the pack's
    // Fading in or out by the game's LOD (drawn translucent only for that): it
    // still casts a traced sun shadow, as solid as the top 6 bits say (0..63)
    R3D_LOD_FADE = 1 << 25,
    R3D_LOD_SHADOW_SHIFT = 26,
};

struct R3DViewport {
    int priority = 0;
    float x = 0, y = 0, w = 496, h = 384;   // native pixels, origin top-left
    float proj[16];                          // column-major, Vulkan clip space, reverse Z
    uint32_t node = 0;                       // culling RAM address of the viewport node (debugging)
    uint32_t build_index = 0;                // its list in R3DSceneBuilder::instances()
    uint32_t frustum[12] = {};               // its words 0x08-0x13: projection and frustum planes (debugging)
    // Its lens in the frame built before (x and y scale and offset, proj 0, 5,
    // 8, 9), when the same viewport was there and its lens did not jump (a cut):
    // R3DScene::proj_at
    bool has_prev_lens = false;
    float prev_lens[4] = {0, 0, 0, 0};
    float sun[3] = {0, 0, 0};
    float sun_intensity = 0, ambient = 0;
    float fog_color[3] = {0, 0, 0};
    float fog_density = 0, fog_start = 0, fog_ambient = 0;
    // Scroll fog (spec 7.4): the fog colour laid over the viewport before the
    // 3D image, so it veils the 2D layers behind; scroll attenuation and
    // spotlight-on-fog strength only decide whether it is drawn
    float scroll_fog = 0, scroll_attenuation = 0, fog_attenuation = 0;
    float spot_fog_color[3] = {0, 0, 0};
    // Spotlight (spec 7.1): extra light in an ellipse around a point of the
    // screen, like a torch (the night at the trailer). Centre and radii as
    // view-direction slopes (x / -z, y / -z) of this viewport's own projection,
    // so the lobe keeps its place in the scene when the picture is widened
    float spot_color[3] = {0, 0, 0};
    float spot_center[2] = {0, 0}, spot_radius[2] = {1, 1};
    float spot_start = 0, spot_extent = 0;
    uint32_t opaque_first = 0, opaque_count = 0;
    uint32_t trans_first = 0, trans_count = 0;
    // Its solid one-sided polygons turned away from the camera, which are not
    // drawn (R3DScene::backs): the traced sun shadows need the whole car
    uint32_t back_first = 0, back_count = 0;
    // Atmosphere: the viewport showing the game world gets its orientation
    // and a camera position tracked from the scenery (track_world)
    bool world = false;
    float world_axes[9] = {};   // world x, y (up), z axes in view space
    float camera[3] = {};       // camera position in the tracked world frame
    float ground = 0;           // world height of the ground around the camera
    float scenery_far = 0;      // distance of the farthest scenery (most of it is nearer)
};

// SUN (sun on): more contrast in clear outdoor scenes (sunlit, little of the
// game's own fog), the fogged, dark and indoor ones keep the game's light.
// The world viewport's gains on the sun and the ambient, and how clear it is
// (0: the game's own light; R3DRenderer's atmosphere, r3d.frag)
inline float r3d_sun_gains(const R3DViewport& w, bool sun_on, float& sun_gain, float& ambient_gain) {
    sun_gain = ambient_gain = 1.0f;
    if (!sun_on || w.sun_intensity <= 0.3f) return 0.0f;
    float fogged = std::clamp(w.scroll_fog * 2.0f + w.fog_density * 300.0f, 0.0f, 1.0f);
    float k = 1.0f - fogged;
    sun_gain = 1.0f + 0.45f * k;
    ambient_gain = 1.0f - 0.4f * k;
    return k;
}

struct R3DScene {
    std::vector<R3DVertex> vertices;
    std::vector<R3DViewport> viewports;   // sorted by priority, then list order
    // The polygons the back-face test left out (R3DViewport::back_first), as
    // triangles, never drawn: the ray tracer takes the player's car's, whose
    // shadow otherwise had holes where the sun's rays left the car through
    // its sides turned away from the camera
    std::vector<R3DVertex> backs;
    bool backs_packed = false;   // pack_backs has run on them (PHOTO MODE)
    uint64_t frame = 0;
    size_t polygons = 0;
    // RAIN: ENHANCED (r3d_rain.cpp; the shaders' atm.rain and atm.bolt): how hard it
    // rains, how wet the ground is, the lightning's light, seconds of rain; and the
    // lightning: its direction in the world (x, z), brightness (0: too far to see), shape
    float rain[4] = {0, 0, 0, 0}, bolt[4] = {0, 1, 0, 0};
    // ... and its clouds: how far over the sky they have come, how much of the sun they
    // hide, the side of the world they come from (x, z)
    float storm[4] = {0, 0, 0, 1};
    // ... and the nearest cars in view space, the frame before and now, three each: where
    // the bodywork is (w: 1), its x (across) and its y axis (up); the drops on it are fixed to it
    float wet_car[2][48] = {};
    size_t moving = 0;   // vertices whose position changed since the previous frame
    // Viewport v's projection at t (smooth motion), its lens blended from the
    // previous frame's to now's. A camera that zooms every frame (the
    // attract's, standing far off with a long lens: 0.6 to 1.3% a frame) was
    // drawn with now's lens all the frame long, the models in between: each
    // frame began with the previous one's places through the new lens,
    // everything jumping 2 to 3 px towards the middle (6 at the picture's
    // sides) at every frame and sliding back through it, trembling and
    // doubled. No previous lens: now's. SR2_PROJ_NOW=1: always now's (to compare)
    void proj_at(size_t v, float t, float out[16]) const;
};

class R3DSceneBuilder {
public:
    void set_vrom(const uint8_t* data, size_t size) {
        vrom_ = data;
        vrom_words_ = size / 4;
        vrom_mask_ = vrom_words_ && !(vrom_words_ & (vrom_words_ - 1)) ? vrom_words_ - 1 : 0;
    }
    void build(const R3DFrameState& state, R3DScene& out);   // build_front then build_back
    // The build in two halves, so that two threads can work on two frames at
    // once (a frame's back half beside the next frame's front half): the front
    // reads the game's scene (nodes, world tracking, screen, texture pack), the
    // back pairs it with the frame before (link_previous), smooths the cars
    // and adds the dust. The front hands the back what it needs in a Part.
    // Fronts in frame order, backs in the same order; one front and one back
    // at most at a time (each half's own state is only its own)
    struct Part {
        std::vector<uint64_t> keys, back_keys;
        std::vector<std::vector<R3DInstance>> instances;
        float ms[4] = {};   // the front's stages
        // the texture RAM as the front half had it: set_texture_pack runs on the
        // front's thread while the back half reads it on the other
        R3DTextureRam* texture_ram = nullptr;
    };
    void build_front(const R3DFrameState& state, R3DScene& out, Part& part);
    void build_back(R3DScene& out, Part& part);
    void pack_backs(R3DScene& out, TexturePack* pack, R3DTextureRam& ram);
    // The models drawn by the last build (its back half), per viewport in build order (R3DViewport::build_index)
    const std::vector<std::vector<R3DInstance>>& instances() const { return link_instances_; }
    // Removes the black cinematic bars the game draws over the scene
    void set_remove_letterbox(bool remove) { remove_letterbox_ = remove; }
    // The last build's stages in ms (LW_FRAMELOG): the nodes and models, the
    // world tracking, the screen heuristics, the texture pack, the previous frame's pairing
    const float* stage_ms() const { return stage_ms_; }
    // link_previous's parts (the stage "pair"), ms: copies, instances, vertices, glows, backs, back grid, kept;
    // and its counts: copy groups, copy pairs weighed, vertices, back faces, glows
    const float* link_ms() const { return link_ms_; }
    const uint32_t* link_counts() const { return link_counts_; }
    uint32_t glow_rings() const { return glow_rings_; }
    // The game's horizontal field of view was widened by this much for
    // full-width viewports (widescreen culling): taken back out of their projection
    void set_fov_widened(float f) { fov_widened_ = f; }
    void set_view_wide(float f) { view_wide_ = f; }   // the 3D view's width over 4:3 (also where the game's culling is not widened)
    // The cars' shadows drawn by the game (dark see-through polygons on the
    // road) left out, where the traced sun shadows of the cars themselves
    // take their place
    void set_hide_blob_shadows(bool on) { hide_blob_shadows_ = on; }
    // FOREST (the race's course, from the game's RAM): its world lit with
    // more ambient light and as much less sun as keeps the sunlit ground as
    // bright (build). sun_on: the SUN option (r3d_sun_gains); shadows_on: the
    // sun shadows (the road's shadows the game paints with a grey colour left out)
    void set_forest(bool on, bool sun_on, bool shadows_on) { forest_ = on, sun_on_ = sun_on, shadows_on_ = shadows_on; }
    // Replacement textures (nullptr = none)
    void set_texture_pack(TexturePack* pack, R3DTextureRam* ram) {
        pack_ = pack;
        texture_ram_ = ram;
    }

    // Pictures of the port's own for models the port draws itself: copies of
    // the game's in VROM the game never uses (from own_from on, set_own_models),
    // so the same polygons can be told apart from the game's. Their polygons
    // with texture word tex take the picture (the rows top to bottom of a
    // PNG, TexturePack::own_picture). pictures: where they are loaded (kept
    // apart from set_texture_pack, which may be off)
    struct OwnPicture {
        std::string file;
        float top = 0, bottom = 1;
        bool flip = false;
        std::string over;   // optional PNG of the same size drawn over it (FOREST's PROTOTYPE badge)
    };
    void set_own_models(uint32_t own_from) { own_from_ = own_from; }
    void set_own_pictures(TexturePack* pictures) { own_pictures_ = pictures; }
    void own_texture(uint32_t tex, const OwnPicture& picture) { own_textures_[tex] = picture; }

private:
    float stage_ms_[7] = {};   // nodes, track, screen, pack, pair, smooth, sync
    float link_ms_[7] = {};
    uint32_t link_counts_[5] = {};
    struct Mat {
        float m[16];   // column-major
    };
    struct Attribs {
        int tex_x = 0, tex_y = 0, page = 0;
        float model_scale = 1, alpha = 1;
        // How solid a caster of sun shadows it is while the LOD fades it: of
        // two models cross-fading only the one more on screen casts (else the
        // shadow paled mid-swap), and a model fading in at the far end casts
        // as much as it is drawn
        float shadow = 1;
        bool no_cull = false;
    };
    struct PrevVertex {
        float pos[3] = {0, 0, 0};
        float nrm[3] = {0, 0, 0};
        float shade = 0;
        uint16_t u = 0, v = 0;
    };

    void viewport(uint32_t addr, int depth);
    void node(uint32_t addr, const Mat& m, Attribs a, int depth);
    void node_ptr(uint32_t ptr, const Mat& m, const Attribs& a, int depth);
    void pointer_list(uint32_t addr, const Mat& m, const Attribs& a, int depth);
    void model(uint32_t addr, const Mat& m, const Attribs& a);
    uint32_t model_word(uint32_t addr) const;
    Mat matrix(uint32_t index) const;
    void link_previous(R3DScene& out);
    // Each viewport's lens by its node, in the last frame built and the one
    // before (R3DViewport::prev_lens)
    std::unordered_map<uint32_t, std::array<float, 4>> lens_last_, lens_prev_;
    uint64_t lens_last_frame_ = ~0ull, lens_prev_frame_ = ~0ull;
    // Sega Rally 2: smooth normals on the cars (r3d_scene.cpp)
    static void smooth_car_normals(R3DScene& out);
    // ... and their see-through layers moved with the bodywork between frames
    static void sync_car_layers(R3DScene& out);
    uint32_t instance_key(uint32_t model_addr);
    void apply_texture_pack(R3DScene& out);

    R3DStateReader rd_;   // the frame being built
    const uint8_t* vrom_ = nullptr;
    size_t vrom_words_ = 0, vrom_mask_ = 0;
    R3DScene* out_ = nullptr;
    std::vector<R3DVertex> opaque_, trans_, backs_;
    uint32_t matrix_base_ = 0, lod_base_ = 0;
    uint32_t color_table_ = 0x400;
    Mat coord_sys_{};
    PrevVertex prev_[4];
    std::unordered_set<uint32_t> visited_viewports_;
    bool remove_letterbox_ = true;
    // Interpolation: every vertex gets a key (scene path + model instance +
    // polygon + corner) to find where it was in the previous frame
    std::vector<uint64_t> keys_, opaque_keys_, trans_keys_;
    // ... and every back face's corner (R3DScene::backs), the same keys: a
    // polygon that turns towards the camera, or away, is still followed
    std::vector<uint64_t> back_keys_, backs_keys_;
    // The back half's (build_back): the front's keys_, back_keys_ and viewport_instances_ of its frame
    std::vector<uint64_t> link_keys_, link_back_keys_;
    std::vector<std::vector<R3DInstance>> link_instances_;
    Part own_part_;   // build's
    // Polygon key (corner bits clear) -> its first vertex: an open-addressing
    // table kept from frame to frame (from Lost World)
    struct KeyIndex {
        static constexpr uint32_t EMPTY = ~0u;
        std::vector<uint64_t> keys;
        std::vector<uint32_t> vertex;   // EMPTY: free slot
        uint32_t mask = 0;
        void reset(size_t count);   // empty, with room for `count` keys
        void insert(uint64_t key, uint32_t v);   // the first vertex with a key stays
        uint32_t find(uint64_t key) const;       // EMPTY if absent
    };
    KeyIndex index_, prev_index_;                        // this frame's, the previous frame's
    // link_previous' glow sprites: the 3-unit cells round them, numbered in
    // the order first met (an open-addressing table kept from frame to frame),
    // and the scenery's corners in each, cell after cell in vertex order
    struct CellTable {
        static constexpr uint32_t EMPTY = ~0u;
        std::vector<uint64_t> keys;
        std::vector<uint32_t> ids;   // EMPTY: free slot
        uint32_t mask = 0, count = 0;
        void reset(size_t n);            // empty, with room for `n` keys
        void insert(uint64_t key);       // numbered 0, 1... as first inserted (grows past half full)
        uint32_t find(uint64_t key) const;   // its number, EMPTY if absent
    };
    CellTable glow_cells_;
    CellTable back_cells_;                      // link_previous: the 5 cm cells round the back corners left to place
    std::vector<uint32_t> back_todo_, back_cand_;   // ... those corners, and the corners facing the camera in their cells
    std::vector<std::pair<uint32_t, uint32_t>> glow_hits_;   // (cell, vertex)
    std::vector<uint32_t> glow_start_, glow_fill_, glow_list_;
    KeyIndex glow_seen_;                       // a corner's place -> the first corner there (the others never win)
    CellTable glow_fine_;                      // the same corners by half-unit cells
    std::vector<uint32_t> glow_fine_of_, glow_fine_start_, glow_fine_list_;
    CellTable glow_mid_;                       // ... and by 1.5-unit cells
    std::vector<uint32_t> glow_mid_start_, glow_mid_list_;
    std::vector<const R3DVertex*> glow_nears_;   // each glow's nearest scenery corner, this frame
    std::vector<uint64_t> glow_around_;          // ... and the 27 cells round it
    uint32_t glow_rings_ = 0;          // glows searched in the middle grid too
    KeyIndex back_front_, back_near_;                    // link_previous: the world's corners facing the camera, by place and by 5 cm cell
    std::vector<uint64_t> prev_keys_;                    // the previous frame's vertex keys
    std::vector<std::array<float, 3>> prev_positions_;   // the previous frame's vertices
    size_t prev_front_count_ = ~size_t(0);              // ... of which those facing the camera (the back faces after)
    struct PrevInstance {
        uint32_t key, path, start;
        float origin[3];
        float ride[3];
        uint32_t ride_on;
        float world[3];
        bool has_world;
    };
    std::unordered_set<uint32_t> placed_;   // copies the game put somewhere new this frame (pair_copies): they stand still in the world
    std::vector<PrevInstance> prev_instances_;   // for pairing identical copies by place
    void pair_copies(const R3DScene& out);
    std::vector<const R3DInstance*> bases_;      // (pair_copies: the models copies may ride on)
    // pair_copies' and link_previous' tables, kept from frame to frame (cleared, their buckets stay)
    std::unordered_map<uint32_t, std::vector<R3DInstance*>> copies_now_;
    std::unordered_map<uint32_t, std::vector<const PrevInstance*>> copies_before_;
    std::unordered_map<uint32_t, uint32_t> rekey_;
    std::unordered_map<uint32_t, std::array<float, 9>> prev_axes_, axes_;   // model instance -> its axes last frame, this frame
    // Instances that turned a lot since the previous frame, and how far their origin travelled meanwhile
    std::unordered_map<uint32_t, std::array<float, 3>> spinning_;
    std::unordered_map<uint32_t, std::array<float, 3>> prev_origins_, origins_;   // model instance -> its origin last frame, this frame
    // The world viewport's axes and camera last frame (link_previous: the glow sprites)
    float prev_world_axes_[9] = {}, prev_world_camera_[3] = {};
    bool prev_world_valid_ = false;
    std::unordered_map<uint32_t, uint32_t> instance_count_;
    uint32_t node_key_ = 0, viewport_key_ = 0;
    bool hide_blob_shadows_ = false;
    bool forest_ = false, sun_on_ = true, shadows_on_ = true;
    // settle_player_car: how far above the road the game keeps the player's car (-1: not known yet)
    void settle_player_car(R3DScene& out);
    struct CarLift {
        float height = -1;
        uint32_t skips = 0;
        uint64_t frame = 0, patch = 0;   // last seen, last measured by its patch
        float raw = 0;                   // the last measurement
        bool kerb = false;               // a step under the car is being waited out
    };
    std::unordered_map<uint32_t, CarLift> car_lifts_;   // by the car's viewport
    float fov_widened_ = 1.0f;
    float view_wide_ = 1.0f;
    TexturePack* pack_ = nullptr;
    R3DTextureRam* texture_ram_ = nullptr;
    std::unordered_map<uint32_t, uint32_t> frame_slots_;   // texture word -> slot, this frame
    TexturePack* own_pictures_ = nullptr;
    uint32_t own_from_ = 0x1000000;                           // VROM words of own models (none)
    std::unordered_map<uint32_t, OwnPicture> own_textures_;   // texture word -> picture (own models only)
    std::unordered_set<uint32_t> own_seen_;                   // own models' texture words already logged

    // Models drawn in each viewport, for the interpolation (copies of a model
    // are paired by place) and the world tracking
    std::vector<R3DInstance> instances_;                         // viewport being built
    std::vector<std::vector<R3DInstance>> viewport_instances_;   // per viewport, in build order
    R3DWorldTracker world_;
};
