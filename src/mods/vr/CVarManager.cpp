#define NOMINMAX

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <span>
#include <nlohmann/json.hpp>

#include <utility/Config.hpp>
#include <utility/Module.hpp>
#include <utility/String.hpp>

#include <sdk/CVar.hpp>
#include <sdk/MafiaDiscovery.hpp>
#include <sdk/threading/GameThreadWorker.hpp>
#include <sdk/ConsoleManager.hpp>
#include <sdk/UGameplayStatics.hpp>
#include <sdk/Utility.hpp>

#include "Framework.hpp"
#include "../VR.hpp"

#include "CVarManager.hpp"
#include "HudCutoutCVar.hpp"
#include "HudCutoutPerEye.hpp"
#include "HudCutoutSlateScan.hpp"
#include "SatisfactoryRuntime.hpp"
#include "mods/VR.hpp"
#include "utility/ImGui.hpp"
#include "utility/Logging.hpp"

#include <tracy/Tracy.hpp>

constexpr std::string_view cvars_standard_txt_name = "cvars_standard.txt";
constexpr std::string_view cvars_data_txt_name = "cvars_data.txt";
constexpr std::string_view user_script_txt_name = "user_script.txt";

namespace {
uevr::cvar_existing_priority::Memory existing_priority_memory() {
    return {nullptr,
        [](void*, uintptr_t address, void* out, size_t size) {
            SIZE_T copied{};
            return address >= 0x10000 && size <= UINTPTR_MAX - address &&
                ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), out, size, &copied) &&
                copied == size;
        },
        [](void*, uintptr_t address, size_t size, bool executable) {
            const auto module = utility::get_module_within(address);
            const auto base = module ? reinterpret_cast<uintptr_t>(*module) : 0;
            const auto extent = module ? utility::get_module_size(*module).value_or(0) : 0;
            if (!base || address < base || address - base > extent ||
                size > extent - (address - base)) { return false; }
            MEMORY_BASIC_INFORMATION region{};
            return VirtualQuery(reinterpret_cast<const void*>(address), &region, sizeof(region)) &&
                region.State == MEM_COMMIT && !(region.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
                reinterpret_cast<uintptr_t>(region.AllocationBase) == base &&
                address - reinterpret_cast<uintptr_t>(region.BaseAddress) <= region.RegionSize &&
                size <= region.RegionSize - (address - reinterpret_cast<uintptr_t>(region.BaseAddress)) &&
                (!executable || (region.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ |
                    PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)));
        }};
}

bool existing_priority_binding(std::wstring_view name, uintptr_t object) {
    const auto manager = sdk::FConsoleManager::get();
    return manager && uevr::cvar_existing_priority::registry_matches(existing_priority_memory(),
        reinterpret_cast<uintptr_t>(manager), name, object);
}

bool invoke_stalker_flags(void* function, sdk::IConsoleVariable* variable, uint32_t& flags) {
    __try {
        flags = reinterpret_cast<uint32_t(__fastcall*)(sdk::IConsoleVariable*)>(function)(variable);
        return true;
    } __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}

std::optional<uint32_t> validated_stalker_flags(sdk::IConsoleVariable* variable) {
    if (!variable || !variable->is_validated_ue55_variable()) { return std::nullopt; }
    uintptr_t table{}, function{};
    MEMORY_BASIC_INFORMATION memory{};
    std::array<uint8_t, 4> code{};
    SIZE_T read{};
    const auto read_exact = [&](const void* source, void* destination, size_t size) {
        return ReadProcessMemory(GetCurrentProcess(), source, destination, size, &read) && read == size;
    };
    if (!read_exact(variable, &table, sizeof(table)) ||
        !read_exact(reinterpret_cast<void*>(table + 3 * sizeof(void*)), &function, sizeof(function)) ||
        utility::get_module_within(reinterpret_cast<void*>(function)).value_or(nullptr) != utility::get_executable() ||
        !VirtualQuery(reinterpret_cast<void*>(function), &memory, sizeof(memory)) || memory.State != MEM_COMMIT ||
        (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        !(memory.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) ||
        !read_exact(reinterpret_cast<void*>(function), code.data(), code.size()) ||
        !uevr::stalker2_native::flags_accessor(code)) { return std::nullopt; }
    uint32_t flags{};
    return invoke_stalker_flags(reinterpret_cast<void*>(function), variable, flags)
        ? std::optional{flags} : std::nullopt;
}

int64_t diagnostic_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}


template <typename T>
std::optional<double> read_raw_cvar_for_diagnostics(sdk::ConsoleVariableDataWrapper* wrapper) {
    __try {
        const auto data = wrapper != nullptr ? wrapper->get<T>() : nullptr;
        if (data == nullptr || IsBadReadPtr(data, sizeof(*data))) {
            return std::nullopt;
        }
        return static_cast<double>(data->get());
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        return std::nullopt;
    }
}

std::optional<double> read_interface_for_diagnostics(sdk::IConsoleVariable* variable, bool floating) {
    if (variable == nullptr) {
        return std::nullopt;
    }
    if (floating) {
        const auto value = variable->TryGetFloat();
        return value && std::isfinite(*value) ? std::optional<double>{*value} : std::nullopt;
    }
    return variable->TryGetInt();
}

bool is_ue_5_1_dx12_backend_for_cvars() {
    if (g_framework == nullptr || !g_framework->is_dx12()) {
        return false;
    }

    static const bool is_ue_5_1 = []() {
        const auto found_version = sdk::search_for_version(utility::get_executable());

        if (found_version) {
            const auto version = utility::narrow(*found_version);
            return version == "5.1" || version.starts_with("5.1.");
        }

        const auto disk_version = sdk::get_file_version_info();
        return disk_version.dwFileVersionMS == 0x00050001;
    }();

    return is_ue_5_1;
}

bool is_stalker2_current_game_for_cvars() {
    static const bool result = []() {
        const auto exe_path = utility::get_module_pathw(utility::get_executable());
        return exe_path && exe_path->find(L"Stalker2-Win64-Shipping") != std::wstring::npos;
    }();

    return result;
}

bool is_stalker2_ue55_current_game_for_cvars() {
    if (!is_stalker2_current_game_for_cvars()) {
        return false;
    }

    static const bool result = []() {
        if (const auto found_version = sdk::search_for_version(utility::get_executable())) {
            const auto version = utility::narrow(*found_version);
            return version == "5.5" || version.starts_with("5.5.");
        }

        return sdk::get_file_version_info().dwFileVersionMS == 0x00050005;
    }();

    return result;
}

bool is_aphelion_current_game_for_cvars() {
    static const bool result = []() {
        const auto exe_path = utility::get_module_pathw(utility::get_executable());
        return exe_path &&
            (exe_path->find(L"PIO-WinGDK-Shipping") != std::wstring::npos ||
             exe_path->find(L"PIO-Win64-Shipping") != std::wstring::npos ||
             exe_path->find(L"Aphelion") != std::wstring::npos);
    }();

    return result;
}

bool is_windrose_ue56_dx12_current_game_for_cvars() {
    if (g_framework == nullptr || !g_framework->is_dx12()) {
        return false;
    }

    static const bool result = []() {
        const auto exe_path = utility::get_module_pathw(utility::get_executable());

        if (!exe_path || exe_path->find(L"Windrose-Win64-Shipping") == std::wstring::npos) {
            return false;
        }

        if (const auto found_version = sdk::search_for_version(utility::get_executable())) {
            const auto version = utility::narrow(*found_version);
            return version == "5.6" || version.starts_with("5.6.");
        }

        const auto disk_version = sdk::get_file_version_info();
        return disk_version.dwFileVersionMS == 0x00050006;
    }();

    return result;
}

bool propagate_alpha_allows_tonemapper_value() {
    static const bool result = []() {
        int major{};
        int minor{};

        if (const auto found_version = sdk::search_for_version(utility::get_executable())) {
            if (swscanf_s(found_version->c_str(), L"%d.%d", &major, &minor) == 2) {
                return major < 5 || (major == 5 && minor <= 4);
            }
        }

        const auto disk_version = sdk::get_file_version_info();
        major = (int)((disk_version.dwFileVersionMS >> 16) & 0xffff);
        minor = (int)(disk_version.dwFileVersionMS & 0xffff);

        return major < 5 || (major == 5 && minor <= 4);
    }();

    return result;
}

bool force_ue51_fsr3_runtime_cvars_once(int attempt) {
    if (!is_ue_5_1_dx12_backend_for_cvars() || !is_stalker2_current_game_for_cvars()) {
        return true;
    }

    const auto console_manager = sdk::FConsoleManager::get();

    if (console_manager == nullptr) {
        return false;
    }

    const auto has_fsr3_plugin_cvars =
        console_manager->find(L"r.FidelityFX.FSR3.Enabled") != nullptr ||
        console_manager->find(L"r.FidelityFX.FI.OverrideSwapChainDX12") != nullptr;

    if (!has_fsr3_plugin_cvars) {
        return false;
    }

    struct ForcedCVar {
        const wchar_t* name;
        const wchar_t* value;
    };

    // Stalker2's current UE 5.1 build can crash on level load when D3D12
    // closes a copy command list containing occlusion query work.
    static constexpr std::array forced_cvars{
        ForcedCVar{L"r.AllowOcclusionQueries", L"0"},
    };

    int found{};
    int set_ok{};
    int set_failed{};
    int missing{};

    for (const auto& forced : forced_cvars) {
        auto object = console_manager->find(forced.name);

        if (object == nullptr) {
            ++missing;
            SPDLOG_INFO("[UE5.1][DX12] cvar missing: {}", utility::narrow(forced.name));
            continue;
        }

        ++found;
        auto variable = (sdk::IConsoleVariable*)object;

        int before{};
        int after{};
        bool ok{};

        try {
            before = variable->GetInt();
            ok = variable->Set(forced.value);
            after = variable->GetInt();
        } catch (...) {
            ok = false;
        }

        if (ok) {
            ++set_ok;
        } else {
            ++set_failed;
        }

        SPDLOG_INFO(
            "[UE5.1][DX12] forced {}: before={} requested={} after={} ok={}",
            utility::narrow(forced.name),
            before,
            utility::narrow(forced.value),
            after,
            ok);
    }

    SPDLOG_INFO(
        "[UE5.1][DX12] runtime cvar pass complete attempt={} found={} missing={} set_ok={} set_failed={}",
        attempt,
        found,
        missing,
        set_ok,
        set_failed);

    return true;
}

bool force_stalker2_ue55_deepdvc_runtime_cvars_once(int attempt) {
    if (g_framework == nullptr || !g_framework->is_dx12() ||
        !is_stalker2_ue55_current_game_for_cvars()) {
        return true;
    }

    struct ForcedCVar {
        const wchar_t* name;
        bool required;
    };

    // DeepDVC is independent from DLSS/DLSSG. The current Stalker 2 UE5.5
    // transition failure ends inside nvngx_deepdvc, so disable only its load
    // gate and runtime feature through the validated console interface.
    static constexpr std::array forced_cvars{
        ForcedCVar{L"r.Streamline.Load.DeepDVC", false},
        ForcedCVar{L"r.Streamline.DeepDVC.Enable", true},
    };

    bool required_found{};
    bool required_disabled{};
    bool retry{};

    for (const auto& forced : forced_cvars) {
        auto* variable = sdk::find_validated_console_variable(forced.name);

        if (variable == nullptr) {
            retry |= forced.required;

            if ((attempt == 1 || attempt % 120 == 0) && forced.required) {
                SPDLOG_INFO(
                    "[Stalker2][UE5.5][DeepDVC] waiting for validated {}",
                    utility::narrow(forced.name));
            }

            continue;
        }

        required_found |= forced.required;

        int before{};
        int after{};
        bool set_ok{};

        try {
            before = variable->GetInt();
            set_ok = before == 0 || variable->Set(L"0");
            after = variable->GetInt();
        } catch (...) {
            set_ok = false;
        }

        const auto disabled = set_ok && after == 0;
        required_disabled |= forced.required && disabled;
        retry |= !disabled;

        if (!disabled || before != 0 || attempt == 1) {
            SPDLOG_INFO(
                "[Stalker2][UE5.5][DeepDVC] {} before={} after={} ok={}",
                utility::narrow(forced.name),
                before,
                after,
                disabled);
        }
    }

    if (retry || !required_found || !required_disabled) {
        return false;
    }

    SPDLOG_INFO(
        "[Stalker2][UE5.5][DeepDVC] runtime feature disabled after {} attempt(s)",
        attempt);
    return true;
}

bool force_aphelion_framegen_runtime_cvars_once(int attempt) {
    if (g_framework == nullptr || !g_framework->is_dx12() || !is_aphelion_current_game_for_cvars()) {
        return true;
    }

    const auto console_manager = sdk::FConsoleManager::get();

    if (console_manager == nullptr) {
        return false;
    }

    struct ForcedCVar {
        const wchar_t* name;
        const wchar_t* value;
    };

    // Aphelion ships both Streamline/DLSSG and FSR3 frame-interpolation paths.
    // In VR these custom-present/frame-generation layers can fight UEVR's OpenXR
    // submission and produce gameplay-only stalls or one-frame camera-cut ghosting.
    static constexpr std::array forced_cvars{
        ForcedCVar{L"r.FidelityFX.FI.Enabled", L"0"},
        ForcedCVar{L"r.FidelityFX.FI.OverrideSwapChainDX12", L"0"},
        ForcedCVar{L"r.FidelityFX.FI.RHIPacingMode", L"0"},
        ForcedCVar{L"r.Streamline.DLSSG.Enable", L"0"},
        ForcedCVar{L"r.Streamline.Latewarp.Enable", L"0"},
        ForcedCVar{L"t.Streamline.Reflex.Enable", L"0"},
        ForcedCVar{L"t.Streamline.Reflex.Auto", L"0"},
        ForcedCVar{L"t.Streamline.Reflex.Mode", L"0"},
        ForcedCVar{L"r.Streamline.Reflex.PredictiveRendering", L"0"},
    };

    int found{};
    int set_ok{};
    int set_failed{};
    int missing{};

    for (const auto& forced : forced_cvars) {
        auto object = console_manager->find(forced.name);

        if (object == nullptr) {
            ++missing;
            continue;
        }

        ++found;
        auto variable = (sdk::IConsoleVariable*)object;

        int before{};
        int after{};
        bool ok{};

        try {
            before = variable->GetInt();
            ok = variable->Set(forced.value);
            after = variable->GetInt();
        } catch (...) {
            ok = false;
        }

        if (ok) {
            ++set_ok;
        } else {
            ++set_failed;
        }

        SPDLOG_INFO(
            "[Aphelion][DX12] forced {}: before={} requested={} after={} ok={}",
            utility::narrow(forced.name),
            before,
            utility::narrow(forced.value),
            after,
            ok);
    }

    if (found == 0) {
        return false;
    }

    SPDLOG_INFO(
        "[Aphelion][DX12] frame-generation cvar pass complete attempt={} found={} missing={} set_ok={} set_failed={}",
        attempt,
        found,
        missing,
        set_ok,
        set_failed);

    return true;
}

bool force_windrose_shadow_runtime_cvars_once(int attempt) {
    if (!is_windrose_ue56_dx12_current_game_for_cvars()) {
        return true;
    }

    const auto console_manager = sdk::FConsoleManager::get();

    if (console_manager == nullptr) {
        return false;
    }

    struct ForcedCVar {
        const wchar_t* name;
        const wchar_t* value;
    };

    // Windrose/R5 crashes in UE5.6 distance-field/heightfield shadow RDG work
    // when UEVR is active. This is deliberately scoped to crash avoidance only;
    // it does not try to fix the separate HUD-only black-scene renderer issue.
    static constexpr std::array forced_cvars{
        ForcedCVar{L"r.DistanceFieldShadowing", L"0"},
        ForcedCVar{L"r.HeightFieldShadowing", L"0"},
        ForcedCVar{L"r.DFShadowQuality", L"0"},
        ForcedCVar{L"r.HFShadowQuality", L"0"},
        ForcedCVar{L"r.DFShadowAsyncCompute", L"0"},
    };

    int found{};
    int set_ok{};
    int set_failed{};
    int missing{};

    for (const auto& forced : forced_cvars) {
        auto object = console_manager->find(forced.name);

        if (object == nullptr) {
            ++missing;
            continue;
        }

        ++found;
        auto variable = (sdk::IConsoleVariable*)object;

        int before{};
        int after{};
        bool ok{};

        try {
            before = variable->GetInt();
            ok = variable->Set(forced.value);
            after = variable->GetInt();
        } catch (...) {
            ok = false;
        }

        if (ok) {
            ++set_ok;
        } else {
            ++set_failed;
        }

        SPDLOG_INFO(
            "[Windrose][UE5.6][ShadowCrash] forced {}: before={} requested={} after={} ok={}",
            utility::narrow(forced.name),
            before,
            utility::narrow(forced.value),
            after,
            ok);
    }

    if (found == 0) {
        return false;
    }

    SPDLOG_INFO(
        "[Windrose][UE5.6][ShadowCrash] cvar pass complete attempt={} found={} missing={} set_ok={} set_failed={}",
        attempt,
        found,
        missing,
        set_ok,
        set_failed);

    return true;
}
}

void CVarManager::process_stalker2_sharpen_priority() {
    const auto vr = VR::get();
    if (!vr || !vr->is_stalker2_sharpen_priority_enabled()) { m_stalker2_sharpen_priority = {}; return; }
    const auto setting = std::find_if(m_all_cvars.begin(), m_all_cvars.end(), [](const auto& cvar) {
        return cvar->get_name() == L"r.Tonemapper.Sharpen" && cvar->get_type() == CVar::Type::FLOAT && cvar->is_frozen();
    });
    if (setting == m_all_cvars.end()) { m_stalker2_sharpen_priority = {}; return; }
    auto* variable = sdk::find_validated_cvar_cached_only(L"r.Tonemapper.Sharpen");
    const auto flags = validated_stalker_flags(variable);
    const auto actual = variable ? variable->TryGetFloat() : std::nullopt;
    if (!flags || !actual) { m_stalker2_sharpen_priority = {}; return; }
    const auto requested = (*setting)->get_frozen_float_value();
    const auto priority = m_stalker2_sharpen_priority.observe(true, reinterpret_cast<uintptr_t>(variable),
        *flags, requested, *actual);
    if (!priority) { return; }
    const auto text = uevr::stalker2_native::float_text(requested);
    const bool callable = !text.empty() && variable->Set(text.c_str(), *priority);
    const auto after = variable->TryGetFloat();
    SPDLOG_INFO_EVERY_N_SEC(2, "[Stalker2][NativeFix][Sharpen] existing_priority=0x{:08x} requested={} before={} after={} callable={} observed={}",
        *priority, requested, *actual, after.value_or(*actual), callable,
        after && uevr::stalker2_native::close_float(requested, *after));
}

CVarManager::CVarManager() {
    ZoneScopedN(__FUNCTION__);

    m_displayed_cvars.insert(m_displayed_cvars.end(), s_default_standard_cvars.begin(), s_default_standard_cvars.end());
    m_displayed_cvars.insert(m_displayed_cvars.end(), s_default_data_cvars.begin(), s_default_data_cvars.end());

    // Sort first by name, then by bool/int/float type. Bools get displayed first.
    std::sort(m_displayed_cvars.begin(), m_displayed_cvars.end(), [](const auto& a, const auto& b) {
        return a->get_name() < b->get_name();
    });

    std::sort(m_displayed_cvars.begin(), m_displayed_cvars.end(), [](const auto& a, const auto& b) {
        return (int)a->get_type() < (int)b->get_type();
    });

    m_all_cvars.insert(m_all_cvars.end(), m_displayed_cvars.begin(), m_displayed_cvars.end());

    // set m_hzbo (shared ptr) to the r.HZBOcclusion cvar in m_all_cvars
    for (auto& cvar : m_all_cvars) {
        if (cvar->get_name() == L"r.HZBOcclusion") {
            m_hzbo = cvar;
            break;
        }
    }
}

CVarManager::~CVarManager() {
    ZoneScopedN(__FUNCTION__);

    /*for (auto& cvar : m_cvars) {
        cvar->save();
    }*/
}

CVarManager::ChangeSnapshot CVarManager::get_change_snapshot() const {
    std::scoped_lock _{s_change_mutex};
    return s_change_snapshot;
}

uint64_t CVarManager::get_change_counter() const {
    return s_change_counter.load(std::memory_order_relaxed);
}

uint64_t CVarManager::CVar::begin_ui_write(double requested) {
    std::scoped_lock lock{m_write_observation_mutex};
    return m_write_observation.begin(requested, m_type == Type::FLOAT);
}

void CVarManager::CVar::finish_ui_write(uint64_t request_id, bool callable) {
    std::scoped_lock lock{m_write_observation_mutex};
    if (m_write_observation.dispatched(request_id, callable, diagnostic_now_ms())) {
        s_pending_ui_readbacks.store(true, std::memory_order_release);
    }
}

uevr::cvar_diagnostics::WriteObservation CVarManager::CVar::get_write_observation() const {
    std::scoped_lock lock{m_write_observation_mutex};
    return m_write_observation;
}

CVarManager::CVar::PriorityAction CVarManager::CVar::get_priority_action() const {
    std::scoped_lock lock{m_write_observation_mutex};
    return m_priority_action;
}

void CVarManager::CVar::draw_existing_priority_action() {
    namespace priority = uevr::cvar_existing_priority;
    const auto edit = get_write_observation();
    if (!edit.request_id || !sdk::should_use_ue57_console_manager_interface()) { return; }
    const auto action = get_priority_action();
    const bool queued = action.edit == edit.request_id && action.result.state == priority::State::queued;
    const bool retryable = !edit.pending && (edit.state == uevr::cvar_diagnostics::WriteState::not_observed ||
        edit.state == uevr::cvar_diagnostics::WriteState::changed_after_observed);
    ImGui::PushID(this);
    if (retryable && !queued && ImGui::SmallButton("Apply requested at existing priority")) {
        queue_existing_priority_action(edit);
    }
    if (retryable && !queued && ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "One explicit game-thread write using this CVar's existing priority (UE5.7/5.8 validated interfaces only).\n"
            "Does not raise priority, clear flags, save an override, or change normal freeze enforcement.\n"
            "Read-only/cheat variables and changed bindings are rejected. The game may override the value again.");
    }
    if (action.attempt && action.edit == edit.request_id) {
        ImGui::TextDisabled("  Existing-priority action: %s", priority::name(action.result.state));
        if (action.result.priority) {
            ImGui::TextDisabled("  Used existing priority: 0x%08X (one shot)", action.result.priority);
            if (action.result.state == priority::State::dispatched && !action.result.after_flags) {
                ImGui::TextDisabled("  Flags readback unavailable; no retry or enforcement.");
            } else if (action.result.after_flags &&
                ((*action.result.after_flags & priority::priority_mask) != action.result.priority ||
                 (*action.result.after_flags & priority::protected_flags))) {
                ImGui::TextDisabled("  Engine changed flags/priority afterward; left unchanged.");
            }
        }
    }
    ImGui::PopID();
}

void CVarManager::CVar::queue_existing_priority_action(
    const uevr::cvar_diagnostics::WriteObservation& edit)
{
    namespace priority = uevr::cvar_existing_priority;
    const bool floating = m_type == Type::FLOAT;
    const priority::Request request{true, sdk::should_use_ue57_console_manager_interface(), floating,
        edit.requested, floating ? double(m_min_float_value) : double(m_min_int_value),
        floating ? double(m_max_float_value) : double(effective_max_int_value())};
    uint64_t attempt{};
    {
        std::scoped_lock lock{m_write_observation_mutex};
        if (m_write_observation.request_id != edit.request_id || m_write_observation.pending ||
            (m_write_observation.state != uevr::cvar_diagnostics::WriteState::not_observed &&
             m_write_observation.state != uevr::cvar_diagnostics::WriteState::changed_after_observed) ||
            m_priority_action.result.state == priority::State::queued) { return; }
        attempt = m_priority_action.attempt + 1;
        m_priority_action = {attempt, edit.request_id, {priority::State::queued}};
    }
    try {
        GameThreadWorker::get().enqueue(
            [sft = shared_from_this(), request, attempt, edit_id = edit.request_id]() {
                const auto current = [&]() {
                    std::scoped_lock lock{sft->m_write_observation_mutex};
                    return sft->m_write_observation.request_id == edit_id &&
                        sft->m_priority_action.attempt == attempt &&
                        sft->m_priority_action.result.state == priority::State::queued;
                };
                priority::Result result{priority::State::setter_unavailable};
                try {
                    priority::Backend backend{
                        current,
                        [&]() -> uintptr_t {
                            auto* variable = sdk::find_validated_cvar_cached_only(sft->m_name);
                            const auto address = reinterpret_cast<uintptr_t>(variable);
                            return variable && existing_priority_binding(sft->m_name, address) &&
                                variable->is_validated_ue57_variable() ? address : 0;
                        },
                        [](uintptr_t object) { return priority::read_flags(existing_priority_memory(), object); },
                        [&](uintptr_t object) { return existing_priority_binding(sft->m_name, object); },
                        [&](uintptr_t object, double value, uint32_t flags) {
                            const auto text = request.floating ? std::to_wstring(static_cast<float>(value))
                                : std::to_wstring(static_cast<int32_t>(value));
                            return reinterpret_cast<sdk::IConsoleVariable*>(object)->Set(text.c_str(), flags);
                        }};
                    result = priority::apply_once(request, backend);
                } catch (...) {}
                bool readback{};
                {
                    std::scoped_lock lock{sft->m_write_observation_mutex};
                    if (sft->m_priority_action.attempt != attempt) { return; }
                    if (sft->m_write_observation.request_id != edit_id ||
                        sft->m_priority_action.result.state != priority::State::queued) {
                        sft->m_priority_action.result = {priority::State::stale_request};
                        return;
                    }
                    sft->m_priority_action.result = result;
                    if (result.state == priority::State::dispatched) {
                        const auto id = sft->m_write_observation.begin(request.value, request.floating);
                        sft->m_priority_action.edit = id;
                        readback = sft->m_write_observation.dispatched(id, true, diagnostic_now_ms());
                    }
                }
                if (readback) {
                    s_pending_ui_readbacks.store(true, std::memory_order_release);
                    CVarManager::record_global_change(sft->m_name,
                        request.floating ? std::to_wstring(request.value) : std::to_wstring(int32_t(request.value)),
                        "ui_existing_priority_once");
                }
                SPDLOG_INFO("[CVarExistingPriority] {} requested={} priority=0x{:08x} result={} after_flags={}",
                    utility::narrow(sft->m_name), request.value, result.priority, priority::name(result.state),
                    result.after_flags ? fmt::format("0x{:08x}", *result.after_flags) : "unavailable");
            });
    } catch (...) {
        std::scoped_lock lock{m_write_observation_mutex};
        if (m_priority_action.attempt == attempt) {
            m_priority_action.result = {priority::State::setter_unavailable};
        }
    }
}

void CVarManager::CVar::poll_write_observation(int64_t now_ms) {
    const auto before = get_write_observation();
    if (!before.due(now_ms)) {
        return;
    }
    std::optional<double> actual;
    try { actual = read_diagnostic_value(); } catch (...) {}
    std::scoped_lock lock{m_write_observation_mutex};
    if (m_write_observation.observe(before.request_id, actual, now_ms) && !m_write_observation.pending) {
        SPDLOG_INFO("[CVarReadback] {} requested={} actual={} status={} (observation only; no priority/retry changes)",
            utility::narrow(m_name), m_write_observation.requested,
            m_write_observation.actual ? fmt::format("{}", *m_write_observation.actual) : "unavailable",
            uevr::cvar_diagnostics::name(m_write_observation.state));
    }
}

void CVarManager::CVar::draw_write_observation() const {
    const auto observation = get_write_observation();
    if (observation.request_id == 0) {
        return;
    }
    ImGui::TextDisabled("  Requested: %.6g | Actual: %s | %s%s", observation.requested,
        observation.actual ? fmt::format("{:.6g}", *observation.actual).c_str() : "unavailable",
        uevr::cvar_diagnostics::name(observation.state), observation.pending ? " (sampling)" : "");
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Readback samples the game-thread value four times. A mismatch may mean rejection, clamping, or a later game override.\nIt does not identify the cause or alter priorities, saved values, or freeze enforcement.");
    }
}

std::optional<double> CVarManager::CVarStandard::read_diagnostic_value() try {
    auto* variable = m_cvar != nullptr && *m_cvar != nullptr ? *m_cvar : m_interface_cvar;
    return read_interface_for_diagnostics(variable, m_type == Type::FLOAT);
} catch (...) { return std::nullopt; }

std::optional<double> CVarManager::CVarData::read_diagnostic_value() try {
    if (m_interface_cvar != nullptr) {
        return read_interface_for_diagnostics(m_interface_cvar, m_type == Type::FLOAT);
    }
    auto* wrapper = m_cvar_data ? &*m_cvar_data : nullptr;
    return m_type == Type::FLOAT ? read_raw_cvar_for_diagnostics<float>(wrapper)
        : read_raw_cvar_for_diagnostics<int32_t>(wrapper);
} catch (...) { return std::nullopt; }

nlohmann::json CVarManager::get_diagnostic_snapshot() const {
    std::unique_lock lock{m_diagnostic_snapshot_mutex, std::try_to_lock};
    if (!lock.owns_lock()) {
        return {{"sampled", false}, {"snapshot_busy", true},
            {"refresh_requested", m_diagnostic_snapshot_requested.load(std::memory_order_acquire)}};
    }
    auto result = m_diagnostic_snapshot;
    result["refresh_requested"] = m_diagnostic_snapshot_requested.load(std::memory_order_acquire);
    return result;
}

void CVarManager::process_diagnostics() try {
    if (!s_pending_ui_readbacks.load(std::memory_order_acquire) &&
        !m_diagnostic_snapshot_requested.load(std::memory_order_acquire)) {
        return;
    }
    const bool readbacks = s_pending_ui_readbacks.exchange(false, std::memory_order_acq_rel);
    const bool report = m_diagnostic_snapshot_requested.exchange(false, std::memory_order_acq_rel);
    if (!readbacks && !report) {
        return;
    }
    const auto now_ms = diagnostic_now_ms();
    if (readbacks) {
        size_t budget = 4;
        for (auto& cvar : m_all_cvars) {
            if (budget != 0 && cvar->get_write_observation().due(now_ms)) {
                cvar->poll_write_observation(now_ms);
                --budget;
            }
            if (cvar->get_write_observation().pending) {
                s_pending_ui_readbacks.store(true, std::memory_order_release);
            }
        }
    }
    if (!report) {
        return;
    }

    // Only already-resolved getters are sampled; support export never starts a CVar scan.
    nlohmann::json snapshot{{"sampled", true}, {"sample_steady_ms", now_ms},
        {"read_only", true}, {"ui_edits", nlohmann::json::array()}, {"values", nlohmann::json::object()},
        {"note", "UI edit readbacks are session-local. Missing values mean not previously resolved/readable, not absent from the game. Owner priority is sampled only by an explicit existing-priority action."}};
    for (auto& cvar : m_all_cvars) {
        const auto observation = cvar->get_write_observation();
        if (observation.request_id != 0) {
            auto edit = uevr::cvar_diagnostics::to_json(observation);
            edit["name"] = utility::narrow(cvar->get_name());
            const auto action = cvar->get_priority_action();
            if (action.attempt && action.edit == observation.request_id) {
                edit["existing_priority_action"] = {
                    {"state", uevr::cvar_existing_priority::name(action.result.state)},
                    {"attempt", action.attempt}, {"one_shot", true},
                    {"priority", action.result.priority},
                    {"after_flags", action.result.after_flags
                        ? nlohmann::json(*action.result.after_flags) : nlohmann::json(nullptr)}};
            }
            snapshot["ui_edits"].push_back(std::move(edit));
        }
    }
    constexpr std::array watched_names{L"r.OneFrameThreadLag", L"r.VSync", L"t.MaxFPS", L"r.ScreenPercentage",
        L"r.AllowOcclusionQueries", L"r.TranslucentLightingVolume", L"r.LightCulling.Quality", L"r.PostProcessing.PropagateAlpha"};
    const auto watched_count = sdk::mafia::uses_ue544_discovery() ? watched_names.size() : size_t{4};
    for (const auto name : std::span{watched_names}.first(watched_count)) {
        std::optional<double> value;
        const auto found = std::find_if(m_all_cvars.begin(), m_all_cvars.end(),
            [name](const auto& cvar) { return cvar->get_name() == name; });
        if (found != m_all_cvars.end()) {
            value = (*found)->read_diagnostic_value();
        }
        if (!value) {
            value = read_interface_for_diagnostics(sdk::find_validated_cvar_cached_only(name),
                std::wstring_view{name} == L"t.MaxFPS" || std::wstring_view{name} == L"r.ScreenPercentage");
        }
        snapshot["values"][utility::narrow(name)] = value && std::isfinite(*value)
            ? nlohmann::json(*value) : nlohmann::json(nullptr);
    }
    {
        std::scoped_lock lock{m_diagnostic_snapshot_mutex};
        m_diagnostic_snapshot = std::move(snapshot);
        m_diagnostic_snapshot_revision.fetch_add(1, std::memory_order_release);
    }
} catch (...) {
    SPDLOG_WARN_ONCE("[CVarReadback] Diagnostic sample unavailable; engine/CVar behavior is unchanged");
}

void CVarManager::record_global_change(std::wstring_view name, std::wstring_view value, std::string_view source) {
    const auto counter = s_change_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    std::scoped_lock _{s_change_mutex};
    s_change_snapshot.counter = counter;
    s_change_snapshot.name = utility::narrow(std::wstring{name});
    s_change_snapshot.value = utility::narrow(std::wstring{value});
    s_change_snapshot.source = std::string{source};
}

void CVarManager::record_global_command(std::string_view command, std::string_view source) {
    const auto counter = s_change_counter.fetch_add(1, std::memory_order_relaxed) + 1;
    std::scoped_lock _{s_change_mutex};
    s_change_snapshot.counter = counter;
    s_change_snapshot.name = "<console_command>";
    s_change_snapshot.value = std::string{command};
    s_change_snapshot.source = std::string{source};
}

void CVarManager::refresh_frozen_cvar_state() {
    m_has_frozen_cvars = std::any_of(m_all_cvars.begin(), m_all_cvars.end(), [](const auto& cvar) {
        return cvar->is_frozen();
    });
}

void CVarManager::spawn_console() {
    if (m_native_console_spawned) {
        return;
    }

    // Find Engine object and add the Console
    const auto engine = sdk::UGameEngine::get();

    if (engine != nullptr) {
        const auto console_class = engine->get_property<sdk::UClass*>(L"ConsoleClass");
        auto game_viewport = engine->get_property<sdk::UObject*>(L"GameViewport");

        if (console_class != nullptr && game_viewport != nullptr) {
            const auto console = sdk::UGameplayStatics::get()->spawn_object(console_class, game_viewport);

            if (console != nullptr) {
                game_viewport->get_property<sdk::UObject*>(L"ViewportConsole") = console;
                m_native_console_spawned = true;
            }
        }
    }
}

void CVarManager::on_pre_engine_tick(sdk::UGameEngine* engine, float delta) {
    ZoneScopedN(__FUNCTION__);

    process_diagnostics();

    const bool process_all_cvars = m_needs_full_refresh || m_cvar_ui_open_this_frame;

    if (process_all_cvars) {
        for (auto& cvar : m_all_cvars) {
            cvar->update();
        }
    } else if (m_has_frozen_cvars) {
        for (auto& cvar : m_all_cvars) {
            if (cvar->is_frozen()) {
                cvar->update();
            }
        }
    }

    if (m_has_frozen_cvars) {
        for (auto& cvar : m_all_cvars) {
            if (process_all_cvars || cvar->is_frozen()) {
                cvar->freeze();
            }
        }
    }
    process_stalker2_sharpen_priority();

    m_needs_full_refresh = false;

    if (m_should_execute_console_script) {
        execute_console_script(engine, user_script_txt_name.data());
        m_should_execute_console_script = false;
        m_ue51_fsr3_runtime_cvars_done = false;
        m_ue51_fsr3_runtime_cvar_attempts = 0;
        m_stalker2_deepdvc_runtime_cvars_done = false;
        m_stalker2_deepdvc_runtime_cvar_attempts = 0;
        m_aphelion_framegen_runtime_cvars_done = false;
        m_aphelion_framegen_runtime_cvar_attempts = 0;
        m_windrose_shadow_runtime_cvars_done = false;
        m_windrose_shadow_runtime_cvar_attempts = 0;
    }

    if (!m_ue51_fsr3_runtime_cvars_done) {
        ++m_ue51_fsr3_runtime_cvar_attempts;

        if (force_ue51_fsr3_runtime_cvars_once(m_ue51_fsr3_runtime_cvar_attempts)) {
            m_ue51_fsr3_runtime_cvars_done = true;
        } else if (m_ue51_fsr3_runtime_cvar_attempts >= 600) {
            SPDLOG_WARN("[UE5.1][DX12] runtime cvars were not found after {} attempts; giving up", m_ue51_fsr3_runtime_cvar_attempts);
            m_ue51_fsr3_runtime_cvars_done = true;
        }
    }

    if (!m_aphelion_framegen_runtime_cvars_done) {
        ++m_aphelion_framegen_runtime_cvar_attempts;

        if (force_aphelion_framegen_runtime_cvars_once(m_aphelion_framegen_runtime_cvar_attempts)) {
            m_aphelion_framegen_runtime_cvars_done = true;
        } else if (m_aphelion_framegen_runtime_cvar_attempts >= 600) {
            SPDLOG_WARN("[Aphelion][DX12] frame-generation cvars were not found after {} attempts; giving up", m_aphelion_framegen_runtime_cvar_attempts);
            m_aphelion_framegen_runtime_cvars_done = true;
        }
    }

    if (!m_stalker2_deepdvc_runtime_cvars_done) {
        ++m_stalker2_deepdvc_runtime_cvar_attempts;

        if (force_stalker2_ue55_deepdvc_runtime_cvars_once(m_stalker2_deepdvc_runtime_cvar_attempts)) {
            m_stalker2_deepdvc_runtime_cvars_done = true;
        } else if (m_stalker2_deepdvc_runtime_cvar_attempts >= 600) {
            SPDLOG_WARN(
                "[Stalker2][UE5.5][DeepDVC] validated runtime controls were not available after {} attempts; giving up",
                m_stalker2_deepdvc_runtime_cvar_attempts);
            m_stalker2_deepdvc_runtime_cvars_done = true;
        }
    }

    if (!m_windrose_shadow_runtime_cvars_done) {
        ++m_windrose_shadow_runtime_cvar_attempts;

        if (force_windrose_shadow_runtime_cvars_once(m_windrose_shadow_runtime_cvar_attempts)) {
            m_windrose_shadow_runtime_cvars_done = true;
        } else if (m_windrose_shadow_runtime_cvar_attempts >= 600) {
            SPDLOG_WARN("[Windrose][UE5.6][ShadowCrash] cvars were not found after {} attempts; giving up", m_windrose_shadow_runtime_cvar_attempts);
            m_windrose_shadow_runtime_cvars_done = true;
        }
    }

    enforce_mopic_windowed_fullscreen(engine);
    enforce_game_hud_character_cutouts(engine);
    enforce_native_stereo_fix_cvars();
    process_autores(engine);
}

// Engine cvars held at 0 while the Native Stereo Fix is on, each behind its own option, and put back once the fix (or
// the option) is off. Checked once a second because games re-apply their own settings (level loads, the options menu).
//
// VR_NativeStereoFixDisableFrameGeneration: the engine's frame generation. UEVR copies the engine's two eye targets, so
// generated frames never reach the headset; their extra Presents only add submits, and one landing between the left and
// right eye renders sends the right eye one engine frame late (Hogwarts Legacy, XeFG X2, 2026-10-03: 14 lone-eye
// lags/min with it, 0 without, engine ~20 fps either way).
//
// VR_NativeStereoFixWholeSkyCapture: UE's real-time sky light capture is time-sliced by default
// (r.SkyLight.RealTimeReflectionCapture.TimeSlice 1), one capture of the sky cubemap spread over several renders. Under
// the Native Stereo Fix the engine renders twice per frame, and in Hogwarts Legacy (UE 4.27) the left eye, the first
// render of each frame, lost its sky light for one frame once per capture cycle: every 12 engine frames the left eye was
// ~26% darker (up-facing ground 30-44%) while the right eye was unchanged, 16-76 times per 4-minute open-world run on
// every build back to 2026-10-04. Held at 0, each render captures the sky whole: 1 such frame in each of two runs and
// no 12-frame pattern left, same frame rate (19.8 fps, against 19.7-20.1); Black Myth: Wukong, GPU-bound: 38.5 fps
// with it, 37.7 without. Hogwarts sets it back once at its level load; the next check holds it again.
//
// UE ignores a Set below the priority the value was last set with. Our default is SetByCode; a game that sets the cvar
// from a higher source (Black Myth: Wukong keeps r.Streamline.DLSSG.Enable at 1, which matters once HAGS lets DLSS-G run)
// would refuse it, so a refused write is retried once with SetByConsole, the highest source a game normally uses.
// Wukong with HAGS, 2026-10-14: DLSS-G off (Presents per engine tick 2.00 -> 1.00), the eyes stay in sync on fast
// turns and the flicker on the way into gameplay is gone.
static constexpr uint32_t native_stereo_fix_set_by_console = 0x9000000; // ECVF_SetByConsole

void CVarManager::enforce_native_stereo_fix_cvars() {
    struct HeldCVar {
        const wchar_t* name;
        bool (VR::*wanted)() const;
        const char* tag;
        const char* why; // logged when it is held
    };

    static constexpr const char* frame_generation_why =
        "generated frames never reach the headset and split the eye pair (VR_NativeStereoFixDisableFrameGeneration)";

    static constexpr std::array<HeldCVar, 4> held_cvars{{
        // Intel XeSS frame generation (XeSS UE plugin)
        { L"r.XeFG.Enabled", &VR::should_disable_frame_generation, "[FrameGen]", frame_generation_why },
        // NVIDIA DLSS frame generation (Streamline UE plugin)
        { L"r.Streamline.DLSSG.Enable", &VR::should_disable_frame_generation, "[FrameGen]", frame_generation_why },
        // AMD FSR frame interpolation (FidelityFX UE plugin)
        { L"r.FidelityFX.FI.Enabled", &VR::should_disable_frame_generation, "[FrameGen]", frame_generation_why },
        // UE's real-time sky light capture (Hogwarts Legacy's UE 4.27 has it; an engine without it is skipped)
        { L"r.SkyLight.RealTimeReflectionCapture.TimeSlice", &VR::should_hold_whole_sky_capture, "[SkyCapture]",
          "each eye render captures the sky light whole; sliced, the left eye lost it for one frame per cycle "
          "(VR_NativeStereoFixWholeSkyCapture)" },
    }};
    static_assert(std::tuple_size_v<decltype(held_cvars)> == std::tuple_size_v<decltype(m_nsf_held_cvar_originals)>);

    const auto now = std::chrono::steady_clock::now();

    if (now < m_next_nsf_held_cvar_check) {
        return;
    }

    m_next_nsf_held_cvar_check = now + std::chrono::seconds{1};

    const auto& vr = VR::get();
    std::array<bool, std::tuple_size_v<decltype(held_cvars)>> want_off{};
    bool any{};

    for (size_t i = 0; i < held_cvars.size(); ++i) {
        want_off[i] = vr != nullptr && (vr.get()->*held_cvars[i].wanted)();
        any = any || want_off[i] || m_nsf_held_cvar_originals[i].has_value() || m_nsf_held_cvar_refused[i];
    }

    if (!any) {
        return;
    }

    const auto console_manager = sdk::FConsoleManager::get();

    if (console_manager == nullptr) {
        return;
    }

    for (size_t i = 0; i < held_cvars.size(); ++i) {
        const auto& held = held_cvars[i];
        const auto name = held.name;
        const auto object = console_manager->find(name);

        if (object == nullptr) {
            continue;
        }

        auto variable = (sdk::IConsoleVariable*)object;
        auto& original = m_nsf_held_cvar_originals[i];

        try {
            const auto before = variable->GetInt();

            if (want_off[i]) {
                if (before == 0 || m_nsf_held_cvar_refused[i]) {
                    continue;
                }

                if (!original.has_value()) {
                    original = before;
                }

                auto ok = variable->Set(L"0");
                auto after = variable->GetInt();

                if (after == before) {
                    ok = variable->Set(L"0", native_stereo_fix_set_by_console);
                    after = variable->GetInt();
                    SPDLOG_INFO("{} {} refused 0 at SetByCode; with SetByConsole: {} -> {} (ok={})",
                        held.tag, utility::narrow(name), before, after, ok);
                }

                if (after == before) {
                    // The game keeps it even at console priority: stop asking until the fix is off again, and leave
                    // nothing to put back.
                    m_nsf_held_cvar_refused[i] = true;
                    original.reset();
                    SPDLOG_WARN("{} Native Stereo Fix is on, but {} stays {} after setting it to 0 (ok={}); not "
                        "retrying", held.tag, utility::narrow(name), after, ok);
                    continue;
                }

                const auto count = ++m_nsf_held_cvar_forced_count[i];

                // The first few, then every 60th: a game that keeps turning it back on would fill the log otherwise.
                if (count <= 3 || count % 60 == 0) {
                    SPDLOG_INFO("{} Native Stereo Fix is on: {} {} -> {} (ok={}, time {}); {}",
                        held.tag, utility::narrow(name), before, after, ok, count, held.why);
                }
            } else if (m_nsf_held_cvar_refused[i]) {
                m_nsf_held_cvar_refused[i] = false;
            } else if (original.has_value()) {
                const auto value = std::to_wstring(*original);
                auto ok = variable->Set(value.c_str());

                if (variable->GetInt() != *original) {
                    // It was set to 0 at console priority: put it back at the same priority.
                    ok = variable->Set(value.c_str(), native_stereo_fix_set_by_console);
                }

                SPDLOG_INFO("{} Native Stereo Fix is off: {} put back {} -> {} (ok={})",
                    held.tag, utility::narrow(name), before, variable->GetInt(), ok);
                original.reset();
                m_nsf_held_cvar_forced_count[i] = 0;
            }
        } catch (...) {
            SPDLOG_WARN("{} reading or setting {} threw", held.tag, utility::narrow(name));
        }
    }
}

// VR_GameHUDCharacterCutouts (0 Hide in VR; 2 Game's own; 3 Cut out for each eye, default; a stored 1, the removed
// "Fit to one eye", reads as 3: VR::normalise_hud_cutout_value). TEKKEN 8 (UE 5.2.1) cuts its HUD
// where a fighter overlaps it: a HUD pixel is dropped where the scene's custom stencil (fighters write 1 / 2) is set at the
// same place on the screen; `polaris.UICharacterPriority` (1 by default) turns that on. In VR the stencil
// the HUD reads is the last-rendered eye's (the right eye under the Native Stereo Fix, rendered alone), whose width is
// the eye's, not the UI target's: the cut-out lands at (eye width / UI width) of its place, on the left half for a
// 1920-wide eye under a 3840-wide UI, and only matches one eye's silhouette when the two widths happen to be equal
// (2026-11-20). Even placed right the cut-out shows one eye's silhouette to both
// eyes, and the fighter part that cuts the HUD is behind the screen plane in nearly every case. "Hide in VR" keeps the
// HUD whole: the variable is held at 0 while VR renders in stereo and the game's own value goes back when it does not.
// "Cut out for each eye", the default, (mods/vr/HudCutoutPerEye.hpp) leaves the variable
// alone, turns the game's own cut off by clearing the stencil its marked HUD draws read while their command list runs (put
// back behind it) and cuts each eye's UI copy with that eye's stencil; it holds the variable at 0 ("Hide") until one of the
// game's cut-out pixel shaders is recognised, and for the rest of the session once anything it relies on is missing or fails (one log line per cause). It works in a
// Mopic XR session only: the mapping needs the size the runtime shows the UI quad at (QUAD_FIT_K), so on any other runtime
// it is "Hide". Nothing runs outside TEKKEN 8's process: the variable is its own, and looking up one that a game does not have
// walks its whole console variable table.
void CVarManager::enforce_game_hud_character_cutouts(sdk::UGameEngine* engine) {
    const auto now = std::chrono::steady_clock::now();

    if (!hud_cutout_per_eye::in_game() || engine == nullptr || now < m_next_hud_cutout_check) {
        return;
    }

    m_next_hud_cutout_check = now + std::chrono::milliseconds{500};

    const auto& vr = VR::get();
    const auto console_manager = sdk::FConsoleManager::get();

    if (vr == nullptr || console_manager == nullptr) {
        return;
    }

    static constexpr auto name = L"polaris.UICharacterPriority";
    const auto variable = (sdk::IConsoleVariable*)console_manager->find(name);

    if (variable == nullptr) {
        return;
    }

    std::optional<int32_t> value{};

    try {
        value = variable->GetInt();
    } catch (...) {
        SPDLOG_WARN_ONCE("[HUDCutout] Reading polaris.UICharacterPriority threw; left to the game");
        return;
    }

    // IConsoleVariable::Set at its default priority (ECVF_SetByCode), as UEVR's Lua set_int does: the console command
    // "polaris.UICharacterPriority 0" through UGameEngine::Exec left it at 1 (2026-11-20, three runs). From its first match on
    // the full game ignores that Set too, as for a variable set at a higher priority (2026-12-22: 1 -> 1 every time, with the
    // game's own cut-out still in the HUD), so a refused write is repeated at the priority the variable has (HudCutoutCVar.hpp),
    // also when the value goes back. SetByConsole as native_stereo_fix_set_by_console numbers it was refused as well.
    const auto exec = [variable](int32_t v) {
        CVarManager::record_global_command(std::format("polaris.UICharacterPriority {}", v), "game_hud_character_cutouts");

        try {
            const auto result = uevr::hud_cutout_cvar::set(*variable, v, [variable]() -> std::optional<uint32_t> {
                const auto proof = uevr::cvar_existing_priority::read_flags(existing_priority_memory(), (uintptr_t)variable);
                return proof ? std::optional{proof->flags} : std::nullopt;
            });

            if (result.value != v) {
                SPDLOG_WARN_ONCE("[HUDCutout] polaris.UICharacterPriority stays {} after setting it to {} (flags 0x{:08x}, second write at priority 0x{:08x}; 0: not read / none)",
                    result.value, v, result.flags, result.priority);
            } else if (result.priority != 0) {
                SPDLOG_INFO_ONCE("[HUDCutout] polaris.UICharacterPriority refused {} at SetByCode and took it at its own priority (flags 0x{:08x})",
                    v, result.flags);
            }
        } catch (...) {
            SPDLOG_ERROR_ONCE("[HUDCutout] Setting polaris.UICharacterPriority threw");
        }
    };

    using Mode = VR::HudCutoutMode;
    const auto stereo = vr->is_rendering_stereo_for_hud();
    auto mode = stereo ? vr->get_game_hud_cutout_mode() : Mode::GAME;

    if (mode == Mode::PER_EYE && !vr->is_mopic_session()) {
        SPDLOG_INFO_ONCE("[HUDCutout] Cut out for each eye works in a Mopic XR session only; hiding the cut-outs instead");
        mode = Mode::HIDE;
    }

    // Cut out for each eye: Hide until the game's Slate pipelines are known, and for the session after any cause below.
    if (mode == Mode::PER_EYE) {
        namespace scan = hud_cutout_slate_scan;
        const char* why = m_hud_cutout_per_eye_off_why;
        const char* session_why = nullptr;

        if (why != nullptr) {
        } else if (g_framework->is_dx11()) {
            why = "D3D11 (D3D12 only)";
        } else if (!hud_cutout_per_eye::session_ok(&session_why)) {
            why = session_why;
        } else if (scan::failed()) {
            why = "the rectangle pass could not be made";
        }

        if (why != nullptr && m_hud_cutout_per_eye_off_why == nullptr) {
            m_hud_cutout_per_eye_off_why = why;
            SPDLOG_INFO("[HUDCutout] Cut out for each eye is not available for this session ({}); hiding the cut-outs instead", why);
        }

        if (why == nullptr && !scan::seen_flag_pipelines()) {
            // not known yet (before the first cut-out pixel shader, or the game's Slate shaders changed): hidden meanwhile
            if (m_hud_cutout_unrecognised_since == std::chrono::steady_clock::time_point{}) {
                m_hud_cutout_unrecognised_since = now;
            }

            if (!m_hud_cutout_unrecognised_logged && now - m_hud_cutout_unrecognised_since >= std::chrono::seconds{30}) {
                m_hud_cutout_unrecognised_logged = true;
                SPDLOG_INFO("[HUDCutout] No cut-out Slate pixel shader of the game is recognised; hiding the cut-outs instead of cutting them per eye");
            }

            why = "";
        }

        const auto on = why == nullptr;
        hud_cutout_per_eye::set_mode(on);

        if (!hud_cutout_per_eye::mode_on()) {
            mode = Mode::HIDE;
        } else if (scan::seconds_without_slate() > 10.0) {
            // safe either way (no flagged draw = nothing cut); a sign the pixel shaders changed
            SPDLOG_INFO_EVERY_N_SEC(60, "[HUDCutout] Cut out for each eye: no cut-out Slate draw recognised for 10 s");
        }
    } else {
        hud_cutout_per_eye::set_mode(false);
    }

    if (mode == Mode::HIDE) {
        if (*value != 0) {
            if (!m_hud_cutout_original) {
                m_hud_cutout_original = *value;
            }

            exec(0);
            const auto count = ++m_hud_cutout_sets;

            // A game that keeps putting it back would fill the log otherwise.
            if (count <= 3 || count % 60 == 0) {
                SPDLOG_INFO("[HUDCutout] polaris.UICharacterPriority {} -> {} while VR renders in stereo (time {}; VR_GameHUDCharacterCutouts: hide)",
                    *value, variable->GetInt(), count);
            }
        }
    } else if (m_hud_cutout_original) {
        if (*value == 0) {
            exec(*m_hud_cutout_original);
            SPDLOG_INFO("[HUDCutout] polaris.UICharacterPriority 0 -> {}: not hiding (VR not in stereo, or game's own / per eye)",
                *m_hud_cutout_original);
        }

        m_hud_cutout_original.reset();
    }
}

// VR_MopicForceWindowedFullscreen: on Mopic's 3D display the game must not run in exclusive fullscreen. The display is
// a desktop monitor, and an exclusive swap chain makes DXGI switch it to the game's resolution whenever the game window
// gets the focus back (TEKKEN 8 demo, its own FullscreenMode=0 at 2560x1440: the 4K Mopic monitor ran at 2560x1440@60
// after every focus return). That breaks the weave, and the 2026-10-19 hang started in such a switch.
//
// The game's settings object (UGameUserSettings) is set to windowed fullscreen in memory (FullscreenMode and
// PreferredFullscreenMode 1), so whenever the game applies its settings again it asks for windowed fullscreen itself.
// TEKKEN re-applies them at every screen load (title -> menu, stage select -> VS screen -> match; Mopic test PC,
// 2026-10-20) with the game window in the foreground all along, and a one-shot request lost to each of those. It is
// put back on every check, in case the game reloads its settings. UEVR writes no file, but a game that saves its
// settings (TEKKEN does on every normal exit) then stores windowed fullscreen in GameUserSettings.ini.
//
// The engine is also asked for that mode right away, at the game's own resolution, as the console commands
// "r.FullScreenMode 1" and "r.setres <W>x<H>wf" would: changing the settings object alone does not move a viewport that
// is already exclusive. r.FullScreenMode alone is not enough either: the viewport keeps its exclusive swap chain until
// the game asks for a mode again (10-19 tests: setting the cvar left 12 of 12 focus transitions switching the monitor,
// both commands 0 of 10).
//
// The swap chain itself is left alone: UE checks the swap chain's fullscreen state against its own mode and asks for
// exclusive fullscreen again when they differ (that is how it re-enters it on focus return), so refusing
// SetFullscreenState(TRUE) in the DXGI hook would fight the engine on every frame instead of changing what it wants.
// The swap chain's state (sampled on the presenting thread) tells the guard that the game went exclusive anyway; it
// asks again then. It stops asking only after three requests in a row left the swap chain exclusive, and starts again
// once the swap chain has left exclusive fullscreen.
void CVarManager::enforce_mopic_windowed_fullscreen(sdk::UGameEngine* engine) {
    const auto now = std::chrono::steady_clock::now();

    if (now < m_next_mopic_fullscreen_check) {
        return;
    }

    m_next_mopic_fullscreen_check = now + std::chrono::milliseconds{250};

    const auto& vr = VR::get();

    if (engine == nullptr || vr == nullptr || !vr->should_force_mopic_windowed_fullscreen()) {
        return;
    }

    const auto exec = [engine](const std::string& command) {
        CVarManager::record_global_command(command, "mopic_windowed_fullscreen");
        engine->exec(utility::widen(command));
    };

    // Held at 1 for the whole session, so a fullscreen request that goes by it picks windowed fullscreen.
    std::optional<int32_t> fullscreen_mode_cvar{};

    if (const auto console_manager = sdk::FConsoleManager::get(); console_manager != nullptr) {
        if (const auto variable = (sdk::IConsoleVariable*)console_manager->find(L"r.FullScreenMode"); variable != nullptr) {
            try {
                const auto before = variable->GetInt();
                fullscreen_mode_cvar = before;

                if (before != 1) {
                    exec("r.FullScreenMode 1");

                    const auto count = ++m_mopic_fullscreen_mode_cvar_sets;

                    // A game that keeps putting it back would fill the log otherwise.
                    if (count <= 3 || count % 60 == 0) {
                        SPDLOG_INFO("[Mopic] r.FullScreenMode {} -> {} (time {}; VR_MopicForceWindowedFullscreen)",
                            before, variable->GetInt(), count);
                    }
                }
            } catch (...) {
                SPDLOG_WARN_ONCE("[Mopic] Reading or setting r.FullScreenMode threw");
            }
        }
    }

    // The game's own settings (UGameUserSettings): FullscreenMode 0 = exclusive, 1 = windowed fullscreen, 2 = windowed.
    std::optional<int32_t> settings_mode{};
    uint32_t width{};
    uint32_t height{};

    if (const auto settings = (sdk::UObject**)engine->get_property_data(L"GameUserSettings"); settings != nullptr && *settings != nullptr) {
        if (const auto mode = (int32_t*)(*settings)->get_property_data(L"FullscreenMode"); mode != nullptr) {
            settings_mode = *mode;

            if (*mode == 0) {
                *mode = 1;

                if (const auto preferred = (int32_t*)(*settings)->get_property_data(L"PreferredFullscreenMode");
                    preferred != nullptr && *preferred == 0)
                {
                    *preferred = 1;
                }

                const auto count = ++m_mopic_settings_mode_sets;

                if (count <= 3 || count % 60 == 0) {
                    SPDLOG_INFO("[Mopic] The game's settings say exclusive fullscreen: FullscreenMode 0 -> 1 in memory "
                        "(time {}; VR_MopicForceWindowedFullscreen)", count);
                }
            }
        }

        const auto size_x = (uint32_t*)(*settings)->get_property_data(L"ResolutionSizeX");
        const auto size_y = (uint32_t*)(*settings)->get_property_data(L"ResolutionSizeY");

        if (size_x != nullptr && size_y != nullptr) {
            width = *size_x;
            height = *size_y;
        }
    }

    bool swapchain_exclusive = false;

    if (g_framework->is_dx12()) {
        const auto& hook = g_framework->get_d3d12_hook();
        swapchain_exclusive = hook != nullptr && hook->is_exclusive_fullscreen();
    } else if (g_framework->is_dx11()) {
        const auto& hook = g_framework->get_d3d11_hook();
        swapchain_exclusive = hook != nullptr && hook->is_exclusive_fullscreen();
    }

    // As the game had it before this check.
    const auto settings_exclusive = settings_mode.has_value() && *settings_mode == 0;

    SPDLOG_INFO_ONCE("[Mopic] Windowed fullscreen guard on: r.FullScreenMode was {}, the game's FullscreenMode={} at {}x{}, "
        "swap chain exclusive={} (VR_MopicForceWindowedFullscreen)",
        fullscreen_mode_cvar.has_value() ? std::to_string(*fullscreen_mode_cvar) : std::string{"not found"},
        settings_mode.has_value() ? std::to_string(*settings_mode) : std::string{"?"}, width, height, swapchain_exclusive);

    // The first check after a request (the settle time below has passed): still exclusive means it did not take.
    if (!swapchain_exclusive) {
        m_mopic_windowed_fullscreen_failed_requests = 0;
    } else if (m_mopic_windowed_fullscreen_request_pending) {
        ++m_mopic_windowed_fullscreen_failed_requests;
    }

    m_mopic_windowed_fullscreen_request_pending = false;

    if (!settings_exclusive && !swapchain_exclusive) {
        return;
    }

    if (m_mopic_windowed_fullscreen_failed_requests >= 3) {
        const auto count = ++m_mopic_windowed_fullscreen_give_ups;

        if (count == 1 || count % 240 == 0) {
            SPDLOG_WARN("[Mopic] The game's swap chain stayed in exclusive fullscreen after {} windowed fullscreen requests "
                "in a row; not asking again until it leaves it (VR_MopicForceWindowedFullscreen)",
                m_mopic_windowed_fullscreen_failed_requests);
        }

        return;
    }

    m_mopic_windowed_fullscreen_give_ups = 0;

    // No settings object: the size of the game's back buffer.
    if (width == 0 || height == 0) {
        const auto rt_size = g_framework->get_rt_size();
        width = (uint32_t)rt_size.x;
        height = (uint32_t)rt_size.y;
    }

    if (width == 0 || height == 0) {
        return;
    }

    const auto command = fmt::format("r.setres {}x{}wf", width, height);
    const auto count = ++m_mopic_windowed_fullscreen_requests;

    if (count <= 10 || count % 60 == 0) {
        SPDLOG_INFO("[Mopic] The game {} exclusive fullscreen (FullscreenMode={}, swap chain exclusive={}); asking for "
            "windowed fullscreen: {} (time {}; VR_MopicForceWindowedFullscreen)",
            count == 1 ? "uses" : "went back to",
            settings_mode.has_value() ? std::to_string(*settings_mode) : std::string{"?"},
            swapchain_exclusive, command, count);
    }

    exec(command);
    m_mopic_windowed_fullscreen_request_pending = true;

    // The engine applies the new mode on a later tick; give it time before the swap chain's state counts again.
    m_next_mopic_fullscreen_check = std::chrono::steady_clock::now() + std::chrono::seconds{2};
}

void CVarManager::on_draw_ui() {
    ZoneScopedN(__FUNCTION__);

    m_cvar_ui_open_this_frame = false;

    ImGui::SetNextItemOpen(true, ImGuiCond_::ImGuiCond_Once);
    if (ImGui::TreeNode("CVars")) {
        m_cvar_ui_open_this_frame = true;
        ImGui::TextWrapped("Note: Any changes here will be frozen.");

        uint32_t frozen_cvars = 0;

        for (auto& cvar : m_all_cvars) {
            if (cvar->is_frozen()) {
                ++frozen_cvars;
            }
        }

        ImGui::TextWrapped("Frozen CVars: %i", frozen_cvars);

        ImGui::Checkbox("Display Console", &m_wants_display_console);
        
        if (!m_native_console_spawned) {
            if (ImGui::Button("Spawn Native Console")) {
                spawn_console();
            }
        }

        if (ImGui::Button("Dump All CVars")) {
            GameThreadWorker::get().enqueue([this]() {
                dump_commands();
            });
        }

        ImGui::SameLine();

        if (ImGui::Button("Clear Frozen CVars")) {
            for (auto& cvar : m_all_cvars) {
                cvar->unfreeze();
            }

            refresh_frozen_cvar_state();

            const auto cvars_txt = Framework::get_persistent_dir(cvars_standard_txt_name.data());

            try {
                if (std::filesystem::exists(cvars_txt)) {
                    std::filesystem::remove(cvars_txt);
                }
            } catch (const std::exception& e) {
                spdlog::error("Failed to remove {}: {}", cvars_standard_txt_name.data(), e.what());
            }

            const auto cvars_data_txt = Framework::get_persistent_dir(cvars_data_txt_name.data());

            try {
                if (std::filesystem::exists(cvars_data_txt)) {
                    std::filesystem::remove(cvars_data_txt);
                }
            } catch (const std::exception& e) {
                spdlog::error("Failed to remove {}: {}", cvars_data_txt_name.data(), e.what());
            }
        }
        
        for (auto& cvar : m_displayed_cvars) {
            cvar->draw_ui();
            cvar->draw_write_observation();
            cvar->draw_existing_priority_action();
        }

        refresh_frozen_cvar_state();

        ImGui::TreePop();
    }
}

void CVarManager::on_frame() {
    if (!g_framework->is_drawing_ui()) {
        m_cvar_ui_open_this_frame = false;
    }

    if (m_wants_display_console) {
        display_console();
    }
}

void CVarManager::on_config_load(const utility::Config& cfg, bool set_defaults) {
    ZoneScopedN(__FUNCTION__);

    const auto cvars_standard_txt = Framework::get_persistent_dir(cvars_standard_txt_name.data());
    utility::Config standard_cfg{};

    if (std::filesystem::exists(cvars_standard_txt)) {
        spdlog::info("[CVarManager] Loading {}...", cvars_standard_txt_name.data());
        standard_cfg.load(cvars_standard_txt.string());
    }

    const auto cvars_data_txt = Framework::get_persistent_dir(cvars_data_txt_name.data());
    utility::Config data_cfg{};

    if (std::filesystem::exists(cvars_data_txt)) {
        spdlog::info("[CVarManager] Loading {}...", cvars_data_txt_name.data());
        data_cfg.load(cvars_data_txt.string());
    }

    for (auto& cvar : m_all_cvars) {
        if (dynamic_cast<CVarStandard*>(cvar.get()) != nullptr) {
            cvar->load_from_config(standard_cfg, set_defaults);
        } else {
            cvar->load_from_config(data_cfg, set_defaults);
        }
    }

    refresh_frozen_cvar_state();
    m_needs_full_refresh = true;

    // TODO: Add arbitrary cvars from the other configs the user can add.

    // calling UEngine::exec here causes a crash, defer to on_pre_engine_tick()
    if (!set_defaults) {
        m_should_execute_console_script = true;
    }
}

void CVarManager::dump_commands() {
    const auto console_manager = sdk::FConsoleManager::get();

    if (console_manager == nullptr) {
        return;
    }

    nlohmann::json json;

    for (auto obj : console_manager->get_console_objects()) {
        if (obj.value == nullptr || obj.key == nullptr || IsBadReadPtr(obj.key, sizeof(wchar_t))) {
            continue;
        }

        auto& entry = json[utility::narrow(obj.key)];
        
        entry["description"] = "";
        //entry["address"] = (std::stringstream{} << std::hex << (uintptr_t)obj.value).str();
        //entry["vtable"] = (std::stringstream{} << std::hex << *(uintptr_t*)obj.value).str();

        bool is_command = false;

        try {
            is_command = obj.value->AsCommand() != nullptr;
            if (is_command) {
                entry["command"] = true;
            } else {
                entry["value"] = ((sdk::IConsoleVariable*)obj.value)->GetFloat();
            }
        } catch(...) {
            SPDLOG_WARN("Failed to check if CVar is a command: {}", utility::narrow(obj.key));
        }

        const auto help_string = obj.value->GetHelp();

        if (help_string != nullptr && !IsBadReadPtr(help_string, sizeof(wchar_t))) {
            try {
                SPDLOG_INFO("Found CVar: {} {}", utility::narrow(obj.key), utility::narrow(help_string));
                entry["description"] = utility::narrow(help_string);
            } catch(...) {

            }
        }
        
        SPDLOG_INFO("Found CVar: {}", utility::narrow(obj.key));
    }

    const auto persistent_dir = g_framework->get_persistent_dir();

    // Dump all CVars to a JSON file.
    std::ofstream file(persistent_dir / "cvardump.json");

    if (file.is_open()) {
        file << json.dump(4);
        file.close();

        SPDLOG_INFO("Dumped CVars to {}", (persistent_dir / "cvardump.json").string());
    }
}

// Use ImGui to display a homebrew console.
void CVarManager::display_console() {
    if (!g_framework->is_drawing_ui()) {
        return;
    }

    bool open = true;

    ImGui::SetNextWindowSize(ImVec2(800, 512), ImGuiCond_::ImGuiCond_Once);
    if (ImGui::Begin("UEVRConsole", &open)) {
        const auto console_manager = sdk::FConsoleManager::get();

        if (console_manager == nullptr) {
            ImGui::TextWrapped("Failed to get FConsoleManager.");
            ImGui::End();
            return;
        }


        ImGui::TextWrapped("Note: This is a homebrew console. It is not the same as the in-game console.");

        ImGui::Separator();

        ImGui::Text("> ");
        ImGui::SameLine();

        ImGui::PushItemWidth(-1);

        std::scoped_lock _{m_console.autocomplete_mutex};

        // Do a preliminary parse of the input buffer to see if we can autocomplete.
        {
            const auto entire_command = std::string_view{ m_console.input_buffer.data() };

            if (entire_command != m_console.last_parsed_buffer) {
                std::vector<std::string> args{};

                // Use getline
                std::stringstream ss{ entire_command.data() };
                while (ss.good()) {
                    std::string arg{};
                    std::getline(ss, arg, ' ');
                    args.push_back(arg);
                }

                if (!args.empty()) {
                    GameThreadWorker::get().enqueue([console_manager, args, this]() {
                        std::scoped_lock _{m_console.autocomplete_mutex};
                        m_console.autocomplete.clear();

                        const auto possible_commands = console_manager->fuzzy_find(utility::widen(args[0]));

                        for (const auto& command : possible_commands) {
                            std::string value = "Command";
                            std::string description = "";

                            try {
                                if (command.value->AsCommand() == nullptr) {
                                    value = std::format("{}", ((sdk::IConsoleVariable*)command.value)->GetFloat());
                                }
                            } catch(...) {
                                value = "Failed to get value.";
                            }

                            try {
                                const auto help_string = command.value->GetHelp();

                                if (help_string != nullptr && !IsBadReadPtr(help_string, sizeof(wchar_t))) {
                                    description = utility::narrow(help_string);
                                }
                            } catch(...) {
                                description = "Failed to get description.";
                            }

                            m_console.autocomplete.emplace_back(AutoComplete{
                                command.value, 
                                utility::narrow(command.key),
                                value,
                                description
                            });
                        }
                    });
                }

                m_console.last_parsed_buffer = entire_command;
            }
        }

        if (ImGui::InputText("##UEVRConsoleInput", m_console.input_buffer.data(), m_console.input_buffer.size(), ImGuiInputTextFlags_EnterReturnsTrue)) {
            m_console.input_buffer[m_console.input_buffer.size() - 1] = '\0';

            if (m_console.input_buffer[0] != '\0') {
                const auto entire_command = std::string_view{ m_console.input_buffer.data() };

                // Split the command into the arguments via ' ' (space).
                std::vector<std::string> args{};

                // Use getline
                std::stringstream ss{ entire_command.data() };
                while (ss.good()) {
                    std::string arg{};
                    std::getline(ss, arg, ' ');
                    args.push_back(arg);
                }

                // Execute the command.
                if (args.size() >= 2) {
                    auto object = console_manager->find(utility::widen(args[0]));
                    const auto is_command = object != nullptr && object->AsCommand() != nullptr;

                    if (object != nullptr && !is_command) {
                        auto var = (sdk::IConsoleVariable*)object;
                        
                        GameThreadWorker::get().enqueue([var, value = utility::widen(args[1])]() {
                            var->Set(value.c_str());
                        });
                    } else if (object != nullptr && is_command) {
                        auto command = (sdk::IConsoleCommand*)object;

                        std::vector<std::wstring> widened_args{};
                        for (auto i = 1; i < args.size(); ++i) {
                            widened_args.push_back(utility::widen(args[i]));
                        }

                        GameThreadWorker::get().enqueue([command, widened_args]() {
                            command->Execute(widened_args);
                        });
                    } else if (object == nullptr) {
                        // Try UEngine::Exec
                        std::string entire_command_str{entire_command.data()};
                        GameThreadWorker::get().enqueue([entire_command_str]() {
                            auto engine = sdk::UGameEngine::get();
                            if (engine != nullptr) {
                                engine->exec(utility::widen(entire_command_str).data());
                            }
                        });
                    }
                }

                m_console.history.push_back(m_console.input_buffer.data());
                m_console.history_index = m_console.history.size();

                m_console.input_buffer.fill('\0');
            }
        }

        // Display autocomplete
        if (!m_console.autocomplete.empty()) {
            // Create a table of all the possible commands.
            if (ImGui::BeginTable("##UEVRAutocomplete", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_Resizable)) {
                ImGui::TableSetupColumn("Command", ImGuiTableColumnFlags_WidthFixed, 300.0f);
                ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 100.0f);
                ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();

                for (const auto& command : m_console.autocomplete) {
                    ImGui::TableNextRow();

                    ImGui::TableSetColumnIndex(0);
                    ImGui::TextUnformatted(command.name.c_str());

                    if (ImGui::IsItemClicked()) {
                        // Copy the command to the input buffer.
                        std::copy(command.name.begin(), command.name.end(), m_console.input_buffer.begin());
                        m_console.input_buffer[command.name.size()] = '\0';
                    }

                    ImGui::TableSetColumnIndex(1);
                    ImGui::TextUnformatted(command.current_value.c_str());

                    ImGui::TableSetColumnIndex(2);
                    imgui::text_wrapped_unformatted(command.description);
                }

                ImGui::EndTable();
            }
        }

        ImGui::End();
    }
}

std::string CVarManager::CVar::get_key_name() {
    ZoneScopedN(__FUNCTION__);

    return std::format("{}_{}", utility::narrow(m_module), utility::narrow(m_name));
}

int CVarManager::CVar::clamp_int_value(int value) const {
    return std::clamp(value, m_min_int_value, effective_max_int_value());
}

float CVarManager::CVar::clamp_float_value(float value) const {
    if (!std::isfinite(value)) {
        return m_min_float_value;
    }

    return std::clamp(value, m_min_float_value, m_max_float_value);
}

int CVarManager::CVar::effective_max_int_value() const {
    if (m_name == L"r.PostProcessing.PropagateAlpha" && !propagate_alpha_allows_tonemapper_value()) {
        return std::min(m_max_int_value, 1);
    }

    return m_max_int_value;
}

void CVarManager::CVar::load_internal(const std::string& filename, bool set_defaults) try {
    ZoneScopedN(__FUNCTION__);

    cancel_existing_priority_action();

    spdlog::info("[CVarManager] Loading {}...", filename);

    const auto cvars_txt = Framework::get_persistent_dir(filename);

    if (!std::filesystem::exists(cvars_txt)) {
        return;
    }

    auto cfg = utility::Config{cvars_txt.string()};
    auto value = cfg.get(get_key_name());

    if (!value) {
        // No need to freeze.
        return;
    }
    
    switch (m_type) {
    case Type::BOOL:
    case Type::INT:
        try {
            m_frozen_int_value = clamp_int_value(*cfg.get<int>(get_key_name()));
        } catch(...) {
            m_frozen_int_value = clamp_int_value((int)*cfg.get<float>(get_key_name()));
        }
        break;
    case Type::FLOAT:
        try {
            m_frozen_float_value = clamp_float_value(*cfg.get<float>(get_key_name()));
        } catch(...) {
            m_frozen_float_value = clamp_float_value((float)*cfg.get<int>(get_key_name()));
        }
        break;
    }

    m_frozen = true;
} catch(const std::exception& e) {
    spdlog::error("Failed to load {}: {}", filename, e.what());
}

void CVarManager::CVar::load_from_config_internal(const utility::Config& cfg, bool set_defaults) {
    ZoneScopedN(__FUNCTION__);

    cancel_existing_priority_action();

    const auto value = cfg.get(get_key_name());

    if (!value) {
        return;
    }

    switch (m_type) {
    case Type::BOOL:
    case Type::INT:
        try {
            m_frozen_int_value = clamp_int_value(*cfg.get<int>(get_key_name()));
        } catch (...) {
            m_frozen_int_value = clamp_int_value((int)*cfg.get<float>(get_key_name()));
        }
        break;
    case Type::FLOAT:
        try {
            m_frozen_float_value = clamp_float_value(*cfg.get<float>(get_key_name()));
        } catch (...) {
            m_frozen_float_value = clamp_float_value((float)*cfg.get<int>(get_key_name()));
        }
        break;
    }

    m_frozen = true;
}

void CVarManager::CVar::save_internal(const std::string& filename) try {
    ZoneScopedN(__FUNCTION__);
    
    spdlog::info("[CVarManager] Saving {}...", filename);

    const auto cvars_txt = Framework::get_persistent_dir(filename);

    auto cfg = utility::Config{cvars_txt.string()};

    switch (m_type) {
    case Type::BOOL:
    case Type::INT:
        m_frozen_int_value = clamp_int_value(m_frozen_int_value);
        cfg.set<int>(get_key_name(), m_frozen_int_value);
        break;
    case Type::FLOAT:
        m_frozen_float_value = clamp_float_value(m_frozen_float_value);
        cfg.set<float>(get_key_name(), m_frozen_float_value);
        break;
    };

    cfg.save(cvars_txt.string());
    m_frozen = true;
} catch (const std::exception& e) {
    spdlog::error("Failed to save {}: {}", filename, e.what());
}

void CVarManager::CVarStandard::load(bool set_defaults) {
    ZoneScopedN(__FUNCTION__);

    load_internal(cvars_standard_txt_name.data(), set_defaults);
}

void CVarManager::CVarStandard::load_from_config(const utility::Config& cfg, bool set_defaults) {
    ZoneScopedN(__FUNCTION__);

    load_from_config_internal(cfg, set_defaults);
}

void CVarManager::CVarStandard::save() {
    ZoneScopedN(__FUNCTION__);

    auto* cvar = m_cvar != nullptr && *m_cvar != nullptr ? *m_cvar : m_interface_cvar;

    if (cvar == nullptr) {
        // CVar not found, don't save.
        return;
    }

    switch (m_type) {
    case Type::BOOL:
        m_frozen_int_value = cvar->GetInt();
        break;
    case Type::INT:
        m_frozen_int_value = cvar->GetInt();
        break;
    case Type::FLOAT:
        m_frozen_float_value = cvar->GetFloat();
        break;
    default:
        break;
    }

    save_internal(cvars_standard_txt_name.data());
}

void CVarManager::CVarStandard::freeze() {
    ZoneScopedN(__FUNCTION__);

    if (!m_frozen || m_setter_unavailable) {
        return;
    }

    auto* cvar = m_cvar != nullptr && *m_cvar != nullptr ? *m_cvar : m_interface_cvar;

    if (cvar == nullptr) {
        return;
    }

    if (!m_ever_frozen) {
        m_ever_frozen = true;
        SPDLOG_INFO("[CVarManager] (Standard) First time freezing \"{}\"...", utility::narrow(m_name));
    }

    const auto set_frozen_value = [&](const std::wstring& value) {
        const auto start = std::chrono::steady_clock::now();
        const auto ok = cvar->Set(value.c_str());
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();

        if (!ok) {
            m_setter_unavailable = true;
            SPDLOG_WARN("[CVarManager] (Standard) Disabling freeze enforcement for \"{}\" because its setter is unavailable", utility::narrow(m_name));
            return;
        }

        if (elapsed_ms > 250) {
            m_setter_unavailable = true;
            SPDLOG_WARN("[CVarManager] (Standard) Disabling freeze enforcement for \"{}\" after slow Set took {}ms", utility::narrow(m_name), elapsed_ms);
        }
    };

    switch(m_type) {
    case Type::BOOL:
        // Limiting the amount of times Set gets called with string conversions.
        if (cvar->GetInt() != m_frozen_int_value) {
            set_frozen_value(std::to_wstring(m_frozen_int_value));
        }
        break;
    case Type::INT:
        if (cvar->GetInt() != m_frozen_int_value) {
            set_frozen_value(std::to_wstring(m_frozen_int_value));
        }
        break;
    case Type::FLOAT:
        if (cvar->GetFloat() != m_frozen_float_value) {
            set_frozen_value(std::to_wstring(m_frozen_float_value));
        }
        break;
    default:
        break;
    };
}

bool CVarManager::CVar::update_satisfactory_interface(sdk::IConsoleVariable*& variable) {
    if (!uevr::satisfactory::is_current_runtime() || !uevr::satisfactory::recover_console_variable(m_name)) {
        return false;
    }

    if (variable == nullptr && uevr::satisfactory::console_abi_ready() &&
        m_satisfactory_interface_retry.begin(diagnostic_now_ms())) {
        variable = uevr::satisfactory::find_console_variable(m_name, m_type == Type::FLOAT);
        if (variable == nullptr && m_satisfactory_interface_retry.attempts == uevr::satisfactory::ConsoleRetry::max_attempts) {
            SPDLOG_WARN("[Satisfactory][CVar] {} interface did not validate; leaving it unavailable without raw-data fallback",
                utility::narrow(m_name));
        }
    }
    return true;
}

void CVarManager::CVarStandard::update() {
    ZoneScopedN(__FUNCTION__);

    if (m_cvar == nullptr && m_interface_cvar == nullptr) {
        if (update_satisfactory_interface(m_interface_cvar)) { return; }
        if (is_stalker2_ue55_current_game_for_cvars() || sdk::should_use_ue57_console_manager_interface()) {
            m_interface_fallback_attempted = true;
            m_interface_cvar = sdk::find_validated_console_variable(m_name);
            return;
        }

        m_cvar = sdk::find_cvar_cached(m_module, m_name);

        if (m_cvar == nullptr && (!m_interface_fallback_attempted ||
            (sdk::mafia::uses_ue544_discovery() && sdk::mafia::supports_interface_fallback(m_name)))) {
            m_interface_fallback_attempted = true;
            m_interface_cvar = sdk::find_validated_console_variable(m_name);
        }
    }
}

void CVarManager::CVarStandard::draw_ui() try {
    ZoneScopedN(__FUNCTION__);

    auto* cvar = m_cvar != nullptr && *m_cvar != nullptr ? *m_cvar : m_interface_cvar;

    if (cvar == nullptr) {
        ImGui::TextWrapped("Failed to find cvar: %s", utility::narrow(m_name).c_str());
        return;
    }
    const auto narrow_name = utility::narrow(m_name);
    
    switch (m_type) {
    case Type::BOOL: {
        auto value = (bool)(m_frozen ? m_frozen_int_value : cvar->GetInt());

        if (ImGui::Checkbox(narrow_name.c_str(), &value)) {
            m_frozen_int_value = clamp_int_value((int)value);
            m_setter_unavailable = false;
            CVarManager::record_global_change(m_name, std::to_wstring(m_frozen_int_value), "standard_ui");
            save_internal(cvars_standard_txt_name.data());

            const auto request = begin_ui_write(static_cast<int>(value));
            GameThreadWorker::get().enqueue([sft = std::static_pointer_cast<CVarStandard>(shared_from_this()), cvar, value, request]() {
                try {
                    const auto callable = cvar->Set(std::to_wstring((int)value).c_str());
                    sft->finish_ui_write(request, callable);
                    if (callable) {
                        sft->m_setter_unavailable = false;
                    } else {
                        sft->m_setter_unavailable = true;
                        spdlog::warn("Setter unavailable for cvar: {}", utility::narrow(sft->get_name()));
                    }
                } catch (...) {
                    sft->finish_ui_write(request, false);
                    spdlog::error("Failed to set cvar: {}", utility::narrow(sft->get_name()));
                }
            });
        }
        break;
    }
    case Type::INT: {
        auto value = m_frozen ? m_frozen_int_value : cvar->GetInt();

        if (ImGui::SliderInt(narrow_name.c_str(), &value, m_min_int_value, effective_max_int_value())) {
            value = clamp_int_value(value);
            m_frozen_int_value = value;
            m_setter_unavailable = false;
            CVarManager::record_global_change(m_name, std::to_wstring(value), "standard_ui");
            save_internal(cvars_standard_txt_name.data());

            const auto request = begin_ui_write(value);
            GameThreadWorker::get().enqueue([sft = std::static_pointer_cast<CVarStandard>(shared_from_this()), cvar, value, request]() {
                try {
                    const auto callable = cvar->Set(std::to_wstring(value).c_str());
                    sft->finish_ui_write(request, callable);
                    if (callable) {
                        sft->m_setter_unavailable = false;
                    } else {
                        sft->m_setter_unavailable = true;
                        spdlog::warn("Setter unavailable for cvar: {}", utility::narrow(sft->get_name()));
                    }
                } catch(...) {
                    sft->finish_ui_write(request, false);
                    spdlog::error("Failed to set cvar: {}", utility::narrow(sft->get_name()));
                }
            });
        }
        break;
    }
    case Type::FLOAT: {
        auto value = m_frozen ? m_frozen_float_value : cvar->GetFloat();

        if (ImGui::SliderFloat(narrow_name.c_str(), &value, m_min_float_value, m_max_float_value)) {
            value = clamp_float_value(value);
            m_frozen_float_value = value;
            m_setter_unavailable = false;
            CVarManager::record_global_change(m_name, std::to_wstring(value), "standard_ui");
            save_internal(cvars_standard_txt_name.data());

            const auto request = begin_ui_write(value);
            GameThreadWorker::get().enqueue([sft = std::static_pointer_cast<CVarStandard>(shared_from_this()), cvar, value, request]() {
                try {
                    const auto callable = cvar->Set(std::to_wstring(value).c_str());
                    sft->finish_ui_write(request, callable);
                    if (callable) {
                        sft->m_setter_unavailable = false;
                    } else {
                        sft->m_setter_unavailable = true;
                        spdlog::warn("Setter unavailable for cvar: {}", utility::narrow(sft->get_name()));
                    }
                } catch(...) {
                    sft->finish_ui_write(request, false);
                    spdlog::error("Failed to set cvar: {}", utility::narrow(sft->get_name()));
                }
            });
        }
        break;
    }
    default:
        ImGui::TextWrapped("Unimplemented cvar type: %s", utility::narrow(m_name).c_str());
        break;
    };
} catch(...) {
    ImGui::TextWrapped("Failed to read cvar: %s", utility::narrow(m_name).c_str());
}

void CVarManager::CVarData::load(bool set_defaults) {
    ZoneScopedN(__FUNCTION__);

    load_internal(cvars_data_txt_name.data(), set_defaults);
}

void CVarManager::CVarData::load_from_config(const utility::Config& cfg, bool set_defaults) {
    ZoneScopedN(__FUNCTION__);

    load_from_config_internal(cfg, set_defaults);
}

void CVarManager::CVarData::save() {
    ZoneScopedN(__FUNCTION__);

    if (!m_cvar_data && m_interface_cvar == nullptr) {
        return;
    }

    if (m_interface_cvar != nullptr) {
        switch (m_type) {
        case Type::BOOL:
        case Type::INT:
            m_frozen_int_value = m_interface_cvar->GetInt();
            break;
        case Type::FLOAT:
            m_frozen_float_value = m_interface_cvar->GetFloat();
            break;
        default:
            break;
        }

        save_internal(cvars_data_txt_name.data());
        return;
    }

    // Points to the same thing, just different data internally.
    auto cvar_int = m_cvar_data->get<int>();
    auto cvar_float = m_cvar_data->get<float>();

    if (cvar_int == nullptr) {
        return;
    }

    switch (m_type) {
    case Type::BOOL:
        m_frozen_int_value = cvar_int->get();
        break;
    case Type::INT:
        m_frozen_int_value = cvar_int->get();
        break;
    case Type::FLOAT:
        m_frozen_float_value = cvar_float->get();
        break;
    default:
        break;
    };

    save_internal(cvars_data_txt_name.data());
}

void CVarManager::CVarData::freeze() {
    ZoneScopedN(__FUNCTION__);

    if (!m_frozen || m_setter_unavailable) {
        return;
    }

    if (!m_cvar_data && m_interface_cvar == nullptr) {
        return;
    }

    if (!m_ever_frozen) {
        m_ever_frozen = true;
        SPDLOG_INFO("[CVarManager] (Data) First time freezing \"{}\"...", utility::narrow(m_name));
    }

    if (m_interface_cvar != nullptr) {
        bool needs_set = false;
        std::wstring value{};

        switch (m_type) {
        case Type::BOOL:
        case Type::INT:
            needs_set = m_interface_cvar->GetInt() != m_frozen_int_value;
            value = std::to_wstring(m_frozen_int_value);
            break;
        case Type::FLOAT:
            needs_set = m_interface_cvar->GetFloat() != m_frozen_float_value;
            value = std::to_wstring(m_frozen_float_value);
            break;
        default:
            break;
        }

        if (needs_set) {
            const auto start = std::chrono::steady_clock::now();
            const auto ok = m_interface_cvar->Set(value.c_str());
            const auto elapsed_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();

            if (!ok || elapsed_ms > 250) {
                m_setter_unavailable = true;
                SPDLOG_WARN(
                    "[CVarManager] Disabling validated interface freeze enforcement for {} (ok={}, elapsed={}ms)",
                    utility::narrow(m_name), ok, elapsed_ms);
            }
        }

        return;
    }

    // Points to the same thing, just different data internally.
    auto cvar_int = m_cvar_data->get<int>();
    auto cvar_float = m_cvar_data->get<float>();

    if (cvar_int == nullptr) {
        return;
    }

    switch (m_type) {
    case Type::BOOL:
        cvar_int->set(m_frozen_int_value);
        break;
    case Type::INT:
        cvar_int->set(m_frozen_int_value);
        break;
    case Type::FLOAT:
        cvar_float->set(m_frozen_float_value);
        break;
    default:
        break;
    };
}

void CVarManager::CVarData::update() {
    ZoneScopedN(__FUNCTION__);

    if (!m_cvar_data && m_interface_cvar == nullptr) {
        if (update_satisfactory_interface(m_interface_cvar)) { return; }
        if (is_stalker2_ue55_current_game_for_cvars() || sdk::should_use_ue57_console_manager_interface()) {
            m_interface_fallback_attempted = true;
            m_interface_cvar = sdk::find_validated_console_variable(m_name);
            return;
        }

        m_cvar_data = sdk::find_cvar_data_cached(m_module, m_name);

        if (!m_cvar_data && (!m_interface_fallback_attempted ||
            (sdk::mafia::uses_ue544_discovery() && sdk::mafia::supports_interface_fallback(m_name)))) {
            m_interface_fallback_attempted = true;
            m_interface_cvar = sdk::find_validated_console_variable(m_name);
        }
    }
}

void CVarManager::CVarData::draw_ui() try {
    ZoneScopedN(__FUNCTION__);

    if (!m_cvar_data && m_interface_cvar == nullptr) {
        ImGui::TextWrapped("Failed to find cvar data: %s", utility::narrow(m_name).c_str());
        return;
    }

    if (m_interface_cvar != nullptr) {
        const auto narrow_name = utility::narrow(m_name);
        const auto set_value = [this](double requested, std::wstring value) {
            m_setter_unavailable = false;
            auto* cvar = m_interface_cvar;
            const auto request = begin_ui_write(requested);

            GameThreadWorker::get().enqueue(
                [sft = std::static_pointer_cast<CVarData>(shared_from_this()), cvar, value = std::move(value), request]() {
                    try {
                        const auto callable = cvar->Set(value.c_str());
                        sft->finish_ui_write(request, callable);
                        if (!callable) {
                            sft->m_setter_unavailable = true;
                            SPDLOG_WARN("Validated CVar interface Set failed for {}", utility::narrow(sft->get_name()));
                        }
                    } catch (...) {
                        sft->finish_ui_write(request, false);
                        sft->m_setter_unavailable = true;
                        SPDLOG_ERROR("Validated CVar interface Set threw for {}", utility::narrow(sft->get_name()));
                    }
                });
        };

        switch (m_type) {
        case Type::BOOL: {
            auto value = static_cast<bool>(m_interface_cvar->GetInt());

            if (ImGui::Checkbox(narrow_name.c_str(), &value)) {
                m_frozen_int_value = static_cast<int>(value);
                CVarManager::record_global_change(m_name, std::to_wstring(m_frozen_int_value), "data_ue55_interface_ui");
                save_internal(cvars_data_txt_name.data());
                set_value(m_frozen_int_value, std::to_wstring(m_frozen_int_value));
            }
            break;
        }
        case Type::INT: {
            auto value = m_interface_cvar->GetInt();

            if (ImGui::SliderInt(narrow_name.c_str(), &value, m_min_int_value, effective_max_int_value())) {
                m_frozen_int_value = clamp_int_value(value);
                CVarManager::record_global_change(m_name, std::to_wstring(m_frozen_int_value), "data_ue55_interface_ui");
                save_internal(cvars_data_txt_name.data());
                set_value(m_frozen_int_value, std::to_wstring(m_frozen_int_value));
            }
            break;
        }
        case Type::FLOAT: {
            auto value = m_interface_cvar->GetFloat();

            if (ImGui::SliderFloat(narrow_name.c_str(), &value, m_min_float_value, m_max_float_value)) {
                m_frozen_float_value = clamp_float_value(value);
                CVarManager::record_global_change(m_name, std::to_wstring(m_frozen_float_value), "data_ue55_interface_ui");
                save_internal(cvars_data_txt_name.data());
                set_value(m_frozen_float_value, std::to_wstring(m_frozen_float_value));
            }
            break;
        }
        default:
            ImGui::TextWrapped("Unimplemented cvar type: %s", narrow_name.c_str());
            break;
        }

        return;
    }

    // Points to the same thing, just different data internally.
    auto cvar_int = m_cvar_data->get<int>();
    auto cvar_float = m_cvar_data->get<float>();

    if (cvar_int == nullptr) {
        ImGui::TextWrapped("Failed to read cvar data: %s", utility::narrow(m_name).c_str());
        return;
    }

    const auto narrow_name = utility::narrow(m_name);

    switch (m_type) {
    case Type::BOOL: {
        auto value = (bool)cvar_int->get();

        if (ImGui::Checkbox(narrow_name.c_str(), &value)) {
            const auto request = begin_ui_write(static_cast<int>(value));
            const auto callable = cvar_int->set((int)value); // no need to run on game thread, direct access
            finish_ui_write(request, callable);
            CVarManager::record_global_change(m_name, std::to_wstring((int)value), "data_ui");
            this->save();
        }
        break;
    }
    case Type::INT: {
        auto value = cvar_int->get();

        if (ImGui::SliderInt(narrow_name.c_str(), &value, m_min_int_value, m_max_int_value)) {
            const auto request = begin_ui_write(value);
            const auto callable = cvar_int->set(value); // no need to run on game thread, direct access
            finish_ui_write(request, callable);
            CVarManager::record_global_change(m_name, std::to_wstring(value), "data_ui");
            this->save();
        }
        break;
    }
    case Type::FLOAT: {
        auto value = cvar_float->get();

        if (ImGui::SliderFloat(narrow_name.c_str(), &value, m_min_float_value, m_max_float_value)) {
            const auto request = begin_ui_write(value);
            const auto callable = cvar_float->set(value); // no need to run on game thread, direct access
            finish_ui_write(request, callable);
            CVarManager::record_global_change(m_name, std::to_wstring(value), "data_ui");
            this->save();
        }
        break;
    }
    default:
        ImGui::TextWrapped("Unimplemented cvar type: %s", narrow_name.c_str());
        break;
    }
} catch (...) {
    ImGui::TextWrapped("Failed to read cvar data: %s", utility::narrow(m_name).c_str());
}

static inline void trim(std::string &s) {
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), [](unsigned char ch) {
        return !std::isspace(ch);
    }));

    s.erase(std::find_if(s.rbegin(), s.rend(), [](unsigned char ch) {
        return !std::isspace(ch);
    }).base(), s.end());
}

void CVarManager::execute_console_script(sdk::UGameEngine* engine, const std::string& filename) {
    ZoneScopedN(__FUNCTION__);

    if (engine == nullptr) {
        spdlog::error("[execute_console_script] engine is null");
        return;
    }

    spdlog::info("[execute_console_script] Loading {}...", filename);

    const auto cscript_txt = Framework::get_persistent_dir(filename);

    if (!std::filesystem::exists(cscript_txt)) {
        return;
    }

    std::ifstream cscript_file(utility::widen(cscript_txt.string()));

    if (!cscript_file) {
        spdlog::error("[execute_console_script] Failed to open file {}...", filename);
        return;
    }

    for (std::string line{}; getline(cscript_file, line); ) {
        trim(line);

        // handle comments
        if (line.starts_with('#') || line.starts_with(';')) {
            continue;
        }

        if (line.contains('#')) {
            line = line.substr(0, line.find_first_of('#'));
            trim(line);
        }

        if (line.contains(';')) {
            line = line.substr(0, line.find_first_of(';'));
            trim(line);
        }

        if (line.length() == 0) {
            continue;
        }

        spdlog::debug("[execute_console_script] Attempting to execute \"{}\"", line);
        CVarManager::record_global_command(line, "console_script");
        engine->exec(utility::widen(line));
    }

    spdlog::debug("[execute_console_script] done");
}
