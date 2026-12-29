#pragma once

#include "runtimes/OpenXR.hpp"

// Mopic: whether neither hand has a controller, for the 250 ms input sync of OpenXR::update_input (MOPIC.md, "OpenXR:
// Sync input every 250 ms while no controller is bound"). Mopic's runtime offers its keyboard and mouse as controllers
// and withdraws them after 2 s without input, but like upstream Monado it keeps reporting the last profile. There a hand
// counts as empty when its grip pose is inactive. Every other runtime is judged by the profile alone: a real controller
// that sleeps keeps its input every frame.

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

} // namespace uevr::input_idle
