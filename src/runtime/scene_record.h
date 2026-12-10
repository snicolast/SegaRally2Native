// Debugging aid: the 3D scenes of a drive recorded as the game made them
// (SR2_SCENE_RECORD=file) and read back for the scene builder offline
// (SR2_SCENE_BENCH=file, app.cpp): the builder timed on the very same frames
// every time, and its scenes compared from one version of it to the next.
// The file holds each frame's Real3D pages that changed since the frame
// before, the texture RAM's rows that changed, and the builder's settings.
#pragma once
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../video/r3d_state.h"

struct SceneSettings {   // R3DSceneBuilder's set_* of the frame
    float fov_widened = 1, view_wide = 1;
    uint8_t hide_blob_shadows = 0, forest = 0, sun = 1, shadows = 1;
};

// Written on a thread of its own (the frames wait in a queue), so the drive
// recorded goes on as it would
class SceneRecorder {
public:
    bool open(const char* path);
    void add(std::shared_ptr<const R3DFrameState> state, const SceneSettings& settings);
    void close();
    ~SceneRecorder() { close(); }

private:
    struct Item {
        std::shared_ptr<const R3DFrameState> state;
        SceneSettings settings;
    };
    void run();
    FILE* f_ = nullptr;
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Item> queue_;
    bool stop_ = false;
    uint64_t dropped_ = 0, frames_ = 0;
    // (the writer's: the pages last written, and the texture RAM)
    std::unordered_map<uint32_t, std::shared_ptr<const R3DPage>> pages_;
    std::vector<uint16_t> texels_, texels_now_;
};

// Frame after frame; the texture RAM's changes go into g_texture_ram
class SceneReader {
public:
    bool open(const char* path);
    bool next(R3DFrameState& state, SceneSettings& settings);
    ~SceneReader() {
        if (f_) fclose(f_);
    }

private:
    FILE* f_ = nullptr;
    std::unordered_map<uint32_t, std::shared_ptr<const R3DPage>> pages_;
    std::vector<uint16_t> texels_;
};
