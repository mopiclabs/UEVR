#pragma once

#include <chrono>

#include "../../utility/Logging.hpp"
#include "runtimes/OpenXR.hpp"

// Mopic: whether neither hand has a controller, for the 250 ms input sync of OpenXR::update_input (MOPIC.md, "OpenXR:
// Sync input every 250 ms while no controller is bound"). Mopic's runtime offers its keyboard and mouse as controllers
// and withdraws them after 2 s without input, but like upstream Monado it keeps reporting the last profile. There a hand
// counts as empty when its grip pose is inactive. Every other runtime is judged by the profile alone: a real controller
// that sleeps keeps its input every frame.
// The cost: a key pressed and released between two of the 250 ms syncs never reaches the emulated controllers.

namespace uevr::input_idle {

// After xrSyncActions, which is what brings the grip pose's state up to date.
inline bool has_no_controller(runtimes::OpenXR& openxr, VRRuntime::Hand hand) {
    if (openxr.get_current_interaction_profile_path(hand) == XR_NULL_PATH) {
        return true;
    }

    if (!openxr.is_mopic_display) {
        return false;
    }

    XrActionStateGetInfo get_info{XR_TYPE_ACTION_STATE_GET_INFO};
    get_info.subactionPath = openxr.hands[hand].path;
    get_info.action = openxr.action_set.action_map["grippose"];

    XrActionStatePose pose_state{XR_TYPE_ACTION_STATE_POSE};
    return xrGetActionStatePose(openxr.session, &get_info, &pose_state) == XR_SUCCESS && !pose_state.isActive;
}

inline bool has_no_controller(runtimes::OpenXR& openxr) {
    return has_no_controller(openxr, VRRuntime::Hand::LEFT) && has_no_controller(openxr, VRRuntime::Hand::RIGHT);
}

// Called by OpenXR::update_input after each sync, with the time it took before it. After 2 s without a controller
// update_input syncs every 250 ms and update_poses skips the hand spaces.
inline void after_sync(runtimes::OpenXR& openxr, std::chrono::steady_clock::time_point input_now) {
    if (!has_no_controller(openxr)) {
        openxr.input_idle_since.reset();
        openxr.input_hands_idle = false;
        return;
    }

    if (!openxr.input_idle_since.has_value()) {
        openxr.input_idle_since = input_now;
    } else if (input_now - *openxr.input_idle_since > std::chrono::seconds{2}) {
        SPDLOG_INFO_ONCE("[VR] No controller for 2 s: syncing OpenXR input every 250 ms until one appears");
        openxr.input_hands_idle = true;
    }

    openxr.last_idle_input_sync = input_now;
}

} // namespace uevr::input_idle
