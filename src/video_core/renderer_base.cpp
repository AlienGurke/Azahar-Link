// Copyright 2015-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include "common/settings.h"
#include "core/core.h"
#include "core/frontend/emu_window.h"
#include "core/hle/service/hid/hid.h"
#include "core/tracer/recorder.h"
#include "video_core/debug_utils/debug_utils.h"
#include "video_core/renderer_base.h"

namespace VideoCore {

LinkCapture& GetLinkCapture() {
    static LinkCapture capture;
    return capture;
}

LinkPacing& GetLinkPacing() {
    static LinkPacing pacing;
    return pacing;
}

namespace {
// the clock time as HH:MM:SS.mmm (to match a moment seen on the screen)
std::string WallClock() {
    const auto wall = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(wall);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    const int ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(wall.time_since_epoch()).count() %
        1000);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec, ms);
    return buf;
}

constexpr const char* kEventNames[LinkPacing::EvCount] = {
    "drawings left out (pipeline still compiling)",
    "top screen filled with one colour by the game",
    "bottom screen filled with one colour by the game",
    "no picture found for a screen (old texture shown)",
    "window swapchain made anew",
    "top screen black for 1-4 frames in what Azahar drew",
    "bottom screen black for 1-4 frames in what Azahar drew",
    "the game's 3D slider",
    "on-screen text or black",
};
} // namespace

void LinkPacing::Event(EventKind kind, const std::string& detail) {
    std::scoped_lock lock{mutex};
    ev_counts[kind]++;
    // once per refresh and kind in the lines (a left-out drawing comes in dozens at once)
    if (ev_last_vblank[kind] == vblank_no + 1) {
        return;
    }
    ev_last_vblank[kind] = vblank_no + 1;
    if (events.size() >= 40) {
        events_dropped++;
        return;
    }
    std::string line = WallClock() + " " + kEventNames[kind];
    if (!detail.empty()) {
        line += " (" + detail + ")";
    }
    events.push_back(std::move(line));
}

std::array<u64, LinkPacing::EvCount> LinkPacing::TakeEventCounts() {
    std::scoped_lock lock{mutex};
    const auto out = ev_counts;
    ev_counts = {};
    return out;
}

std::vector<std::string> LinkPacing::TakeEvents() {
    std::scoped_lock lock{mutex};
    std::vector<std::string> out = std::move(events);
    events.clear();
    if (events_dropped > 0) {
        out.push_back(std::to_string(events_dropped) + " more");
        events_dropped = 0;
    }
    return out;
}

void LinkPacing::Limiter(double ms) {
    std::scoped_lock lock{mutex};
    limiter_cur += ms;
}

void LinkPacing::Compiled(bool pipeline, double ms, bool count) {
    std::scoped_lock lock{mutex};
    if (pipeline) {
        cur.pipelines += count;
        cur.pipeline_ms += ms;
        f_pipelines += count;
        f_pipeline_ms += ms;
    } else {
        cur.shaders += count;
        cur.shader_ms += ms;
        f_shaders += count;
        f_shader_ms += ms;
    }
}

void LinkPacing::ServiceCall(const std::string& name, double ms) {
    std::scoped_lock lock{mutex};
    cur.slow_calls++;
    cur.slow_call_ms += ms;
    if (ms > cur.slowest_call_ms) {
        cur.slowest_call_ms = ms;
        cur.slowest_call = name;
    }
    f_calls++;
    f_call_ms += ms;
    if (ms > f_slowest_ms) {
        f_slowest_ms = ms;
        f_slowest = name;
    }
}

LinkPacing::Scope::~Scope() {
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (ms > 0.2) {
        GetLinkPacing().Work(kind, ms);
    }
}

void LinkPacing::Work(WorkKind kind, double ms) {
    if (std::this_thread::get_id() != emu_thread.load(std::memory_order_relaxed)) {
        return;
    }
    std::scoped_lock lock{mutex};
    cur.work_ms[kind] += ms;
    cur.work_n[kind]++;
    f_work_ms[kind] += ms;
    f_work_n[kind]++;
}

void LinkPacing::FileAccess(double ms) {
    std::scoped_lock lock{mutex};
    cur.slow_files++;
    cur.slow_file_ms += ms;
    f_files++;
    f_file_ms += ms;
}

void LinkPacing::VBlank(double swap_total_ms) {
    const auto now = Clock::now();
    emu_thread.store(std::this_thread::get_id(), std::memory_order_relaxed);
    std::scoped_lock lock{mutex};
    if (since == Clock::time_point{}) {
        since = second_start = now;
    }
    const double limiter = std::min(limiter_cur, swap_total_ms);
    const double swap_ms = swap_total_ms - limiter;
    limiter_cur = 0;
    cur.vblanks++;
    swap_sum += swap_ms;
    limiter_sum += limiter;
    cur.swap_max_ms = std::max(cur.swap_max_ms, swap_ms);
    if (swap_ms > 8.0) {
        cur.swaps_over_8++;
    }
    if (last_vblank != Clock::time_point{}) {
        const double gap = std::chrono::duration<double, std::milli>(now - last_vblank).count();
        const double emu = std::max(0.0, gap - swap_total_ms);
        emu_sum += emu;
        cur.emu_max_ms = std::max(cur.emu_max_ms, emu);
        cur.gap_max_ms = std::max(cur.gap_max_ms, gap);
        cur.gaps_over_20 += gap > 20.0;
        cur.gaps_over_25 += gap > 25.0;
        cur.gaps_over_34 += gap > 34.0;
        cur.gaps_under_12 += gap < 12.0;
        if (gap > 22.0) {
            if (hitches.size() < 30) {
                const auto wall = std::chrono::system_clock::now();
                const std::time_t t = std::chrono::system_clock::to_time_t(wall);
                std::tm tm{};
#ifdef _WIN32
                localtime_s(&tm, &t);
#else
                localtime_r(&t, &tm);
#endif
                const int ms = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(wall.time_since_epoch())
                        .count() %
                    1000);
                char buf[768];
                std::snprintf(buf, sizeof(buf),
                              "%02d:%02d:%02d.%03d refresh after %.1f ms (emulation %.1f, "
                              "drawing %.1f, frame limiter %.1f; new shaders %llu in %.1f ms, "
                              "new pipelines %llu in %.1f ms; service calls over 1 ms %llu in "
                              "%.1f ms%s%s%s; disk accesses over 0.5 ms %llu in %.1f ms; waiting "
                              "for the GPU %.1f ms (%llu), textures loaded %.1f ms (%llu), read "
                              "back from the GPU %.1f ms (%llu), new surfaces %.1f ms (%llu))",
                              tm.tm_hour, tm.tm_min, tm.tm_sec, ms, gap, emu, swap_ms, limiter,
                              static_cast<unsigned long long>(f_shaders), f_shader_ms,
                              static_cast<unsigned long long>(f_pipelines), f_pipeline_ms,
                              static_cast<unsigned long long>(f_calls), f_call_ms,
                              f_calls ? ", longest " : "", f_calls ? f_slowest.c_str() : "",
                              f_calls ? (" " + std::to_string(static_cast<int>(f_slowest_ms + 0.5)) +
                                         " ms")
                                            .c_str()
                                      : "",
                              static_cast<unsigned long long>(f_files), f_file_ms, f_work_ms[0],
                              static_cast<unsigned long long>(f_work_n[0]), f_work_ms[1],
                              static_cast<unsigned long long>(f_work_n[1]), f_work_ms[2],
                              static_cast<unsigned long long>(f_work_n[2]), f_work_ms[3],
                              static_cast<unsigned long long>(f_work_n[3]));
                hitches.emplace_back(buf);
            } else {
                hitches_dropped++;
            }
        }
    }
    f_shaders = f_pipelines = 0;
    f_shader_ms = f_pipeline_ms = 0;
    for (int k = 0; k < 4; k++) {
        f_work_ms[k] = 0;
        f_work_n[k] = 0;
    }
    f_calls = f_files = 0;
    f_call_ms = f_file_ms = f_slowest_ms = 0;
    f_slowest.clear();
    last_vblank = now;
    vblank_no++;
    second_vblanks++;
    const double sec = std::chrono::duration<double>(now - second_start).count();
    if (sec >= 1.0) {
        const double speed = 100.0 * second_vblanks * FrameMs / (sec * 1000.0);
        if (cur.speed_min == 0 || speed < cur.speed_min) {
            cur.speed_min = speed;
        }
        cur.speed_max = std::max(cur.speed_max, speed);
        second_start = now;
        second_vblanks = 0;
    }
}

void LinkPacing::Swap(bool top) {
    std::scoped_lock lock{mutex};
    (top ? cur.top_swaps : cur.bottom_swaps)++;
}

void LinkPacing::Present(bool shown) {
    const auto now = Clock::now();
    std::scoped_lock lock{mutex};
    if (!shown) {
        cur.copies_left_out++;
        return;
    }
    cur.presents++;
    if (last_present != Clock::time_point{}) {
        const double gap = std::chrono::duration<double, std::milli>(now - last_present).count();
        cur.present_gap_max_ms = std::max(cur.present_gap_max_ms, gap);
        const int k = std::max(1, static_cast<int>(gap / FrameMs + 0.5));
        if (std::abs(gap - k * FrameMs) > 4.0) {
            cur.present_off_grid++;
        }
        cur.present_apart[std::min(k, 4) - 1]++;
        if (last_k != 0 && k != last_k && gap < 200.0) {
            cur.present_rhythm_changes++;
        }
        last_k = gap < 200.0 ? k : 0;
    }
    last_present = now;
}

std::vector<std::string> LinkPacing::TakeHitches() {
    std::scoped_lock lock{mutex};
    std::vector<std::string> out = std::move(hitches);
    hitches.clear();
    if (hitches_dropped > 0) {
        out.push_back(std::to_string(hitches_dropped) + " more");
        hitches_dropped = 0;
    }
    return out;
}

void LinkPacing::Shown(const char* mode) {
    const auto now = Clock::now();
    std::scoped_lock lock{mutex};
    mode_now = mode;
    cur.shown++;
    if (last_shown != Clock::time_point{}) {
        const double gap = std::chrono::duration<double, std::milli>(now - last_shown).count();
        cur.shown_gap_max_ms = std::max(cur.shown_gap_max_ms, gap);
        const int k = std::max(1, static_cast<int>(gap / FrameMs + 0.5));
        if (std::abs(gap - k * FrameMs) > 4.0) {
            cur.shown_off_grid++;
        }
        cur.shown_apart[std::min(k, 4) - 1]++;
        if (last_shown_k != 0 && k != last_shown_k && gap < 200.0) {
            cur.shown_rhythm_changes++;
        }
        last_shown_k = gap < 200.0 ? k : 0;
    }
    last_shown = now;
}

LinkPacing::Stats LinkPacing::Take() {
    const auto now = Clock::now();
    std::scoped_lock lock{mutex};
    Stats out = cur;
    if (since != Clock::time_point{}) {
        out.seconds = std::chrono::duration<double>(now - since).count();
    }
    out.swap_avg_ms = cur.vblanks ? swap_sum / cur.vblanks : 0.0;
    out.limiter_avg_ms = cur.vblanks ? limiter_sum / cur.vblanks : 0.0;
    out.emu_avg_ms = cur.vblanks ? emu_sum / cur.vblanks : 0.0;
    out.present_mode = mode_now;
    cur = Stats{};
    swap_sum = limiter_sum = emu_sum = 0;
    since = now;
    return out;
}

Layout::FramebufferLayout LinkCapture::MakeLayout(const Layout::FramebufferLayout& base,
                                                  u32 mode) {
    const bool with_top = (mode & ModeTop) != 0;
    Layout::FramebufferLayout layout = base;
    layout.width = WidthOf(mode);
    layout.height = HeightOf(mode);
    // stereo: the right eye at layout.width / 2 (the bottom screen is drawn there again)
    layout.render_3d_mode = with_top && (mode & ModeStereo)
                                ? Settings::StereoRenderOption::SideBySideFull
                                : Settings::StereoRenderOption::Off;
    layout.top_screen_enabled = with_top;
    layout.bottom_screen_enabled = !with_top || !(mode & ModeNoBottom);
    layout.top_screen = with_top ? Common::Rectangle<u32>{0, 0, TopWidth, 240}
                                 : Common::Rectangle<u32>{0, 0, 0, 0};
    layout.bottom_screen = with_top ? Common::Rectangle<u32>{40, 240, 40 + Width, 240 + Height}
                                    : Common::Rectangle<u32>{0, 0, Width, Height};
    layout.is_rotated = true;
    layout.additional_screen_enabled = false;
    layout.top_opacity = 1.0f;
    layout.bottom_opacity = 1.0f;
    return layout;
}

void LinkCapture::Submit(const void* pixels, u32 width, u32 height, bool bgra, bool bottom_up,
                         u64 frame, u32 mode) {
    const u8* src = static_cast<const u8*>(pixels);
    // (into the spare buffer: no new 750 KB every frame; only this thread uses it)
    std::vector<u16>& out = spare;
    out.resize(static_cast<size_t>(width) * height);
    const u32 r_off = bgra ? 2 : 0;
    const u32 b_off = bgra ? 0 : 2;
    for (u32 y = 0; y < height; y++) {
        const u8* row = src + (bottom_up ? height - 1 - y : y) * width * 4;
        u16* dst = out.data() + y * width;
        for (u32 x = 0; x < width; x++) {
            const u8* p = row + x * 4;
            dst[x] = static_cast<u16>(((p[r_off] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[b_off] >> 3));
        }
    }
    // (for the log) is each screen black - no channel above ~1/16
    bool has[2] = {false, false};
    bool dark[2] = {true, true};
    {
        constexpr u16 kLit = 0xF79E; // r >= 2/31, g >= 4/63, b >= 2/31
        const auto region_dark = [&](u32 y0, u32 y1, u32 x0, u32 x1) {
            u16 acc = 0;
            for (u32 y = y0; y < y1 && y < height; y++) {
                const u16* r = out.data() + static_cast<size_t>(y) * width;
                for (u32 x = x0; x < x1 && x < width; x++) {
                    acc |= r[x];
                }
            }
            return (acc & kLit) == 0;
        };
        if (mode & ModeTop) {
            has[0] = true;
            dark[0] = region_dark(0, 240, 0, width);
            if (height > 240) {
                has[1] = true;
                dark[1] = region_dark(240, height, 40, 40 + Width);
            }
        } else {
            has[1] = true;
            dark[1] = region_dark(0, height, 0, width);
        }
    }
    {
        std::scoped_lock lock{mutex};
        // an older picture than the one handed over already (the readbacks finish a few frames
        // apart at most). Far back is a new game: its renderer counts from 0 again - dropping
        // everything up to 1000 frames back kept the 3DS on the last picture of the game
        // before for up to 16 s when the one before had run less than that
        if (frame < latest_frame && latest_frame - frame < 8) {
            return;
        }
        std::swap(latest, out); // the older picture's buffer is the next spare one
        latest_fresh = true;
        latest_seq++;
        latest_frame = frame;
        latest_mode = mode;
    }
    cv.notify_all();
    NoteDark(dark, has, frame, mode);
}

// A screen black for at most 4 emulated frames between lit pictures: counted for the log (a
// fade to black lasts longer). It is what Azahar drew, so it shows whether a black flash
// comes from the game/emulation or only from presenting it in the window.
void LinkCapture::NoteDark(const bool dark[2], const bool has[2], u64 frame, u32 mode) {
    if (mode != dark_mode) {
        dark_mode = mode;
        for (int i = 0; i < 2; i++) {
            dark_prev[i] = false;
            lit_seen[i] = false;
            dark_since[i] = 0;
        }
    }
    for (int i = 0; i < 2; i++) {
        if (!has[i]) {
            continue;
        }
        if (dark[i]) {
            if (!dark_prev[i]) {
                dark_since[i] = lit_seen[i] ? frame : 0;
            }
        } else {
            if (dark_prev[i] && dark_since[i] != 0 && frame > dark_since[i] &&
                frame - dark_since[i] <= 4) {
                dark_flashes[i]++;
                GetLinkPacing().Event(i == 0 ? LinkPacing::EvDarkTop : LinkPacing::EvDarkBottom,
                                      std::to_string(frame - dark_since[i]) + " frames");
            }
            lit_seen[i] = true;
            dark_since[i] = 0;
        }
        dark_prev[i] = dark[i];
    }
}

void LinkCapture::Forget() {
    std::scoped_lock lock{mutex};
    latest_fresh = false;
    latest_frame = 0;
}

bool LinkCapture::Take(std::vector<u16>& rgb565, u64& seq, std::chrono::milliseconds timeout,
                       u64* frame, u32* mode) {
    std::unique_lock lock{mutex};
    const bool fresh = cv.wait_for(lock, timeout, [&] {
        return (latest_seq != seq && latest_fresh) || wake;
    }) && latest_seq != seq && latest_fresh;
    wake = false;
    if (!fresh) {
        return false;
    }
    // swapped, not copied (the copy held up the renderer's next Submit): `latest` gets the
    // caller's old buffer, which is never handed out (latest_fresh) - the next Submit
    // replaces it (one reader: the link's picture thread)
    std::swap(rgb565, latest);
    latest_fresh = false;
    seq = latest_seq;
    if (frame) {
        *frame = latest_frame;
    }
    if (mode) {
        *mode = latest_mode;
    }
    return true;
}

void LinkCapture::Wake() {
    {
        std::scoped_lock lock{mutex};
        wake = true;
    }
    cv.notify_all();
}

RendererBase::RendererBase(Core::System& system_, Frontend::EmuWindow& window,
                           Frontend::EmuWindow* secondary_window_)
    : system{system_}, render_window{window}, secondary_window{secondary_window_} {}

RendererBase::~RendererBase() = default;

u32 RendererBase::GetResolutionScaleFactor() {
    const auto graphics_api = Settings::GetWorkingGraphicsAPI();
    if (graphics_api == Settings::GraphicsAPI::Software) {
        // Software renderer always render at native resolution
        return 1;
    }

    const u32 scale_factor = Settings::values.resolution_factor.GetValue();
    return scale_factor != 0 ? scale_factor
                             : render_window.GetFramebufferLayout().GetScalingRatio();
}

u8 RendererBase::GetSampleCount() const {
    return Settings::GetAntiAliasingSampleCount(Settings::values.antialiasing.GetValue());
}

void RendererBase::UpdateCurrentFramebufferLayout(bool is_portrait_mode) {
    const auto update_layout = [is_portrait_mode](Frontend::EmuWindow& window) {
        const Layout::FramebufferLayout& layout = window.GetFramebufferLayout();
        window.UpdateCurrentFramebufferLayout(layout.width, layout.height, is_portrait_mode);
    };
    update_layout(render_window);
    if (secondary_window != nullptr) {
        update_layout(*secondary_window);
    }
}

void RendererBase::EndFrame() {
    current_frame++;

    system.perf_stats->EndSystemFrame();

    render_window.PollEvents();

    // Wait for the GPU to finish and to be at most one game frame behind.
    // Below 60 FPS a guest frame spans several VBlanks, and its GPU work may still run while the
    // next one is emulated.
    const u64 game_frames = system.perf_stats->GetGameFrameCount();
    if (game_frames != limited_game_frames) {
        limited_game_frames = game_frames;
        if (Settings::values.use_limit_frames_ahead_of_gpu.GetValue()) {
            LimitFramesAheadOfGpu();
        }
    }

    {
        const auto limit_start = std::chrono::steady_clock::now();
        system.frame_limiter.DoFrameLimiting(system.CoreTiming().GetGlobalTimeUs());
        GetLinkPacing().Limiter(std::chrono::duration<double, std::milli>(
                                    std::chrono::steady_clock::now() - limit_start)
                                    .count());
    }

    // On fast enough devices, the time limiter sleep spans most of the 16ms period
    // between VBlank events. If an input event lands in that period, then the change
    // will not reflect in HID until the next HID event. For applications that only
    // check the input just after VBlank, it will cause them to lose the event until
    // the next frame. Sacrifice HID timing accuracy for input latency by triggering
    // the event just after VBlank (frame limiting behaviour is not accurate anyways).
    if (const auto hid = Service::HID::GetModule(system)) {
        hid->RestartPadUpdates();
    }

    system.perf_stats->BeginSystemFrame();
}

bool RendererBase::IsScreenshotPending() const {
    return settings.screenshot_requested;
}

void RendererBase::RequestScreenshot(void* data, std::function<void(bool)> callback,
                                     const Layout::FramebufferLayout& layout) {
    if (settings.screenshot_requested) {
        LOG_ERROR(Render, "A screenshot is already requested or in progress, ignoring the request");
        return;
    }
    settings.screenshot_bits = data;
    settings.screenshot_complete_callback = callback;
    settings.screenshot_framebuffer_layout = layout;
    settings.screenshot_requested = true;
}
} // namespace VideoCore
