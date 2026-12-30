#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

// Mopic: an engine that draws its UI into each view itself, on a 16:9 canvas as high as the view and centred on it. What
// sets the canvas is not known (FViewport::GetSizeXY is not it). An eye of 4:3 shows the middle of it only, so such an
// engine gets a 16:9 eye (MopicMovedViewOptions.hpp, on_present). Its r.InGameUI.FixedWidth / FixedHeight (0: the
// engine's choice) give the shape the UI is laid out for before it is stretched over the canvas; their size makes no
// difference. While VR runs, both are held at the eye's: the game's own layout in a 16:9 eye. In a 4:3 eye, where the
// size can't change, it keeps menus whole, drawn too wide. A value the user or the game set is left alone. Only engines
// with moved view options that have both variables.

namespace uevr::ui_layout {

// Game thread, before the engine's tick: the shape to hold. Not `active`: puts the engine's own choice back.
void on_engine_tick(bool active, uint32_t width, uint32_t height);

} // namespace uevr::ui_layout

// Mopic: the game's UI stays in the picture because its window has no render target provider (VR::on_pre_slate_draw_window
// in MopicVR.cpp). UEVR's Slate hook finds the texture it redirects through that provider, and the engine sets one only
// while it reallocates the game's viewport, on the window that shows the viewport at that moment. When VR starts during
// the game's start movies that window may show the movie instead, and then nothing sets the provider until the viewport
// is reallocated for another reason. So ask for one more reallocation, at the same size, a few times at most.

namespace uevr::ui_provider {

using Clock = std::chrono::steady_clock;

// Requests after 8, 20 and 40 s of drawn UI without a provider; the last entry is the wait before giving up. Only time in
// which the UI is drawn counts: a game that gets its provider by itself once its start movies and loads are over is not
// asked, while a window that never gets one draws all along. Measured in Stellar Blade: up to 17 s, at most 7 s of them
// drawn (as UE 4.26 it would not be asked anyway, see VR::on_pre_slate_draw_window).
inline constexpr std::array<std::chrono::seconds, 4> waits{
    std::chrono::seconds{8}, std::chrono::seconds{12}, std::chrono::seconds{20}, std::chrono::seconds{10}};
inline constexpr size_t max_requests = waits.size() - 1;
inline constexpr std::chrono::milliseconds max_draw_interval{100}; // a longer gap between two UI draws counts as this much

enum class Step {
    None,
    Request, // reallocate the viewport once, at its size
    Found,   // the UI's texture is there after a request
    GiveUp,  // still not there after the last request; nothing more this session
};

struct State {
    std::optional<Clock::time_point> last{}; // the last UI draw that counted; empty while not wanted or pending
    Clock::duration drawn{};                 // in the current wait
    size_t requests{0};
    bool done{false}; // the texture was there once, or given up
};

// Once per UI draw. wanted: VR shows a scene and the UI should go to its own layer. found: a UI draw had the texture
// already (FFakeStereoRenderingHook::has_seen_stable_slate_draw), also in games whose UI is then left in the picture on
// purpose: those have a provider, and another reallocation would change nothing. pending: a reallocation was asked for, by
// this or by anyone, and the engine has not taken it yet (FFakeStereoRenderingHook::should_recreate_textures). Another
// request would only merge into it, so none is counted, and the wait starts anew once it is taken.
inline Step on_ui_draw(State& state, bool wanted, bool found, bool pending, Clock::time_point now) {
    if (state.done) {
        return Step::None;
    }

    if (found) {
        state.done = true;
        return state.requests != 0 ? Step::Found : Step::None;
    }

    if (!wanted || pending) {
        state.last.reset();
        state.drawn = {};
        return Step::None;
    }

    if (state.last) {
        state.drawn += std::min<Clock::duration>(now - *state.last, max_draw_interval);
    }

    state.last = now;

    if (state.drawn < waits[state.requests]) {
        return Step::None;
    }

    if (state.requests == max_requests) {
        state.done = true;
        return Step::GiveUp;
    }

    state.drawn = {};
    ++state.requests;
    return Step::Request;
}

// UE 5.5+ passes the UI's texture another way, and the Slate hook doesn't look for a provider there. No version, or one
// that is no engine's (an executable's file version may be the game's own), counts as an engine that has them.
inline bool engine_has_provider(std::optional<std::pair<int, int>> version) {
    return !version || version->first != 5 || version->second < 5;
}

} // namespace uevr::ui_provider
