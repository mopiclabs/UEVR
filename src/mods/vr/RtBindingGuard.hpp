#pragma once

// The rules of the ray tracing binding guard (its hooks are in RtSceneShare.hpp).
//
// A UE 4.26/4.27 renderer builds one ray tracing scene per view, but gathers the hit group bindings once, for the first
// view of the family, and applies that list to every view's scene. The views gather their instances separately, so the
// second scene can hold fewer. The list's last bindings then name instances the scene does not have, and
// SetRayTracingHitGroups looks their shader records up past the end of the scene's per-instance table and writes to
// whatever address comes out. A game renders one view per family and never gets there; stereo puts both eyes in one
// family (plain native stereo on every frame, the Native Stereo Fix for the one frame it holds after a change of the
// render target). The guard leaves out the bindings that go past the end; the others are bound as before.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uevr::rt_guard {
// FRayTracingLocalShaderBindings (UE 4.26/4.27)
struct Binding {
    uint32_t instance{};
    uint32_t segment{};
    uint32_t shader_slot{};
    int32_t shader_index{};
    uint32_t user_data{};
    uint16_t num_uniform_buffers{};
    uint16_t loose_parameter_size{};
    uintptr_t uniform_buffers{};
    uintptr_t loose_parameters{};
};
static_assert(sizeof(Binding) == 0x28);

constexpr uint32_t kMaxBindings = 1u << 20;   // more than this is not a binding list

inline uint32_t max_instance(std::span<const Binding> list) {
    uint32_t out{0};
    for (const auto& b : list) {
        out = (std::max)(out, b.instance);
    }
    return out;
}

inline bool goes_past_end(std::span<const Binding> list, uint32_t instances) {
    return !list.empty() && max_instance(list) >= instances;
}

// For a list known to belong to another scene (goes_past_end). Its segment numbers are not this scene's either: near
// the end of the scene they can go past the last segment although the instance exists. Every instance has at least one
// segment, so 'instances - instance' segments are certain to exist from this instance on.
inline bool fits(const Binding& b, uint32_t instances) {
    return b.instance < instances && b.segment < instances - b.instance;
}

inline std::vector<Binding> bindings_that_fit(std::span<const Binding> list, uint32_t instances) {
    std::vector<Binding> out{};
    out.reserve(list.size());
    std::copy_if(list.begin(), list.end(), std::back_inserter(out), [&](const Binding& b) { return fits(b, instances); });
    return out;
}

// The guard only acts once ordinary lists have shown that the two values it compares are what they are taken for: were
// the instance count or the binding layout something else in some game, (nearly) every list would seem to go past the
// end, and leaving bindings out would take the game's ray tracing away. In plain native stereo up to half of the lists
// (the second view's) can really go past the end.
class Trust {
public:
    static constexpr uint32_t kOrdinaryLists = 64;

    // Notes one list; whether the guard may act (from this list on, for good).
    bool note(bool past_end) {
        if (!m_trusted) {
            ++(past_end ? m_past_end : m_ordinary);
            m_trusted = m_ordinary >= kOrdinaryLists && m_ordinary >= m_past_end;
        }
        return m_trusted;
    }

    bool trusted() const {
        return m_trusted;
    }

private:
    uint64_t m_ordinary{0};
    uint64_t m_past_end{0};
    bool m_trusted{false};
};

// What to do with one list.
struct Verdict {
    bool known{};           // the scene's instance count is known; nothing below is set otherwise
    bool past_end{};
    bool act{};             // bind 'kept' instead of the list
    bool became_active{};   // this list completed the trust check
    uint32_t instances{};
    std::vector<Binding> kept{};

    // Calls original(std::span<const Binding>) with what is to be bound: the list itself, the bindings that fit, or not at
    // all when none does.
    template <typename Original>
    void bind(std::span<const Binding> list, Original&& original) const {
        if (!act) {
            original(list);
        } else if (!kept.empty()) {
            original(std::span<const Binding>{kept});
        }
    }
};

// The scenes' instance counts and the verdict on each list. The caller locks.
class Scenes {
public:
    // A scene was created. nullopt: its instance count could not be read, so its lists are left alone. That is not the
    // same as 0, a scene without instances, whose every binding is past the end.
    void note(uintptr_t scene, std::optional<uint32_t> instances) {
        if (!instances) {
            m_instances.erase(scene);   // the address may be an earlier scene's
            return;
        }
        if (m_instances.size() >= 4096) {
            m_instances.clear();   // scenes come from a pool of a few addresses; this only bounds the map
        }
        m_instances[scene] = *instances;
    }

    // highest: max_instance(list), which the caller works out before it locks. The list is not empty.
    Verdict check(uintptr_t scene, std::span<const Binding> list, uint32_t highest) {
        Verdict out{};
        const auto it = m_instances.find(scene);
        if (it == m_instances.end()) {
            return out;
        }
        out.known = true;
        out.instances = it->second;
        out.past_end = highest >= out.instances;
        const bool was_trusted = m_trust.trusted();
        const bool trusted = m_trust.note(out.past_end);
        out.became_active = trusted && !was_trusted;
        if (out.past_end && trusted) {
            out.act = true;
            out.kept = bindings_that_fit(list, out.instances);
        }
        return out;
    }

private:
    std::unordered_map<uintptr_t, uint32_t> m_instances{};  // by scene; an address used again is overwritten at its creation
    Trust m_trust{};
};
}  // namespace uevr::rt_guard
