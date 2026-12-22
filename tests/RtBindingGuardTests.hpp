#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "mods/vr/RtBindingGuard.hpp"

// Mopic: hit group bindings gathered for one eye's ray tracing scene and applied to the other eye's smaller one.
namespace rt_binding_guard_tests {

template <typename Expect>
void run(const Expect& expect) {
    namespace g = uevr::rt_guard;

    // One binding per (instance, segment) and shader slot, the way the engine lists them.
    const auto list_for = [](uint32_t instances, uint32_t segments) {
        std::vector<g::Binding> out{};
        for (uint32_t i = 0; i < instances; ++i) {
            for (uint32_t s = 0; s < segments; ++s) {
                for (uint32_t slot = 0; slot < 2; ++slot) {
                    g::Binding b{};
                    b.instance = i;
                    b.segment = s;
                    b.shader_slot = slot;
                    out.push_back(b);
                }
            }
        }
        return out;
    };

    {
        const auto list = list_for(100, 3);
        expect(!g::goes_past_end(list, 100), "a scene's own bindings do not go past its end");
        expect(!g::goes_past_end(list, 120), "bindings of a smaller scene do not go past a larger scene's end");
        expect(g::goes_past_end(list, 99), "the instance right after the last one is past the end");
        expect(!g::goes_past_end({}, 0), "an empty list has nothing past the end");
        expect(g::goes_past_end(list, 0), "every binding is past the end of a scene without instances");
    }

    {
        // The scene has 90 instances with at least one segment each: 90 segments are certain.
        const auto list = list_for(100, 3);
        const auto kept = g::bindings_that_fit(list, 90);
        bool in_range = true;
        for (const auto& b : kept) {
            in_range = in_range && b.instance + b.segment < 90;
        }
        expect(in_range, "no kept binding can reach past the scene's last segment");
        // 88 instances keep all 3 segments, instance 88 keeps 2, instance 89 keeps 1; two slots each
        expect(kept.size() == (88 * 3 + 2 + 1) * 2, "only the bindings that can reach past the end are left out");
        expect(kept.front().instance == 0 && kept.back().instance == 89 && kept.back().shader_slot == 1,
            "the kept bindings stay in order");
        expect(g::bindings_that_fit(list, 0).empty(), "nothing is kept for a scene without instances");
    }

    {
        g::Binding b{};
        b.instance = 5;
        b.segment = 0xffffffff;
        expect(!g::fits(b, 10), "a segment number that would overflow does not fit");
        b.instance = 0xffffffff;
        b.segment = 0;
        expect(!g::fits(b, 10), "an instance number far past the end does not fit");
    }

    {
        g::Trust trust{};
        for (uint32_t i = 0; i + 1 < g::Trust::kOrdinaryLists; ++i) {
            trust.note(false);
        }
        expect(!trust.trusted(), "the guard does not act before enough ordinary lists");
        expect(!trust.note(true), "a list past the end does not count as an ordinary one");
        expect(trust.note(false), "the guard acts after enough ordinary lists");
        expect(trust.note(true) && trust.trusted(), "the guard keeps acting on lists past the end");
    }

    {
        g::Trust trust{};
        for (uint32_t i = 0; i < 10000; ++i) {
            trust.note(i % 10 != 0);
        }
        expect(!trust.trusted(), "the guard never acts where nearly every list seems to go past the end");
    }

    {
        // Plain native stereo with a smaller second scene: every other list goes past the end.
        g::Trust trust{};
        for (uint32_t i = 0; i < 2 * g::Trust::kOrdinaryLists; ++i) {
            trust.note(i % 2 != 0);
        }
        expect(trust.trusted(), "the guard acts where every second list goes past the end");
    }

    // The path the hooks take: a scene is created, then the game binds a list into it. 'bound' is what reaches the game's
    // own function, nullopt when it is not called.
    struct Guard {
        g::Scenes scenes{};
        std::optional<std::vector<g::Binding>> bound{};

        g::Verdict set_hit_groups(uintptr_t scene, const std::vector<g::Binding>& list) {
            bound.reset();
            auto verdict = scenes.check(scene, list, g::max_instance(list));
            verdict.bind(list, [&](std::span<const g::Binding> b) { bound.emplace(b.begin(), b.end()); });
            return verdict;
        }
    };
    constexpr uintptr_t kFirst = 0x1000, kSecond = 0x2000;
    const auto active_guard = [&] {
        Guard guard{};
        guard.scenes.note(kFirst, 100);
        for (uint32_t i = 0; i < g::Trust::kOrdinaryLists; ++i) {
            guard.set_hit_groups(kFirst, list_for(100, 3));
        }
        return guard;
    };
    const auto list = list_for(100, 3);

    {
        auto guard = active_guard();
        guard.scenes.note(kSecond, 90);
        const auto verdict = guard.set_hit_groups(kSecond, list);
        expect(verdict.act && guard.bound && guard.bound->size() == (88 * 3 + 2 + 1) * 2, "a smaller scene gets the bindings that fit");
        guard.set_hit_groups(kFirst, list);
        expect(guard.bound && guard.bound->size() == list.size(), "the first scene still gets its whole list");
    }

    {
        auto guard = active_guard();
        guard.scenes.note(kSecond, 0);
        const auto verdict = guard.set_hit_groups(kSecond, list);
        expect(verdict.known && verdict.past_end && verdict.act, "a scene without instances is a known scene");
        expect(!guard.bound, "nothing is bound into a scene without instances");
    }

    {
        // The address was a scene of 100 instances before.
        auto guard = active_guard();
        guard.scenes.note(kFirst, 0);
        guard.set_hit_groups(kFirst, list);
        expect(!guard.bound, "an address used again for a scene without instances does not keep the old count");
        guard.scenes.note(kFirst, 90);
        guard.scenes.note(kFirst, std::nullopt);
        const auto verdict = guard.set_hit_groups(kFirst, list);
        expect(!verdict.known && guard.bound && guard.bound->size() == list.size(),
            "the list of a scene whose instance count could not be read is left alone");
    }

    {
        Guard guard{};
        guard.scenes.note(kSecond, 0);
        const auto verdict = guard.set_hit_groups(kSecond, list);
        expect(verdict.past_end && !verdict.act && guard.bound && guard.bound->size() == list.size(),
            "a list is left alone before the trust check is done");
    }
}

}  // namespace rt_binding_guard_tests
