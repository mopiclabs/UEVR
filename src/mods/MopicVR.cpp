// Mopic: Present-path code of class VR that UEVR upstream does not have, moved out of VR::on_present and
// VR::on_post_present so a joeyhodge release that rewrites those meets one call line in each (MOPIC.md, "Updating to
// a new joeyhodge release"), and the UI provider retry, which upstream's Slate hook calls as it calls every mod's.

#include <chrono>
#include <optional>
#include <utility>

#include <windows.h>

#include <spdlog/spdlog.h>
#include <utility/Config.hpp>
#include <utility/Module.hpp>
#include <utility/String.hpp>

#include <sdk/Utility.hpp>

#include "Framework.hpp"
#include "utility/Logging.hpp"
#include "VR.hpp"
#include "vr/MopicUiLayout.hpp"
#include "vr/SlateVrTargetPolicy.hpp"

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
// off; read from the file when the first request is due, so a game whose UI is found never looks.
static bool is_missing_ui_rebuild_allowed() {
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

    switch (on_ui_draw(state, wanted, m_fake_stereo_hook->has_seen_stable_slate_draw(), Clock::now())) {
    case Step::Request:
        if (!is_missing_ui_rebuild_allowed()) {
            state.done = true;
            return;
        }

        spdlog::info("[SlateUI] The game window has no UI target provider: rebuilding the view target at its size so the engine sets one ({} of {})",
            state.requests, max_requests);
        m_fake_stereo_hook->set_should_recreate_textures(true);
        break;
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
