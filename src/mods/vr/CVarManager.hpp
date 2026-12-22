#pragma once

#include <array>
#include <chrono>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <utility/Config.hpp>
#include <sdk/CVar.hpp>

#include "../../Mod.hpp"
#include "AutoResPolicy.hpp"
#include "CVarDiagnostics.hpp"
#include "CVarExistingPriority.hpp"
#include "Stalker2NativePolicy.hpp"
#include "SatisfactoryModular.hpp"

// For UE cvars.
class CVarManager final : public ModComponent {
public:
    CVarManager();
    virtual ~CVarManager();

    void on_pre_engine_tick(sdk::UGameEngine* engine, float delta) override;
    void on_draw_ui() override;
    void on_frame() override;
    void display_console();
    void on_config_load(const utility::Config& cfg, bool set_defaults) override;

    void dump_commands();
    void spawn_console();
    void process_stalker2_sharpen_priority();

    void execute_console_script(sdk::UGameEngine* engine, const std::string& filename);

    // Automatic resolution's game-thread actuators (VR_AutoRes; AutoResActuators.cpp). The present thread sets the
    // targets, the next engine ticks carry them out and report back.
    // active: the controller runs, so the game's upscaler is looked for (the whole session, AutoResPolicy.hpp
    // UpscalerProbe).
    void set_autores_active(bool active) { m_autores_active.store(active); }
    void set_autores_sp(int percent) { m_autores_sp_target.store(percent); }
    void set_autores_upscaler(int steps) { m_autores_upscaler_target.store(steps); }
    // The DLSS floor (uevr::autores::UpscalerFloor): how far the upscaler steps may go.
    void set_autores_upscaler_floor(int floor) { m_autores_upscaler_floor.store(floor); }

    struct AutoResReport {
        int sp_percent{100};    // of the game's own screen percentage
        int upscaler_steps{0};  // quality modes below the game's own
        int upscaler_max_steps{-1}; // how many the game's own mode leaves above the floor (-1: not known yet)
        int sp_max_steps{uevr::autores::SP_STEPS}; // SP_STEPS_TEMPORAL with a temporal upscaler
        // Now, not for good: SP is out while DLSS sets the input resolution, the upscaler while none is found (yet).
        bool sp_unavailable{false};
        bool upscaler_unavailable{false};
        int upscaler_kind{-1}; // uevr::autores::Upscaler
    };

    AutoResReport get_autores_report() const {
        const auto kind = (uevr::autores::Upscaler)m_autores_upscaler_kind.load();
        const auto dlss = kind == uevr::autores::Upscaler::dlss_mode || kind == uevr::autores::Upscaler::dlss_quality;
        return AutoResReport{m_autores_sp_applied.load(), m_autores_upscaler_applied.load(), m_autores_upscaler_max_steps.load(),
            m_autores_sp_max_steps.load(), m_autores_sp_unavailable.load() || dlss, m_autores_upscaler_unavailable.load() || !dlss,
            (int)kind};
    }

    // A cvar an actuator moves away from the game's own value and puts back.
    struct AutoResCVar {
        const wchar_t* name{};
        bool is_int{false};
        sdk::IConsoleVariable* cvar{nullptr};
        uint32_t lookups{0};
        std::chrono::steady_clock::time_point next_lookup{};
        std::optional<float> base{};    // the game's own value
        std::optional<float> written{}; // ours, while it is moved
        uint32_t priority{0};           // the Set priority it took
        uint32_t taken_back{0};         // the game put its own value back, within 30 s of the last time
        std::chrono::steady_clock::time_point last_taken_back{};
    };

    // The UE5 DLSS plugin's Blueprint library (UDLSSLibrary): its modes ranked by their optimal screen percentage.
    struct AutoResDlssMode {
        void* library{nullptr};  // sdk::UClass*
        void* get_mode{nullptr}; // sdk::UFunction*
        void* set_mode{nullptr};
        void* get_info{nullptr};
        void* get_supported{nullptr};
        bool incomplete{false};
        uint32_t lookups{0};
        std::chrono::steady_clock::time_point next_lookup{}; // the class is looked for again a minute after a miss
        std::optional<uint8_t> base{};
        std::optional<uint8_t> written{};
        std::vector<uint8_t> lower{}; // modes rendering fewer pixels than the input does now, down to the floor
        std::vector<float> lower_percent{}; // their optimal screen percentages, set with them
        int ranked_floor{-1};         // the floor lower was ranked for
    };

    struct ChangeSnapshot {
        uint64_t counter{};
        std::string name{};
        std::string value{};
        std::string source{};
    };

    ChangeSnapshot get_change_snapshot() const;
    uint64_t get_change_counter() const;
    void request_diagnostic_snapshot() { m_diagnostic_snapshot_requested.store(true, std::memory_order_release); }
    nlohmann::json get_diagnostic_snapshot() const;
    uint64_t diagnostic_snapshot_revision() const { return m_diagnostic_snapshot_revision.load(std::memory_order_acquire); }
    static void record_global_change(std::wstring_view name, std::wstring_view value, std::string_view source);
    static void record_global_command(std::string_view command, std::string_view source);

    bool is_hzbo_frozen_and_enabled() const {
        if (m_hzbo == nullptr) {
            return false;
        }

        return m_hzbo->is_frozen() && m_hzbo->get_frozen_int_value() == 1;
    }

public:
    class CVar : public std::enable_shared_from_this<CVar> {
    public:
        enum class Type {
            BOOL,
            INT,
            FLOAT
        };

    public:
        CVar(const std::wstring& module, const std::wstring& name, Type type, int min_value, int max_value) 
            : m_module{module}
            , m_name{name}
            , m_type{type}
            , m_min_int_value{min_value}
            , m_max_int_value{max_value}
        {
        }

        CVar(const std::wstring& module, const std::wstring& name, Type type, float min_value, float max_value) 
            : m_module{module}
            , m_name{name}
            , m_type{type}
            , m_min_float_value{min_value}
            , m_max_float_value{max_value}
        {
        }

        virtual ~CVar() = default;

        virtual void load(bool set_defaults) = 0;
        virtual void load_from_config(const utility::Config& cfg, bool set_defaults) = 0;
        virtual void save() = 0;
        virtual void freeze() = 0;
        virtual void update() = 0;
        virtual void draw_ui() = 0;
        virtual std::optional<double> read_diagnostic_value() = 0;
        uevr::cvar_diagnostics::WriteObservation get_write_observation() const;
        void poll_write_observation(int64_t now_ms);
        void draw_write_observation() const;
        void draw_existing_priority_action();

        struct PriorityAction {
            uint64_t attempt{};
            uint64_t edit{};
            uevr::cvar_existing_priority::Result result{};
        };
        PriorityAction get_priority_action() const;

        void unfreeze() {
            m_frozen = false;
            cancel_existing_priority_action();
        }

        void cancel_existing_priority_action() {
            std::scoped_lock lock{m_write_observation_mutex};
            if (m_priority_action.result.state == uevr::cvar_existing_priority::State::queued) {
                m_priority_action.result.state = uevr::cvar_existing_priority::State::stale_request;
            }
        }

        bool is_frozen() const {
            return m_frozen;
        }

        std::string get_key_name();

        const auto& get_name() {
            return m_name;
        }

        const auto& get_module() {
            return m_module;
        }

        auto get_type() const {
            return m_type;
        }

        int get_frozen_int_value() const {
            return m_frozen_int_value;
        }

        float get_frozen_float_value() const {
            return m_frozen_float_value;
        }

    protected:
        void queue_existing_priority_action(const uevr::cvar_diagnostics::WriteObservation& edit);
        bool update_satisfactory_interface(sdk::IConsoleVariable*& variable);
        uint64_t begin_ui_write(double requested);
        void finish_ui_write(uint64_t request_id, bool callable);
        void load_internal(const std::string& filename, bool set_defaults);
        void load_from_config_internal(const utility::Config& cfg, bool set_defaults);
        void save_internal(const std::string& filename);
        int clamp_int_value(int value) const;
        float clamp_float_value(float value) const;
        int effective_max_int_value() const;

        std::wstring m_module{};
        std::wstring m_name{};
        Type m_type{};

        union {
            int m_frozen_int_value{};
            float m_frozen_float_value;
        };

        union {
            int m_min_int_value{};
            float m_min_float_value;
        };

        union {
            int m_max_int_value{};
            float m_max_float_value;
        };

        bool m_frozen{false};
        bool m_ever_frozen{false};
        uevr::satisfactory::ConsoleRetry m_satisfactory_interface_retry{};
        mutable std::mutex m_write_observation_mutex{};
        uevr::cvar_diagnostics::WriteObservation m_write_observation{};
        PriorityAction m_priority_action{};
    };

    class CVarStandard : public CVar {
    public:
        CVarStandard(const std::wstring& module, const std::wstring& name, Type type, int min_value, int max_value) 
            : CVar{module, name, type, min_value, max_value}
        {
        }

        CVarStandard(const std::wstring& module, const std::wstring& name, Type type, float min_value, float max_value)
            : CVar{module, name, type, min_value, max_value}
        {
        }

        void load(bool set_defaults) override;
        void load_from_config(const utility::Config& cfg, bool set_defaults) override;
        void save() override;
        void freeze() override;
        void update() override;
        void draw_ui() override;
        std::optional<double> read_diagnostic_value() override;

    protected:
        std::wstring m_frozen_value{};
        sdk::IConsoleVariable** m_cvar{nullptr};
        sdk::IConsoleVariable* m_interface_cvar{nullptr};
        bool m_interface_fallback_attempted{false};
        bool m_setter_unavailable{false};
    };

    class CVarData : public CVar {
    public:
        CVarData(const std::wstring& module, const std::wstring& name, Type type, int min_value, int max_value)
            : CVar{module, name, type, min_value, max_value}
        {
        }
        CVarData(const std::wstring& module, const std::wstring& name, Type type, float min_value, float max_value)
            : CVar{module, name, type, min_value, max_value}
        {
        }

        void load(bool set_defaults) override;
        void load_from_config(const utility::Config& cfg, bool set_defaults) override;
        void save() override;
        void freeze() override;
        void update() override;
        void draw_ui() override;
        std::optional<double> read_diagnostic_value() override;

    protected:
        std::optional<sdk::ConsoleVariableDataWrapper> m_cvar_data;
        sdk::IConsoleVariable* m_interface_cvar{nullptr};
        bool m_interface_fallback_attempted{false};
        bool m_setter_unavailable{false};
    };

private:
    void refresh_frozen_cvar_state();
    void process_diagnostics();

    static inline std::atomic_bool s_pending_ui_readbacks{false};
    std::atomic_bool m_diagnostic_snapshot_requested{false};
    std::atomic<uint64_t> m_diagnostic_snapshot_revision{0};
    mutable std::mutex m_diagnostic_snapshot_mutex{};
    nlohmann::json m_diagnostic_snapshot = {{"sampled", false}};

    std::vector<std::shared_ptr<CVar>> m_displayed_cvars{};
    std::vector<std::shared_ptr<CVar>> m_all_cvars{}; // ones the user can manually add to cvars.txt'
    uevr::stalker2_native::SharpenPriority m_stalker2_sharpen_priority{};

    std::shared_ptr<CVar> m_hzbo{};

    struct AutoComplete {
        sdk::IConsoleObject* object;
        std::string name;
        std::string current_value;
        std::string description;
    };

    struct {
        std::array<char, 256> input_buffer{};
        std::vector<std::string> history{};
        std::string last_parsed_name{};
        std::string last_parsed_buffer{};
        //std::string last_autocomplete_string{};
        std::recursive_mutex autocomplete_mutex{};
        std::vector<AutoComplete> autocomplete{};
        size_t history_index{0};
    } m_console;
    
    bool m_wants_display_console{false};
    bool m_native_console_spawned{false};
    bool m_should_execute_console_script{false};
    bool m_has_frozen_cvars{false};
    bool m_needs_full_refresh{true};
    bool m_cvar_ui_open_this_frame{false};
    bool m_ue51_fsr3_runtime_cvars_done{false};
    int m_ue51_fsr3_runtime_cvar_attempts{0};
    bool m_stalker2_deepdvc_runtime_cvars_done{false};
    int m_stalker2_deepdvc_runtime_cvar_attempts{0};
    bool m_aphelion_framegen_runtime_cvars_done{false};
    int m_aphelion_framegen_runtime_cvar_attempts{0};
    bool m_windrose_shadow_runtime_cvars_done{false};
    int m_windrose_shadow_runtime_cvar_attempts{0};

    // VR_NativeStereoFixDisableFrameGeneration / VR_NativeStereoFixWholeSkyCapture: the values of the cvars held at 0
    // while the Native Stereo Fix is on, from before they were (put back when it is off), one entry per name in
    // enforce_native_stereo_fix_cvars().
    void enforce_native_stereo_fix_cvars();
    std::array<std::optional<int>, 4> m_nsf_held_cvar_originals{};
    std::array<uint32_t, 4> m_nsf_held_cvar_forced_count{};
    std::array<bool, 4> m_nsf_held_cvar_refused{}; // Set() left the value unchanged: not retried
    std::chrono::steady_clock::time_point m_next_nsf_held_cvar_check{};

    // VR_AutoRes: see AutoResActuators.cpp.
    void process_autores(sdk::UGameEngine* engine);
    void probe_autores_upscaler(sdk::UGameEngine* engine);
    uevr::autores::ProbeReading read_autores_upscaler(sdk::UGameEngine* engine, std::string& seen);
    void restore_autores_upscalers(sdk::UGameEngine* engine);
    void put_back_dlss_mode(sdk::UGameEngine* engine);
    bool rank_autores_dlss_modes(sdk::UGameEngine* engine, uint8_t current);
    void check_autores_temporal_upscale();
    void log_autores_dynamic_resolution();
    void probe_autores_upscaler_soon();
    void process_autores_sp();
    void process_autores_dlss_quality();
    void process_autores_dlss_mode(sdk::UGameEngine* engine);
    std::atomic<bool> m_autores_active{false};
    std::atomic<int> m_autores_sp_target{100};
    std::atomic<int> m_autores_upscaler_kind{-1}; // uevr::autores::Upscaler, m_autores_probe's kind
    std::atomic<int> m_autores_upscaler_target{0};
    std::atomic<int> m_autores_upscaler_floor{0};
    std::atomic<int> m_autores_sp_max_steps{uevr::autores::SP_STEPS};
    int m_autores_floor_processed{0};
    int m_autores_temporal_seen{-1}; // -1 not read yet, 0 no, 1 a temporal upscaler
    bool m_autores_dynamic_resolution_logged{false};
    // The probe's state is the game thread's (process_autores).
    uevr::autores::UpscalerProbe m_autores_probe{};
    std::chrono::steady_clock::time_point m_autores_probe_started{};
    std::chrono::steady_clock::time_point m_autores_probe_next{};
    std::chrono::steady_clock::time_point m_autores_probe_last{};
    bool m_autores_probe_failed{false};
    bool m_autores_was_active{false};
    int m_autores_kind_processed{-1};
    std::atomic<int> m_autores_sp_applied{100};
    std::atomic<int> m_autores_upscaler_applied{0};
    std::atomic<int> m_autores_upscaler_max_steps{-1};
    // For good: the actuator itself failed (cvar missing, the game keeps its own value, SetDLSSMode doesn't take).
    std::atomic<bool> m_autores_sp_unavailable{false};
    std::atomic<bool> m_autores_upscaler_unavailable{false};
    int m_autores_sp_processed{100};
    int m_autores_upscaler_processed{0};
    std::chrono::steady_clock::time_point m_autores_next_check{};
    AutoResCVar m_autores_sp{L"r.ScreenPercentage"};
    AutoResCVar m_autores_resize_method{L"r.SceneRenderTargetResizeMethod", true};
    AutoResCVar m_autores_dlss_quality{L"r.NGX.DLSS.Quality", true};
    AutoResCVar m_autores_dlss_enable{L"r.NGX.DLSS.Enable", true};
    // r.ScreenPercentage as the DLSS mode step sets it (its own base and priority, apart from the SP steps').
    AutoResCVar m_autores_dlss_sp{L"r.ScreenPercentage"};
    AutoResCVar m_autores_aa_method{L"r.AntiAliasingMethod", true};
    AutoResCVar m_autores_taa_upsampling{L"r.TemporalAA.Upsampling", true};
    AutoResDlssMode m_autores_dlss_mode{};

    // VR_GameHUDCharacterCutouts: see enforce_game_hud_character_cutouts().
    void enforce_game_hud_character_cutouts(sdk::UGameEngine* engine);
    std::chrono::steady_clock::time_point m_next_hud_cutout_check{};
    std::optional<int32_t> m_hud_cutout_original{}; // the game's value while UEVR holds it at 0
    uint32_t m_hud_cutout_sets{0};
    bool m_hud_cutout_unrecognised_logged{false};
    std::chrono::steady_clock::time_point m_hud_cutout_unrecognised_since{};
    const char* m_hud_cutout_per_eye_off_why{nullptr}; // "Cut out for each eye" hidden for the session: the first cause

    // VR_MopicForceWindowedFullscreen: see enforce_mopic_windowed_fullscreen().
    void enforce_mopic_windowed_fullscreen(sdk::UGameEngine* engine);
    std::chrono::steady_clock::time_point m_next_mopic_fullscreen_check{};
    bool m_mopic_windowed_fullscreen_request_pending{false};
    uint32_t m_mopic_windowed_fullscreen_requests{0};
    uint32_t m_mopic_windowed_fullscreen_failed_requests{0}; // in a row
    uint32_t m_mopic_windowed_fullscreen_give_ups{0};
    uint32_t m_mopic_fullscreen_mode_cvar_sets{0};
    uint32_t m_mopic_settings_mode_sets{0};

    static inline std::mutex s_change_mutex{};
    static inline std::atomic_uint64_t s_change_counter{};
    static inline ChangeSnapshot s_change_snapshot{};

    static inline std::vector<std::shared_ptr<CVarStandard>> s_default_standard_cvars {
        // Bools
        std::make_unique<CVarStandard>(L"Renderer", L"r.HZBOcclusion", CVar::Type::BOOL, 0, 1),
        std::make_unique<CVarStandard>(L"Renderer", L"r.SSGI.Enable", CVar::Type::BOOL, 0, 1),
        std::make_unique<CVarStandard>(L"Renderer", L"r.Shadow.Virtual.Enable", CVar::Type::BOOL, 0, 1),
        std::make_unique<CVarStandard>(L"Renderer", L"r.TranslucentLightingVolume", CVar::Type::BOOL, 0, 1),

        // Ints
        std::make_unique<CVarStandard>(L"Renderer", L"r.DefaultFeature.AntiAliasing", CVar::Type::INT, 0, 2),
        std::make_unique<CVarStandard>(L"Renderer", L"r.DefaultFeature.AmbientOcclusion", CVar::Type::INT, 0, 2),
        std::make_unique<CVarStandard>(L"Renderer", L"r.TemporalAA.Algorithm", CVar::Type::INT, 0, 1),
        std::make_unique<CVarStandard>(L"Renderer", L"r.TemporalAA.Upsampling", CVar::Type::INT, 0, 1),
        std::make_unique<CVarStandard>(L"Renderer", L"r.PostProcessing.PropagateAlpha", CVar::Type::INT, 0, 2),
        // Registered in Core; preserve the engine/game default until configured.
        std::make_unique<CVarStandard>(L"Core", L"r.MaxAnisotropy", CVar::Type::INT, 1, 16),
        std::make_unique<CVarStandard>(L"Renderer", L"r.Upscale.Quality", CVar::Type::INT, 0, 5),
        std::make_unique<CVarStandard>(L"Renderer", L"r.LightCulling.Quality", CVar::Type::INT, 0, 2),
        std::make_unique<CVarStandard>(L"Renderer", L"r.SubsurfaceScattering", CVar::Type::INT, 0, 2),
        
        // Floats
        std::make_unique<CVarStandard>(L"Renderer", L"r.Upscale.Softness", CVar::Type::FLOAT, 0.0f, 1.0f),
        std::make_unique<CVarStandard>(L"Core", L"r.ScreenPercentage", CVar::Type::FLOAT, 10.0f, 150.0f),
    };

    static inline std::vector<std::shared_ptr<CVarData>> s_default_data_cvars {
        // Bools
        std::make_unique<CVarData>(L"Engine", L"r.OneFrameThreadLag", CVar::Type::BOOL, 0, 1),
        std::make_unique<CVarData>(L"Engine", L"r.AllowOcclusionQueries", CVar::Type::BOOL, 0, 1),
        std::make_unique<CVarData>(L"Engine", L"r.VolumetricCloud", CVar::Type::BOOL, 0, 1),

        // Ints
        std::make_unique<CVarData>(L"Engine", L"r.AmbientOcclusionLevels", CVar::Type::INT, 0, 4),
        std::make_unique<CVarData>(L"Engine", L"r.DepthOfFieldQuality", CVar::Type::INT, 0, 2),
        std::make_unique<CVarData>(L"Engine", L"r.MotionBlurQuality", CVar::Type::INT, 0, 4),
        std::make_unique<CVarData>(L"Engine", L"r.SceneColorFringeQuality", CVar::Type::INT, 0, 1),

        // Floats
        std::make_unique<CVarData>(L"Engine", L"r.MotionBlur.Max", CVar::Type::FLOAT, -1.0f, 100.0f),
        std::make_unique<CVarData>(L"Engine", L"r.SceneColorFringe.Max", CVar::Type::FLOAT, -1.0f, 100.0f),
        std::make_unique<CVarData>(L"Renderer", L"r.Color.Min", CVar::Type::FLOAT, -1.0f, 1.0f),
        std::make_unique<CVarData>(L"Renderer", L"r.Color.Mid", CVar::Type::FLOAT, 0.0f, 1.0f),
        std::make_unique<CVarData>(L"Renderer", L"r.Color.Max", CVar::Type::FLOAT, -1.0f, 2.0f),
        std::make_unique<CVarData>(L"Renderer", L"r.Tonemapper.Sharpen", CVar::Type::FLOAT, 0.0f, 10.0f),
        std::make_unique<CVarData>(L"Renderer", L"r.TonemapperGamma", CVar::Type::FLOAT, -5.0f, 5.0f),
    };
};
