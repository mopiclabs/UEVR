#include "mods/vr/MopicUiLayout.hpp"
#include "mods/vr/SlatePoseHandoffPolicy.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <utility>
#include <vector>

using namespace uevr::slate_pose_handoff;

static int g_failures = 0;

static void expect(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++g_failures;
    }
}

// One RenderTexture call as the Slate worker runs it. hook_ok = what hook_new_rhi_command returns (false: it rejected
// the command and enqueued directly).
static Action call(State& state, uint32_t frame, bool have_command, bool hook_ok = true) {
    const auto action = decide(state, frame, have_command);
    if (action == Action::HookCommand) {
        note_hook_result(state, frame, hook_ok);
    }
    return action;
}

static void test_hooked_then_same_frame() {
    State s{};
    expect(call(s, 10, true) == Action::HookCommand, "first call with a command hooks it");
    expect(call(s, 10, true) == Action::Skip, "second call of a carried frame is skipped");
    expect(call(s, 10, false) == Action::Skip, "carried frame stays skipped without a command");
}

static void test_no_command_both_calls() {
    State s{};
    expect(call(s, 10, false) == Action::EnqueueDirect, "no command: enqueue directly");
    expect(call(s, 10, false) == Action::EnqueueDirect, "no command again, same frame: enqueue again, as before");
}

static void test_no_command_then_command() {
    State s{};
    expect(call(s, 10, false) == Action::EnqueueDirect, "no command: enqueue directly");
    expect(call(s, 10, true) == Action::HookCommand, "a command on the second call is hooked");
    expect(call(s, 10, true) == Action::Skip, "third call after the hook is skipped");
}

static void test_command_then_no_command_next_frame() {
    State s{};
    expect(call(s, 10, true) == Action::HookCommand, "frame 10 hooked");
    expect(call(s, 11, false) == Action::EnqueueDirect, "frame 11 without a command: enqueue directly");
    expect(call(s, 11, false) == Action::EnqueueDirect, "frame 11 again without a command: enqueue again");
}

static void test_number_advancing() {
    State s{};
    for (uint32_t frame = 100; frame < 110; ++frame) {
        expect(call(s, frame, true) == Action::HookCommand, "each new frame is hooked");
        expect(call(s, frame, true) == Action::Skip, "each frame's repeat is skipped");
    }
}

static void test_rejected_command() {
    // hook_new_rhi_command rejected the candidate and enqueued directly: not a verified submission.
    State s{};
    expect(call(s, 10, true, false) == Action::HookCommand, "rejected candidate still goes through the hook call");
    expect(call(s, 10, true, false) == Action::HookCommand, "rejected frame is not skipped on the next call");
    expect(call(s, 10, false) == Action::EnqueueDirect, "rejected frame without a command: enqueue directly");
    expect(call(s, 10, true) == Action::HookCommand, "accepted on a later call");
    expect(call(s, 10, true) == Action::Skip, "then skipped");
}

static void test_rejected_after_verified() {
    // A rejection on a later frame does not keep the earlier verified number from mattering, and does not
    // make the later frame skippable.
    State s{};
    expect(call(s, 10, true) == Action::HookCommand, "frame 10 hooked");
    expect(call(s, 11, true, false) == Action::HookCommand, "frame 11 rejected");
    expect(call(s, 11, false) == Action::EnqueueDirect, "frame 11 repeat enqueues directly");
}

static void test_initial_state() {
    const uint32_t frames[] = {0u, 1u, UINT32_MAX};
    for (const uint32_t frame : frames) {
        State s{};
        expect(call(s, frame, false) == Action::EnqueueDirect, "fresh state never skips");
        expect(call(s, frame, true) == Action::HookCommand, "fresh state hooks");
        expect(call(s, frame, true) == Action::Skip, "then skips, at any frame number");
    }
}

namespace provider = uevr::ui_provider;

// The UI provider retry (uevr::ui_provider): a UI draw every 10 ms from `from` to `to`, both in ms. The times of the
// requests, and -1 for Found, -2 for GiveUp.
static std::vector<int> ui_draws(provider::State& state, int from, int to, bool wanted, bool found = false, bool pending = false) {
    std::vector<int> out{};
    for (int ms = from; ms < to; ms += 10) {
        switch (provider::on_ui_draw(state, wanted, found, pending, provider::Clock::time_point{std::chrono::milliseconds{ms}})) {
        case provider::Step::Request: out.push_back(ms); break;
        case provider::Step::Found: out.push_back(-1); break;
        case provider::Step::GiveUp: out.push_back(-2); break;
        default: break;
        }
    }
    return out;
}

static void test_ui_provider_retry() {
    using Times = std::vector<int>;

    provider::State never{};
    expect(ui_draws(never, 0, 120000, true) == Times{8000, 20000, 40000, -2}, "no provider: 8, 20 and 40 s, then give up");
    expect(ui_draws(never, 120000, 240000, true, true).empty(), "nothing after giving up");

    provider::State at_once{};
    expect(ui_draws(at_once, 0, 10, true, true).empty() && ui_draws(at_once, 10, 120000, true).empty(),
        "a UI that is found at once never asks, not even if its texture goes away later");

    provider::State by_itself{};
    expect(ui_draws(by_itself, 0, 7900, true).empty() && ui_draws(by_itself, 7900, 120000, true, true).empty(),
        "found within 8 s: no request and no line");

    provider::State second{};
    expect(ui_draws(second, 0, 20500, true) == Times{8000, 20000}, "two requests by 20.5 s");
    expect(ui_draws(second, 20500, 120000, true, true) == Times{-1}, "found after the second: said once, no third request");

    provider::State not_wanted{};
    expect(ui_draws(not_wanted, 0, 60000, false).empty(), "VR off, 2D, no scene yet: no request");
    expect(ui_draws(not_wanted, 60000, 69000, true) == Times{68000}, "the wait starts when it is wanted");
    expect(ui_draws(not_wanted, 69000, 80000, false).empty(), "wanted no more: no request");
    expect(ui_draws(not_wanted, 80000, 93000, true) == Times{92000}, "the second wait starts over; the first request still counts");

    // The engine does not take the request for 50 s while the UI is drawn, as in a start movie.
    provider::State pending{};
    expect(ui_draws(pending, 0, 8010, true) == Times{8000}, "the first request");
    expect(ui_draws(pending, 8010, 58000, true, false, true).empty() && pending.requests == 1 && !pending.done,
        "not taken yet: no second request, and no giving up");
    expect(ui_draws(pending, 58000, 120000, true) == Times{70000, 90000, -2}, "taken after 58 s: the other two come 12 and 20 s of drawing later");

    provider::State taken_late{};
    expect(ui_draws(taken_late, 0, 8010, true) == Times{8000} && ui_draws(taken_late, 8010, 30000, true, false, true).empty(), "one request, not taken");
    expect(ui_draws(taken_late, 30000, 120000, true, true, true) == Times{-1}, "found while a request is pending: said once, nothing after it");

    provider::State others{};
    expect(ui_draws(others, 0, 7900, true).empty() && ui_draws(others, 7900, 7910, true, false, true).empty(), "somebody else asks for a rebuild after 7.9 s");
    expect(ui_draws(others, 7910, 16000, true) == Times{15910}, "the wait starts anew after it");

    // Loads: no UI draw for seconds at a time.
    provider::State loading{};
    int ms = 0;
    for (; ms < 21000; ms += 3000) {
        expect(ui_draws(loading, ms, ms + 1000, true).empty(), "1 s drawn, 2 s not: 7 s drawn after 21 s, no request yet");
    }
    expect(ui_draws(loading, ms, ms + 1000, true) == Times{ms + 370}, "a gap counts as 0.1 s");
}

static void test_ui_provider_engines() {
    using provider::engine_has_provider;
    using Version = std::pair<int, int>;
    expect(engine_has_provider(Version{4, 18}) && engine_has_provider(Version{4, 27}), "UE4");
    expect(engine_has_provider(Version{5, 0}) && engine_has_provider(Version{5, 3}) && engine_has_provider(Version{5, 4}), "UE 5.0-5.4");
    expect(!engine_has_provider(Version{5, 5}) && !engine_has_provider(Version{5, 7}), "UE 5.5+ has no provider to wait for");
    expect(engine_has_provider(std::nullopt) && engine_has_provider(Version{0, 0}) && engine_has_provider(Version{1, 0}),
        "no version, or the game's own: counts");
}

int main() {
    test_ui_provider_retry();
    test_ui_provider_engines();
    test_hooked_then_same_frame();
    test_no_command_both_calls();
    test_no_command_then_command();
    test_command_then_no_command_next_frame();
    test_number_advancing();
    test_rejected_command();
    test_rejected_after_verified();
    test_initial_state();

    if (g_failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", g_failures);
        return 1;
    }

    std::printf("slate-pose-handoff-policy-tests: all passed\n");
    return 0;
}
