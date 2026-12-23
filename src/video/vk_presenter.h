// Win32 window + Vulkan 1.3 device + swapchain. Each frame calls a
// function that records the draw commands onto the swapchain image.
#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdint>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#include "volk.h"
#include "wait_picture.h"

class VkPresenter {
public:
    using RecordFn = std::function<void(VkCommandBuffer cmd, VkImageView target, VkExtent2D extent)>;

    // with_ngx: also enables the Vulkan extensions NVIDIA's NGX features (DLSS,
    // DLAA) need: their list is fixed at device creation. mode, mode_w, mode_h:
    // the saved MODE and RESOLUTION (set_mode), applied before the window shows,
    // so it opens black and as it will stay (not a white window, then full screen).
    // hidden: the window is left unseen, for show() once it is in place and drawn
    // (a versus: both halves appear at once, already there, instead of a window that moves)
    bool init(const char* title, int width, int height, bool with_ngx = false, int mode = 0, int mode_w = 0,
              int mode_h = 0, bool hidden = false);
    void show(bool activate);   // a hidden window (init) on screen; activate: in front, with the keyboard
    bool shown() const { return hwnd_ && IsWindowVisible(hwnd_); }
    void shutdown();

    // Processes window messages; returns false once it is closed
    bool pump();
    // While the game still loads: the window's own messages (painting, moving,
    // closing), so Windows does not take it for hung; keys and the mouse wait
    // in the queue for the menu (pump() once it is up)
    bool pump_loading();
    // Records and presents a frame with vsync. The image arrives in
    // COLOR_ATTACHMENT_OPTIMAL and must be left that way when done.
    void frame(const RecordFn& record);

    std::string device_name() const { return device_name_; }
    // The GPU's own memory, MB: all of it, and what this program uses and may
    // use of it now (0: the driver does not tell)
    struct MemoryUse {
        uint32_t total = 0, used = 0, budget = 0;
    };
    MemoryUse memory_use() const;
    // The GPU stopped working (driver reset, out of memory): nothing is drawn any more
    bool device_lost() const { return lost_; }
    // The device has ray queries and acceleration structures (ray traced effects)
    bool ray_query() const { return ray_query_; }
    // Sampled images can be bound with update-after-bind (higher descriptor limits)
    bool update_after_bind() const { return update_after_bind_; }
    bool independent_blend() const { return independent_blend_; }   // the device feature, on when the GPU has it
    HWND hwnd() const { return hwnd_; }
    void toggle_fullscreen();   // F11 / Alt+Enter: the window, or the last full-screen mode
    bool fullscreen() const { return fullscreen_; }
    // MODE: 0 a window (w x h inside, 0: as it is), 1 borderless at the
    // desktop's resolution, 2 exclusive full screen: the monitor set to w x h
    // (0: the desktop's) while the game runs. SR2_DISPLAY_DRYRUN=1 (tests):
    // the window stays as it is, a mode is only checked with Windows (CDS_TEST)
    void set_mode(int mode, int w, int h);
    int mode() const { return mode_; }
    // A borderless window at that place of the desktop (a versus on one PC:
    // a window a player, one above the other)
    void set_rect(int x, int y, int w, int h);
    // VSYNC: on, FIFO (no tearing); off, MAILBOX if the driver has it, else
    // IMMEDIATE (less latency, may tear without G-SYNC / FreeSync)
    // ADAPTIVE: FIFO_RELAXED (a late picture goes out at once), FIFO without it
    void set_vsync(int mode) {   // 1 on, 2 adaptive, 0 off
        if (mode != vsync_) vsync_ = mode, resized_ = true;   // the swapchain made again
    }
    // The monitor's whole area (the desktop's resolution) and the window's inside
    RECT monitor_rect() const;
    // The monitor's resolutions (its modes, each size once, smallest first)
    std::vector<std::pair<int, int>> display_modes() const;
    void close() { quit_ = true; }

    // Sees key presses and mouse messages first; returning true swallows
    // them (Esc then no longer closes the window)
    std::function<bool(UINT msg, WPARAM wp, LPARAM lp)> input_hook;
    // Arrow pointer over the window instead of none (menus); takes effect at
    // once, without waiting for the mouse to move
    void set_cursor_visible(bool visible);

    VkInstance instance() const { return instance_; }
    VkDevice device() const { return device_; }
    VkPhysicalDevice gpu() const { return gpu_; }
    VkFormat swap_format() const { return format_; }
    uint32_t find_memory(uint32_t type_bits, VkMemoryPropertyFlags flags) const;
    // A shader module from SPIR-V (the spv_* arrays glslang writes); VK_NULL_HANDLE if it fails
    VkShaderModule shader_module(const uint32_t* code, size_t bytes) const;
    // Compiled pipelines kept between runs, in the file the owner names
    // before init() (none: kept for this run alone): every
    // vkCreateGraphicsPipelines goes through it. save_pipeline_cache() writes
    // the file if it grew (after start-up and from shutdown())
    void set_pipeline_cache_file(std::string path) { pipeline_cache_file_ = std::move(path); }
    VkPipelineCache pipeline_cache() const { return pipeline_cache_; }
    void save_pipeline_cache();
    // Whether the pipelines of these shaders were compiled in an earlier run
    // and are in the file (shaders: a number that changes when they do, the
    // renderer's hash of its SPIR-V). The file is then kept for them: the
    // number goes beside it (<file>.for) the next time it is saved
    bool pipelines_kept(uint64_t shaders);
    // The window while the program has no picture of its own yet
    // (wait_picture.h): the game's mark on a dark ground, shown at once;
    // under it a line (null: none) and a bar filled up to `done` (0 to 1;
    // negative: none). init() shows the mark alone; whoever then takes long
    // says why (the renderer: "Compiling shaders"). It stays until the
    // owner's first frame()
    void show_wait(const char* line = nullptr, float done = -1.0f);
    VkImage current_image() const { return current_image_; }   // the swapchain image frame() is recording
    // Runs one-off commands (initial uploads) and waits
    // (false: the GPU did not take it, or was lost)
    bool run_once(const std::function<void(VkCommandBuffer)>& fn);
    // Saves the next presented frame as a BMP file
    void capture_next(const std::string& path) { capture_path_ = path; }

    // Where the time of frame() goes, in seconds, summed since the last take_timing():
    // gpu_wait: waiting for the previous frame's GPU work and for a swapchain image;
    // record: the record callback (CPU); present: vkQueuePresentKHR (vsync may block here)
    struct Timing {
        double gpu_wait = 0, record = 0, present = 0;
        int frames = 0;
    };
    Timing take_timing() {
        Timing t = timing_;
        timing_ = Timing{};
        return t;
    }
    // The last frame() alone, in seconds (debugging aid, LW_FRAMELOG): waits
    // for the previous frame's GPU work (fence) and for a swapchain image
    // (acquire), and the id its present was given (0 without VK_KHR_present_id)
    struct LastFrame {
        double fence = 0, acquire = 0, record = 0, present = 0;
        uint64_t present_id = 0;
    };
    const LastFrame& last_frame() const { return last_; }
    // VK_KHR_present_wait: blocks until the present with that id is on screen
    // (or the timeout, in ns, runs out); false if it could not be waited for.
    // Safe to call from another thread
    bool wait_present(uint64_t id, uint64_t timeout_ns);
    bool can_wait_present() const { return present_wait_; }
    // Keeps at most `depth` images queued for the screen: waits until the one
    // presented `depth` frames before the next is on screen, so what is drawn
    // next goes out `depth` refreshes later (less latency than a full
    // swapchain, and a steady one). Needs VK_KHR_present_wait; same thread as
    // frame(). Returns when it saw that image go out (seconds()), 0 if it did not wait
    double limit_queue(int depth, uint64_t timeout_ns);

private:
    VkImage current_image_ = VK_NULL_HANDLE;
    bool create_swapchain();
    void destroy_swapchain();
    static LRESULT CALLBACK wndproc(HWND, UINT, WPARAM, LPARAM);

    HWND hwnd_ = nullptr;
    bool quit_ = false, resized_ = false, fullscreen_ = false, show_cursor_ = false;
    int mode_ = 0, full_mode_ = 1, full_w_ = 0, full_h_ = 0;   // the mode on; the last full-screen one (F11)
    bool changed_display_ = false;   // the monitor is in another mode (exclusive full screen)
    bool lost_display_ = false;      // ...given back while the game lost the focus
    int vsync_ = 1;
    void restore_display();
    void on_activate(bool active);   // exclusive full screen: the desktop's mode while another window has the focus
    WINDOWPLACEMENT placement_{sizeof(WINDOWPLACEMENT)};

    VkInstance instance_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice gpu_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    uint32_t queue_family_ = 0;
    VkQueue queue_ = VK_NULL_HANDLE;
    std::string device_name_;
    bool lost_ = false, memory_budget_ = false;
    VkPipelineCache pipeline_cache_ = VK_NULL_HANDLE;
    std::string pipeline_cache_file_;
    size_t pipeline_cache_saved_ = 0;   // bytes of the file as last loaded or written
    uint64_t shaders_kept_ = 0, shaders_now_ = 0;   // the shaders the file is for (<file>.for) and this run's (0: not told)
    bool waiting_ = false, in_wait_ = false;   // show_wait's picture is in the window; it is being shown now
    std::string wait_line_;
    float wait_done_ = -1.0f;
    nico::WaitSpinner spinner_;   // going round under the mark while there is no line (show_wait)

    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat format_ = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D extent_{};
    uint32_t image_count_ = 0;
    std::vector<VkImage> images_;
    std::vector<VkImageView> views_;

    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkSemaphore acquired_ = VK_NULL_HANDLE;
    std::vector<VkSemaphore> rendered_;
    VkFence fence_ = VK_NULL_HANDLE;

    std::string capture_path_;
    Timing timing_;
    LastFrame last_;
    bool present_wait_ = false;
    bool ray_query_ = false;
    bool update_after_bind_ = false;
    bool independent_blend_ = false;
    uint64_t present_id_ = 0, swapchain_first_id_ = 1;   // the first id presented to the current swapchain
    std::shared_mutex swapchain_mutex_;   // wait_present() against the swapchain being replaced
    VkBuffer capture_buffer_ = VK_NULL_HANDLE;
    VkDeviceMemory capture_memory_ = VK_NULL_HANDLE;
};

// Simple image barrier (all stages)
void vk_image_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
                      VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT, uint32_t layers = 1);
