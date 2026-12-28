#pragma once

#include <array>
#include <cstdint>

#include <d3d12.h>

#include "../MopicLeftOnlyPicture.hpp"
#include "ComPtr.hpp"
#include "CommandContext.hpp"

namespace d3d12 {

// Mopic: looks at a few pixels of both eyes every few frames (MopicLeftOnlyPicture.hpp). The copies are read once the
// GPU is done with them, a few frames later; nothing waits. Present thread only.
class MopicLeftOnlyProbe {
public:
    // The eyes lie at (0,0) of `left` and `right`, each `width` x `height`. Returns whether only the left has a picture.
    bool update(ID3D12Resource* left, D3D12_RESOURCE_STATES left_state, ID3D12Resource* right, D3D12_RESOURCE_STATES right_state,
        uint32_t width, uint32_t height);
    bool left_only() const { return m_decision.left_only(); }
    // Waits for the copies under way and lets go of the textures.
    void reset();

private:
    struct Slot {
        CommandContext commands{};
        ComPtr<ID3D12Resource> readback{};
        ComPtr<ID3D12Resource> left{};
        ComPtr<ID3D12Resource> right{};
        DXGI_FORMAT left_format{};
        DXGI_FORMAT right_format{};
        bool pending{};
    };

    void collect(Slot& slot);

    std::array<Slot, 3> m_slots{};
    uevr::left_only_picture::Decision m_decision{};
    uint32_t m_calls{};
    size_t m_next{};
    bool m_failed{};
};

} // namespace d3d12
