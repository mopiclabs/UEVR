#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <utility>

#include <spdlog/spdlog.h>
#include <sdk/FSceneView.hpp>
#include <utility/Logging.hpp>

#include "Framework.hpp"

#include "../VR.hpp"
#include "FFakeStereoRenderingHook.hpp"
#include "MopicMovedViewOptions.hpp"
#include "MopicSceneViewRects.hpp"
#include "MopicSystemResolution.hpp"
#include "MopicUiLayout.hpp"
#include "MopicViewportSize.hpp"

namespace uevr::moved_view_options {
namespace {

std::atomic<bool> g_found{};
thread_local bool t_widening_eye{};

struct Adjusted {
    uint32_t viewport_width{};
    uint32_t viewport_height{};
    scene_view_rects::Rect rect{};
};
thread_local Adjusted t_adjusted{}; // AdjustViewRect's last answer on this thread

} // namespace

bool active() {
    if (!g_found.load(std::memory_order_relaxed)) {
        return false;
    }
    const auto& vr = VR::get();
    return vr->is_hmd_active() && vr->is_moved_view_options_fix_enabled();
}

void on_adjust_view_rect_begin(uint32_t width, uint32_t height) {
    t_adjusted = {width, height, {}};
}

void on_adjust_view_rect_end(int32_t x, int32_t y, uint32_t width, uint32_t height) {
    t_adjusted.rect = {x, y, x + static_cast<int32_t>(width), y + static_cast<int32_t>(height)};
}

void on_view(sdk::FSceneViewInitOptions* options, int32_t* view_rect, int32_t* constrained_view_rect) {
    namespace rects = scene_view_rects;
    const auto as_rect = [](const int32_t* r) { return rects::Rect{r[0], r[1], r[2], r[3]}; };

    if (rects::is_sane(as_rect(view_rect)) && rects::is_sane(as_rect(constrained_view_rect))) {
        return;
    }

    const auto family_offset = sdk::FSceneViewInitOptionsBase::get_layout_snapshot()->view_family.value_or(0);
    if (family_offset <= rects::STOCK_UE4_FAMILY_OFFSET || family_offset > rects::MAX_FAMILY_OFFSET ||
        !VR::get()->is_moved_view_options_fix_enabled() || IsBadReadPtr(options, family_offset))
    {
        return;
    }

    // Used once: a view AdjustViewRect was not asked about must not get the eye's rectangle of the view before it.
    const auto adjusted = std::exchange(t_adjusted, {});
    const std::span<uint8_t> bytes{reinterpret_cast<uint8_t*>(options), family_offset};

    static std::mutex mutex{};
    static std::optional<rects::Layout> layout{};
    std::scoped_lock _{mutex};

    if (!layout) {
        layout = rects::find(bytes, adjusted.rect);
        if (!layout) {
            SPDLOG_WARNING_EVERY_N_SEC(10, "[MovedViewOptions] No view rectangles at the stock offsets or anywhere before the view family at 0x{:x} (AdjustViewRect returned [{},{},{},{}])",
                family_offset, adjusted.rect[0], adjusted.rect[1], adjusted.rect[2], adjusted.rect[3]);
            return;
        }
        SPDLOG_INFO("[MovedViewOptions] {} view rectangles from 0x{:x} (view family at 0x{:x}); AdjustViewRect's answer is in number {}",
            layout->count, layout->first, family_offset, layout->supplied + 1);
    }

    if (!rects::holds(bytes, *layout, adjusted.rect)) {
        return; // keeps its own
    }

    // The size the engine gave the view itself, where that is not the eye's: its output size, or part of it.
    uint32_t own_width = 0, own_height = 0;
    for (uint32_t i = 0; i < layout->count; ++i) {
        const auto own = rects::read(bytes, layout->first + i * static_cast<uint32_t>(sizeof(rects::Rect)));
        if (own != adjusted.rect) {
            own_width = own[2] - own[0];
            own_height = own[3] - own[1];
            break;
        }
    }
    system_resolution::note_sizes(own_width, own_height, adjusted.viewport_width, adjusted.viewport_height);
    viewport_size::on_view(VR::get()->get_fake_stereo_hook()->get_render_target_manager()->get_viewport(), adjusted.viewport_width, adjusted.viewport_height);

    rects::match(bytes, *layout, adjusted.rect);
    std::ranges::copy(adjusted.rect, view_rect);
    std::ranges::copy(adjusted.rect, constrained_view_rect);
    g_found.store(true, std::memory_order_relaxed);
}

void on_engine_tick() {
    if (!g_found.load(std::memory_order_relaxed)) {
        return;
    }

    const auto& vr = VR::get();
    const bool on = active();
    const uint32_t eye_width = vr->get_hmd_width();
    const uint32_t eye_height = vr->get_hmd_height();
    // The Native Stereo Fix renders each eye at the target's left edge, plain native stereo side by side.
    const auto covered_width = eye_width * (vr->is_native_stereo_fix_enabled() ? 1 : 2);

    system_resolution::on_engine_tick(on, eye_width * 2, eye_height);
    viewport_size::on_engine_tick(on ? covered_width : 0, on ? eye_height : 0);
    ui_layout::on_engine_tick(on, eye_width, eye_height);
}

bool is_widening_eye() {
    return t_widening_eye;
}

void on_present() {
    using clock = std::chrono::steady_clock;
    static clock::time_point recognised{};
    static int refused = 0;

    if (!active() || refused >= 3) {
        return;
    }

    const auto& vr = VR::get();
    auto* const openxr = vr->get_runtime()->is_openxr() ? static_cast<runtimes::OpenXR*>(vr->get_runtime()) : nullptr;
    if (openxr == nullptr || !openxr->is_mopic_display || openxr->view_configs.empty() || !g_framework->is_dx12() ||
        vr->is_using_2d_screen() || vr->is_extreme_compatibility_mode_enabled())
    {
        return;
    }

    const auto now = clock::now();
    if (recognised == clock::time_point{}) {
        recognised = now;
    }

    const auto height = openxr->get_height();
    const auto width = (height * 16 / 9) & ~1u;
    // Both eyes lie side by side in one texture of at most 16384.
    if (now - recognised < std::chrono::seconds{2} || height == 0 || openxr->get_width() >= width ||
        width > (std::min)(openxr->view_configs[0].maxImageRectWidth, 8192u))
    {
        return;
    }

    t_widening_eye = true;
    const bool applied = openxr->apply_autores_level(width, height, "16:9 for the engine's own UI");
    t_widening_eye = false;

    if (applied) {
        ++openxr->autores.slider_applies; // automatic resolution takes this size as its start
    } else {
        ++refused;
        SPDLOG_WARN("[MovedViewOptions] The eye stays {}x{}; the game's UI is cut at the sides", openxr->get_width(), height);
    }
}

} // namespace uevr::moved_view_options
