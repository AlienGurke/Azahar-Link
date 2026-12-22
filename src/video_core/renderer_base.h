// Copyright 2014-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "common/common_types.h"
#include "core/frontend/framebuffer_layout.h"
#include "video_core/rasterizer_interface.h"

namespace Frontend {
class EmuWindow;
}

namespace Core {
class System;
}

namespace VideoCore {

enum class ScreenId : u32 {
    TopLeft,
    TopRight,
    Bottom,
};

/**
 * 3DS Link: the bottom screen at its native size for the 3DS app, which shows it on the
 * real console. While enabled, the renderer draws it into a small extra target after each
 * presented frame and reads it back without waiting for the GPU (it arrives a frame or two
 * later). The Link client takes the newest picture from its own thread.
 */
class LinkCapture {
public:
    /// the bottom screen alone
    static constexpr u32 Width = 320;
    static constexpr u32 Height = 240;
    /// with the top screen: 400 x 480, the top screen above, the bottom one below it in the
    /// middle (40 pixels in). Stereo: twice as wide, the right eye in the right half (the
    /// bottom screen there again). Without the bottom screen: only the upper 240 rows.
    static constexpr u32 TopWidth = 400;
    static constexpr u32 TopHeight = 480;

    /// what the picture holds (0: the bottom screen alone)
    static constexpr u32 ModeTop = 1;      ///< the top screen too
    static constexpr u32 ModeStereo = 2;   ///< both eyes of the top screen
    static constexpr u32 ModeNoBottom = 4; ///< without the bottom screen

    void SetEnabled(bool on) {
        enabled = on;
    }
    /// what goes into the picture (Mode*; without ModeTop the others do not count)
    void SetMode(u32 m) {
        mode = (m & ModeTop) ? m : 0;
    }
    [[nodiscard]] u32 Mode() const {
        return mode;
    }
    [[nodiscard]] bool WithTop() const {
        return (mode & ModeTop) != 0;
    }
    [[nodiscard]] static u32 WidthOf(u32 m) {
        return !(m & ModeTop) ? Width : (m & ModeStereo) ? TopWidth * 2 : TopWidth;
    }
    [[nodiscard]] static u32 HeightOf(u32 m) {
        return !(m & ModeTop) ? Height : (m & ModeNoBottom) ? 240 : TopHeight;
    }
    [[nodiscard]] u32 CurrentWidth() const {
        return WidthOf(mode);
    }
    [[nodiscard]] u32 CurrentHeight() const {
        return HeightOf(mode);
    }
    [[nodiscard]] bool IsEnabled() const {
        return enabled;
    }

    /// The layout the renderers draw the picture with (based on the window's layout, so
    /// the 3D mode and the like stay the same).
    static Layout::FramebufferLayout MakeLayout(const Layout::FramebufferLayout& base,
                                                u32 mode = 0);

    /// Renderer thread: hands over a picture, 4 bytes per pixel.
    /// bgra: bytes B,G,R,A (else R,G,B,A). bottom_up: the first row is the bottom one.
    /// frame: the emulated frame it shows (older ones than the newest handed over are ignored).
    /// mode: what it holds (Mode*, as it was when the picture was drawn).
    void Submit(const void* pixels, u32 width, u32 height, bool bgra, bool bottom_up, u64 frame,
                u32 mode);

    /// Client thread: waits up to `timeout` for a picture newer than `seq`. On success
    /// `rgb565` gets Width * Height pixels (rows top to bottom; TopWidth * TopHeight with the
    /// top screen) and `seq` is updated.
    /// `frame` (if given) gets the emulated frame the picture shows, `mode` what it holds.
    /// The picture is swapped into `rgb565` (its old buffer is reused): one reader only.
    bool Take(std::vector<u16>& rgb565, u64& seq, std::chrono::milliseconds timeout,
              u64* frame = nullptr, u32* mode = nullptr);

    /// Any thread: a waiting Take returns at once (false if no new picture came), so the
    /// client reacts without waiting for the next picture or the timeout.
    void Wake();

    /// Any thread: the game ended - a picture of it not taken yet is never handed out, and
    /// the frame count starts over (the next game's renderer counts from 0 again: its first
    /// pictures are not taken for old ones).
    void Forget();

private:
    std::atomic_bool enabled{false};
    std::atomic<u32> mode{0};
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<u16> latest;
    std::vector<u16> spare; // Submit's buffer (renderer thread only)
    bool latest_fresh = false; // `latest` holds a picture not taken yet
    bool wake = false;         // see Wake
    u64 latest_seq = 0;
    u64 latest_frame = 0;
    u32 latest_mode = 0;

    // short black pictures (renderer thread only, see Submit): per screen (0 top, 1 bottom)
    void NoteDark(const bool dark[2], const bool has[2], u64 frame, u32 mode);
    bool dark_prev[2] = {false, false};
    bool lit_seen[2] = {false, false};
    u64 dark_since[2] = {0, 0};
    u32 dark_mode = ~0u;

public:
    /// Frames not read back because the GPU was still busy with earlier copies (for the log).
    std::atomic<u64> skipped{0};
    /// For the log: a screen that went black for 1-4 emulated frames and came back (what
    /// Azahar drew - the same picture as in its window). [0] top, [1] bottom.
    std::atomic<u32> dark_flashes[2]{0, 0};
};

LinkCapture& GetLinkCapture();

/**
 * 3DS Link: how evenly Azahar itself runs (only for the log). Every emulated refresh
 * (VBlank, ~59.83 a second) with the time it took the renderer, the games' buffer swaps,
 * and every picture handed to the window (or left out as a copy).
 */
class LinkPacing {
public:
    static constexpr double FrameMs = 1000.0 * 4481136.0 / 268111856.0; // 16.713 ms

    struct Stats {
        double seconds = 0;
        u64 vblanks = 0, top_swaps = 0, bottom_swaps = 0, presents = 0, copies_left_out = 0;
        // time between refreshes (the frame limiter's aim: FrameMs)
        double gap_max_ms = 0;
        u64 gaps_over_20 = 0, gaps_over_25 = 0, gaps_over_34 = 0, gaps_under_12 = 0;
        // time the renderer took for a refresh (drawing, waiting for the GPU) - without the
        // frame limiter's wait, which is counted on its own
        double swap_avg_ms = 0, swap_max_ms = 0;
        u64 swaps_over_8 = 0;
        double limiter_avg_ms = 0;
        // the emulation between two refreshes (game code, its drawing commands)
        double emu_avg_ms = 0, emu_max_ms = 0;
        // new shaders and pipelines (each one compiled the first time it is needed)
        u64 shaders = 0, pipelines = 0;
        double shader_ms = 0, pipeline_ms = 0;
        // the game's calls to system services that took over 1 ms, and file accesses on the
        // PC's disk over 0.5 ms (both hold up the emulation where they run on its thread)
        // work of the emulation thread for the GPU (see Work): time and count per kind
        double work_ms[4] = {};
        u64 work_n[4] = {};
        u64 slow_calls = 0, slow_files = 0;
        double slow_call_ms = 0, slow_file_ms = 0, slowest_call_ms = 0;
        std::string slowest_call;
        // speed in each whole second (100 = like the 3DS)
        double speed_min = 0, speed_max = 0;
        // pictures to the window: the longest gap, gaps off the refresh grid by over 4 ms,
        // and changes of rhythm (e.g. 2,2,2,3 refreshes apart)
        double present_gap_max_ms = 0;
        u64 present_off_grid = 0, present_rhythm_changes = 0;
        u64 present_apart[4] = {}; // 1, 2, 3, 4+ refreshes apart
        // the same where the picture really goes to the screen (Vulkan's present call, in
        // its own thread - with "async presentation" later than above)
        u64 shown = 0;
        double shown_gap_max_ms = 0;
        u64 shown_off_grid = 0, shown_rhythm_changes = 0;
        u64 shown_apart[4] = {};
        std::string present_mode;
    };

    void VBlank(double swap_ms);
    void Limiter(double ms);
    void Compiled(bool pipeline, double ms, bool count = true);
    void ServiceCall(const std::string& name, double ms);
    /// Work of the emulation thread for the GPU: 0 waiting for the GPU, 1 textures loaded,
    /// 2 pictures read back from the GPU, 3 new surfaces (only that thread's, over 0.2 ms).
    enum WorkKind { GpuWait = 0, TextureUpload = 1, Readback = 2, NewSurface = 3 };
    void Work(WorkKind kind, double ms);
    class Scope {
    public:
        explicit Scope(WorkKind k) : kind{k}, start{std::chrono::steady_clock::now()} {}
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        WorkKind kind;
        std::chrono::steady_clock::time_point start;
    };
    void FileAccess(double ms);
    void Swap(bool top);
    void Present(bool shown);
    /// The picture really goes to the screen now (present thread), with the swapchain's mode.
    void Shown(const char* mode);
    Stats Take();
    /// Lines about single refreshes that took long (at most 30 since the last call).
    std::vector<std::string> TakeHitches();

    /// Rare things that can make the picture wrong for a frame, each with the clock time (to
    /// match a flash seen in the window): any thread. `key` counts them for the 10-s line;
    /// the same key within the same refresh is noted once.
    enum EventKind {
        EvDrawSkipped = 0, // the game's drawings left out: their pipeline was still compiling
        EvFillTop,         // the game filled the top screen with one colour (LCD fill)
        EvFillBottom,      // ... the bottom screen
        EvNoDisplay,       // no picture found for a screen (the renderer drew its old texture)
        EvSwapchain,       // the window's swapchain was made anew
        EvDarkTop,         // top screen black for 1-4 frames in what Azahar drew
        EvDarkBottom,      // ... bottom screen
        EvGame3D,          // the game was told the 3D slider went up/down (stereo on/off)
        EvOverlay,         // something of the link's own over the picture shown or hidden
        EvCount
    };
    void Event(EventKind kind, const std::string& detail = {});
    /// counts since the last call (per EventKind) and the lines with times (at most 40)
    std::array<u64, EvCount> TakeEventCounts();
    std::vector<std::string> TakeEvents();

private:
    using Clock = std::chrono::steady_clock;
    std::mutex mutex;
    Stats cur;
    double swap_sum = 0, limiter_sum = 0, emu_sum = 0;
    double limiter_cur = 0; // of the refresh going on
    u64 f_shaders = 0, f_pipelines = 0;
    double f_shader_ms = 0, f_pipeline_ms = 0;
    double f_work_ms[4] = {};
    u64 f_work_n[4] = {};
    std::atomic<std::thread::id> emu_thread{};
    u64 f_calls = 0, f_files = 0;
    double f_call_ms = 0, f_file_ms = 0, f_slowest_ms = 0;
    std::string f_slowest;
    std::vector<std::string> hitches;
    u64 hitches_dropped = 0;
    std::array<u64, EvCount> ev_counts{};
    std::array<u64, EvCount> ev_last_vblank{}; // (once per refresh and kind in the lines)
    u64 vblank_no = 0;
    std::vector<std::string> events;
    u64 events_dropped = 0;
    Clock::time_point since{}, last_vblank{}, last_present{}, second_start{};
    u64 second_vblanks = 0;
    int last_k = 0;
    Clock::time_point last_shown{};
    int last_shown_k = 0;
    std::string mode_now;
};

LinkPacing& GetLinkPacing();

struct RendererSettings {
    // Screenshot
    std::atomic_bool screenshot_requested{false};
    void* screenshot_bits{};
    std::function<void(bool)> screenshot_complete_callback;
    Layout::FramebufferLayout screenshot_framebuffer_layout;
    // Renderer
    std::atomic_bool bg_color_update_requested{false};
    std::atomic_bool shader_update_requested{false};
};

class RendererBase : NonCopyable {
public:
    explicit RendererBase(Core::System& system, Frontend::EmuWindow& window,
                          Frontend::EmuWindow* secondary_window);
    virtual ~RendererBase();

    /// Returns the rasterizer owned by the renderer
    virtual VideoCore::RasterizerInterface* Rasterizer() = 0;

    /// Finalize rendering the guest frame and draw into the presentation texture
    virtual void SwapBuffers() = 0;

    /// Draws the latest frame to the window waiting timeout_ms for a frame to arrive (Renderer
    /// specific implementation)
    virtual void TryPresent(int timeout_ms, bool is_secondary) = 0;
    virtual void TryPresent(int timeout_ms) {
        TryPresent(timeout_ms, false);
    }

    /// Prepares for video dumping (e.g. create necessary buffers, etc)
    virtual void PrepareVideoDumping() {}

    /// Cleans up after video dumping is ended
    virtual void CleanupVideoDumping() {}

    /// This is called to notify the rendering backend of a surface change
    // if second == true then it is the second screen
    virtual void NotifySurfaceChanged(bool second) {}

    /// Returns the resolution scale factor relative to the native 3DS screen resolution
    u32 GetResolutionScaleFactor();

    /// Returns the MSAA sample count
    u8 GetSampleCount() const;

    /// Updates the framebuffer layout of the contained render window handle.
    void UpdateCurrentFramebufferLayout(bool is_portrait_mode = {});

    /// Ends the current frame
    void EndFrame();

    f32 GetCurrentFPS() const {
        return current_fps;
    }

    u64 GetCurrentFrame() const {
        return current_frame;
    }

    Frontend::EmuWindow& GetRenderWindow() {
        return render_window;
    }

    const Frontend::EmuWindow& GetRenderWindow() const {
        return render_window;
    }

    [[nodiscard]] RendererSettings& Settings() {
        return settings;
    }

    [[nodiscard]] const RendererSettings& Settings() const {
        return settings;
    }

    /// Returns true if a screenshot is being processed
    [[nodiscard]] bool IsScreenshotPending() const;

    /// Request a screenshot of the next frame
    void RequestScreenshot(void* data, std::function<void(bool)> callback,
                           const Layout::FramebufferLayout& layout);

protected:
    /// Waits until the GPU is at most one game frame behind the emulation.
    /// Called on VBlanks where the guest application submits a frame.
    virtual void LimitFramesAheadOfGpu() {}

    Core::System& system;
    RendererSettings settings;
    Frontend::EmuWindow& render_window;    /// Reference to the render window handle.
    Frontend::EmuWindow* secondary_window; /// Reference to the secondary render window handle.

protected:
    f32 current_fps = 0.0f; /// Current framerate, should be set by the renderer
    u64 current_frame = 0;  /// Current frame, should be set by the renderer

private:
    u64 limited_game_frames = 0; /// Guest frame count at the last LimitFramesAheadOfGpu call
};

} // namespace VideoCore
