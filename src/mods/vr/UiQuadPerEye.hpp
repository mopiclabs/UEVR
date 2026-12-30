#pragma once

// UEVR's UI distance on the Mopic XR runtime. With auto-convergence the runtime brings a UI quad both eyes see to the screen's
// depth, wherever the app put it. So while the distance is not the default, that quad goes out as two, one for each eye: each
// stands on the screen and shows its eye the same picture as before (hud_cutout_per_eye::place_quad), so the runtime has nothing
// to move and the distance stays in force. A frame whose UI was cut for each eye (HudCutoutPerEye.hpp) goes out as two at any
// distance: the right eye's copy is in an image of its own.
//
// The exchange is made in the frame's layers as they are submitted (uevr::perf::XrEndFrameProbe): D3D11 and D3D12, and every
// game's UI, pass there. Placed by hud_cutout_per_eye::place_layer. Present thread only.

#include <algorithm>
#include <vector>

#include <openxr/openxr.h>

namespace ui_quad_per_eye {
struct Exchange {
    const XrCompositionLayerQuad* shared{};  // the UI quad for both eyes; none: every layer goes out as it is
    XrPosef pose[2]{};  // where it stands for the left and for the right eye
    XrExtent2Df size[2]{};
    XrSwapchain right_image{XR_NULL_HANDLE};  // the right eye's image; none: both eyes see the shared quad's

    // The frame with the two quads in the shared one's place, good until the next call; `info` itself when it is not in there.
    const XrFrameEndInfo* apply(const XrFrameEndInfo* info) {
        const auto first = info->layers, last = first + info->layerCount;
        const auto at = std::find(first, last, reinterpret_cast<const XrCompositionLayerBaseHeader*>(shared));

        if (shared == nullptr || at == last) {
            return info;
        }

        for (int eye = 0; eye < 2; ++eye) {
            m_quads[eye] = *shared;
            m_quads[eye].eyeVisibility = eye == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
            m_quads[eye].pose = pose[eye];
            m_quads[eye].size = size[eye];
        }

        if (right_image != XR_NULL_HANDLE) {
            m_quads[1].subImage.swapchain = right_image;
        }

        m_layers.assign(first, at);
        m_layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&m_quads[0]));
        m_layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&m_quads[1]));
        m_layers.insert(m_layers.end(), at + 1, last);
        m_info = *info;
        m_info.layerCount = (uint32_t)m_layers.size();
        m_info.layers = m_layers.data();
        return &m_info;
    }

private:
    XrCompositionLayerQuad m_quads[2]{};
    std::vector<const XrCompositionLayerBaseHeader*> m_layers{};
    XrFrameEndInfo m_info{};
};

inline Exchange g_ui{};
}
