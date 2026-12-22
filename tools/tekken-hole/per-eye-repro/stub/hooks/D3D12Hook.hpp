#pragma once
// Repro stand-in for UEVR's D3D12Hook (only what mods/vr/HudCutoutPerEye.cpp uses). The repro calls the feeds that
// UEVR's own D3D12 hooks call (pipeline / DSV creation, SetPipelineState, ExecuteCommandLists) itself.
#include <d3d12.h>

class D3D12Hook {
public:
    ID3D12Device4* m_device{};
    ID3D12Device4* get_device() const { return m_device; }
    bool hook_execute_command_lists(ID3D12CommandQueue*) { return true; }

    class InternalExecuteScope {
    public:
        InternalExecuteScope() noexcept;
        ~InternalExecuteScope();
    };
};
