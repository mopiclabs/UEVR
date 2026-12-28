#include <array>
#include <chrono>
#include <optional>
#include <string>

#include <spdlog/spdlog.h>
#include <sdk/CVar.hpp>
#include <sdk/ConsoleManager.hpp>

#include "MopicUiLayout.hpp"

namespace uevr::ui_layout {
namespace {

using Size = std::array<int32_t, 2>;

struct Variables {
    sdk::IConsoleVariable* width{};
    sdk::IConsoleVariable* height{};
};

std::optional<Variables> find_variables() {
    const auto console = sdk::FConsoleManager::get();
    if (console == nullptr) {
        return std::nullopt;
    }
    const Variables found{reinterpret_cast<sdk::IConsoleVariable*>(console->find(L"r.InGameUI.FixedWidth")),
        reinterpret_cast<sdk::IConsoleVariable*>(console->find(L"r.InGameUI.FixedHeight"))};
    return found.width != nullptr && found.height != nullptr ? std::optional{found} : std::nullopt;
}

std::optional<Size> read(const Variables& variables) {
    const auto width = variables.width->TryGetFloat();
    const auto height = variables.height->TryGetFloat();
    return width && height ? std::optional{Size{static_cast<int32_t>(*width), static_cast<int32_t>(*height)}} : std::nullopt;
}

void write(const Variables& variables, const Size& size) {
    variables.width->Set(std::to_wstring(size[0]).c_str());
    variables.height->Set(std::to_wstring(size[1]).c_str());
    const auto now = read(variables);
    SPDLOG_INFO("[UiLayout] r.InGameUI.FixedWidth/Height -> {}x{}, reads {}x{}", size[0], size[1], now ? (*now)[0] : -1, now ? (*now)[1] : -1);
}

} // namespace

void on_engine_tick(bool active, uint32_t width, uint32_t height) {
    static std::optional<Variables> variables{};
    static std::optional<Size> held{};
    static bool looked = false;
    static bool given_up = false;
    static std::chrono::steady_clock::time_point next{};

    if (given_up || (!active && !held)) {
        return;
    }
    if (!active) {
        write(*variables, {0, 0});
        held.reset();
        return;
    }

    const auto now = std::chrono::steady_clock::now();
    if (now < next || width == 0 || height == 0) {
        return;
    }
    next = now + std::chrono::seconds{1};

    if (!looked) {
        looked = true;
        variables = find_variables();
        if (!variables) {
            SPDLOG_INFO("[UiLayout] This engine has no r.InGameUI.FixedWidth/Height");
            given_up = true;
            return;
        }
    }

    const auto current = read(*variables);
    if (!current) {
        SPDLOG_WARN("[UiLayout] r.InGameUI.FixedWidth/Height can't be read");
        given_up = true;
        return;
    }

    // Set by the user or the game: theirs.
    if (*current != Size{0, 0} && (!held || *current != *held)) {
        SPDLOG_INFO("[UiLayout] r.InGameUI.FixedWidth/Height is {}x{}, not ours: left alone", (*current)[0], (*current)[1]);
        held.reset();
        given_up = true;
        return;
    }

    const Size wanted{static_cast<int32_t>(width), static_cast<int32_t>(height)};
    if (*current == wanted) {
        return;
    }
    write(*variables, wanted);
    held = wanted;
    if (read(*variables) != wanted) {
        SPDLOG_WARN("[UiLayout] The engine refused it; the UI keeps the engine's layout");
        held.reset();
        given_up = true;
    }
}

} // namespace uevr::ui_layout
