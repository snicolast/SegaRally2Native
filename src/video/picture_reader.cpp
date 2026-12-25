#include "picture_reader.h"

#include <windows.h>
#include <objbase.h>

#include <algorithm>
#include <utility>

PictureReader::PictureReader(std::function<void(Picture&)> prepare)
    : prepare_(std::move(prepare)), thread_([this] { run(); }) {}

PictureReader::~PictureReader() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    wake_.notify_one();
    thread_.join();
}

void PictureReader::ask(const std::string& path) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!files_.try_emplace(path).second) return;
        queue_.push_back(path);
    }
    wake_.notify_one();
}

bool PictureReader::ready(const std::string& path) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto [it, added] = files_.try_emplace(path);
        File& f = it->second;
        if (f.state == State::Read) return true;
        if (f.state != State::Queued) return false;
        if (!added) queue_.erase(std::find(queue_.begin(), queue_.end(), path));
        f.state = State::Urgent;
        urgent_.push_back(path);
    }
    wake_.notify_one();
    return false;
}

PictureReader::Picture PictureReader::take(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = files_.find(path);
    if (it == files_.end() || it->second.state != State::Read) return {};
    Picture p = std::move(it->second.picture);
    files_.erase(it);
    return p;
}

void PictureReader::run() {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);   // (the PNG codec's)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        wake_.wait(lock, [&] { return stop_ || !urgent_.empty() || !queue_.empty(); });
        if (stop_) break;
        std::deque<std::string>& from = urgent_.empty() ? queue_ : urgent_;
        const std::string path = std::move(from.front());
        from.pop_front();
        files_[path].state = State::Reading;
        lock.unlock();
        Picture p;
        p.ok = png_load(path, p.img.w, p.img.h, p.img.rgba) && p.img.w > 0 && p.img.h > 0;
        if (p.ok && prepare_) prepare_(p);
        lock.lock();
        File& f = files_[path];
        f.picture = std::move(p);
        f.state = State::Read;
    }
    lock.unlock();
    if (SUCCEEDED(com)) CoUninitialize();
}
