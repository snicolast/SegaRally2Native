// Reads the PNGs of the 2D packs (Pack2D, SkyPack) on a thread of its own.
// Read when a picture was first shown, each held up the 3D scene while the
// disk and the PNG decoder took their time: the rev counter at the start, the
// gear box at each new gear, the co-driver's arrow before each new kind of
// bend (issue #248: with a hard disk the picture stops, the sound goes on).
// The packs ask every frame for what they show and draw the game's own until
// it is here (TexturePack has a thread like this one for the liveries).
#pragma once
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "image_io.h"

class PictureReader {
public:
    struct Picture {
        bool ok = false;   // false: the file could not be read
        RgbaImage img;
        std::vector<uint32_t> low;   // for `prepare` (SkyPack's reduction)
    };
    // prepare: more work on each picture read, on this thread
    explicit PictureReader(std::function<void(Picture&)> prepare = {});
    ~PictureReader();

    // To be read when there is nothing more urgent; kept until taken
    void ask(const std::string& path);
    // Never waits. false: not read yet, it goes before the others
    bool ready(const std::string& path);
    // One that is ready. Asked for again, it is read again
    Picture take(const std::string& path);

private:
    void run();

    enum class State { Queued, Urgent, Reading, Read };
    struct File {
        State state = State::Queued;
        Picture picture;
    };
    std::function<void(Picture&)> prepare_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::unordered_map<std::string, File> files_;
    std::deque<std::string> queue_, urgent_;
    bool stop_ = false;
    std::thread thread_;   // (last: it uses all of the above)
};
