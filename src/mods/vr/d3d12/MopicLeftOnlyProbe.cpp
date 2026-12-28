#include <algorithm>
#include <cstring>

#include <spdlog/spdlog.h>

#include "MopicLeftOnlyProbe.hpp"

namespace d3d12 {
namespace {

using namespace uevr::left_only_picture;

constexpr uint32_t EVERY = 4; // submits
constexpr UINT64 STRIDE = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;

// The formats an eye comes in, as one that can be copied to a buffer. UNKNOWN: not looked at.
DXGI_FORMAT readable_format(DXGI_FORMAT format) {
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

uint8_t brightest(uint32_t pixel, DXGI_FORMAT format) {
    if (format == DXGI_FORMAT_R10G10B10A2_UNORM) {
        return static_cast<uint8_t>((std::max)({pixel & 0x3FF, pixel >> 10 & 0x3FF, pixel >> 20 & 0x3FF}) >> 2);
    }
    return static_cast<uint8_t>((std::max)({pixel & 0xFF, pixel >> 8 & 0xFF, pixel >> 16 & 0xFF}));
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

} // namespace

void MopicLeftOnlyProbe::collect(Slot& slot) {
    slot.pending = false;
    slot.left.Reset();
    slot.right.Reset();

    const D3D12_RANGE read{0, static_cast<SIZE_T>(2 * SAMPLES * STRIDE)};
    const D3D12_RANGE written{0, 0};
    void* data{};
    if (FAILED(slot.readback->Map(0, &read, &data)) || data == nullptr) {
        return;
    }

    std::array<Eye, 2> eyes{};
    for (uint32_t i = 0; i < 2 * SAMPLES; ++i) {
        uint32_t pixel{};
        std::memcpy(&pixel, static_cast<const uint8_t*>(data) + i * STRIDE, sizeof(pixel));
        const bool right = i >= SAMPLES;
        eyes[right ? 1 : 0][i % SAMPLES] = brightest(pixel, right ? slot.right_format : slot.left_format);
    }
    slot.readback->Unmap(0, &written);

    const bool before = m_decision.left_only();
    if (const bool now = m_decision.observe(eyes[0], eyes[1]); now != before) {
        spdlog::info("[LeftOnlyPicture] {}", now ? "The right eye is black under a lit left eye (a full-screen movie?): left eye in both halves"
            : "The right eye has a picture of its own again");
    }
}

bool MopicLeftOnlyProbe::update(ID3D12Resource* left, D3D12_RESOURCE_STATES left_state, ID3D12Resource* right, D3D12_RESOURCE_STATES right_state,
    uint32_t width, uint32_t height)
{
    if (m_failed || left == nullptr || right == nullptr || left == right || width < GRID || height < GRID) {
        return false;
    }

    // Oldest first.
    for (size_t i = 0; i < m_slots.size(); ++i) {
        auto& slot = m_slots[(m_next + i) % m_slots.size()];
        if (slot.pending && slot.commands.try_wait()) {
            collect(slot);
        }
    }

    auto& slot = m_slots[m_next];
    if (m_calls++ % EVERY != 0 || slot.pending) {
        return m_decision.left_only();
    }

    const auto left_desc = left->GetDesc();
    const auto right_desc = right->GetDesc();
    const auto left_format = readable_format(left_desc.Format);
    const auto right_format = readable_format(right_desc.Format);
    if (left_format == DXGI_FORMAT_UNKNOWN || right_format == DXGI_FORMAT_UNKNOWN || left_desc.SampleDesc.Count != 1 || right_desc.SampleDesc.Count != 1 ||
        left_desc.Width < width || left_desc.Height < height || right_desc.Width < width || right_desc.Height < height)
    {
        return false;
    }

    if (slot.readback == nullptr) {
        ComPtr<ID3D12Device> device{};
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = 2 * SAMPLES * STRIDE;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(left->GetDevice(IID_PPV_ARGS(&device))) || !slot.commands.setup(L"Mopic left-only picture probe") ||
            FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot.readback))))
        {
            spdlog::error("[LeftOnlyPicture] No readback buffer; a movie may show in the left eye only");
            m_failed = true;
            return false;
        }
    }
    if (!slot.commands.ready()) {
        return m_decision.left_only();
    }

    auto* const list = slot.commands.cmd_list.Get();
    const std::array to_copy{transition(left, left_state, D3D12_RESOURCE_STATE_COPY_SOURCE), transition(right, right_state, D3D12_RESOURCE_STATE_COPY_SOURCE)};
    const std::array back{transition(left, D3D12_RESOURCE_STATE_COPY_SOURCE, left_state), transition(right, D3D12_RESOURCE_STATE_COPY_SOURCE, right_state)};
    list->ResourceBarrier(static_cast<UINT>(to_copy.size()), to_copy.data());
    for (uint32_t i = 0; i < 2 * SAMPLES; ++i) {
        const bool is_right = i >= SAMPLES;
        const auto x = sample_position(i % GRID, width);
        const auto y = sample_position(i % SAMPLES / GRID, height);
        const D3D12_BOX box{x, y, 0, x + 1, y + 1, 1};

        D3D12_TEXTURE_COPY_LOCATION from{};
        from.pResource = is_right ? right : left;
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION to{};
        to.pResource = slot.readback.Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint.Offset = i * STRIDE;
        to.PlacedFootprint.Footprint = {is_right ? right_format : left_format, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT};
        list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
    }
    list->ResourceBarrier(static_cast<UINT>(back.size()), back.data());

    slot.commands.has_commands = true;
    slot.commands.execute();
    if (!slot.commands.waiting_for_fence) {
        return m_decision.left_only();
    }
    slot.left = left;
    slot.right = right;
    slot.left_format = left_format;
    slot.right_format = right_format;
    slot.pending = true;
    m_next = (m_next + 1) % m_slots.size();
    return m_decision.left_only();
}

void MopicLeftOnlyProbe::reset() {
    for (auto& slot : m_slots) {
        slot.commands.reset();
        slot.readback.Reset();
        slot.left.Reset();
        slot.right.Reset();
        slot.pending = false;
    }
    m_decision = {};
    m_failed = false;
}

} // namespace d3d12
