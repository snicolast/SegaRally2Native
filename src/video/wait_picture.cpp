#include "wait_picture.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <thread>

#include "image_io.h"
#endif

namespace nico {

namespace {

const uint32_t GROUND = 0xFF0E0F12, TEXT = 0xFFC9CDD6, TRACK = 0xFF24272E, BAR = 0xFF0063F7;   // (the bar in the mark's blue)

// c over the pixel, a of it (0 to 255)
void blend(uint32_t& px, uint32_t c, uint32_t a) {
    uint32_t out = 0xFF000000;
    for (int shift = 0; shift < 24; shift += 8) {
        uint32_t under = (px >> shift) & 255, over = (c >> shift) & 255;
        out |= ((over * a + under * (255 - a) + 127) / 255) << shift;
    }
    px = out;
}

// The mark a quarter of the window's height (never larger than twice its
// own size, nor wider than half the window), a little above the middle
void mark_box(int w, int h, int mark_w, int mark_h, int& mw, int& mh, int& top) {
    mw = mh = 0;
    if (mark_w > 0 && mark_h > 0) {
        mh = std::max(0, std::min({h / 4, mark_h * 2, (w / 2) * mark_h / mark_w}));
        mw = mh * mark_w / mark_h;
    }
    top = std::max(0, h * 46 / 100 - mh / 2);
}

}  // namespace

int wait_line_top(int w, int h, int mark_w, int mark_h) {
    int mw, mh, top;
    mark_box(w, h, mark_w, mark_h, mw, mh, top);
    return top + mh + std::max(mh / 5, 8);
}

std::vector<uint32_t> wait_spinner_frame(int size, float turn) {
    std::vector<uint32_t> px(size_t(std::max(size, 0)) * size_t(std::max(size, 0)), 0u);
    if (size <= 0) return px;
    // A ring, its track dim, and an arc of a third of it in the bar's blue
    // that fades towards its tail; the whole goes round once per turn
    const float c = 0.5f * float(size), radius = 0.36f * float(size), half = std::max(1.0f, 0.06f * float(size));
    const float two_pi = 6.2831853f, head = (turn - std::floor(turn)) * two_pi, arc = two_pi / 3.0f;
    auto channel = [](uint32_t colour, int shift) { return float((colour >> shift) & 255); };
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            float dx = float(x) + 0.5f - c, dy = float(y) + 0.5f - c;
            float cover = std::clamp(half + 0.5f - std::fabs(std::sqrt(dx * dx + dy * dy) - radius), 0.0f, 1.0f);
            if (cover <= 0.0f) continue;
            // How far behind the head, clockwise (0 at the head, up to a turn)
            float behind = head - std::atan2(dx, -dy);
            behind -= two_pi * std::floor(behind / two_pi);
            float lit = behind < arc ? 1.0f - behind / arc : 0.0f;
            lit *= lit;   // (a soft tail)
            float rgb[3];
            for (int k = 0; k < 3; k++)
                rgb[k] = channel(TRACK, 16 - 8 * k) * (1 - lit) + channel(BAR, 16 - 8 * k) * lit;
            // premultiplied, as a layered window takes it
            px[size_t(y) * size + x] = uint32_t(cover * 255.0f + 0.5f) << 24 | uint32_t(rgb[0] * cover + 0.5f) << 16 |
                                       uint32_t(rgb[1] * cover + 0.5f) << 8 | uint32_t(rgb[2] * cover + 0.5f);
        }
    return px;
}

// The text's letters are a 36th of the window's height, and its strip twice that
int wait_text_rows(int h) { return 2 * std::max(13, h / 36); }

std::vector<uint32_t> wait_compose(int w, int h, const uint32_t* mark, int mark_w, int mark_h, const uint8_t* text,
                                   int text_w, float done) {
    std::vector<uint32_t> px(size_t(std::max(w, 0)) * size_t(std::max(h, 0)), GROUND);
    if (w <= 0 || h <= 0) return px;
    int mw = 0, mh = 0, top = 0;
    if (mark) mark_box(w, h, mark_w, mark_h, mw, mh, top);
    else mark_box(w, h, 0, 0, mw, mh, top);
    int rows = wait_text_rows(h);
    if (mw > 0 && mh > 0) {
        int left = (w - mw) / 2;
        // Each pixel the average of the mark's texels under it (2x2 points of
        // it, each between four texels): a mark made smaller keeps its edges
        float sx = float(mark_w) / mw, sy = float(mark_h) / mh;
        auto texel = [&](int x, int y, float out[4]) {
            uint32_t t = mark[size_t(std::clamp(y, 0, mark_h - 1)) * mark_w + std::clamp(x, 0, mark_w - 1)];
            float a = float(t >> 24) / 255.0f;
            out[0] = float((t >> 16) & 255) * a, out[1] = float((t >> 8) & 255) * a, out[2] = float(t & 255) * a, out[3] = a;
        };
        for (int y = 0; y < mh && top + y < h; y++)
            for (int x = 0; x < mw; x++) {
                float sum[4] = {0, 0, 0, 0};
                for (int j = 0; j < 2; j++)
                    for (int i = 0; i < 2; i++) {
                        float u = (x + 0.25f + 0.5f * i) * sx - 0.5f, v = (y + 0.25f + 0.5f * j) * sy - 0.5f;
                        int x0 = int(std::floor(u)), y0 = int(std::floor(v));
                        float fu = u - x0, fv = v - y0, t[4][4];
                        texel(x0, y0, t[0]), texel(x0 + 1, y0, t[1]), texel(x0, y0 + 1, t[2]), texel(x0 + 1, y0 + 1, t[3]);
                        for (int k = 0; k < 4; k++)
                            sum[k] += 0.25f * ((t[0][k] * (1 - fu) + t[1][k] * fu) * (1 - fv) + (t[2][k] * (1 - fu) + t[3][k] * fu) * fv);
                    }
                if (sum[3] <= 0.0f) continue;
                // (colour times alpha so far: the colour alone again)
                uint32_t c = uint32_t(std::clamp(sum[0] / sum[3], 0.0f, 255.0f) + 0.5f) << 16 |
                             uint32_t(std::clamp(sum[1] / sum[3], 0.0f, 255.0f) + 0.5f) << 8 |
                             uint32_t(std::clamp(sum[2] / sum[3], 0.0f, 255.0f) + 0.5f);
                blend(px[size_t(top + y) * w + left + x], c, uint32_t(std::clamp(sum[3], 0.0f, 1.0f) * 255.0f + 0.5f));
            }
    }
    // The text's strip under the mark, centred
    int text_top = wait_line_top(w, h, mark ? mark_w : 0, mark ? mark_h : 0);
    if (text && text_w > 0) {
        int left = (w - text_w) / 2;
        for (int y = 0; y < rows && text_top + y < h; y++)
            for (int x = std::max(0, -left); x < text_w && left + x < w; x++)
                if (uint8_t a = text[size_t(y) * text_w + x]) blend(px[size_t(text_top + y) * w + left + x], TEXT, a);
    }
    // The bar under it: thin, a third of the window wide at most
    if (done >= 0.0f) {
        int bar_w = std::clamp(mw * 2, 160, std::max(160, w / 3)), bar_h = std::max(2, h / 300);
        bar_w = std::min(bar_w, w);
        int left = (w - bar_w) / 2, bar_top = text_top + rows + std::max(rows / 4, 4);
        int filled = int(std::clamp(done, 0.0f, 1.0f) * bar_w + 0.5f);
        for (int y = bar_top; y < bar_top + bar_h && y < h; y++)
            for (int x = 0; x < bar_w; x++) px[size_t(y) * w + left + x] = x < filled ? BAR : TRACK;
    }
    return px;
}

#ifdef _WIN32
namespace {

// The mark, read once (the game's logo, res/menu/logo.png, as 0xAARRGGBB)
const std::vector<uint32_t>& logo(int& w, int& h) {
    static int mark_w = 0, mark_h = 0;
    static const std::vector<uint32_t> mark = [] {
        std::vector<uint32_t> px;
        std::vector<uint8_t> rgba;
        if (png_load("res/menu/logo.png", mark_w, mark_h, rgba) && rgba.size() >= size_t(mark_w) * mark_h * 4) {
            px.resize(size_t(mark_w) * mark_h);
            for (size_t i = 0; i < px.size(); i++)
                px[i] = uint32_t(rgba[i * 4 + 3]) << 24 | uint32_t(rgba[i * 4]) << 16 | uint32_t(rgba[i * 4 + 1]) << 8 |
                        rgba[i * 4 + 2];
        } else {
            mark_w = mark_h = 0;
        }
        return px;
    }();
    w = mark_w, h = mark_h;
    return mark;
}

}  // namespace

std::vector<uint32_t> wait_picture(int w, int h, const char* line, float done) {
    int mark_w = 0, mark_h = 0;
    const std::vector<uint32_t>& mark = logo(mark_w, mark_h);
    // The text, drawn by Windows white on black in a strip of its own: how
    // white each pixel came out is how much of it the letters cover
    std::vector<uint8_t> text;
    int rows = wait_text_rows(h), text_w = std::max(w, 0);
    if (line && *line && text_w > 0) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = text_w;
        bi.bmiHeader.biHeight = -rows;   // (rows top to bottom)
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bitmap = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
        if (bitmap && bits) {
            HFONT font = CreateFontA(-(rows / 2), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                     CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
            HGDIOBJ old_bitmap = SelectObject(dc, bitmap), old_font = font ? SelectObject(dc, font) : nullptr;
            std::fill_n(static_cast<uint32_t*>(bits), size_t(text_w) * rows, 0u);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(255, 255, 255));
            RECT r{0, 0, text_w, rows};
            DrawTextA(dc, line, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            GdiFlush();
            text.resize(size_t(text_w) * rows);
            const uint32_t* drawn = static_cast<const uint32_t*>(bits);
            for (size_t i = 0; i < text.size(); i++) text[i] = uint8_t((drawn[i] >> 8) & 255);
            if (old_font) SelectObject(dc, old_font);
            SelectObject(dc, old_bitmap);
            if (font) DeleteObject(font);
        }
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
    }
    return wait_compose(w, h, mark.empty() ? nullptr : mark.data(), mark_w, mark_h, text.empty() ? nullptr : text.data(),
                        text_w, done);
}

// The spinner: a window of its own with a thread of its own, laid over the
// presenter's where the line goes. The presenter's thread is busy (loading,
// compiling) and its Vulkan queue is not to be shared, so this one draws
// with GDI into a layered window, on the dark ground the picture already has
struct WaitSpinner::Impl {
    HWND owner = nullptr;
    std::thread thread;
    std::atomic<bool> stop{false}, wanted{false};

    void run() {
        HINSTANCE inst = GetModuleHandleA(nullptr);
        WNDCLASSEXA wc{sizeof(wc)};
        wc.lpfnWndProc = DefWindowProcA;
        wc.hInstance = inst;
        wc.lpszClassName = "NicoWaitSpinner";
        RegisterClassExA(&wc);   // (a second time: already there, fine)
        // Not owned by the presenter's window: an owned one would wait on that busy thread
        HWND wnd = CreateWindowExA(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                   wc.lpszClassName, "", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, inst, nullptr);
        if (!wnd) return;
        int mark_w = 0, mark_h = 0;
        logo(mark_w, mark_h);
        HDC screen = GetDC(nullptr), dc = CreateCompatibleDC(screen);
        HBITMAP bitmap = nullptr;
        void* bits = nullptr;
        int size = 0;
        bool shown = false;
        const ULONGLONG start = GetTickCount64();
        while (!stop) {
            MSG msg;
            while (PeekMessageA(&msg, wnd, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
            RECT client{};
            POINT corner{0, 0};
            bool show = wanted && IsWindowVisible(owner) && !IsIconic(owner) && GetForegroundWindow() == owner &&
                        GetClientRect(owner, &client) && ClientToScreen(owner, &corner) && client.right > 0 && client.bottom > 0;
            if (show) {
                int w = client.right, h = client.bottom, want = std::max(16, wait_text_rows(h) * 3 / 4);
                if (want != size || !bitmap) {
                    if (bitmap) DeleteObject(bitmap);
                    BITMAPINFO bi{};
                    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
                    bi.bmiHeader.biWidth = want;
                    bi.bmiHeader.biHeight = -want;
                    bi.bmiHeader.biPlanes = 1;
                    bi.bmiHeader.biBitCount = 32;
                    bi.bmiHeader.biCompression = BI_RGB;
                    bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                    size = bitmap && bits ? want : 0;
                }
                if (size > 0) {
                    float turn = float(GetTickCount64() - start) / 900.0f;   // a turn in 0.9 s
                    std::vector<uint32_t> px = wait_spinner_frame(size, turn);
                    memcpy(bits, px.data(), px.size() * 4);
                    HGDIOBJ old = SelectObject(dc, bitmap);
                    // in the line's place, under the mark
                    int rows = wait_text_rows(h), top = wait_line_top(w, h, mark_w, mark_h) + (rows - size) / 2;
                    POINT at{corner.x + (w - size) / 2, corner.y + top}, from{0, 0};
                    SIZE extent{size, size};
                    BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                    UpdateLayeredWindow(wnd, screen, &at, &extent, dc, &from, 0, &blend, ULW_ALPHA);
                    SelectObject(dc, old);
                    if (!shown) ShowWindow(wnd, SW_SHOWNOACTIVATE), shown = true;
                }
            } else if (shown) {
                ShowWindow(wnd, SW_HIDE), shown = false;
            }
            Sleep(16);
        }
        DestroyWindow(wnd);
        if (bitmap) DeleteObject(bitmap);
        DeleteDC(dc);
        ReleaseDC(nullptr, screen);
    }
};

void WaitSpinner::show(void* owner, bool on) {
    if (!impl_) {
        if (!on || !owner) return;
        impl_ = new Impl;
        impl_->owner = static_cast<HWND>(owner);
        impl_->wanted = true;
        impl_->thread = std::thread([impl = impl_] { impl->run(); });
        return;
    }
    impl_->wanted = on;
}

void WaitSpinner::stop() {
    if (!impl_) return;
    impl_->stop = true;
    if (impl_->thread.joinable()) impl_->thread.join();
    delete impl_;
    impl_ = nullptr;
}
#else
struct WaitSpinner::Impl {};
void WaitSpinner::show(void*, bool) {}
void WaitSpinner::stop() {}
#endif

WaitSpinner::~WaitSpinner() { stop(); }

}  // namespace nico
