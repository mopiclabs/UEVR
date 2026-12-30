// Mopic: Present-path code that UEVR upstream does not have, moved out of VR::on_present, VR::on_post_present,
// OverlayComponent::OpenXR::generate_slate_quad and D3D12Component::on_frame so a joeyhodge release that rewrites those meets one
// call in each (MOPIC.md, "Updating to a new joeyhodge release").

#include <bit>
#include <chrono>
#include <utility>
#include <vector>

#include <windows.h>

#include <spdlog/spdlog.h>

#include "Framework.hpp"
#include "utility/Logging.hpp"
#include "VR.hpp"
#include "vr/HudCutoutPerEye.hpp"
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
    auto& ui = ui_quad_per_eye::g_ui;
    ui.shared = nullptr;
    const auto own_distance = share != 1.0f && xr.is_mopic_display;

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

    if (own_distance) {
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

bool hud_cutout_per_eye::add_quads(std::vector<XrCompositionLayerBaseHeader*>& layers, bool right_acquired, const vrmod::UILayerPoseBasis* pose_basis) {
    using Image = runtimes::OpenXR::SwapchainIndex;

    if (!frame() || !right_acquired) {
        return false;
    }

    auto& overlay = VR::get()->get_overlay_component().get_openxr();
    const auto add = [&](Image image, XrEyeVisibility eye) {
        if (const auto layer = overlay.generate_slate_layer(image, eye, pose_basis)) {
            layers.push_back(&layer->get());
        }
    };

    add(Image::UI, XR_EYE_VISIBILITY_LEFT);
    add(Image::UI_RIGHT, XR_EYE_VISIBILITY_RIGHT);
    return true;
}
