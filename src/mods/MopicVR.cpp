// Mopic: Present-path code that UEVR upstream does not have, moved out of VR::on_present, VR::on_post_present and
// OverlayComponent::OpenXR::generate_slate_quad so a joeyhodge release that rewrites those meets one call in each (MOPIC.md,
// "Updating to a new joeyhodge release"), and the UI provider retry, which upstream's Slate hook calls as it calls every mod's.

#include <bit>
#include <chrono>
#include <optional>
#include <utility>
#include <vector>

#include <windows.h>

#include <spdlog/spdlog.h>
#include <utility/Config.hpp>
#include <utility/Module.hpp>
#include <utility/String.hpp>

#include <sdk/Utility.hpp>

#include "Framework.hpp"
#include "utility/Logging.hpp"
#include "VR.hpp"
#include "vr/HudCutoutPerEye.hpp"
#include "vr/MopicUiLayout.hpp"
#include "vr/SlateVrTargetPolicy.hpp"
#include "vr/UiQuadPerEye.hpp"

bool VR::handle_session_ended_for_exit(VRRuntime* runtime) {
    // The session was destroyed because the game's window was gone and it had stopped presenting
    // (end_openxr_session_for_exit). The frame work below would touch the destroyed swapchains, so it is skipped.
    // A Present to a live window is a recreated window, not an exit: take the wants_reinitialize path right away.
    // One to the destroyed window is the game still shutting down: stay ended rather than create a new instance and
    // session (and bring the runtime's window back) in a process that is exiting.
    if (runtime->is_openxr() && m_openxr->session_ended_for_exit) {
        // Recorded by Framework::on_frame_d3d11/d3d12 for this Present; m_wnd when the swap chain has no window.
        const auto last_present_wnd = g_framework->get_last_present_window();
        const auto present_wnd = last_present_wnd != nullptr ? last_present_wnd : g_framework->get_window();

        if (present_wnd != nullptr && !IsWindow(present_wnd)) {
            SPDLOG_INFO_EVERY_N_SEC(5, "[VR] The game presents to its destroyed window {:x} after its OpenXR session was ended for exit; keeping the session ended",
                (uintptr_t)present_wnd);
            return true;
        }

        std::scoped_lock __{m_reinitialize_mtx};

        spdlog::info("[VR] The game presents again (window {:x}) after its OpenXR session was ended for exit; reinitializing OpenXR",
            (uintptr_t)present_wnd);
        m_openxr->wants_reinitialize = false;
        reinitialize_openxr();
        return true;
    }

    return false;
}

// The UI provider retry (uevr::ui_provider in vr/MopicUiLayout.hpp). VR_RebuildForMissingUI=false in config.txt turns it
// off. The file and the engine version are read once, when the first request is due, so a game whose UI is found never looks.
static bool is_missing_ui_rebuild_allowed() {
    static const bool allowed = []() {
        utility::Config cfg{ Framework::get_persistent_dir("config.txt").string() };

        if (!cfg.get<bool>("VR_RebuildForMissingUI").value_or(true)) {
            spdlog::info("[SlateUI] VR_RebuildForMissingUI=false (config): the view target is not rebuilt for the missing UI target provider");
            return false;
        }

        const auto embedded = utility::narrow(sdk::search_for_version(utility::get_executable()).value_or(L"0.00"));
        auto version = uevr::slate_vr_target::parse_engine_version(embedded);

        if (!version || version->first == 0) {
            const auto file_version = sdk::get_file_version_info().dwFileVersionMS;
            version = std::pair{(int)HIWORD(file_version), (int)LOWORD(file_version)};
        }

        return uevr::ui_provider::engine_has_provider(version);
    }();

    return allowed;
}

void VR::on_pre_slate_draw_window(void* renderer, void* command_list, sdk::FViewportInfo* viewport_info) {
    using namespace uevr::ui_provider;

    static State state{}; // the Slate hook runs on the render thread only

    if (state.done || m_fake_stereo_hook == nullptr) {
        return;
    }

    auto* const rtm = m_fake_stereo_hook->get_render_target_manager();
    const bool wanted = viewport_info != nullptr && rtm != nullptr && rtm->get_render_target() != nullptr &&
        is_hmd_active() && !is_stereo_emulation_enabled() && !is_using_2d_screen() && !is_extreme_compatibility_mode_enabled();

    switch (on_ui_draw(state, wanted, m_fake_stereo_hook->has_seen_stable_slate_draw(),
        m_fake_stereo_hook->should_recreate_textures(), Clock::now())) {
    case Step::Request: {
        if (!is_missing_ui_rebuild_allowed()) {
            state.done = true;
            return;
        }

        // The same engines as an automatic level step: not where a live rebuild is off on purpose (UE4 before 4.27,
        // Stalker 2), and with VR_AutoResLevelOnAnyEngine off only UE 4.27 and 5.3+. It logs the version it refuses.
        const auto width = get_hmd_width();
        const auto height = get_hmd_height();

        if (!autores_level_rebuilds_live(width, height, width, height)) {
            spdlog::info("[SlateUI] The game window has no UI target provider, and this engine path does not rebuild live: the game's UI stays in the picture");
            state.done = true;
            return;
        }

        spdlog::info("[SlateUI] The game window has no UI target provider: rebuilding the view target at its size so the engine sets one ({} of {})",
            state.requests, max_requests);
        m_fake_stereo_hook->set_should_recreate_textures(true);
        break;
    }
    case Step::Found:
        spdlog::info("[SlateUI] The UI target provider is there after {} rebuild(s)", state.requests);
        break;
    case Step::GiveUp:
        spdlog::warn("[SlateUI] Still no UI target provider after {} rebuilds; the game's UI stays in the picture", state.requests);
        break;
    default:
        break;
    }
}

// VR_SubmitOncePerEngineFrame: a new Present pass has skipped nothing yet, and when the engine frame counter last
// moved (see should_skip_duplicate_present).
void VR::begin_duplicate_present_check() {
    m_skipped_duplicate_present = false;

    if (m_frame_count != m_last_advanced_frame_count) {
        m_last_advanced_frame_count = m_frame_count;
        m_last_engine_frame_advance = std::chrono::steady_clock::now();
    }
}

// The views are the ones end_frame submits this frame with (OpenXR::get_submit_state).
void hud_cutout_per_eye::place_layer(runtimes::OpenXR& xr, XrCompositionLayerQuad& layer, bool view_space, float share) {
    constexpr auto RIGHT = (uint32_t)runtimes::OpenXR::SwapchainIndex::UI_RIGHT;
    auto& ui = ui_quad_per_eye::g_ui;
    // A cut frame goes out as two quads wherever they stand, also where the views below are missing: one for both eyes would show
    // the right eye the left eye's copy. An image that was never released can't be submitted.
    const auto cut = layer.eyeVisibility == XR_EYE_VISIBILITY_BOTH && frame() && VR::get()->d3d12().openxr().ever_acquired(RIGHT);
    const auto own_distance = share != 1.0f && xr.is_mopic_display;
    ui.shared = cut ? &layer : nullptr;
    ui.right_image = cut ? xr.swapchains[RIGHT].handle : XR_NULL_HANDLE;
    ui.pose[0] = ui.pose[1] = layer.pose;
    ui.size[0] = ui.size[1] = layer.size;

    if (!mode_on() && !own_distance) {
        return;
    }

    std::vector<XrView> views{};
    XrSpaceLocation head{};
    {
        std::scoped_lock _{xr.sync_assignment_mtx};
        const auto frame = xr.has_render_frame_count ? xr.internal_render_frame_count : xr.internal_frame_count;
        views = xr.get_stage_view(frame);
        head = xr.get_view_space_location(frame);
    }

    constexpr auto valid = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;

    if (views.size() < 2 || (head.locationFlags & valid) != valid) {
        return;
    }

    const auto pose = [](const XrPosef& p) { return std::bit_cast<Pose>(p); };
    const auto eye = [&](const XrView& v) { return Eye{pose(v.pose), {v.fov.angleLeft, v.fov.angleRight, v.fov.angleUp, v.fov.angleDown}}; };
    const auto place = [&, made = Quad{pose(layer.pose), {layer.size.width, layer.size.height}, view_space}](int seen_by, XrPosef& at, XrExtent2Df& size) {
        auto quad = made;
        place_quad(quad, pose(head.pose), {eye(views[0]), eye(views[1])}, seen_by, share);
        at = std::bit_cast<XrPosef>(quad.pose);
        size = {quad.size[0], quad.size[1]};
    };

    if (layer.eyeVisibility != XR_EYE_VISIBILITY_BOTH) {
        place(layer.eyeVisibility == XR_EYE_VISIBILITY_LEFT ? 0 : 1, layer.pose, layer.size);
        return;
    }

    if (cut || own_distance) {
        place(0, ui.pose[0], ui.size[0]);
        place(1, ui.pose[1], ui.size[1]);
    }

    place(-1, layer.pose, layer.size);

    // the same size: no plane is known yet, or the distance is none (0), and nothing moved
    if (own_distance && ui.size[0].height != layer.size.height) {
        ui.shared = &layer;
        static float logged{};

        if (std::exchange(logged, share) != share) {
            spdlog::info("[VR] UI distance x{:.3f} the default: the UI goes out as a quad for each eye", share);
        }
    }
}
