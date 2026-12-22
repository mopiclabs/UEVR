#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "CVarExistingPriority.hpp"

// Holding one of the game's console variables (polaris.UICharacterPriority, VR_GameHUDCharacterCutouts "Hide in VR").
// Free of the engine, so tools/tekken-hole/per-eye-repro can run it against a variable with UE's own rule.
namespace uevr::hud_cutout_cvar {
struct Result {
    int32_t value{};         // read back after the last write
    uint32_t flags{};        // the variable's flags after a refused first write; 0 when they could not be read
    uint32_t priority{};     // the priority of the second write; 0 when there was none
};

// UE ignores a Set below the priority the value was last set with, and takes one at the same priority. The first write is
// at the default (SetByCode); a refused one is repeated once at the priority the variable has. That priority is read from
// the variable, never named here: what SetByConsole is numbered as differs between engine versions. read_flags gives
// nothing unless the variable's own GetFlags has the known code (CVarExistingPriority.hpp); then there is no second write.
template <typename Variable, typename ReadFlags>
Result set(Variable& variable, int32_t value, ReadFlags&& read_flags) {
    namespace priority = cvar_existing_priority;
    const auto text = std::to_wstring(value);
    Result result{};

    variable.Set(text.c_str());
    result.value = variable.GetInt();

    if (result.value == value) {
        return result;
    }

    const std::optional<uint32_t> flags = read_flags();

    if (!flags) {
        return result;
    }

    result.flags = *flags;
    const auto current = *flags & priority::priority_mask;

    // at or below SetByCode the priority is not what refused it; above 0x0f is no engine's numbering
    if (current <= priority::normal_priority || current > 0x0f000000) {
        return result;
    }

    result.priority = current;
    variable.Set(text.c_str(), current);
    result.value = variable.GetInt();
    return result;
}
} // namespace uevr::hud_cutout_cvar
