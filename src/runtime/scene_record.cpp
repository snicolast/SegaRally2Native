#include "scene_record.h"

#include <cstring>

#include "runtime.h"   // g_texture_ram

namespace {
constexpr char MAGIC[8] = {'S', 'R', '2', 'S', 'C', 'N', '0', '1'};
constexpr uint32_t TAG_TEXTURE = 0x52584554;   // "TEXR": rows of texture RAM
constexpr uint32_t TAG_FRAME = 0x4D415246;     // "FRAM"
constexpr int TEX_W = 2048, TEX_H = 2048;
constexpr size_t QUEUE_MAX = 600;   // frames waiting (~10 s) before the newest are dropped
}

bool SceneRecorder::open(const char* path) {
    f_ = fopen(path, "wb");
    if (!f_) return false;
    setvbuf(f_, nullptr, _IOFBF, 4 << 20);
    fwrite(MAGIC, 1, 8, f_);
    thread_ = std::thread([this] { run(); });
    printf("[scene record] %s\n", path);
    return true;
}

void SceneRecorder::add(std::shared_ptr<const R3DFrameState> state, const SceneSettings& settings) {
    if (!f_) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= QUEUE_MAX) {
            dropped_++;
            return;
        }
        queue_.push_back({std::move(state), settings});
    }
    cv_.notify_one();
}

void SceneRecorder::close() {
    if (!f_) return;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    cv_.notify_one();
    if (thread_.joinable()) thread_.join();
    fclose(f_);
    f_ = nullptr;
    printf("[scene record] %llu frames written, %llu dropped\n", (unsigned long long)frames_, (unsigned long long)dropped_);
}

void SceneRecorder::run() {
    for (;;) {
        Item item;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) return;   // (stopped, all written)
            item = std::move(queue_.front());
            queue_.pop_front();
        }
        // The texture RAM's rows changed since last looked at (every 4th frame: it
        // changes as a stage loads, seldom during the race)
        if (frames_ % 4 == 0) {
            g_texture_ram.copy_all(texels_now_);
            bool first = texels_.empty();
            for (int y = 0; y < TEX_H;) {
                auto row_same = [&](int r) {
                    return !first && memcmp(&texels_now_[size_t(r) * TEX_W], &texels_[size_t(r) * TEX_W], TEX_W * 2) == 0;
                };
                if (row_same(y)) {
                    y++;
                    continue;
                }
                int y1 = y + 1;
                while (y1 < TEX_H && !row_same(y1)) y1++;
                uint32_t h[3] = {TAG_TEXTURE, uint32_t(y), uint32_t(y1 - y)};
                fwrite(h, 4, 3, f_);
                fwrite(&texels_now_[size_t(y) * TEX_W], 2, size_t(y1 - y) * TEX_W, f_);
                y = y1;
            }
            texels_.swap(texels_now_);
        }
        const R3DFrameState& s = *item.state;
        const SceneSettings& st = item.settings;
        uint32_t tag = TAG_FRAME, count = uint32_t(s.pages.size());
        fwrite(&tag, 4, 1, f_);
        fwrite(&s.frame, 8, 1, f_);
        fwrite(&s.vblank, 8, 1, f_);
        fwrite(&s.time, 8, 1, f_);
        fwrite(&s.flushed, 8, 1, f_);
        fwrite(&st.fov_widened, 4, 1, f_);
        fwrite(&st.view_wide, 4, 1, f_);
        uint8_t flags[4] = {st.hide_blob_shadows, st.forest, st.sun, st.shadows};
        fwrite(flags, 1, 4, f_);
        fwrite(&count, 4, 1, f_);
        std::unordered_map<uint32_t, std::shared_ptr<const R3DPage>> now;
        for (const auto& [key, page] : s.pages) {
            auto it = pages_.find(key);
            uint8_t changed = it == pages_.end() || (it->second != page && memcmp(it->second->data(), page->data(), page->size()) != 0);
            fwrite(&key, 4, 1, f_);
            fwrite(&changed, 1, 1, f_);
            if (changed) fwrite(page->data(), 1, page->size(), f_);
            now[key] = page;
        }
        pages_.swap(now);
        frames_++;
    }
}

bool SceneReader::open(const char* path) {
    f_ = fopen(path, "rb");
    if (!f_) return false;
    setvbuf(f_, nullptr, _IOFBF, 4 << 20);
    char magic[8];
    if (fread(magic, 1, 8, f_) != 8 || memcmp(magic, MAGIC, 8) != 0) return false;
    texels_.assign(size_t(TEX_W) * TEX_H, 0);
    return true;
}

bool SceneReader::next(R3DFrameState& state, SceneSettings& settings) {
    bool textures = false;
    for (;;) {
        uint32_t tag;
        if (fread(&tag, 4, 1, f_) != 1) return false;
        if (tag == TAG_TEXTURE) {
            uint32_t y0, n;
            if (fread(&y0, 4, 1, f_) != 1 || fread(&n, 4, 1, f_) != 1 || y0 + n > uint32_t(TEX_H)) return false;
            if (fread(&texels_[size_t(y0) * TEX_W], 2, size_t(n) * TEX_W, f_) != size_t(n) * TEX_W) return false;
            textures = true;
            continue;
        }
        if (tag != TAG_FRAME) return false;
        break;
    }
    if (textures) g_texture_ram.load_all(texels_);
    uint8_t flags[4];
    uint32_t count;
    bool ok = fread(&state.frame, 8, 1, f_) == 1 && fread(&state.vblank, 8, 1, f_) == 1 && fread(&state.time, 8, 1, f_) == 1 &&
              fread(&state.flushed, 8, 1, f_) == 1 && fread(&settings.fov_widened, 4, 1, f_) == 1 &&
              fread(&settings.view_wide, 4, 1, f_) == 1 && fread(flags, 1, 4, f_) == 4 && fread(&count, 4, 1, f_) == 1;
    if (!ok) return false;
    settings.hide_blob_shadows = flags[0], settings.forest = flags[1], settings.sun = flags[2], settings.shadows = flags[3];
    state.pages.clear();
    std::unordered_map<uint32_t, std::shared_ptr<const R3DPage>> now;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t key;
        uint8_t changed;
        if (fread(&key, 4, 1, f_) != 1 || fread(&changed, 1, 1, f_) != 1) return false;
        std::shared_ptr<const R3DPage> page;
        if (changed) {
            auto p = std::make_shared<R3DPage>();
            if (fread(p->data(), 1, p->size(), f_) != p->size()) return false;
            page = p;
        } else {
            auto it = pages_.find(key);
            if (it == pages_.end()) return false;
            page = it->second;
        }
        now[key] = page;
        state.pages[key] = page;
    }
    pages_.swap(now);
    return true;
}
