#pragma once
// Repro stand-in for UEVR's Framework (only what mods/vr/HudCutoutPerEye.cpp uses).
#include <filesystem>
#include <memory>

#include "hooks/D3D12Hook.hpp"

class Framework {
public:
    std::unique_ptr<D3D12Hook> m_d3d12_hook{std::make_unique<D3D12Hook>()};
    auto& get_d3d12_hook() const { return m_d3d12_hook; }
    static std::filesystem::path get_persistent_dir();
};

extern std::unique_ptr<Framework> g_framework;
