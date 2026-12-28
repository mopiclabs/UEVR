#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

// Mopic: the engine's own output size (GSystemResolution: ResX, ResY, WindowMode) on an engine that sizes its picture
// from it. Such an engine draws a window-sized picture into UEVR's double-wide target, whatever size UEVR asked for, so
// the right part of the target stays black and the eyes don't line up with the picture. While VR runs, the value is
// held at the double-wide size; the window itself is not resized.
//
// The variable has no name to look up. It is found by its value (the size the engine gives its views, or the window's,
// and a window mode) in the executable's writable data, and by code that uses all three fields close together. Only
// engines with moved view options (MopicMovedViewOptions.hpp) are looked at: every other game never gets here.

namespace uevr::system_resolution {

inline constexpr size_t VALUE_SIZE = 3 * sizeof(int32_t);
inline constexpr int32_t WINDOW_MODES = 3; // fullscreen, windowed fullscreen, windowed
inline constexpr size_t CLUSTER_BYTES = 0x180;

struct References {
    uintptr_t address{};
    uint32_t fields[3]{}; // references to ResX, ResY, WindowMode
    uint32_t clusters{};  // places where all three are referenced within CLUSTER_BYTES
    uintptr_t last[3]{};  // scan state
};

// Every {width, height, window mode} in `data`, which starts at `base` (4-byte aligned).
inline void find_values(std::span<const uint8_t> data, uintptr_t base, int32_t width, int32_t height, std::vector<References>& out) {
    if (width <= 0 || height <= 0) {
        return;
    }

    for (size_t at = 0; at + VALUE_SIZE <= data.size(); at += sizeof(int32_t)) {
        int32_t value[3];
        std::memcpy(value, data.data() + at, sizeof(value));
        if (value[0] == width && value[1] == height && value[2] >= 0 && value[2] < WINDOW_MODES) {
            out.push_back({.address = base + at});
        }
    }
}

// Counts the RIP-relative references to each candidate. `candidates` is sorted by address. An instruction with an
// immediate behind the displacement is missed, which costs a count, never adds a wrong one of its own.
inline void count_references(std::span<const uint8_t> code, uintptr_t base, std::span<References> candidates) {
    if (candidates.empty() || code.size() < 5) {
        return;
    }

    const auto lowest = candidates.front().address;
    const auto span = candidates.back().address + VALUE_SIZE - lowest;

    for (size_t at = 1; at + sizeof(int32_t) <= code.size(); ++at) {
        if ((code[at - 1] & 0xC7) != 0x05) { // ModRM: [rip + disp32]
            continue;
        }

        int32_t displacement;
        std::memcpy(&displacement, code.data() + at, sizeof(displacement));
        const auto from = base + at;
        const auto target = from + sizeof(displacement) + static_cast<intptr_t>(displacement);
        if (target - lowest >= span) {
            continue;
        }

        const auto next = std::upper_bound(candidates.begin(), candidates.end(), target,
            [](uintptr_t value, const References& candidate) { return value < candidate.address; });
        if (next == candidates.begin()) {
            continue;
        }

        auto& candidate = *(next - 1);
        const auto offset = target - candidate.address;
        if (offset >= VALUE_SIZE || offset % sizeof(int32_t) != 0) {
            continue;
        }

        const auto field = offset / sizeof(int32_t);
        ++candidate.fields[field];
        candidate.last[field] = from;

        if (std::ranges::all_of(candidate.last, [&](uintptr_t last) { return last != 0 && from - last <= CLUSTER_BYTES; })) {
            ++candidate.clusters;
            std::ranges::fill(candidate.last, 0);
        }
    }
}

// The candidate the engine uses as one value in the most places, nothing when two are level. When none is used that way
// (the code may reach the fields through a pointer), the only one that code refers to at all.
inline std::optional<size_t> pick(std::span<const References> candidates) {
    std::optional<size_t> best{};
    bool level = false;
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (candidates[i].clusters == 0) {
            continue;
        }
        if (!best || candidates[i].clusters > candidates[*best].clusters) {
            best = i;
            level = false;
        } else if (candidates[i].clusters == candidates[*best].clusters) {
            level = true;
        }
    }
    if (best) {
        return level ? std::nullopt : best;
    }

    for (size_t i = 0; i < candidates.size(); ++i) {
        if (candidates[i].fields[0] == 0) {
            continue;
        }
        if (best) {
            return std::nullopt;
        }
        best = i;
    }
    return best;
}

// The sizes the value may have (called for every view; cheap): the size the engine gave a view's own rectangles where
// that is not the eye's, else 0, and the viewport's.
void note_sizes(uint32_t view_width, uint32_t view_height, uint32_t viewport_width, uint32_t viewport_height);

// Game thread, before the engine's tick. `active`: VR is running and the setting is on; false puts the engine's own
// value back.
void on_engine_tick(bool active, uint32_t width, uint32_t height);

} // namespace uevr::system_resolution
