#include "vk_presenter.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "dlss.h"
#include "../common/clock.h"

namespace {

bool check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) {
        fprintf(stderr, "[vulkan] %s failed (%d)\n", what, int(r));
        return false;
    }
    return true;
}

}  // namespace

void vk_image_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                      VkImageAspectFlags aspect, uint32_t layers) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, 0, 1, 0, layers};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &b);
}

// What vkGetPipelineCacheData wrote for this very GPU and driver (header
// version one: size, version, vendor, device, cache UUID); anything else,
// a file from another card or an older driver, is left out
static bool cache_matches(const std::vector<uint8_t>& data, const VkPhysicalDeviceProperties& props) {
    if (data.size() < 16 + VK_UUID_SIZE) return false;
    uint32_t head[4];
    memcpy(head, data.data(), sizeof(head));
    return head[0] >= 16 + VK_UUID_SIZE && head[0] <= data.size() && head[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE &&
           head[2] == props.vendorID && head[3] == props.deviceID &&
           !memcmp(data.data() + 16, props.pipelineCacheUUID, VK_UUID_SIZE);
}

void VkPresenter::save_pipeline_cache() {
    if (!pipeline_cache_ || pipeline_cache_file_.empty()) return;
    size_t size = 0;
    if (vkGetPipelineCacheData(device_, pipeline_cache_, &size, nullptr) != VK_SUCCESS || size == 0) return;
    if (size != pipeline_cache_saved_) {   // (the same size: nothing new compiled since it was loaded or written)
        std::vector<uint8_t> data(size);
        if (vkGetPipelineCacheData(device_, pipeline_cache_, &size, data.data()) != VK_SUCCESS) return;
        // (its folder, if it is not there yet: one level, as a game's save/)
        if (size_t slash = pipeline_cache_file_.find_last_of("/\\"); slash != std::string::npos)
            CreateDirectoryA(pipeline_cache_file_.substr(0, slash).c_str(), nullptr);
        // Written aside and then moved over: a run cut short leaves the old file whole
        // (aside under this process' own name: a versus' two copies may save at once)
        std::string tmp = pipeline_cache_file_ + "." + std::to_string(GetCurrentProcessId()) + ".tmp";
        FILE* f = fopen(tmp.c_str(), "wb");
        if (!f) return;
        bool ok = fwrite(data.data(), 1, size, f) == size;
        ok = fclose(f) == 0 && ok;
        if (ok && MoveFileExA(tmp.c_str(), pipeline_cache_file_.c_str(), MOVEFILE_REPLACE_EXISTING)) pipeline_cache_saved_ = size;
        else {
            DeleteFileA(tmp.c_str());
            return;
        }
    }
    // The shaders the file now holds the pipelines of (pipelines_kept)
    if (shaders_now_ && shaders_now_ != shaders_kept_ && pipeline_cache_saved_)
        if (FILE* f = fopen((pipeline_cache_file_ + ".for").c_str(), "w")) {
            fprintf(f, "%016llx\n", static_cast<unsigned long long>(shaders_now_));
            fclose(f);
            shaders_kept_ = shaders_now_;
        }
}

bool VkPresenter::pipelines_kept(uint64_t shaders) {
    shaders_now_ = shaders;
    if (!shaders_kept_ && !pipeline_cache_file_.empty())
        if (FILE* f = fopen((pipeline_cache_file_ + ".for").c_str(), "r")) {
            unsigned long long kept = 0;
            if (fscanf(f, "%llx", &kept) == 1) shaders_kept_ = kept;
            fclose(f);
        }
    // (pipeline_cache_saved_: the file was there and the driver took it)
    return shaders && shaders == shaders_kept_ && pipeline_cache_saved_ > 0;
}

void VkPresenter::show_wait(const char* line, float done) {
    if (!device_ || !swapchain_) return;
    wait_line_ = line ? line : "";
    wait_done_ = done;
    waiting_ = true;
    // The picture's bytes go to the swapchain's image as they are
    bool bgra = format_ == VK_FORMAT_B8G8R8A8_UNORM || format_ == VK_FORMAT_B8G8R8A8_SRGB;
    bool rgba = format_ == VK_FORMAT_R8G8B8A8_UNORM || format_ == VK_FORMAT_R8G8B8A8_SRGB;
    if (!bgra && !rgba) return;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    bool shown = false;
    in_wait_ = true;
    // (twice at most: the first may find the swapchain out of date and only make it again;
    // not again after a buffer that could not be filled)
    for (int attempt = 0; attempt < 2 && !shown && !buffer; attempt++)
        frame([&](VkCommandBuffer cmd, VkImageView, VkExtent2D extent) {
            std::vector<uint32_t> px = nico::wait_picture(int(extent.width), int(extent.height), line, done);
            if (rgba)
                for (uint32_t& p : px) p = (p & 0xFF00FF00u) | ((p >> 16) & 255u) | ((p & 255u) << 16);
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bci.size = VkDeviceSize(px.size()) * 4;
            bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            if (px.empty() || vkCreateBuffer(device_, &bci, nullptr, &buffer) != VK_SUCCESS) return;
            VkMemoryRequirements req;
            vkGetBufferMemoryRequirements(device_, buffer, &req);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            mai.allocationSize = req.size;
            mai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                      VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            void* data = nullptr;
            if (mai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(device_, &mai, nullptr, &memory) != VK_SUCCESS ||
                vkBindBufferMemory(device_, buffer, memory, 0) != VK_SUCCESS ||
                vkMapMemory(device_, memory, 0, VK_WHOLE_SIZE, 0, &data) != VK_SUCCESS)
                return;
            memcpy(data, px.data(), px.size() * 4);
            vkUnmapMemory(device_, memory);
            vk_image_barrier(cmd, current_image_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            VkBufferImageCopy c{};
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageExtent = {extent.width, extent.height, 1};
            vkCmdCopyBufferToImage(cmd, buffer, current_image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
            vk_image_barrier(cmd, current_image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            shown = true;
        });
    in_wait_ = false;
    // (the copy done before its buffer goes)
    if (buffer || memory) vkQueueWaitIdle(queue_);
    if (buffer) vkDestroyBuffer(device_, buffer, nullptr);
    if (memory) vkFreeMemory(device_, memory, nullptr);
    // A look at the window's messages, taking none of them: while the
    // pipelines compile nobody reads them, and after five seconds Windows took
    // the window for hung ("Not responding", the picture whitened over). A
    // look is enough for it; what is waiting stays for the owner's own loop
    MSG msg;
    PeekMessageA(&msg, nullptr, 0, 0, PM_NOREMOVE);
    // No line (start-up's mark alone, or the compile done): the spinner says
    // the program is still at work; with a line, its bar says it instead
    if (shown) spinner_.show(hwnd_, wait_line_.empty());
}

VkShaderModule VkPresenter::shader_module(const uint32_t* code, size_t bytes) const {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(device_, &ci, nullptr, &m);
    return m;
}

uint32_t VkPresenter::find_memory(uint32_t type_bits, VkMemoryPropertyFlags flags) const {
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(gpu_, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; i++)
        if ((type_bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags) return i;
    return UINT32_MAX;
}

VkPresenter::MemoryUse VkPresenter::memory_use() const {
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2};
    if (memory_budget_) props.pNext = &budget;
    vkGetPhysicalDeviceMemoryProperties2(gpu_, &props);
    VkDeviceSize total = 0, used = 0, may_use = 0;
    for (uint32_t i = 0; i < props.memoryProperties.memoryHeapCount; i++) {
        if (!(props.memoryProperties.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
        total += props.memoryProperties.memoryHeaps[i].size;
        used += budget.heapUsage[i];
        may_use += budget.heapBudget[i];
    }
    return {uint32_t(total >> 20), uint32_t(used >> 20), uint32_t(may_use >> 20)};
}

LRESULT CALLBACK VkPresenter::wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = reinterpret_cast<VkPresenter*>(GetWindowLongPtrA(hwnd, GWLP_USERDATA));
    if (self && self->input_hook) {
        switch (msg) {
        case WM_KEYDOWN: case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MOUSEWHEEL:
            if (self->input_hook(msg, wp, lp)) return 0;
            break;
        }
    }
    switch (msg) {
    case WM_CLOSE:
        if (self) self->quit_ = true;
        return 0;
    case WM_SIZE:
        if (self) self->resized_ = true;
        return 0;
    case WM_ACTIVATEAPP:
        if (self) self->on_activate(wp != 0);
        break;
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE && self) self->quit_ = true;
        if (wp == VK_F11 && self) self->toggle_fullscreen();
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {   // the renderer draws its own crosshair (menus use the arrow)
            SetCursor(self && self->show_cursor_ ? LoadCursor(nullptr, IDC_ARROW) : nullptr);
            return TRUE;
        }
        break;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN && self) { self->toggle_fullscreen(); return 0; }   // Alt+Enter
        break;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

void VkPresenter::set_cursor_visible(bool visible) {
    if (visible == show_cursor_) return;
    show_cursor_ = visible;
    // WM_SETCURSOR only comes when the mouse moves: change it now if it is over the window
    POINT p;
    if (GetForegroundWindow() == hwnd_ && GetCursorPos(&p) && WindowFromPoint(p) == hwnd_ &&
        SendMessageA(hwnd_, WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y)) == HTCLIENT)
        SetCursor(visible ? LoadCursor(nullptr, IDC_ARROW) : nullptr);
}

void VkPresenter::toggle_fullscreen() {
    if (fullscreen_) set_mode(0, 0, 0);
    else set_mode(full_mode_, full_w_, full_h_);
}

// Exclusive full screen and Alt+Tab (or another window taking the focus):
// the desktop's mode back and the game minimised; back to the game: its mode again
void VkPresenter::on_activate(bool active) {
    if (mode_ != 2 || full_w_ <= 0 || full_h_ <= 0) return;
    if (!active && changed_display_) {
        restore_display();
        ShowWindow(hwnd_, SW_MINIMIZE);
        lost_display_ = true;
    } else if (active && lost_display_) {
        lost_display_ = false;
        ShowWindow(hwnd_, SW_RESTORE);
        set_mode(2, full_w_, full_h_);
    }
}

void VkPresenter::restore_display() {   // the monitor back to the desktop's mode
    if (!changed_display_) return;
    MONITORINFOEXA mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoA(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY), &mi);
    ChangeDisplaySettingsExA(mi.szDevice, nullptr, nullptr, 0, nullptr);
    changed_display_ = false;
}

void VkPresenter::set_mode(int mode, int w, int h) {
    static const bool dry_run = getenv("SR2_DISPLAY_DRYRUN") != nullptr;
    mode = std::clamp(mode, 0, 2);
    MONITORINFOEXA mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoA(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY), &mi);
    if (mode) full_mode_ = mode, full_w_ = w, full_h_ = h;
    if (dry_run) {   // tests: nothing changes on the screen
        LONG test = DISP_CHANGE_SUCCESSFUL;
        if (mode == 2 && w > 0 && h > 0) {
            DEVMODEA dm{};
            dm.dmSize = sizeof(dm);
            dm.dmPelsWidth = DWORD(w), dm.dmPelsHeight = DWORD(h);
            dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
            test = ChangeDisplaySettingsExA(mi.szDevice, &dm, nullptr, CDS_FULLSCREEN | CDS_TEST, nullptr);
        }
        printf("[display] dry run: mode %d, %dx%d%s\n", mode, w, h,
               mode == 2 && w > 0 ? (test == DISP_CHANGE_SUCCESSFUL ? " (Windows: the monitor can take it)" : " (Windows: refused)") : "");
        mode_ = mode;
        fullscreen_ = mode != 0;
        return;
    }
    DWORD style = GetWindowLongA(hwnd_, GWL_STYLE);
    if (mode != 2) restore_display();
    if (mode == 0) {
        if (fullscreen_) {
            SetWindowLongA(hwnd_, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
            SetWindowPlacement(hwnd_, &placement_);
            SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        }
        if (w > 0 && h > 0) {   // RESOLUTION: the window's inside; smaller (same shape) where it does not fit, centred
            if (IsZoomed(hwnd_)) ShowWindow(hwnd_, SW_RESTORE);
            RECT frame{0, 0, 100, 100};
            AdjustWindowRect(&frame, WS_OVERLAPPEDWINDOW, FALSE);
            int bw = frame.right - frame.left - 100, bh = frame.bottom - frame.top - 100;   // the borders and the title bar
            RECT work = mi.rcWork;
            int ww = work.right - work.left, wh = work.bottom - work.top;
            double k = std::min({1.0, double(ww - bw) / w, double(wh - bh) / h});
            int cw = std::max(320, int(w * k + 0.5)), ch = std::max(240, int(h * k + 0.5));
            int x = work.left + (ww - cw - bw) / 2, y = work.top + (wh - ch - bh) / 2;
            if (getenv("SR2_WINDOW_POS")) x = mi.rcWork.left - 30000, y = 0;   // (the test's: out of sight)
            SetWindowPos(hwnd_, nullptr, x, y, cw + bw, ch + bh, SWP_NOZORDER | SWP_NOOWNERZORDER);
        }
        RECT got;
        GetClientRect(hwnd_, &got);
        printf("[display] window: asked %dx%d, inside now %ldx%ld\n", w, h, got.right, got.bottom);
    } else {
        if (!fullscreen_) {
            GetWindowPlacement(hwnd_, &placement_);
            if (placement_.showCmd == SW_HIDE) placement_.showCmd = SW_SHOWNORMAL;   // (at launch: not shown yet)
        }
        if (mode == 2 && w > 0 && h > 0) {   // the monitor to that mode, for as long as the game runs (CDS_FULLSCREEN)
            DEVMODEA dm{};
            dm.dmSize = sizeof(dm);
            dm.dmPelsWidth = DWORD(w), dm.dmPelsHeight = DWORD(h);
            dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
            LONG r = ChangeDisplaySettingsExA(mi.szDevice, &dm, nullptr, CDS_FULLSCREEN, nullptr);
            if (r == DISP_CHANGE_SUCCESSFUL) changed_display_ = true;
            else {   // BORDERLESS instead (the menu shows it)
                printf("[display] the monitor did not take %dx%d (%ld): BORDERLESS instead\n", w, h, r);
                mode = 1;
            }
            GetMonitorInfoA(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY), &mi);
        }
        if (const char* fake = getenv("SR2_FAKE_MONITOR")) {   // debugging aid: "x,y,w,h", full screen there (out of sight)
            int x = 0, y = 0, fw = 0, fh = 0;
            if (sscanf(fake, "%d,%d,%d,%d", &x, &y, &fw, &fh) == 4) mi.rcMonitor = RECT{x, y, x + fw, y + fh};
        }
        SetWindowLongA(hwnd_, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(hwnd_, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    mode_ = mode;
    fullscreen_ = mode != 0;
    resized_ = true;
    // (still start-up's picture in the window: again, at its new size)
    if (waiting_) {
        std::string line = wait_line_;
        show_wait(line.empty() ? nullptr : line.c_str(), wait_done_);
    }
}

void VkPresenter::set_rect(int x, int y, int w, int h) {
    restore_display();
    if (!fullscreen_) GetWindowPlacement(hwnd_, &placement_);
    SetWindowLongA(hwnd_, GWL_STYLE, GetWindowLongA(hwnd_, GWL_STYLE) & ~WS_OVERLAPPEDWINDOW);
    SetWindowPos(hwnd_, HWND_TOP, x, y, w, h, SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    mode_ = 1;
    fullscreen_ = true;
    resized_ = true;
    printf("[display] borderless window at %d,%d, %dx%d\n", x, y, w, h);
}

RECT VkPresenter::monitor_rect() const {
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoA(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY), &mi);
    return mi.rcMonitor;
}

std::vector<std::pair<int, int>> VkPresenter::display_modes() const {
    std::vector<std::pair<int, int>> modes;
    MONITORINFOEXA mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoA(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTOPRIMARY), &mi);
    DEVMODEA dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsA(mi.szDevice, i, &dm); i++)
        if (dm.dmBitsPerPel >= 24 && dm.dmPelsWidth >= 800 && dm.dmPelsHeight >= 600)
            modes.push_back({int(dm.dmPelsWidth), int(dm.dmPelsHeight)});
    std::sort(modes.begin(), modes.end());
    modes.erase(std::unique(modes.begin(), modes.end()), modes.end());
    if (getenv("LW_ALL_MODES")) return modes;   // debugging aid: the list before the filter below
    // Only the usual shapes (4:3, 5:4, 16:10, 16:9, the 21:9 ones, 32:9; within 0.2 %,
    // even sizes), plus the desktop's mode and the largest (the monitor's own)
    // (the desktop's as saved: exclusive full screen may already have the monitor in another mode)
    DEVMODEA cur{};
    cur.dmSize = sizeof(cur);
    if (!EnumDisplaySettingsA(mi.szDevice, ENUM_REGISTRY_SETTINGS, &cur) || cur.dmPelsWidth == 0)
        EnumDisplaySettingsA(mi.szDevice, ENUM_CURRENT_SETTINGS, &cur);
    std::pair<int, int> desktop{int(cur.dmPelsWidth), int(cur.dmPelsHeight)}, largest = modes.empty() ? desktop : modes.back();
    for (const auto& m : modes)
        if (m.first * m.second > largest.first * largest.second) largest = m;
    static const double SHAPES[] = {4.0 / 3, 5.0 / 4, 16.0 / 10, 16.0 / 9, 64.0 / 27, 43.0 / 18, 12.0 / 5, 32.0 / 9};
    std::vector<std::pair<int, int>> usual;
    for (const auto& m : modes) {
        double a = double(m.first) / m.second;
        bool shape = false;
        for (double s : SHAPES) shape = shape || std::abs(a / s - 1) < 0.002;
        if ((shape && m.first % 2 == 0 && m.second % 2 == 0) || m == desktop || m == largest) usual.push_back(m);
    }
    return usual;
}

void VkPresenter::show(bool activate) {
    if (!hwnd_ || IsWindowVisible(hwnd_)) return;
    if (getenv("LW_BACKGROUND"))   // (a test's: behind all the others, never the keyboard)
        SetWindowPos(hwnd_, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    else if (activate) {
        ShowWindow(hwnd_, SW_SHOW);
        SetForegroundWindow(hwnd_);
    } else ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
}

bool VkPresenter::init(const char* title, int width, int height, bool with_ngx, int mode, int mode_w, int mode_h,
                       bool hidden) {
    double step = qpc_seconds();   // [boot] sub-steps
    HINSTANCE inst = GetModuleHandleA(nullptr);
    WNDCLASSA wc{};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconA(inst, MAKEINTRESOURCEA(1));  // res/app.rc
    wc.hCursor = LoadCursor(nullptr, IDC_CROSS);
    // Black until the first picture: the window shows while the game still
    // loads (Vulkan, the renderer, the packs, the menu), and without a brush
    // Windows painted it white all that time
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = "SegaRally2Native";
    RegisterClassA(&wc);
    RECT r{0, 0, width, height};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    // Debugging aid: LW_BACKGROUND, the window behind all the others, never
    // taking the keyboard (test runs while somebody is using the computer)
    static const bool background = getenv("LW_BACKGROUND") != nullptr;
    // Debugging aid: SR2_WINDOW_POS, the window there (e.g. -30000,0: out of sight) from the start,
    // made there unseen and only then shown (never a moment at the usual place on the screen)
    int at_x = CW_USEDEFAULT, at_y = CW_USEDEFAULT;
    bool placed = false;
    if (const char* at = getenv("SR2_WINDOW_POS")) placed = sscanf(at, "%d,%d", &at_x, &at_y) == 2;
    if (!placed) at_x = at_y = CW_USEDEFAULT;
    // Created hidden: placed and in its MODE first, then shown (painted black)
    hwnd_ = CreateWindowExA(background ? WS_EX_NOACTIVATE : 0, wc.lpszClassName, title, WS_OVERLAPPEDWINDOW,
                            at_x, at_y, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    if (!hwnd_) return false;
    if (placed) SetWindowPos(hwnd_, nullptr, at_x, at_y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowLongPtrA(hwnd_, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    if (mode != 0 || (mode_w > 0 && mode_h > 0)) set_mode(mode, mode_w, mode_h);
    if (hidden) {}   // (shown by show(), once in place and drawn)
    else if (background) SetWindowPos(hwnd_, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    else if (placed) ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    else ShowWindow(hwnd_, SW_SHOW);
    UpdateWindow(hwnd_);   // its black now, not when the main loop first takes the messages
    pump_loading();
    boot_step("window shown", step);

    if (!check(volkInitialize(), "volkInitialize (is the Vulkan driver missing?)")) return false;

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "Sega Rally 2 Native";
    app.apiVersion = VK_API_VERSION_1_3;
    std::vector<std::string> inst_names = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    if (with_ngx) {
        uint32_t count = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> avail(count);
        vkEnumerateInstanceExtensionProperties(nullptr, &count, avail.data());
        for (const std::string& e : dlss::instance_extensions())
            for (auto& a : avail)
                if (e == a.extensionName && std::find(inst_names.begin(), inst_names.end(), e) == inst_names.end())
                    inst_names.push_back(e);
    }
    std::vector<const char*> inst_ext;
    for (auto& e : inst_names) inst_ext.push_back(e.c_str());
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = uint32_t(inst_ext.size());
    ici.ppEnabledExtensionNames = inst_ext.data();
    if (!check(vkCreateInstance(&ici, nullptr, &instance_), "vkCreateInstance")) return false;
    boot_step("Vulkan instance", step);
    volkLoadInstance(instance_);

    VkWin32SurfaceCreateInfoKHR sci{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    sci.hinstance = inst;
    sci.hwnd = hwnd_;
    if (!check(vkCreateWin32SurfaceKHR(instance_, &sci, nullptr, &surface_), "vkCreateWin32SurfaceKHR")) return false;

    // GPU: prefer a discrete one with Vulkan 1.3 and a graphics queue that can present
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(instance_, &n, nullptr);
    std::vector<VkPhysicalDevice> gpus(n);
    vkEnumeratePhysicalDevices(instance_, &n, gpus.data());
    int best_score = -1;
    for (auto g : gpus) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(g, &p);
        if (p.apiVersion < VK_API_VERSION_1_3) continue;
        uint32_t qn = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> qs(qn);
        vkGetPhysicalDeviceQueueFamilyProperties(g, &qn, qs.data());
        for (uint32_t q = 0; q < qn; q++) {
            VkBool32 present = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(g, q, surface_, &present);
            if (!(qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !present) continue;
            int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
            if (score > best_score) {
                best_score = score;
                gpu_ = g;
                queue_family_ = q;
                device_name_ = p.deviceName;
            }
            break;
        }
    }
    if (!gpu_) {
        fprintf(stderr, "[vulkan] no GPU with Vulkan 1.3 that can present to the window\n");
        return false;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    std::vector<std::string> dev_names = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (with_ngx) {   // only the ones this GPU/driver actually offers
        uint32_t count = 0;
        vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> avail(count);
        vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &count, avail.data());
        for (const std::string& e : dlss::device_extensions(instance_, gpu_))
            for (auto& a : avail)
                if (e == a.extensionName && std::find(dev_names.begin(), dev_names.end(), e) == dev_names.end())
                    dev_names.push_back(e);
    }
    // Present ids and waiting for them: when each image is really on screen
    VkPhysicalDevicePresentWaitFeaturesKHR fwait{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
    VkPhysicalDevicePresentIdFeaturesKHR fid{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR};
    fid.pNext = &fwait;
    {
        uint32_t count = 0;
        vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> avail(count);
        vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &count, avail.data());
        int found = 0;
        for (auto& a : avail) memory_budget_ |= !strcmp(a.extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        for (auto& a : avail)
            found += !strcmp(a.extensionName, VK_KHR_PRESENT_ID_EXTENSION_NAME) ||
                     !strcmp(a.extensionName, VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
        if (found == 2) {
            VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            query.pNext = &fid;
            vkGetPhysicalDeviceFeatures2(gpu_, &query);
            present_wait_ = fid.presentId && fwait.presentWait;
        }
        if (present_wait_) {
            dev_names.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
            dev_names.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
        }
    }
    // Ray queries (sun shadows traced through the game world): only when the
    // driver offers all three extensions and the features they need
    VkPhysicalDeviceAccelerationStructureFeaturesKHR fas{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR frq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
    {
        uint32_t count = 0;
        vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> avail(count);
        vkEnumerateDeviceExtensionProperties(gpu_, nullptr, &count, avail.data());
        int found = 0;
        for (auto& a : avail)
            found += !strcmp(a.extensionName, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) ||
                     !strcmp(a.extensionName, VK_KHR_RAY_QUERY_EXTENSION_NAME) ||
                     !strcmp(a.extensionName, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        // Ray tracing is offered only on GPUs with ray tracing hardware. Left out:
        // - NVIDIA GTX 10 and 16: no RT cores, yet their driver may offer ray
        //   queries traced on the shaders, far too slow for this (GitHub issue
        //   #142: a GTX 1080 at 15-20 fps). Below Ampere (PCI id 0x2200) only
        //   the cards named RTX (RTX 20, TITAN RTX, Quadro RTX) keep it.
        // - Integrated GPUs (the Steam Deck's, Radeon 680M/780M, Intel's):
        //   their drivers may offer ray queries, far too slow with the
        //   traced shadows, occlusion and bounced light all on.
        // (RTX 20 and RX 6000 were left out for a while too, issues #184, #202, #208.)
        // SR2_RT_ANY_GPU=1: offered on any GPU whose driver has ray queries
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(gpu_, &p);
        static const bool any_gpu = getenv("SR2_RT_ANY_GPU") && atoi(getenv("SR2_RT_ANY_GPU")) != 0;
        const char* too_weak = nullptr;
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
            too_weak = "an integrated GPU";
        else if (p.vendorID == 0x10DE && p.deviceID < 0x2200 && !strstr(p.deviceName, "RTX"))
            too_weak = "a GTX (no RT cores)";
        if (any_gpu) too_weak = nullptr;
        if (found == 3 && too_weak)
            printf("[vulkan] ray tracing left off: %s is %s (SR2_RT_ANY_GPU=1 to try it)\n", p.deviceName, too_weak);
        if (found == 3 && !too_weak) {
            VkPhysicalDeviceVulkan12Features have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
            frq.pNext = &have;
            fas.pNext = &frq;
            VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
            query.pNext = &fas;
            vkGetPhysicalDeviceFeatures2(gpu_, &query);
            ray_query_ = fas.accelerationStructure && frq.rayQuery && have.bufferDeviceAddress;
        }
        if (ray_query_) {
            for (const char* e : {VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME,
                                  VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME})
                if (std::find(dev_names.begin(), dev_names.end(), e) == dev_names.end()) dev_names.push_back(e);
            fas = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
            fas.accelerationStructure = VK_TRUE;
            frq = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
            frq.rayQuery = VK_TRUE;
            fas.pNext = &frq;
        }
    }
    std::vector<const char*> dev_ext;
    for (auto& e : dev_names) dev_ext.push_back(e.c_str());
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    // Texture pack: an array of replacement images indexed per polygon
    f12.descriptorBindingPartiallyBound = VK_TRUE;
    f12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
    f12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
    {
        // Its size is set at run time (the GPU's limits, r3d_renderer.cpp), and
        // with update-after-bind the much higher limits for that kind of binding
        // apply (Intel drivers allow few textures per shader without it)
        VkPhysicalDeviceVulkan12Features have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        query.pNext = &have;
        vkGetPhysicalDeviceFeatures2(gpu_, &query);
        f12.runtimeDescriptorArray = have.runtimeDescriptorArray;
        if (!have.runtimeDescriptorArray) fprintf(stderr, "[vulkan] the driver has no runtimeDescriptorArray\n");
        update_after_bind_ = have.descriptorBindingSampledImageUpdateAfterBind;
        f12.descriptorBindingSampledImageUpdateAfterBind = have.descriptorBindingSampledImageUpdateAfterBind;
    }
    if (with_ngx) {   // NGX reads its own buffers through device addresses
        VkPhysicalDeviceVulkan12Features have{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceFeatures2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        query.pNext = &have;
        vkGetPhysicalDeviceFeatures2(gpu_, &query);
        f12.bufferDeviceAddress = have.bufferDeviceAddress;
    }
    if (ray_query_) f12.bufferDeviceAddress = VK_TRUE;   // acceleration structures are built from buffer addresses
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.pNext = &f12;
    f13.dynamicRendering = VK_TRUE;
    if (present_wait_) {
        fwait.pNext = f13.pNext;
        f13.pNext = &fid;
    }
    if (ray_query_) {
        frq.pNext = f13.pNext;
        f13.pNext = &fas;
    }
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features.pNext = &f13;
    features.features.samplerAnisotropy = VK_TRUE;
    // DLAA: the translucent pass blends colour but leaves the motion vectors alone.
    // On wherever the GPU has it; without it every pipeline gives all its colour
    // attachments the same blend (R3DRenderer::make_pipeline: invalid otherwise, issue #158)
    {
        VkPhysicalDeviceFeatures have;
        vkGetPhysicalDeviceFeatures(gpu_, &have);
        independent_blend_ = have.independentBlend == VK_TRUE;
    }
    features.features.independentBlend = independent_blend_ ? VK_TRUE : VK_FALSE;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &features;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = uint32_t(dev_ext.size());
    dci.ppEnabledExtensionNames = dev_ext.data();
    boot_step("GPU chosen", step);
    if (!check(vkCreateDevice(gpu_, &dci, nullptr, &device_), "vkCreateDevice")) return false;
    boot_step("Vulkan device", step);
    volkLoadDevice(device_);
    vkGetDeviceQueue(device_, queue_family_, 0, &queue_);

    // Pipelines compiled in earlier runs (where the owner names a file for
    // them, set_pipeline_cache_file): the drivers of NVIDIA and AMD keep
    // their own disk cache, others do not and recompile every shader at start-up
    {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(gpu_, &props);
        std::vector<uint8_t> data;
        if (FILE* f = pipeline_cache_file_.empty() ? nullptr : fopen(pipeline_cache_file_.c_str(), "rb")) {
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fseek(f, 0, SEEK_SET);
            if (size > 0) {
                data.resize(size_t(size));
                if (fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
            }
            fclose(f);
        }
        if (!data.empty() && !cache_matches(data, props)) {
            printf("[vulkan] %s is from another GPU or driver: compiling the pipelines again\n", pipeline_cache_file_.c_str());
            data.clear();
        }
        VkPipelineCacheCreateInfo cci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        cci.initialDataSize = data.size();
        cci.pInitialData = data.empty() ? nullptr : data.data();
        if (vkCreatePipelineCache(device_, &cci, nullptr, &pipeline_cache_) != VK_SUCCESS && !data.empty()) {
            cci.initialDataSize = 0;   // the driver refused the file: an empty cache
            cci.pInitialData = nullptr;
            vkCreatePipelineCache(device_, &cci, nullptr, &pipeline_cache_);
        } else {
            pipeline_cache_saved_ = data.size();
        }
    }
    boot_step("pipeline cache", step);

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queue_family_;
    vkCreateCommandPool(device_, &pci, nullptr, &pool_);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    vkAllocateCommandBuffers(device_, &cai, &cmd_);
    VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    vkCreateSemaphore(device_, &semi, nullptr, &acquired_);
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(device_, &fi, nullptr, &fence_);

    bool swapchain = create_swapchain();
    boot_step("swapchain", step);
    if (swapchain) show_wait();
    return swapchain;
}

bool VkPresenter::create_swapchain() {
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu_, surface_, &caps);
    if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0) return false;   // minimized
    extent_ = caps.currentExtent;

    uint32_t fn = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu_, surface_, &fn, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fn);
    vkGetPhysicalDeviceSurfaceFormatsKHR(gpu_, surface_, &fn, formats.data());
    VkSurfaceFormatKHR format = formats[0];
    for (auto& f : formats)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM) format = f;
    format_ = format.format;

    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = surface_;
    ci.minImageCount = std::min(std::max(caps.minImageCount, 3u), caps.maxImageCount ? caps.maxImageCount : 8u);
    ci.imageFormat = format.format;
    ci.imageColorSpace = format.colorSpace;
    ci.imageExtent = extent_;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;   // vsync at the monitor's refresh rate
    static int logged_mode = -1;
    struct LogMode {   // (once per change: which present mode the swapchain got)
        const VkSwapchainCreateInfoKHR& ci;
        ~LogMode() {
            if (int(ci.presentMode) != logged_mode) {
                logged_mode = int(ci.presentMode);
                printf("[video] present mode %d (0 immediate, 1 mailbox, 2 fifo, 3 fifo relaxed)\n", logged_mode);
            }
        }
    } log_mode{ci};
    if (vsync_ == 2 && !getenv("LW_NO_VSYNC")) {   // VSYNC ADAPTIVE
        uint32_t pn = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &pn, nullptr);
        std::vector<VkPresentModeKHR> pm(pn);
        vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &pn, pm.data());
        for (VkPresentModeKHR m : pm)
            if (m == VK_PRESENT_MODE_FIFO_RELAXED_KHR) ci.presentMode = m;
        if (ci.presentMode != VK_PRESENT_MODE_FIFO_RELAXED_KHR) printf("[video] VSYNC ADAPTIVE: not offered by the driver, VSYNC ON instead\n");
    }
    if (!vsync_ || getenv("LW_NO_VSYNC")) {   // VSYNC OFF (LW_NO_VSYNC=1: as when the driver forces it off)
        uint32_t pn = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &pn, nullptr);
        std::vector<VkPresentModeKHR> pm(pn);
        vkGetPhysicalDeviceSurfacePresentModesKHR(gpu_, surface_, &pn, pm.data());
        for (VkPresentModeKHR m : pm)
            if (m == VK_PRESENT_MODE_IMMEDIATE_KHR && ci.presentMode == VK_PRESENT_MODE_FIFO_KHR) ci.presentMode = m;
        for (VkPresentModeKHR m : pm)   // MAILBOX first: no tearing, the newest picture at each refresh
            if (m == VK_PRESENT_MODE_MAILBOX_KHR && !getenv("LW_NO_VSYNC")) ci.presentMode = m;
    }
    ci.clipped = VK_TRUE;
    std::unique_lock<std::shared_mutex> lock(swapchain_mutex_);
    swapchain_first_id_ = present_id_ + 1;
    VkSwapchainKHR old = swapchain_;
    ci.oldSwapchain = old;
    if (!check(vkCreateSwapchainKHR(device_, &ci, nullptr, &swapchain_), "vkCreateSwapchainKHR")) return false;
    for (uint32_t i = 0; i < image_count_; i++)
        if (views_[i]) vkDestroyImageView(device_, views_[i], nullptr);
    if (old) vkDestroySwapchainKHR(device_, old, nullptr);

    // The driver decides how many images the swapchain holds: ask, then fetch
    if (!check(vkGetSwapchainImagesKHR(device_, swapchain_, &image_count_, nullptr), "vkGetSwapchainImagesKHR")) return false;
    images_.assign(image_count_, VK_NULL_HANDLE);
    views_.assign(image_count_, VK_NULL_HANDLE);
    if (!check(vkGetSwapchainImagesKHR(device_, swapchain_, &image_count_, images_.data()), "vkGetSwapchainImagesKHR")) return false;
    if (rendered_.size() < image_count_) rendered_.resize(image_count_, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < image_count_; i++) {
        if (!rendered_[i]) vkCreateSemaphore(device_, &semi, nullptr, &rendered_[i]);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = images_[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format_;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCreateImageView(device_, &vi, nullptr, &views_[i]);
    }
    return true;
}

void VkPresenter::destroy_swapchain() {
    std::unique_lock<std::shared_mutex> lock(swapchain_mutex_);
    for (uint32_t i = 0; i < image_count_; i++)
        if (views_[i]) vkDestroyImageView(device_, views_[i], nullptr);
    if (swapchain_) vkDestroySwapchainKHR(device_, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
}

bool VkPresenter::pump_loading() {
    static const UINT RANGES[][2] = {{0, WM_KEYFIRST - 1}, {WM_KEYLAST + 1, WM_MOUSEFIRST - 1}, {WM_MOUSELAST + 1, 0xFFFFFFFFu}};
    MSG msg;
    for (const auto& r : RANGES)
        while (PeekMessageA(&msg, nullptr, r[0], r[1], PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    return !quit_;
}

bool VkPresenter::pump() {
    MSG msg;
    while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return !quit_;
}

bool VkPresenter::run_once(const std::function<void(VkCommandBuffer)>& fn) {
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    vkAllocateCommandBuffers(device_, &cai, &cmd);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    fn(cmd);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    VkResult r = vkQueueSubmit(queue_, 1, &si, VK_NULL_HANDLE);
    if (r == VK_SUCCESS) r = vkQueueWaitIdle(queue_);
    lost_ |= r == VK_ERROR_DEVICE_LOST;
    vkFreeCommandBuffers(device_, pool_, 1, &cmd);
    return r == VK_SUCCESS;
}

void VkPresenter::frame(const RecordFn& record) {
    if (!device_) return;
    if (resized_) {
        vkDeviceWaitIdle(device_);
        if (!create_swapchain()) { Sleep(16); return; }
        resized_ = false;
    }
    if (!swapchain_) return;

    double t0 = qpc_seconds();
    vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
    double t_fence = qpc_seconds();
    uint32_t index = 0;
    VkResult r = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, acquired_, VK_NULL_HANDLE, &index);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { resized_ = true; return; }
    vkResetFences(device_, 1, &fence_);
    double t1 = qpc_seconds();

    vkResetCommandBuffer(cmd_, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd_, &bi);
    vk_image_barrier(cmd_, images_[index], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    current_image_ = images_[index];
    record(cmd_, views_[index], extent_);
    double t2 = qpc_seconds();
    bool capture = !capture_path_.empty();
    if (capture) {
        // Copy the finished image to a host-visible buffer
        if (capture_buffer_) {
            vkDestroyBuffer(device_, capture_buffer_, nullptr);
            vkFreeMemory(device_, capture_memory_, nullptr);
        }
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = VkDeviceSize(extent_.width) * extent_.height * 4;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        vkCreateBuffer(device_, &bci, nullptr, &capture_buffer_);
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(device_, capture_buffer_, &req);
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = find_memory(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                                  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        vkAllocateMemory(device_, &mai, nullptr, &capture_memory_);
        vkBindBufferMemory(device_, capture_buffer_, capture_memory_, 0);
        vk_image_barrier(cmd_, images_[index], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy c{};
        c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        c.imageExtent = {extent_.width, extent_.height, 1};
        vkCmdCopyImageToBuffer(cmd_, images_[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, capture_buffer_, 1, &c);
        vk_image_barrier(cmd_, images_[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    } else {
        vk_image_barrier(cmd_, images_[index], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                         VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    vkEndCommandBuffer(cmd_);

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &acquired_;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &rendered_[index];
    lost_ |= vkQueueSubmit(queue_, 1, &si, fence_) == VK_ERROR_DEVICE_LOST;

    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered_[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &index;
    VkPresentIdKHR pid{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
    uint64_t id = 0;
    if (present_wait_) {
        id = ++present_id_;
        pid.swapchainCount = 1;
        pid.pPresentIds = &id;
        pi.pNext = &pid;
    }
    r = vkQueuePresentKHR(queue_, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) resized_ = true;
    double t3 = qpc_seconds();
    timing_.gpu_wait += t1 - t0;
    timing_.record += t2 - t1;
    timing_.present += t3 - t2;
    timing_.frames++;
    last_ = {t_fence - t0, t1 - t_fence, t2 - t1, t3 - t2, id};
    if (!in_wait_ && waiting_) {   // the owner's own picture: start-up's is gone, and its spinner
        waiting_ = false;
        spinner_.stop();
    }
    if (capture) {
        vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
        void* data = nullptr;
        vkMapMemory(device_, capture_memory_, 0, VK_WHOLE_SIZE, 0, &data);
        if (FILE* f = fopen(capture_path_.c_str(), "wb")) {
            BITMAPFILEHEADER fh{};
            BITMAPINFOHEADER ih{};
            fh.bfType = 0x4D42;
            fh.bfOffBits = sizeof(fh) + sizeof(ih);
            fh.bfSize = fh.bfOffBits + extent_.width * extent_.height * 4;
            ih.biSize = sizeof(ih);
            ih.biWidth = LONG(extent_.width);
            ih.biHeight = -LONG(extent_.height);   // top-down
            ih.biPlanes = 1;
            ih.biBitCount = 32;
            fwrite(&fh, sizeof(fh), 1, f);
            fwrite(&ih, sizeof(ih), 1, f);
            fwrite(data, 4, size_t(extent_.width) * extent_.height, f);   // BGRA swapchain = BMP order
            fclose(f);
        }
        vkUnmapMemory(device_, capture_memory_);
        capture_path_.clear();
    }
}

bool VkPresenter::wait_present(uint64_t id, uint64_t timeout_ns) {
    std::shared_lock<std::shared_mutex> lock(swapchain_mutex_);
    if (!present_wait_ || !swapchain_ || id < swapchain_first_id_) return false;
    VkResult r = vkWaitForPresentKHR(device_, swapchain_, id, timeout_ns);
    return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
}

double VkPresenter::limit_queue(int depth, uint64_t timeout_ns) {
    if (!present_wait_ || !swapchain_ || depth <= 0 || present_id_ < uint64_t(depth)) return 0;
    uint64_t id = present_id_ + 1 - uint64_t(depth);
    if (id < swapchain_first_id_ || vkWaitForPresentKHR(device_, swapchain_, id, timeout_ns) != VK_SUCCESS) return 0;
    return qpc_seconds();
}

void VkPresenter::shutdown() {
    spinner_.stop();
    restore_display();
    if (device_) {
        vkDeviceWaitIdle(device_);
        destroy_swapchain();
        save_pipeline_cache();
        if (pipeline_cache_) vkDestroyPipelineCache(device_, pipeline_cache_, nullptr);
        vkDestroyDevice(device_, nullptr);
    }
    if (surface_) vkDestroySurfaceKHR(instance_, surface_, nullptr);
    if (instance_) vkDestroyInstance(instance_, nullptr);
    if (hwnd_) DestroyWindow(hwnd_);
}
