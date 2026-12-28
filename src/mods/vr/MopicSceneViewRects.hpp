#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>

// Mopic: the view rectangles of an engine whose FSceneViewInitOptions has extra fields in front of the view family.
// sdk::FSceneViewInitOptionsUE4 reads them at fixed offsets, while the family's offset is searched for, so on such an
// engine the rectangles came out as whatever lies there and the Native Stereo Fix refused every eye pair. The rectangle
// UEVR itself returned from AdjustViewRect right before the constructor says where they are.
//
// Such an engine may also keep more than the stock two and give only one of them AdjustViewRect's answer: the others hold
// the size the game's resolution option asks for, the same for both eyes, so both eyes draw over each other in one
// picture. A stock engine gives every one of them the answer; match() does that here. Pure functions, so
// tests/SceneViewRectsTests.cpp covers them; MopicMovedViewOptions.cpp uses them.

namespace uevr::scene_view_rects {

using Rect = std::array<int32_t, 4>; // min x, min y, max x, max y

// Stock UE4: ViewRect +0x90, ConstrainedViewRect +0xA0, ViewFamily +0xB0.
inline constexpr uint32_t STOCK_UE4_FAMILY_OFFSET = 0xB0;
inline constexpr uint32_t MAX_FAMILY_OFFSET = 0x200;

inline constexpr bool is_sane(const Rect& rect) {
    const auto width = static_cast<int64_t>(rect[2]) - rect[0];
    const auto height = static_cast<int64_t>(rect[3]) - rect[1];
    return width > 0 && height > 0 && width <= 32768 && height <= 32768;
}

inline Rect read(std::span<const uint8_t> options, uint32_t offset) {
    Rect rect{};
    if (offset + sizeof(rect) <= options.size()) {
        std::memcpy(rect.data(), options.data() + offset, sizeof(rect));
    }
    return rect;
}

// A rectangle a view can have: tighter than is_sane, because match() writes over it.
inline constexpr bool is_view(const Rect& rect) {
    return is_sane(rect) && rect[0] >= 0 && rect[1] >= 0 && rect[2] - rect[0] >= 64 && rect[3] - rect[1] >= 64;
}

struct Layout {
    uint32_t first{};    // offset of the first rectangle
    uint32_t count{};    // rectangles one behind the other
    uint32_t supplied{}; // which of them AdjustViewRect's answer is in
};

// The rectangles around the one AdjustViewRect returned (`supplied`), or nothing when it is not there or stands alone.
// `options` ends at the view family, which follows them all.
inline std::optional<Layout> find(std::span<const uint8_t> options, const Rect& supplied) {
    constexpr uint32_t STEP = sizeof(Rect);
    if (options.size() <= STOCK_UE4_FAMILY_OFFSET || options.size() > MAX_FAMILY_OFFSET || !is_view(supplied)) {
        return std::nullopt; // the stock layout keeps the stock offsets
    }

    for (uint32_t offset = 0; offset + STEP <= options.size(); offset += sizeof(int32_t)) {
        if (read(options, offset) != supplied) {
            continue;
        }

        Layout layout{.first = offset, .count = 1};
        while (layout.first >= STEP && is_view(read(options, layout.first - STEP))) {
            layout.first -= STEP;
            ++layout.count;
            ++layout.supplied;
        }
        while (is_view(read(options, layout.first + layout.count * STEP))) {
            ++layout.count;
        }
        if (layout.count >= 2) {
            return layout;
        }
    }

    return std::nullopt;
}

// Whether these options hold views at `layout`, with AdjustViewRect's answer in its place. False for a view it was not
// asked about, which keeps its own rectangles.
inline bool holds(std::span<const uint8_t> options, const Layout& layout, const Rect& supplied) {
    if (!is_view(supplied) || read(options, layout.first + layout.supplied * (uint32_t)sizeof(Rect)) != supplied) {
        return false;
    }
    for (uint32_t i = 0; i < layout.count; ++i) {
        if (!is_view(read(options, layout.first + i * (uint32_t)sizeof(Rect)))) {
            return false;
        }
    }
    return true;
}

// Gives every rectangle AdjustViewRect's answer. Only after holds(). Returns how many were something else.
inline uint32_t match(std::span<uint8_t> options, const Layout& layout, const Rect& supplied) {
    uint32_t changed = 0;
    for (uint32_t i = 0; i < layout.count; ++i) {
        const auto offset = layout.first + i * (uint32_t)sizeof(Rect);
        if (read(options, offset) != supplied) {
            std::memcpy(options.data() + offset, supplied.data(), sizeof(Rect));
            ++changed;
        }
    }
    return changed;
}

} // namespace uevr::scene_view_rects
