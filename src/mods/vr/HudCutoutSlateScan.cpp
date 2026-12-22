// HUD character cut-outs "Cut out for each eye", part 1: see HudCutoutSlateScan.hpp.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <ctime>
#include <intrin.h>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <spdlog/spdlog.h>
#include <wrl/client.h>

#include "HudCutoutDxilReflect.hpp"
#include "HudCutoutSlateScan.hpp"
#include "shaders/hud_cutout_slate_reset_cs.h"  // fxc of shaders/hud_cutout_slate_scan.hlsl (commands there)
#include "shaders/hud_cutout_slate_scan_cs.h"

namespace hud_cutout_slate_scan {
namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;

constexpr size_t MAX_ROOT = 64;
// $Globals of TEKKEN 8's Slate pixel shaders: root CBV 2 (measured 2026-12-04). The Slate pipelines' root signatures are
// made at the engine's start-up, before injection (4 shared ones in the demo, 2026-12-05), so the index cannot be read
// from them; their layout is the engine RHI's, not the game's shaders'.
constexpr UINT GLOBALS_ROOT = 2;
constexpr uint32_t CONSTANTS = 21;  // k[20]: the draw's predicate offset in the predicate buffer
constexpr uint32_t PRED_BYTES = 8;  // one 64-bit predicate per scanned draw: 0 = flagged (cut), 1 = not flagged
constexpr uint32_t PRED_SLOT_BYTES = MAX_DRAWS * PRED_BYTES;
// the replay keeps every graphics state up to the D3D12 limits: a scene draw earlier in the same list may use more
// than the UI does, and its state is still bound (unless the UI's own draws set it again) when the UI draws
constexpr uint32_t MAX_ARG_CONSTANTS = 64;  // root 32-bit constants per root parameter (a root signature holds at most 64 DWORDs)
constexpr uint32_t MAX_VB = D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;                       // 32
constexpr uint32_t MAX_VIEWPORTS = D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;  // 16
constexpr uint32_t MAX_SCISSORS = D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;

double now_s() {
    static const auto s_start = Clock::now();
    return std::chrono::duration<double>(Clock::now() - s_start).count();
}

std::atomic<bool> g_active{false};
std::atomic<uint64_t> g_epoch{0};  // activations: a list's state is only trusted when reset in the current one

// ---- pipelines ----
struct PsoInfo {
    uint32_t offset{116};
    int32_t pos_offset{-1};  // FSlateVertex::Position in vertex slot 0 (R32G32_FLOAT at 24); -1 = layout not recognised
};

std::shared_mutex g_pso_mutex{};
std::unordered_map<ID3D12PipelineState*, PsoInfo> g_psos{};  // pipelines with a flag pixel shader
std::atomic<bool> g_seen_flag{false};                        // a flag pipeline was made this session
std::unordered_set<ID3D12PipelineState*> g_all_psos{};        // every pipeline made after the hooks
std::unordered_set<ID3D12RootSignature*> g_slate_rs{};        // root signatures of recognised Slate draws
// pipelines with a depth-stencil format: whether they test depth (bit 1) or stencil (bit 2), or a stream not read to its end
// (DS_UNKNOWN), and the format; absent: no depth-stencil format, no tests
constexpr uint8_t DS_UNKNOWN = 4;
struct DsInfo {
    uint8_t bits{};
    DXGI_FORMAT format{};
};
std::unordered_map<ID3D12PipelineState*, DsInfo> g_ds_psos{};

uint64_t fnv(const void* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    const auto* b = static_cast<const uint8_t*>(p);

    for (size_t i = 0; i < n; ++i) {
        h ^= b[i];
        h *= 1099511628211ull;
    }

    return h;
}

// ---- pixel shaders on Slate pipelines: read once per distinct bytecode ----
struct PsKey {
    uint64_t hash{};
    size_t size{};
    bool operator==(const PsKey& o) const { return hash == o.hash && size == o.size; }
};
struct PsKeyHash {
    size_t operator()(const PsKey& k) const { return (size_t)(k.hash ^ ((uint64_t)k.size * 0x9E3779B97F4A7C15ull)); }
};

struct PsStats {
    uint64_t flag{}, flag_116{}, flag_68{}, flag_other{}, rejected{};      // distinct pixel shaders
    double parse_ms{}, parse_max_ms{};
    uint64_t logged_rejects{};
};

std::mutex g_ps_mutex{};
std::unordered_map<PsKey, hud_cutout_dxil::Result, PsKeyHash> g_ps_cache{};  // under g_ps_mutex
PsStats g_ps_stats{};                                                       // under g_ps_mutex
PsStats g_ps_stats_logged{};                                                // under g_ps_mutex: at the last summary line

hud_cutout_dxil::Result read_ps(const D3D12_SHADER_BYTECODE& ps, bool& first_time, uint64_t& hash) {
    hash = fnv(ps.pShaderBytecode, ps.BytecodeLength);
    const PsKey key{hash, ps.BytecodeLength};
    first_time = false;
    {
        std::scoped_lock _{g_ps_mutex};

        if (const auto it = g_ps_cache.find(key); it != g_ps_cache.end()) {
            return it->second;
        }
    }

    // read outside the lock (the game creates pipelines on several threads); once per distinct pixel shader
    const auto start = Clock::now();
    hud_cutout_dxil::Result r{};

    try {
        r = hud_cutout_dxil::read_flag_shader(ps.pShaderBytecode, ps.BytecodeLength);
    } catch (...) {
        r = {hud_cutout_dxil::Verdict::malformed};  // allocation failure: not a flag shader
    }

    const auto ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();

    std::scoped_lock _{g_ps_mutex};
    first_time = g_ps_cache.emplace(key, r).second;

    if (first_time) {
        auto& st = g_ps_stats;
        st.parse_ms += ms;
        st.parse_max_ms = (std::max)(st.parse_max_ms, ms);

        if (r.verdict == hud_cutout_dxil::Verdict::flag) {
            ++st.flag;
            ++(r.offset == 116 ? st.flag_116 : r.offset == 68 ? st.flag_68 : st.flag_other);
        } else {
            ++st.rejected;
        }
    }

    return r;
}

// Pipelines whose vertex slot 0 has FSlateVertex::Position (R32G32_FLOAT at 24) are the Slate candidates: their pixel
// shader is read by the reflection rule (HudCutoutDxilReflect.hpp).
void note_pso(ID3D12PipelineState* pso, const D3D12_SHADER_BYTECODE& ps, const D3D12_INPUT_LAYOUT_DESC& il, DsInfo ds) {
    bool slate_layout = false;

    for (UINT i = 0; il.pInputElementDescs != nullptr && i < il.NumElements; ++i) {
        const auto& e = il.pInputElementDescs[i];

        if (e.InputSlot == 0 && e.Format == DXGI_FORMAT_R32G32_FLOAT && e.AlignedByteOffset == 24) {
            slate_layout = true;
        }
    }

    bool flag = false;
    PsoInfo info{};

    if (slate_layout && ps.pShaderBytecode != nullptr && ps.BytecodeLength != 0) {
        bool first_time = false;
        uint64_t hash = 0;
        const auto r = read_ps(ps, first_time, hash);

        if (r.verdict != hud_cutout_dxil::Verdict::flag) {
            std::scoped_lock _{g_ps_mutex};

            if (first_time && g_ps_stats.logged_rejects < 100) {
                ++g_ps_stats.logged_rejects;
                spdlog::info("[HUDCutout] Slate pipeline pixel shader {:016x} ({} bytes) not used for cut-outs: {}", hash, ps.BytecodeLength,
                    hud_cutout_dxil::to_string(r.verdict));
            }
        } else {
            flag = true;
            info.offset = r.offset;
            info.pos_offset = 24;
        }
    }

    std::unique_lock _{g_pso_mutex};
    g_all_psos.insert(pso);

    if (ds.bits != 0 || ds.format != DXGI_FORMAT_UNKNOWN) {
        g_ds_psos[pso] = ds;
    } else {
        g_ds_psos.erase(pso);
    }

    if (!flag) {
        g_psos.erase(pso);  // an address that held a flag pipeline before
    } else {
        g_psos[pso] = info;

        if (!g_seen_flag.exchange(true)) {
            spdlog::info("[HUDCutout] Seen one of the game's cut-out Slate pixel shaders");
        }
    }
}

template <typename T>
constexpr size_t payload_offset() {
    return (sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) + alignof(T) - 1) / alignof(T) * alignof(T);
}

template <typename T>
constexpr size_t subobject_size() {
    return (payload_offset<T>() + sizeof(T) + sizeof(void*) - 1) / sizeof(void*) * sizeof(void*);
}

template <typename T>
bool read_payload(const uint8_t* base, size_t size, size_t offset, T& out, size_t& advance) {
    advance = subobject_size<T>();

    if (offset + advance > size) {
        return false;
    }

    std::memcpy(&out, base + offset + payload_offset<T>(), sizeof(T));
    return true;
}

// ---- one scanned draw: the root descriptors and constants of its dispatch, made at draw time ----
struct Draw {
    uint64_t globals{};  // the draw's $Globals root CBV (256-byte aligned, as every CBV)
    uint64_t vb{};       // 4-byte-aligned bases of its vertex / index view (0 = the dummy buffer)
    uint64_t ib{};
    std::array<uint32_t, CONSTANTS> k{};  // slot_off, tag (k[0], k[1]) and the predicate offset (k[20]) are filled in at Close
};

// ---- one recorded command of the replay (HudCutoutSlateScan.hpp) ----
enum class OpType : uint8_t { pso, rs, arg, heaps, viewports, scissors, topology, vb, ib, blend, stencil_ref, clear, draw, dsv, clear_dsv };
enum ArgKind : uint8_t { arg_none, arg_cbv, arg_srv, arg_uav, arg_table, arg_constants };

// 16 bytes: the arguments of a list share a few cache lines (the constants are in ListState::consts, apart)
struct RootArg {
    ArgKind kind{arg_none};
    uint32_t n{};  // constants: dwords set so far (from 0)
    uint64_t v{};  // address or descriptor handle
};

struct Op {
    OpType type{};
    uint32_t a{};  // root index / slot / count / topology / stencil ref / draw: indexed
    uint32_t b{};  // arg kind / draw: scan draw index + 1 (0: not a flag-pixel-shader draw)
    uint64_t p{}, q{};
    uint32_t off{};  // the list's blob (root constants, viewports, scissors, clear rects): first DWORD
    std::array<uint32_t, 16> k{};
};

std::atomic<ID3D12Resource*> g_ui{nullptr};  // the UI target as the last present passed it

uint32_t pred_offset(uint64_t tag, uint32_t i) {
    return (uint32_t)(tag % SLOTS) * PRED_SLOT_BYTES + i * PRED_BYTES;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

constexpr auto TARGET_READ_STATE = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

// Appends the replay of `ops` (payloads in `blob`) to the game's list (after the scan dispatches of the same Close): into
// `rtv` (the replay target, in TARGET_READ_STATE between lists; cleared at every present by end_frame, so each list's replay
// lands on the GPU right after that list, in the game's own submission order), each flag-pixel-shader draw predicated on
// its scan result in `pred` (COMMON between uses; written by this list's scan when `scanned`).
// A dsv op binds `dsv(format)` (our depth-stencil view of that format) with the replay target, or none; a clear_dsv op
// clears ours as the game cleared the view it had bound with the UI.
template <typename DsvFor>
void append_replay(ID3D12GraphicsCommandList* list, const std::vector<Op>& ops, const std::vector<uint32_t>& blob, ID3D12Resource* target,
    D3D12_CPU_DESCRIPTOR_HANDLE rtv, ID3D12Resource* pred, bool scanned, uint64_t tag, uint32_t pred_base, const DsvFor& dsv) {
    D3D12_RESOURCE_BARRIER b[2]{transition(target, TARGET_READ_STATE, D3D12_RESOURCE_STATE_RENDER_TARGET)};
    UINT nb = 1;

    if (scanned) {
        b[nb++] = transition(pred, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PREDICATION);
    }

    list->ResourceBarrier(nb, b);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    bool predicated = false;
    // b2 skips a draw whose predicate is 0 (flagged); b1 skips one whose predicate is 1 (not flagged)
    const auto op_kind = REPLAY == Replay::without_flagged ? D3D12_PREDICATION_OP_EQUAL_ZERO : D3D12_PREDICATION_OP_NOT_EQUAL_ZERO;

    for (const auto& o : ops) {
        switch (o.type) {
        case OpType::pso: list->SetPipelineState((ID3D12PipelineState*)o.p); break;
        case OpType::rs: list->SetGraphicsRootSignature((ID3D12RootSignature*)o.p); break;
        case OpType::arg:
            switch ((ArgKind)o.b) {
            case arg_cbv: list->SetGraphicsRootConstantBufferView(o.a, o.p); break;
            case arg_srv: list->SetGraphicsRootShaderResourceView(o.a, o.p); break;
            case arg_uav: list->SetGraphicsRootUnorderedAccessView(o.a, o.p); break;
            case arg_table: list->SetGraphicsRootDescriptorTable(o.a, D3D12_GPU_DESCRIPTOR_HANDLE{o.p}); break;
            case arg_constants: list->SetGraphicsRoot32BitConstants(o.a, (UINT)o.q, blob.data() + o.off, 0); break;
            default: break;
            }
            break;
        case OpType::heaps: {
            ID3D12DescriptorHeap* h[2]{(ID3D12DescriptorHeap*)o.p, (ID3D12DescriptorHeap*)o.q};
            list->SetDescriptorHeaps(o.a, h);
            break;
        }
        case OpType::viewports: list->RSSetViewports(o.a, (const D3D12_VIEWPORT*)(blob.data() + o.off)); break;
        case OpType::scissors: list->RSSetScissorRects(o.a, (const D3D12_RECT*)(blob.data() + o.off)); break;
        case OpType::topology: list->IASetPrimitiveTopology((D3D12_PRIMITIVE_TOPOLOGY)o.a); break;
        case OpType::vb: {
            const D3D12_VERTEX_BUFFER_VIEW v{o.p, o.k[0], o.k[1]};
            list->IASetVertexBuffers(o.a, 1, o.p != 0 ? &v : nullptr);
            break;
        }
        case OpType::ib: {
            const D3D12_INDEX_BUFFER_VIEW v{o.p, o.k[0], (DXGI_FORMAT)o.k[1]};
            list->IASetIndexBuffer(o.p != 0 ? &v : nullptr);
            break;
        }
        case OpType::blend: list->OMSetBlendFactor((const FLOAT*)o.k.data()); break;
        case OpType::stencil_ref: list->OMSetStencilRef(o.a); break;
        case OpType::dsv: {
            const auto h = dsv((DXGI_FORMAT)o.a);
            list->OMSetRenderTargets(1, &rtv, FALSE, h.ptr != 0 ? &h : nullptr);
            break;
        }
        case OpType::clear_dsv: {
            if (predicated) {
                list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);  // never skip a clear
                predicated = false;
            }

            float depth{};
            std::memcpy(&depth, &o.k[0], sizeof(depth));
            list->ClearDepthStencilView(dsv((DXGI_FORMAT)o.p), (D3D12_CLEAR_FLAGS)o.b, depth, (UINT8)o.k[1], o.a,
                o.a != 0 ? (const D3D12_RECT*)(blob.data() + o.off) : nullptr);
            break;
        }
        case OpType::clear: {
            if (predicated) {
                list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);  // a clear is predicated too: never skip one
                predicated = false;
            }

            const float zero[4]{};
            const auto* c = REPLAY == Replay::without_flagged ? (const float*)o.k.data() : zero;
            list->ClearRenderTargetView(rtv, c, o.a, o.a != 0 ? (const D3D12_RECT*)(blob.data() + o.off) : nullptr);
            break;
        }
        case OpType::draw:
            if (o.b != 0 && scanned) {
                list->SetPredication(pred, pred_offset(tag, pred_base + o.b - 1), op_kind);
                predicated = true;
            } else if (predicated) {
                list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
                predicated = false;
            }

            if (o.a != 0) {
                list->DrawIndexedInstanced(o.k[0], o.k[1], o.k[2], (INT)o.k[3], o.k[4]);
            } else {
                list->DrawInstanced(o.k[0], o.k[1], o.k[2], o.k[4]);
            }
            break;
        }
    }

    if (predicated) {
        list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
    }

    nb = 0;
    b[nb++] = transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET, TARGET_READ_STATE);

    if (scanned) {
        b[nb++] = transition(pred, D3D12_RESOURCE_STATE_PREDICATION, D3D12_RESOURCE_STATE_COMMON);  // for the next list
    }

    list->ResourceBarrier(nb, b);
}

// ---- the rect buffer and its GPU work ----
class Rects {
public:
    bool init(ID3D12Device* device, std::string& error) {
        D3D12_ROOT_PARAMETER p[6]{};
        p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[0].Descriptor.ShaderRegister = 0;
        p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[1].Descriptor.ShaderRegister = 0;
        p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        p[2].Descriptor.ShaderRegister = 1;
        p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[3].Descriptor.ShaderRegister = 0;
        p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        p[4].Constants.ShaderRegister = 1;
        p[4].Constants.Num32BitValues = CONSTANTS;
        p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        p[5].Descriptor.ShaderRegister = 1;

        for (auto& q : p) {
            q.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }

        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 6;
        rsd.pParameters = p;
        ComPtr<ID3DBlob> blob{}, msg{};
        auto hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &msg);

        if (SUCCEEDED(hr)) {
            hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&m_rs));
        }

        if (SUCCEEDED(hr)) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = m_rs.Get();
            pd.CS = {g_hud_cutout_slate_reset_cs, sizeof(g_hud_cutout_slate_reset_cs)};
            hr = device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&m_reset));

            if (SUCCEEDED(hr)) {
                pd.CS = {g_hud_cutout_slate_scan_cs, sizeof(g_hud_cutout_slate_scan_cs)};
                hr = device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&m_scan));
            }
        }

        if (FAILED(hr)) {
            error = fmt::format("root signature / pipeline creation failed (0x{:08x})", (uint32_t)hr);
            return false;
        }

        m_dummy = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        m_rects = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, UINT64(SLOTS) * SLOT_BYTES, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COMMON);
        m_header_rb = make_buffer(device, D3D12_HEAP_TYPE_READBACK, UINT64(SLOTS) * 16, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        m_pred = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, UINT64(SLOTS) * PRED_SLOT_BYTES, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COMMON);

        if (m_dummy == nullptr || m_rects == nullptr || m_header_rb == nullptr || m_pred == nullptr) {
            error = "buffer creation failed";
            return false;
        }

        m_ready = true;
        return true;
    }

    bool ready() const { return m_ready; }
    ID3D12Resource* buffer() const { return m_rects.Get(); }
    ID3D12Resource* pred() const { return m_pred.Get(); }

    // Appends this list's dispatches (right before the game's Close). first_of_frame: also resets the frame's slot.
    // Returns false when nothing was recorded.
    bool record(ID3D12GraphicsCommandList* list, std::vector<Draw>& draws, uint64_t tag, bool first_of_frame, uint32_t pred_base) {
        if (!m_ready || list == nullptr || (draws.empty() && !first_of_frame)) {
            return false;
        }

        const auto slot_off = slot_offset(tag);
        const auto dummy = m_dummy->GetGPUVirtualAddress();
        list->SetComputeRootSignature(m_rs.Get());
        list->SetComputeRootUnorderedAccessView(3, m_rects->GetGPUVirtualAddress());
        list->SetComputeRootConstantBufferView(0, dummy);
        list->SetComputeRootShaderResourceView(1, dummy);
        list->SetComputeRootShaderResourceView(2, dummy);
        list->SetComputeRootUnorderedAccessView(5, m_pred->GetGPUVirtualAddress());

        if (first_of_frame) {
            const uint32_t k[2] = {slot_off, (uint32_t)tag};
            list->SetPipelineState(m_reset.Get());
            list->SetComputeRoot32BitConstants(4, 2, k, 0);
            list->Dispatch(1, 1, 1);
            D3D12_RESOURCE_BARRIER u{};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = m_rects.Get();
            list->ResourceBarrier(1, &u);
        }

        list->SetPipelineState(m_scan.Get());

        for (auto& d : draws) {
            d.k[0] = slot_off;
            d.k[1] = (uint32_t)tag;
            d.k[20] = pred_offset(tag, pred_base + (uint32_t)(&d - draws.data()));
            list->SetComputeRootConstantBufferView(0, d.globals);
            list->SetComputeRootShaderResourceView(1, d.vb != 0 ? d.vb : dummy);
            list->SetComputeRootShaderResourceView(2, d.ib != 0 ? d.ib : dummy);
            list->SetComputeRoot32BitConstants(4, CONSTANTS, d.k.data(), 0);
            list->Dispatch(1, 1, 1);
        }

        // the rect buffer: promoted to UNORDERED_ACCESS by the dispatches above (there is at least one); header out to
        // the readback ring, then back to COMMON for the next list and the mask pass's read in a later submission
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = m_rects.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        list->CopyBufferRegion(m_header_rb.Get(), UINT64(tag % SLOTS) * 16, m_rects.Get(), slot_off, 16);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        list->ResourceBarrier(1, &b);

        if (!draws.empty()) {
            // the predicates: promoted to UNORDERED_ACCESS by the scan dispatches, back to COMMON (the replay moves them on)
            b.Transition.pResource = m_pred.Get();
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            list->ResourceBarrier(1, &b);
        }

        return true;
    }

    // The rect count of frame `tag` as copied back (read it >= SLOTS / 2 frames later); false if the slot holds another frame.
    bool read_count(uint64_t tag, uint32_t& count) {
        if (!m_ready) {
            return false;
        }

        const auto off = (SIZE_T)(tag % SLOTS) * 16;
        const D3D12_RANGE range{off, off + 16};
        void* p{};

        if (FAILED(m_header_rb->Map(0, &range, &p)) || p == nullptr) {
            return false;
        }

        uint32_t h[4]{};
        std::memcpy(h, (const uint8_t*)p + off, sizeof(h));
        const D3D12_RANGE none{0, 0};
        m_header_rb->Unmap(0, &none);
        count = h[0];
        return h[1] == (uint32_t)tag;
    }

private:
    static ComPtr<ID3D12Resource> make_buffer(ID3D12Device* device, D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_FLAGS flags,
        D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heap;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = size;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = flags;
        ComPtr<ID3D12Resource> r{};

        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r)))) {
            return nullptr;
        }

        return r;
    }

    bool m_ready{};
    ComPtr<ID3D12RootSignature> m_rs{};
    ComPtr<ID3D12PipelineState> m_reset{}, m_scan{};
    ComPtr<ID3D12Resource> m_dummy{}, m_rects{}, m_header_rb{}, m_pred{};
};

// ---- per command list ----
// state kinds for the carried-state count: set in this recording (set_kinds), set since the UI target was last bound (fresh)
enum Kind : uint32_t {
    K_PSO = 1, K_RS = 2, K_HEAPS = 4, K_VPS = 8, K_SCS = 16, K_TOPOLOGY = 32, K_IB = 64, K_BLEND = 128, K_STENCIL = 256,
};
constexpr uint32_t CARRIED_KINDS = 11;  // the nine above, root arguments, vertex buffers
constexpr const char* CARRIED_NAMES[CARRIED_KINDS]{"PSO", "root signature", "heaps", "viewports", "scissors", "topology", "index buffer",
    "blend factor", "stencil ref", "root arguments", "vertex buffers"};

struct ListState {
    bool valid{};        // reset since the hooks went active: its bound state is fully known
    uint64_t epoch{};    // ... in this activation (state from an earlier one may hold freed addresses)
    bool slate{};        // the bound pipeline is a recognised Slate pipeline (flag pixel shader)
    bool flag_ps{};      // ... with a flag pixel shader
    PsoInfo info{};
    bool pre{};          // the bound pipeline was made before the hooks (before UEVR was injected)
    ID3D12RootSignature* rs{};
    uint64_t globals{};  // root CBV GLOBALS_ROOT under the bound root signature (0: not set)
    D3D12_RECT scissor{};
    bool has_scissor{};
    D3D12_VERTEX_BUFFER_VIEW vb0{};
    D3D12_INDEX_BUFFER_VIEW ib{};
    std::vector<Draw> draws{};
    bool dropped{};         // a flag-shader draw of this recording could not be scanned: its frame is incomplete
    bool slate_seen{};      // a recognised Slate draw in this recording so far
    uint32_t pre_pending{}; // pre-hook draws since it (they count once another recognised Slate draw follows)
    bool pre_seen{};        // ... and one counted in this recording: its frame is not cut

    // the replay: the list's graphics state as the game set it, what changed since the last recorded op, the ops
    ID3D12PipelineState* game_pso{};  // the bound pipeline
    bool pso_resolved{};              // slate / flag_ps / pre / info / ds are for game_pso
    DsInfo ds{};                      // game_pso's depth-stencil use
    DXGI_FORMAT replay_dsv{};         // the depth-stencil format the replay has bound so far (a replay starts with none)
    SIZE_T dsv_handle{};              // the bound depth-stencil view (0: none)
    uint8_t ds_known{};               // its depth (1) / stencil (2) cleared in this recording since it was bound
    uint32_t set_kinds{}, fresh{};    // Kind bits: set in this recording / since the UI target was bound
    uint64_t fresh_args{};            // root arguments set since the UI target was bound
    uint32_t vbs_set{}, fresh_vbs{};  // vertex slots with a view in this recording / set since the UI target was bound
    std::array<RootArg, MAX_ROOT> args{};  // valid where args_set has the bit (no fills: a root signature change clears the mask)
    uint64_t args_set{};    // root parameters set under the bound root signature
    uint64_t dirty_args{};  // root parameters to set again before the next recorded draw
    ID3D12DescriptorHeap* heaps[2]{};
    UINT heap_count{};
    UINT vp_count{}, sc_count{};
    std::array<D3D12_VIEWPORT, MAX_VIEWPORTS> vps{};
    std::array<D3D12_RECT, MAX_SCISSORS> scs{};
    D3D12_PRIMITIVE_TOPOLOGY topology{};
    std::array<D3D12_VERTEX_BUFFER_VIEW, MAX_VB> vbs{};
    uint32_t dirty_vbs{};
    std::array<float, 4> blend{1, 1, 1, 1};
    UINT stencil_ref{};
    bool dirty_pso{true}, dirty_rs{true}, dirty_heaps{true}, dirty_vps{true}, dirty_scs{true}, dirty_topology{true}, dirty_ib{true},
        dirty_blend{true}, dirty_stencil{true};
    bool ui_bound{};        // render target 0 (of exactly one) is the UI target
    bool dsv_bound{};
    bool ui_render_pass{};  // the UI was a render pass target in this recording (its draws there are not replayed)
    // state seldom used by the game's UI in this recording (bits: 1 root constants > 16, 2 viewports > 2,
    // 4 scissors > 4, 8 a vertex slot >= 4): counted per list with UI draws at its Close
    uint8_t rare_state{};
    std::vector<Op> ops{};
    std::vector<uint32_t> blob{};  // the ops' payloads
    // root constants per root parameter (last: away from the state every hook writes)
    std::array<std::array<uint32_t, MAX_ARG_CONSTANTS>, MAX_ROOT> consts{};
    uint32_t ui_draws{}, flag_ui_draws{};
    uint32_t other_draws{}, dispatches{}, indirect{};  // work outside the UI target in this recording

    // a new recording: everything as after a list Reset (vectors keep their capacity; arrays stay, masked by counts / bits)
    void reset(uint64_t current_epoch) {
        valid = true;
        epoch = current_epoch;
        slate = flag_ps = pre = false;
        info = PsoInfo{};
        rs = nullptr;
        globals = 0;
        scissor = D3D12_RECT{};
        has_scissor = false;
        vb0 = D3D12_VERTEX_BUFFER_VIEW{};
        ib = D3D12_INDEX_BUFFER_VIEW{};
        draws.clear();
        dropped = slate_seen = pre_seen = false;
        pre_pending = 0;
        game_pso = nullptr;
        pso_resolved = false;
        replay_dsv = DXGI_FORMAT_UNKNOWN;
        dsv_handle = 0;
        ds_known = 0;
        set_kinds = fresh = 0;
        fresh_args = 0;
        vbs_set = fresh_vbs = 0;
        args_set = dirty_args = 0;
        heaps[0] = heaps[1] = nullptr;
        heap_count = vp_count = sc_count = 0;
        topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        dirty_vbs = 0;
        blend = {1, 1, 1, 1};
        stencil_ref = 0;
        dirty_pso = dirty_rs = dirty_heaps = dirty_vps = dirty_scs = dirty_topology = dirty_ib = dirty_blend = dirty_stencil = true;
        ui_bound = dsv_bound = ui_render_pass = false;
        rare_state = 0;
        ops.clear();
        blob.clear();
        ui_draws = flag_ui_draws = 0;
        other_draws = dispatches = indirect = 0;
    }
};

// a cause per dropped UI draw (the frame is not cut)
// UI draws with a depth-stencil view bound, by their pipeline: testing depth / stencil (counted in both if both; dropped),
// use not known (dropped), neither (replayed, with our own view of its format)
std::atomic<uint64_t> g_dsv_depth{0}, g_dsv_stencil{0}, g_dsv_unknown{0}, g_dsv_replayed{0};
std::array<std::atomic<uint64_t>, 5> g_dsv_totals{};  // the same for the session (depth, stencil, unknown, replayed testing neither,
                                                      // replayed testing depth / stencil), never reset
std::atomic<uint64_t> g_rdrop_no_dsv{0};              // a replay's depth-stencil view could not be made
// UI draws testing depth / stencil with the view bound, replayed (cleared in the recording) / dropped (not)
std::atomic<uint64_t> g_dsv_tested_replayed{0}, g_rdrop_ds_unknown{0};
// recorded UI draws whose replay uses state set before the UI target was bound, by kind (CARRIED_NAMES), and all of them
std::array<std::atomic<uint64_t>, CARRIED_KINDS> g_carried{};
std::atomic<uint64_t> g_carried_any{0}, g_carried_draws{0};
std::array<std::atomic<uint64_t>, CARRIED_KINDS> g_carried_totals{};  // the same for the session, never reset
std::atomic<uint64_t> g_rdrop_dsv{0}, g_rdrop_render_pass{0}, g_rdrop_state{0}, g_rdrop_no_clear{0}, g_rdrop_no_target{0},
    g_rdrop_not_cleared{0};
// lists with UI draws and seldom used state, by kind (ListState::rare_state), and all lists with UI draws
std::array<std::atomic<uint64_t>, 4> g_rare_state{};
std::atomic<uint64_t> g_ui_lists{0};
// lists with marked HUD draws (the stencil is cleared while they run), those of them with other work, and that work: draws
// outside the UI target, dispatches, indirect calls
std::atomic<uint64_t> g_hud_lists{0}, g_hud_lists_other{0}, g_hud_other_draws{0}, g_hud_dispatches{0}, g_hud_indirect{0};
// CPU time on the recording threads per frame (state capture in the hooks; scan + replay appended at Close), in TSC ticks,
// hooked calls and draw counts. The hooks add to the recording thread's own counters (no shared atomic per call); a
// thread adds them to the globals at each Close it makes.
// The hooks' time is sampled: one call in CAP_SAMPLE is timed (rdtsc pair), the per-frame figure is scaled by calls / timed.
constexpr uint64_t CAP_SAMPLE = 32;
std::atomic<uint64_t> g_cap_sampled{0};
std::atomic<uint64_t> g_cap_ticks{0}, g_cap_calls{0}, g_close_ticks{0}, g_frame_ui_draws{0}, g_frame_flag_ui_draws{0}, g_frame_ops{0};
// hooked calls per entry point (the log's call mix), counted on the recording thread and added at its Close
enum class Hook : uint32_t { reset, pso, rs, cbv, scissors, vb, ib, draw, rts, viewports, topology, blend, stencil, heaps, table, constants, srv, uav, clear, render_pass, clear_dsv, count };
constexpr uint32_t hook_count = (uint32_t)Hook::count;
constexpr const char* HOOK_NAMES[hook_count]{"reset", "PSO", "root signature", "root CBV", "scissors", "vertex buffers", "index buffer", "draw", "render targets", "viewports", "topology", "blend factor", "stencil ref", "heaps", "root table", "root constants", "root SRV", "root UAV", "clear", "render pass", "depth-stencil clear"};
std::array<std::atomic<uint64_t>, hook_count> g_hook_calls{};
ListState* state_slow(ID3D12GraphicsCommandList* list);

// everything a hook keeps per recording thread, in one thread_local (one TLS lookup per hook): the list it records last
// and its state, the capture timing and the entry-point counts (both on the timed calls only, scaled at the log)
struct ThreadCtx {
    ID3D12GraphicsCommandList* list{};
    ListState* state{};
    uint64_t cap_ticks{}, cap_calls{}, cap_sampled{};
    std::array<uint64_t, hook_count> hook_calls{};
};
thread_local ThreadCtx t_ctx{};

struct CaptureTimer {
    ThreadCtx& c;
    uint64_t start{};
    explicit CaptureTimer(Hook h) : c{t_ctx} {
        if (++c.cap_calls % CAP_SAMPLE == 0) {
            ++c.hook_calls[(uint32_t)h];
            start = __rdtsc();
        }
    }
    ~CaptureTimer() {
        if (start != 0) {
            c.cap_ticks += __rdtsc() - start;
            ++c.cap_sampled;
        }
    }
    // the list's state through this thread's context
    ListState* state(ID3D12GraphicsCommandList* list) { return list == c.list && c.state != nullptr ? c.state : state_slow(list); }
};

void flush_thread_capture() {
    auto& c = t_ctx;

    if (c.cap_calls != 0) {
        g_cap_ticks.fetch_add(c.cap_ticks, std::memory_order_relaxed);
        g_cap_calls.fetch_add(c.cap_calls, std::memory_order_relaxed);
        g_cap_sampled.fetch_add(c.cap_sampled, std::memory_order_relaxed);
        c.cap_ticks = c.cap_calls = c.cap_sampled = 0;

        for (uint32_t i = 0; i < hook_count; ++i) {
            if (c.hook_calls[i] != 0) {
                g_hook_calls[i].fetch_add(c.hook_calls[i], std::memory_order_relaxed);
                c.hook_calls[i] = 0;
            }
        }
    }
}

// render target views -> resources and view formats (device feed), to know when the UI target is bound and in which
// format the game draws into it (the replay target's view takes the same: the game's pipelines are made for it)
struct RtvInfo {
    ID3D12Resource* resource{};
    DXGI_FORMAT format{};
};
std::shared_mutex g_rtv_mutex{};
std::unordered_map<SIZE_T, RtvInfo> g_rtv{};
std::atomic<int> g_ui_rtv_format{0};  // the view format of the UI target's last bind (0: none seen)

RtvInfo rtv_info(SIZE_T handle) {
    std::shared_lock _{g_rtv_mutex};
    const auto it = g_rtv.find(handle);
    return it != g_rtv.end() ? it->second : RtvInfo{};
}

ID3D12Resource* rtv_resource(SIZE_T handle) {
    return rtv_info(handle).resource;
}

// depth-stencil views -> their format (the format of our view a recorded clear goes to)
std::shared_mutex g_dsv_mutex{};
std::unordered_map<SIZE_T, DXGI_FORMAT> g_dsv_format{};

DXGI_FORMAT dsv_format(SIZE_T handle) {
    std::shared_lock _{g_dsv_mutex};
    const auto it = g_dsv_format.find(handle);
    return it != g_dsv_format.end() ? it->second : DXGI_FORMAT_UNKNOWN;
}

// the UI's last clear colour (b2: the replay target starts each frame with it)
std::mutex g_clear_mutex{};
std::array<float, 4> g_ui_clear{};
bool g_ui_clear_known{};

void emit_state(ListState& s) {
    auto push = [&](OpType t) -> Op& { return s.ops.emplace_back(Op{t}); };

    if (s.dirty_pso) {
        push(OpType::pso).p = (uint64_t)s.game_pso;
    }

    if (s.dirty_rs) {
        push(OpType::rs).p = (uint64_t)s.rs;
        s.dirty_args |= s.args_set;  // the replay's root signature bind clears its arguments too
    }

    if (s.dirty_heaps && s.heap_count != 0) {
        auto& o = push(OpType::heaps);
        o.a = s.heap_count;
        o.p = (uint64_t)s.heaps[0];
        o.q = (uint64_t)s.heaps[1];
    }

    const auto to_blob = [&](const void* data, size_t bytes) {
        const auto off = (uint32_t)s.blob.size();
        s.blob.resize(off + bytes / 4);
        std::memcpy(s.blob.data() + off, data, bytes);
        return off;
    };

    for (auto m = s.dirty_args & s.args_set; m != 0; m &= m - 1) {
        const auto i = (uint32_t)std::countr_zero(m);
        const auto& g = s.args[i];
        auto& o = push(OpType::arg);
        o.a = i;
        o.b = g.kind;
        o.p = g.v;
        o.q = g.n;

        if (g.kind == arg_constants) {
            o.off = to_blob(s.consts[i].data(), sizeof(uint32_t) * g.n);
        }
    }

    if (s.dirty_vps && s.vp_count != 0) {
        const auto off = to_blob(s.vps.data(), sizeof(D3D12_VIEWPORT) * s.vp_count);
        auto& o = push(OpType::viewports);
        o.a = s.vp_count;
        o.off = off;
    }

    if (s.dirty_scs && s.sc_count != 0) {
        const auto off = to_blob(s.scs.data(), sizeof(D3D12_RECT) * s.sc_count);
        auto& o = push(OpType::scissors);
        o.a = s.sc_count;
        o.off = off;
    }

    if (s.dirty_topology) {
        push(OpType::topology).a = (uint32_t)s.topology;
    }

    for (auto m = s.dirty_vbs; m != 0; m &= m - 1) {
        const auto i = (uint32_t)std::countr_zero(m);
        auto& o = push(OpType::vb);
        o.a = i;
        o.p = s.vbs[i].BufferLocation;
        o.k[0] = s.vbs[i].SizeInBytes;
        o.k[1] = s.vbs[i].StrideInBytes;
    }

    if (s.dirty_ib) {
        auto& o = push(OpType::ib);
        o.p = s.ib.BufferLocation;
        o.k[0] = s.ib.SizeInBytes;
        o.k[1] = (uint32_t)s.ib.Format;
    }

    if (s.dirty_blend) {
        auto& o = push(OpType::blend);
        std::memcpy(o.k.data(), s.blend.data(), sizeof(float) * 4);
    }

    if (s.dirty_stencil) {
        push(OpType::stencil_ref).a = s.stencil_ref;
    }

    s.dirty_pso = s.dirty_rs = s.dirty_heaps = s.dirty_vps = s.dirty_scs = s.dirty_topology = s.dirty_ib = s.dirty_blend = s.dirty_stencil = false;
    s.dirty_args = 0;
    s.dirty_vbs = 0;
}

std::mutex g_lists_mutex{};
std::unordered_map<ID3D12GraphicsCommandList*, std::unique_ptr<ListState>> g_lists{};
ListState* state_for(ID3D12GraphicsCommandList* list) {
    auto& c = t_ctx;
    return list == c.list && c.state != nullptr ? c.state : state_slow(list);
}

ListState* state_slow(ID3D12GraphicsCommandList* list) {
    std::scoped_lock _{g_lists_mutex};
    auto& s = g_lists[list];

    if (s == nullptr) {
        s = std::make_unique<ListState>();
    }

    auto& c = t_ctx;
    c.list = list;
    c.state = s.get();
    return c.state;
}

// a root CBV / SRV / UAV / table argument
void set_arg(ListState& s, UINT index, ArgKind kind, uint64_t v) {
    auto& g = s.args[index];
    g.kind = kind;
    g.v = v;
    g.n = 0;
    s.args_set |= 1ull << index;
    s.dirty_args |= 1ull << index;
    s.fresh_args |= 1ull << index;
}

// ---- frames ----
std::atomic<uint64_t> g_frame{1};  // the present count as the frame tag (1-based: a zeroed header never matches)
std::atomic<uint64_t> g_draw_frame{0};
std::atomic<uint32_t> g_draws_this_frame{0};
std::array<std::atomic<uint64_t>, SLOTS> g_incomplete{};  // frame tags with a dropped Slate draw (by tag % SLOTS), set at Close

void mark_incomplete(uint64_t frame) {
    g_incomplete[frame % SLOTS].store(frame, std::memory_order_relaxed);
}

std::array<std::atomic<uint64_t>, SLOTS> g_pre_frame{};  // the same for frame tags with a counted pre-hook draw

std::mutex g_gpu_mutex{};
Rects g_rects{};
bool g_failed{};               // under g_gpu_mutex
uint64_t g_reset_frame{};      // under g_gpu_mutex: the frame whose slot was reset

// Slate lists closed and not yet submitted, then the submitted ones since the last present (queue order)
struct Tagged {
    uint64_t tag{};
    bool reset{};         // the scan of this list reset the frame's rect slot
    bool scan{};
    bool replay{};        // this list replays UI draws into the replay target
};

// the replay target: the UI's size and format, RENDER_TARGET only inside a list's replay, TARGET_READ_STATE between
struct Target {
    ComPtr<ID3D12Resource> res{};
    ComPtr<ID3D12DescriptorHeap> heap{};
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    ID3D12Resource* ui{};
    UINT64 width{};
    UINT height{};
    DXGI_FORMAT format{};
    // frames whose replays land on a cleared target: from valid_from on (the frame after its first clear), except one
    // whose clear at the present before it was skipped (dirty_frame)
    uint64_t valid_from{UINT64_MAX};
    uint64_t dirty_frame{};
    // depth-stencil views of the target's size, one per format the replayed pipelines have (made at the first Close that
    // needs one; DEPTH_WRITE throughout): written only by replayed clears and draws, tested only after a replayed clear
    ComPtr<ID3D12DescriptorHeap> dsv_heap{};
    std::array<ComPtr<ID3D12Resource>, 4> ds{};
    std::array<DXGI_FORMAT, 4> ds_format{};
    uint32_t ds_count{};
    bool ds_failed{};

    D3D12_CPU_DESCRIPTOR_HANDLE dsv(DXGI_FORMAT format) const {
        for (uint32_t i = 0; i < ds_count; ++i) {
            if (ds_format[i] == format) {
                auto h = dsv_heap->GetCPUDescriptorHandleForHeapStart();
                h.ptr += (SIZE_T)i * dsv_size;
                return h;
            }
        }

        return D3D12_CPU_DESCRIPTOR_HANDLE{};
    }

    // a view of `format` (none for DXGI_FORMAT_UNKNOWN); false if it could not be made
    bool ensure_dsv(ID3D12Device* device, DXGI_FORMAT format) {
        if (format == DXGI_FORMAT_UNKNOWN || dsv(format).ptr != 0) {
            return true;
        }

        if (ds_failed || ds_count == ds.size() || res == nullptr) {
            return false;
        }

        if (dsv_heap == nullptr) {
            D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, (UINT)ds.size(), D3D12_DESCRIPTOR_HEAP_FLAG_NONE};

            if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsv_heap)))) {
                ds_failed = true;
                return false;
            }

            dsv_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        }

        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = width;
        rd.Height = height;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = format;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        D3D12_CLEAR_VALUE cv{format};
        cv.DepthStencil = {1.0f, 0};
        ComPtr<ID3D12Resource> r{};

        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, IID_PPV_ARGS(&r)))) {
            ds_failed = true;  // not a depth-stencil format this device takes: no replay with it in this target's life
            return false;
        }

        auto h = dsv_heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)ds_count * dsv_size;
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = format;
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(r.Get(), &dv, h);
        ds[ds_count] = std::move(r);
        ds_format[ds_count] = format;
        ++ds_count;
        return true;
    }

    UINT dsv_size{};
};
Target g_target{};                                      // under g_gpu_mutex
std::vector<std::pair<Target, uint64_t>> g_retired{};    // under g_gpu_mutex: old targets and the frame they may go at

// the replay target's clear at every present (after the per-eye pass read it): our own list on the game's queue
struct ClearList {
    std::array<ComPtr<ID3D12CommandAllocator>, 3> alloc{};
    std::array<uint64_t, 3> fence_value{};
    ComPtr<ID3D12GraphicsCommandList> list{};
    ComPtr<ID3D12Fence> fence{};
    uint64_t next_value{};
    uint32_t next_slot{};
    bool failed{};
};
ClearList g_clear_list{};                               // under g_gpu_mutex
uint64_t g_pred_frame{};                                // under g_gpu_mutex: the frame g_pred_next counts in
uint32_t g_pred_next{};
std::mutex g_tag_mutex{};
std::unordered_map<ID3D12CommandList*, Tagged> g_closed{};
std::vector<Tagged> g_submitted{};

// counters: session totals (fallbacks) and the 10 s log window
std::atomic<uint64_t> g_total_pre{0}, g_pre_draws{0};  // draws on pre-hook pipelines inside a Slate pass: session, window
std::atomic<int64_t> g_pre_last_ms{0};                 // the last of them (system clock, ms; 0: none)
std::atomic<uint32_t> g_pre_run{0};                    // pre_hook_lasting(): frames with them, in a row, with fighters
// per frame slot (present thread): a stencil read of that frame was cleared, custom depth was drawn in it
struct FrameRead {
    bool cleared{}, fighters{};
};
std::array<FrameRead, SLOTS> g_frame_read{};
std::atomic<uint32_t> g_uncleared_frames{0};  // own_cut_on(): in a row, with fighters
std::atomic<uint32_t> g_unseen_frames{0};     // without them, before the first cleared read (log only)
std::atomic<bool> g_ever_cleared{false};
std::atomic<double> g_last_slate{-1.0};
std::atomic<double> g_active_since{-1.0};
struct Window {
    uint64_t frames{}, used{}, no_list{}, split{}, incomplete{}, no_replay{}, overflow{}, rects_max{};
    uint64_t dropped_cap{}, dropped_no_globals{}, dropped_layout{}, dropped_unreset{};
    uint64_t pre_frames{}, pre_fighter_frames{};  // frames with a pre-hook draw, of them with fighters
    uint64_t cap_ticks{}, cap_max_ticks{}, cap_calls{}, cap_sampled{}, cap_sampled_ticks{}, close_ticks{}, close_max_ticks{}, ui_draws{}, ui_draws_max{}, flag_ui_draws{},
        flag_ui_draws_max{}, ops{};
};
std::mutex g_window_mutex{};
Window g_window{};
std::atomic<uint64_t> g_dropped_cap{0}, g_dropped_no_globals{0}, g_dropped_layout{0}, g_dropped_unreset{0};

void on_slate_draw(ListState& s, bool indexed, UINT count, UINT start_index, INT base_vertex, UINT start_vertex) {
    const auto frame = g_frame.load(std::memory_order_relaxed);  // for the per-frame cap only

    if (s.flag_ps) {
        // a recognised Slate draw: the no-Slate timer, the Slate root signatures, the pre-hook draws since the last one
        g_last_slate.store(now_s(), std::memory_order_relaxed);
        s.slate_seen = true;

        if (s.pre_pending != 0) {
            // what they drew is not known to be marked or not: this frame is not cut (the HUD is whole in it)
            g_total_pre.fetch_add(s.pre_pending, std::memory_order_relaxed);
            g_pre_draws.fetch_add(s.pre_pending, std::memory_order_relaxed);
            g_pre_last_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
            s.pre_seen = s.dropped = true;
            s.pre_pending = 0;
        }

        if (s.rs != nullptr) {
            bool known = false;
            {
                std::shared_lock _{g_pso_mutex};
                known = g_slate_rs.contains(s.rs);
            }

            if (!known) {
                std::unique_lock _{g_pso_mutex};
                g_slate_rs.insert(s.rs);
            }
        }
    }

    if (!s.flag_ps) {
        return;  // a Slate pipeline without a flag pixel shader never cuts
    }

    // the draw's own state is incomplete (recorded partly before the hooks went active), or a layout / root parameter
    // this was not made for: the frame cannot be scanned in full, so nothing is cut in it
    if (!s.valid || s.epoch != g_epoch.load(std::memory_order_relaxed)) {
        g_dropped_unreset.fetch_add(1, std::memory_order_relaxed);
        s.dropped = true;
        return;
    }

    if (g_draw_frame.exchange(frame, std::memory_order_relaxed) != frame) {
        g_draws_this_frame.store(0, std::memory_order_relaxed);
    }

    if (g_draws_this_frame.fetch_add(1, std::memory_order_relaxed) >= MAX_DRAWS || s.draws.size() >= 2 * MAX_DRAWS) {
        g_dropped_cap.fetch_add(1, std::memory_order_relaxed);
        s.dropped = true;
        return;
    }

    const auto globals = s.globals;

    if (globals == 0 || (globals & 255) != 0) {
        g_dropped_no_globals.fetch_add(1, std::memory_order_relaxed);
        s.dropped = true;
        return;
    }

    if (s.info.pos_offset < 0 || s.vb0.BufferLocation == 0 || s.vb0.StrideInBytes == 0 || (indexed && s.ib.BufferLocation == 0)) {
        g_dropped_layout.fetch_add(1, std::memory_order_relaxed);
        s.dropped = true;
        return;
    }

    Draw d{};
    d.globals = globals;
    d.vb = s.vb0.BufferLocation & ~3ull;
    const auto vb_bias = (uint32_t)(s.vb0.BufferLocation - d.vb);
    uint32_t ib_bias = 0, ib_size = 0, isz = 2;

    if (indexed) {
        d.ib = s.ib.BufferLocation & ~3ull;
        ib_bias = (uint32_t)(s.ib.BufferLocation - d.ib);
        ib_size = s.ib.SizeInBytes;
        isz = s.ib.Format == DXGI_FORMAT_R32_UINT ? 4u : 2u;
    }

    d.k = {
        0, 0, s.info.offset / 4, s.vb0.SizeInBytes,
        s.vb0.StrideInBytes, (uint32_t)s.info.pos_offset, indexed ? 1u : 0u, count,
        indexed ? start_index : start_vertex, (uint32_t)(indexed ? base_vertex : 0), ib_size, isz,
        1u, vb_bias, ib_bias, s.has_scissor ? 1u : 0u,
        (uint32_t)s.scissor.left, (uint32_t)s.scissor.top, (uint32_t)s.scissor.right, (uint32_t)s.scissor.bottom,
    };
    s.draws.push_back(d);
}
}

void set_active(bool on) {
    if (g_active.exchange(on) != on && on) {
        g_epoch.fetch_add(1);
        g_active_since.store(now_s());
        g_uncleared_frames = 0;
        g_pre_run = 0;
    }
}

bool active() {
    return g_active.load(std::memory_order_relaxed);
}

void on_graphics_pso_created(ID3D12PipelineState* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc) {
    if (pso == nullptr || desc == nullptr) {
        return;
    }

    const auto& d = desc->DepthStencilState;
    const auto bits = (uint8_t)(desc->DSVFormat == DXGI_FORMAT_UNKNOWN ? 0 : (d.DepthEnable ? 1 : 0) | (d.StencilEnable ? 2 : 0));
    note_pso(pso, desc->PS, desc->InputLayout, DsInfo{bits, desc->DSVFormat});
}

void on_stream_pso_created(ID3D12PipelineState* pso, const D3D12_PIPELINE_STATE_STREAM_DESC* desc) {
    if (pso == nullptr || desc == nullptr || desc->pPipelineStateSubobjectStream == nullptr) {
        return;
    }

    const auto* base = static_cast<const uint8_t*>(desc->pPipelineStateSubobjectStream);
    const auto size = desc->SizeInBytes;
    D3D12_SHADER_BYTECODE ps{};
    D3D12_INPUT_LAYOUT_DESC il{};
    bool depth = true, stencil = false;  // the stream defaults (D3D12_DEPTH_STENCIL_DESC's): depth on, stencil off
    DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
    size_t offset = 0;

    while (offset + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= size) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
        std::memcpy(&type, base + offset, sizeof(type));
        size_t advance = 0;
        bool ok = true;

        switch ((int)type) {
        case 0: { ID3D12RootSignature* v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 2: { ok = read_payload(base, size, offset, ps, advance); break; }
        case 1: case 3: case 4: case 5: case 6: case 24: case 25: { D3D12_SHADER_BYTECODE v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 7: { D3D12_STREAM_OUTPUT_DESC v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 8: { D3D12_BLEND_DESC v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 9: case 18: { UINT v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 10: { D3D12_RASTERIZER_DESC v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 11: { D3D12_DEPTH_STENCIL_DESC v{}; ok = read_payload(base, size, offset, v, advance); depth = v.DepthEnable; stencil = v.StencilEnable; break; }
        case 12: { ok = read_payload(base, size, offset, il, advance); break; }
        case 13: { D3D12_INDEX_BUFFER_STRIP_CUT_VALUE v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 14: { D3D12_PRIMITIVE_TOPOLOGY_TYPE v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 15: { D3D12_RT_FORMAT_ARRAY v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 16: { DXGI_FORMAT v{}; ok = read_payload(base, size, offset, v, advance); dsv = v; break; }
        case 17: { DXGI_SAMPLE_DESC v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 19: { D3D12_CACHED_PIPELINE_STATE v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 20: { D3D12_PIPELINE_STATE_FLAGS v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 21: { D3D12_DEPTH_STENCIL_DESC1 v{}; ok = read_payload(base, size, offset, v, advance); depth = v.DepthEnable; stencil = v.StencilEnable; break; }
        case 22: { D3D12_VIEW_INSTANCING_DESC v{}; ok = read_payload(base, size, offset, v, advance); break; }
        default: ok = false; break;
        }

        if (!ok || advance == 0) {
            break;
        }

        offset += advance;
    }

    const bool read_all = offset >= size;  // a subobject this does not know stops the walk: depth-stencil use unknown

    const auto bits = (uint8_t)(!read_all ? DS_UNKNOWN : dsv == DXGI_FORMAT_UNKNOWN ? 0 : (depth ? 1 : 0) | (stencil ? 2 : 0));
    note_pso(pso, ps, il, DsInfo{bits, dsv});
}

void on_list_reset(ID3D12GraphicsCommandList* list) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::reset};
    timer.state(list)->reset(g_epoch.load(std::memory_order_relaxed));
}

void on_pso_bound(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::pso};
    auto* s = timer.state(list);
    s->game_pso = pso;  // resolved at the first draw into the UI that uses it (resolve_pso)
    s->set_kinds |= K_PSO;
    s->fresh |= K_PSO;
    s->pso_resolved = false;
    s->dirty_pso = true;
}

// what the bound pipeline is (a recognised Slate / flag pipeline, one made before the hooks): looked up once per bind, at its
// first draw into the UI (a pipeline bound before the UI target was bound is resolved there too)
void resolve_pso(ListState* s) {
    const auto pso = s->game_pso;
    s->pso_resolved = true;
    s->slate = false;
    s->flag_ps = false;
    s->pre = false;
    s->ds = DsInfo{DS_UNKNOWN};

    if (pso == nullptr) {
        return;
    }

    {
        std::shared_lock _{g_pso_mutex};

        if (const auto it = g_ds_psos.find(pso); it != g_ds_psos.end()) {
            s->ds = it->second;
        } else if (g_all_psos.contains(pso)) {
            s->ds = DsInfo{};  // no depth-stencil format
        }

        if (const auto it = g_psos.find(pso); it != g_psos.end()) {
            s->slate = true;
            s->flag_ps = true;
            s->info = it->second;
        } else if (!g_all_psos.contains(pso)) {
            s->pre = true;  // made before the hooks: not recognised
        }
    }
}

void on_root_signature_bound(ID3D12GraphicsCommandList* list, ID3D12RootSignature* rs) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::rs};
    auto* s = timer.state(list);
    s->set_kinds |= K_RS;
    s->fresh |= K_RS;

    if (s->rs != rs) {
        s->rs = rs;
        s->globals = 0;  // a new root signature invalidates the bound root arguments
        s->args_set = 0;
        s->dirty_args = 0;
        s->dirty_rs = true;
    }
}

void on_root_cbv(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!active() || list == nullptr || index >= MAX_ROOT) {
        return;
    }

    CaptureTimer timer{Hook::cbv};
    auto* s = timer.state(list);

    if (index == GLOBALS_ROOT) {
        s->globals = va;
    }

    set_arg(*s, index, arg_cbv, va);
}

void on_scissor(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RECT* rects) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::scissors};
    auto* s = timer.state(list);
    s->has_scissor = count > 0 && rects != nullptr;

    if (s->has_scissor) {
        s->scissor = rects[0];
    }

    s->rare_state |= count > 4 ? 4 : 0;
    s->sc_count = rects != nullptr ? (std::min)(count, MAX_SCISSORS) : 0;
    std::copy_n(rects != nullptr ? rects : s->scs.data(), s->sc_count, s->scs.data());
    s->dirty_scs = true;
    s->set_kinds |= K_SCS;
    s->fresh |= K_SCS;
}

void on_vertex_buffers(ID3D12GraphicsCommandList* list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) {
    if (!active() || list == nullptr || count == 0) {
        return;
    }

    CaptureTimer timer{Hook::vb};
    auto* s = timer.state(list);

    if (start == 0) {
        s->vb0 = views != nullptr ? views[0] : D3D12_VERTEX_BUFFER_VIEW{};
    }

    for (UINT i = 0; i < count; ++i) {
        const auto slot = start + i;

        if (slot >= MAX_VB) {
            break;  // past the D3D12 limit (the debug layer rejects it)
        }

        s->rare_state |= slot >= 4 && views != nullptr ? 8 : 0;

        s->vbs[slot] = views != nullptr ? views[i] : D3D12_VERTEX_BUFFER_VIEW{};
        s->dirty_vbs |= 1u << slot;
        s->fresh_vbs |= 1u << slot;
        s->vbs_set = views != nullptr ? s->vbs_set | (1u << slot) : s->vbs_set & ~(1u << slot);
    }
}

void on_index_buffer(ID3D12GraphicsCommandList* list, const D3D12_INDEX_BUFFER_VIEW* view) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::ib};
    auto* s = timer.state(list);
    s->ib = view != nullptr ? *view : D3D12_INDEX_BUFFER_VIEW{};
    s->dirty_ib = true;
    s->set_kinds |= K_IB;
    s->fresh |= K_IB;
}

// a draw into the UI target: its changed state and the draw itself become replay ops (or the frame is dropped)
void record_ui_draw(ListState& s, bool indexed, UINT count, UINT start_index, INT base_vertex, UINT start_vertex, UINT instances,
    UINT start_instance, uint32_t scan_index) {
    const auto drop = [&](std::atomic<uint64_t>& cause) {
        cause.fetch_add(1, std::memory_order_relaxed);
        s.dropped = true;
    };

    if (!s.valid || s.epoch != g_epoch.load(std::memory_order_relaxed) || s.game_pso == nullptr || s.rs == nullptr) {
        drop(g_rdrop_state);
        return;
    }

    // (3a) the pipeline's depth-stencil use: one that tests neither draws the same without the game's view; the replay
    // binds one of its format (ours, untouched) so the pipeline and the bound view agree
    const auto ds = s.ds;  // resolve_pso: DS_UNKNOWN for a pipeline made before the hooks

    if (s.dsv_bound) {
        if (ds.bits & DS_UNKNOWN) {
            g_dsv_unknown.fetch_add(1, std::memory_order_relaxed);
        } else {
            g_dsv_depth.fetch_add(ds.bits & 1, std::memory_order_relaxed);
            g_dsv_stencil.fetch_add((ds.bits >> 1) & 1, std::memory_order_relaxed);
        }

        for (uint32_t i = 0; i < 3; ++i) {
            g_dsv_totals[i].fetch_add((ds.bits >> i) & 1, std::memory_order_relaxed);
        }

        if (ds.bits & DS_UNKNOWN) {
            drop(g_rdrop_dsv);
            return;
        }

        if (ds.bits != 0) {
            // the planes it tests must have been cleared in this recording (then our view holds the same)
            if ((s.ds_known & ds.bits) != ds.bits) {
                drop(g_rdrop_ds_unknown);
                return;
            }

            g_dsv_tested_replayed.fetch_add(1, std::memory_order_relaxed);
            g_dsv_totals[4].fetch_add(1, std::memory_order_relaxed);
        } else {
            g_dsv_replayed.fetch_add(1, std::memory_order_relaxed);
            g_dsv_totals[3].fetch_add(1, std::memory_order_relaxed);
        }
    }

    // no view in the game: the replay binds none either where the pipeline tests (as the game drew it)
    const auto replay_dsv = ds.bits == 0 || s.dsv_bound ? ds.format : DXGI_FORMAT_UNKNOWN;

    if (s.ui_render_pass) {
        drop(g_rdrop_render_pass);
        return;
    }

    ++s.ui_draws;
    s.flag_ui_draws += scan_index != 0 ? 1 : 0;

    // state this draw's replay uses that was set before the UI target was bound (a strict UI window would not have it)
    {
        auto carried = s.set_kinds & ~s.fresh;
        carried &= indexed ? ~0u : ~(uint32_t)K_IB;
        const bool args = (s.args_set & ~s.fresh_args) != 0;
        const bool vbs = (s.vbs_set & ~s.fresh_vbs) != 0;
        g_carried_draws.fetch_add(1, std::memory_order_relaxed);

        if (carried != 0 || args || vbs) {
            g_carried_any.fetch_add(1, std::memory_order_relaxed);

            for (uint32_t i = 0; i < CARRIED_KINDS; ++i) {
                const bool c = i < 9 ? (carried >> i) & 1 : i == 9 ? args : vbs;

                if (c) {
                    g_carried[i].fetch_add(1, std::memory_order_relaxed);
                    g_carried_totals[i].fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }

    if (REPLAY == Replay::flagged_mask && scan_index == 0) {
        return;  // b1: only the flagged draws go into the mask (their state is still emitted at the next one)
    }

    emit_state(s);

    if (replay_dsv != s.replay_dsv) {
        s.ops.emplace_back(Op{OpType::dsv}).a = (uint32_t)replay_dsv;
        s.replay_dsv = replay_dsv;
    }

    auto& o = s.ops.emplace_back(Op{OpType::draw});
    o.a = indexed ? 1u : 0u;
    o.b = scan_index;
    o.k[0] = count;
    o.k[1] = instances;
    o.k[2] = indexed ? start_index : start_vertex;
    o.k[3] = (uint32_t)base_vertex;
    o.k[4] = start_instance;
}

void on_draw(ID3D12GraphicsCommandList* list, bool indexed, UINT count, UINT start_index, INT base_vertex, UINT start_vertex,
    UINT instances, UINT start_instance) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::draw};
    auto* s = timer.state(list);

    if (!s->ui_bound) {
        ++s->other_draws;
        return;  // only draws into the UI target are scanned and replayed (their state is kept by every hook)
    }

    if (!s->pso_resolved) {
        resolve_pso(s);
    }

    uint32_t scan_index = 0;  // the scan draw this draw got (index + 1), 0 = none

    if (s->slate) {
        const auto before = s->draws.size();
        on_slate_draw(*s, indexed, count, start_index, base_vertex, start_vertex);

        if (s->draws.size() > before) {
            scan_index = (uint32_t)s->draws.size();
        }
    } else if (s->pre && s->slate_seen && s->rs != nullptr) {
        // a draw on a pipeline made before the hooks, with a Slate root signature, after a recognised Slate draw of this
        // recording: it counts once another recognised Slate draw follows (inside the Slate pass, not trailing after it)
        std::shared_lock _{g_pso_mutex};

        if (g_slate_rs.contains(s->rs)) {
            ++s->pre_pending;
        }
    }

    record_ui_draw(*s, indexed, count, start_index, base_vertex, start_vertex, instances, start_instance, scan_index);
}

void on_dispatch(ID3D12GraphicsCommandList* list, bool indirect) {
    if (!active() || list == nullptr) {
        return;
    }

    auto* s = list == t_ctx.list && t_ctx.state != nullptr ? t_ctx.state : state_slow(list);
    ++(indirect ? s->indirect : s->dispatches);
}

// under g_gpu_mutex: the target's depth-stencil views for every format the ops bind
bool ensure_replay_dsvs(ID3D12GraphicsCommandList* list, const std::vector<Op>& ops) {
    ComPtr<ID3D12Device> device{};

    for (const auto& o : ops) {
        const auto format = o.type == OpType::dsv ? (DXGI_FORMAT)o.a : o.type == OpType::clear_dsv ? (DXGI_FORMAT)o.p : DXGI_FORMAT_UNKNOWN;

        if (format == DXGI_FORMAT_UNKNOWN || g_target.dsv(format).ptr != 0) {
            continue;
        }

        if (device == nullptr && (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)) {
            return false;
        }

        if (!g_target.ensure_dsv(device.Get(), format)) {
            return false;
        }
    }

    return true;
}

void on_close(ID3D12GraphicsCommandList* list) {
    if (!active() || list == nullptr) {
        return;
    }

    const auto start = __rdtsc();
    flush_thread_capture();
    auto* s = state_for(list);
    s->slate_seen = false;
    s->pre_pending = 0;
    const auto dropped = s->dropped;
    s->dropped = false;

    if (std::exchange(s->pre_seen, false)) {
        const auto frame = g_frame.load();
        g_pre_frame[frame % SLOTS].store(frame, std::memory_order_relaxed);
    }

    std::vector<Draw> draws{};
    draws.swap(s->draws);
    std::vector<Op> ops{};
    ops.swap(s->ops);
    std::vector<uint32_t> blob{};
    blob.swap(s->blob);
    if (s->ui_draws != 0) {
        g_ui_lists.fetch_add(1, std::memory_order_relaxed);

        for (uint32_t i = 0; i < 4; ++i) {
            if (s->rare_state & (1u << i)) {
                g_rare_state[i].fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    s->rare_state = 0;

    if (s->flag_ui_draws != 0) {
        g_hud_lists.fetch_add(1, std::memory_order_relaxed);
        g_hud_lists_other.fetch_add(s->other_draws + s->dispatches + s->indirect != 0 ? 1 : 0, std::memory_order_relaxed);
        g_hud_other_draws.fetch_add(s->other_draws, std::memory_order_relaxed);
        g_hud_dispatches.fetch_add(s->dispatches, std::memory_order_relaxed);
        g_hud_indirect.fetch_add(s->indirect, std::memory_order_relaxed);
    }

    s->other_draws = s->dispatches = s->indirect = 0;
    g_frame_ui_draws.fetch_add(s->ui_draws, std::memory_order_relaxed);
    g_frame_flag_ui_draws.fetch_add(s->flag_ui_draws, std::memory_order_relaxed);
    g_frame_ops.fetch_add(ops.size(), std::memory_order_relaxed);
    s->ui_draws = s->flag_ui_draws = 0;
    const bool direct = list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT;
    const auto done = [&] {
        ops.clear();
        s->ops.swap(ops);  // keep the capacity for the next recording
        blob.clear();
        s->blob.swap(blob);
        g_close_ticks.fetch_add(__rdtsc() - start, std::memory_order_relaxed);
    };

    // a dropped draw (or a Slate / UI list we cannot append to) makes the frame this list is closed in incomplete: the
    // tag every other Slate list closed in the same frame carries
    if (dropped || ((!draws.empty() || !ops.empty()) && !direct)) {
        mark_incomplete(g_frame.load());
    }

    if ((draws.empty() && ops.empty()) || !direct) {
        done();
        return;
    }

    Tagged tagged{};
    {
        std::scoped_lock _{g_gpu_mutex};

        if (!g_rects.ready() && !g_failed) {
            ComPtr<ID3D12Device> device{};
            std::string error{};

            if (FAILED(list->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr) {
                error = "GetDevice failed";
            } else {
                g_rects.init(device.Get(), error);
            }

            if (!g_rects.ready()) {
                g_failed = true;
                spdlog::error("[HUDCutout] Cut out for each eye: the Slate scan could not be made ({}); hiding the cut-outs", error);
            } else {
                spdlog::info("[HUDCutout] Cut out for each eye: Slate scan ready (up to {} rects, {} Slate draws per frame; replay {})", MAX_RECTS,
                    MAX_DRAWS, REPLAY == Replay::without_flagged ? "without the flagged draws" : "of the flagged draws as a mask");
            }
        }

        if (!g_rects.ready()) {
            done();
            return;
        }

        const auto frame = g_frame.load();
        tagged.tag = frame;

        if (g_pred_frame != frame) {
            g_pred_frame = frame;
            g_pred_next = 0;
        }

        const auto pred_base = g_pred_next;

        if (pred_base + draws.size() > MAX_DRAWS) {
            mark_incomplete(frame);  // never past the frame's predicate slot (the per-frame draw cap keeps it below)
            done();
            return;
        }

        if (!draws.empty()) {
            g_pred_next += (uint32_t)draws.size();
            tagged.reset = g_reset_frame != frame;

            if (g_rects.record(list, draws, frame, tagged.reset, pred_base)) {
                g_reset_frame = frame;
                tagged.scan = true;
            }
        }

        if (!ops.empty()) {
            bool clear_known = REPLAY == Replay::flagged_mask;

            if (REPLAY == Replay::without_flagged) {
                std::scoped_lock __{g_clear_mutex};
                clear_known = g_ui_clear_known;
            }

            if (g_target.res == nullptr) {
                g_rdrop_no_target.fetch_add(1, std::memory_order_relaxed);
                mark_incomplete(frame);
            } else if (!clear_known) {
                g_rdrop_no_clear.fetch_add(1, std::memory_order_relaxed);
                mark_incomplete(frame);
            } else if (!ensure_replay_dsvs(list, ops)) {
                g_rdrop_no_dsv.fetch_add(1, std::memory_order_relaxed);
                mark_incomplete(frame);
            } else {
                append_replay(list, ops, blob, g_target.res.Get(), g_target.rtv, g_rects.pred(), tagged.scan, frame, pred_base,
                    [](DXGI_FORMAT f) { return g_target.dsv(f); });
                tagged.replay = true;
            }
        }
    }

    done();

    if (tagged.scan || tagged.replay) {
        std::scoped_lock _{g_tag_mutex};
        g_closed[list] = tagged;  // a recording closed again without being submitted replaces the old one
    }
}

void on_execute(UINT count, ID3D12CommandList* const* lists) {
    if (!active() || lists == nullptr || count == 0) {
        return;
    }

    std::scoped_lock _{g_tag_mutex};

    if (g_closed.empty()) {
        return;
    }

    for (UINT i = 0; i < count; ++i) {
        if (const auto it = g_closed.find(lists[i]); it != g_closed.end()) {
            g_submitted.push_back(it->second);
            g_closed.erase(it);
        }
    }
}

uint64_t frame_tag(bool stencil_cleared, bool fighters) {
    const auto frame = g_frame.fetch_add(1);
    g_frame_read[frame % SLOTS] = {stencil_cleared, fighters};
    g_ever_cleared = g_ever_cleared || stencil_cleared;
    std::vector<Tagged> submitted{};
    {
        std::scoped_lock _{g_tag_mutex};
        submitted.swap(g_submitted);
    }

    if (!active()) {
        return 0;
    }

    uint64_t tag = 0;
    std::scoped_lock _{g_window_mutex};
    auto& w = g_window;
    ++w.frames;

    // the frame is the replay's: every list of it submitted since the last present with one tag (the replay target was
    // cleared at the last present, replay_target() checks that)
    const auto first_replay = std::find_if(submitted.begin(), submitted.end(), [](const Tagged& t) { return t.replay; });

    if (submitted.empty()) {
        ++w.no_list;
    } else if (std::any_of(submitted.begin(), submitted.end(), [&](const Tagged& t) { return t.tag != submitted.front().tag; })) {
        ++w.split;
    } else if (g_incomplete[submitted.front().tag % SLOTS].load(std::memory_order_relaxed) == submitted.front().tag) {
        ++w.incomplete;
    } else if (first_replay == submitted.end()) {
        ++w.no_replay;
    } else {
        tag = submitted.front().tag;
        ++w.used;
    }

    // pre-hook draws in it: in a row over the frames with fighters and Slate lists (the others say nothing either way)
    {
        const bool pre = std::any_of(submitted.begin(), submitted.end(), [](const Tagged& t) {
            return g_pre_frame[t.tag % SLOTS].load(std::memory_order_relaxed) == t.tag;
        });
        w.pre_frames += pre ? 1 : 0;
        w.pre_fighter_frames += pre && fighters ? 1 : 0;

        if (fighters && !submitted.empty()) {
            g_pre_run = pre ? g_pre_run + 1 : 0;
        }
    }

    // the recording threads' CPU time and draw counts since the last present
    {
        // the frame's capture time, scaled from its timed calls (one in CAP_SAMPLE) to all of them
        const auto sampled_ticks = g_cap_ticks.exchange(0, std::memory_order_relaxed);
        const auto calls = g_cap_calls.exchange(0, std::memory_order_relaxed);
        const auto sampled = g_cap_sampled.exchange(0, std::memory_order_relaxed);
        const auto cap = sampled != 0 ? (uint64_t)((double)sampled_ticks * (double)calls / (double)sampled) : 0;
        const auto close = g_close_ticks.exchange(0, std::memory_order_relaxed);
        w.cap_calls += calls;
        w.cap_sampled += sampled;
        w.cap_sampled_ticks += sampled_ticks;
        const auto ui = g_frame_ui_draws.exchange(0, std::memory_order_relaxed);
        const auto flag = g_frame_flag_ui_draws.exchange(0, std::memory_order_relaxed);
        const auto ops = g_frame_ops.exchange(0, std::memory_order_relaxed);
        w.cap_ticks += cap;
        w.cap_max_ticks = (std::max)(w.cap_max_ticks, cap);
        w.close_ticks += close;
        w.close_max_ticks = (std::max)(w.close_max_ticks, close);
        w.ui_draws += ui;
        w.ui_draws_max = (std::max)(w.ui_draws_max, ui);
        w.flag_ui_draws += flag;
        w.flag_ui_draws_max = (std::max)(w.flag_ui_draws_max, flag);
        w.ops += ops;
    }

    // the count of a frame SLOTS / 2 back, as the GPU wrote it (> MAX_RECTS: the pass cut nothing in it)
    if (frame > SLOTS / 2) {
        std::scoped_lock __{g_gpu_mutex};
        uint32_t n{};

        if (g_rects.read_count(frame - SLOTS / 2, n)) {
            w.overflow += n > MAX_RECTS ? 1 : 0;
            w.rects_max = std::max<uint64_t>(w.rects_max, n);

            if (const auto& r = g_frame_read[(frame - SLOTS / 2) % SLOTS]; r.cleared) {
                g_uncleared_frames = 0;
            } else if (n > 0 && r.fighters) {
                ++g_uncleared_frames;
            } else if (n > 0 && !g_ever_cleared) {
                if (++g_unseen_frames == UNSEEN_LOG) {
                    spdlog::info("[HUDCutout] Cut out for each eye: {} frames with marked HUD draws and no fighters recognised so far "
                                 "(custom depth draws). Normal before the first fight; after one, fighters are no longer recognised "
                                 "and the game's own cut-outs stay", UNSEEN_LOG);
                }
            }
        }
    }

    return tag;
}

void on_render_targets(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::rts};
    auto* s = timer.state(list);
    const auto ui = g_ui.load(std::memory_order_relaxed);
    // rtvs[0] is the first view in both forms (an array of handles, or one handle to a contiguous range)
    const auto info = count == 1 && rtvs != nullptr ? rtv_info(rtvs[0].ptr) : RtvInfo{};
    const bool was_bound = s->ui_bound;
    s->ui_bound = ui != nullptr && info.resource == ui;

    if (s->ui_bound && !was_bound) {
        s->fresh = 0;  // the UI pass starts: what is set from here on is "fresh", the rest carried into it
        s->fresh_args = 0;
        s->fresh_vbs = 0;
    }
    s->dsv_bound = dsv != nullptr;

    if (const auto h = dsv != nullptr ? dsv->ptr : 0; h != s->dsv_handle) {
        s->dsv_handle = h;
        s->ds_known = 0;  // another view: what it holds is not known until it is cleared in this recording
    }

    if (s->ui_bound) {
        g_ui_rtv_format.store((int)info.format, std::memory_order_relaxed);
    }
}

void on_viewports(ID3D12GraphicsCommandList* list, UINT count, const D3D12_VIEWPORT* viewports) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::viewports};
    auto* s = timer.state(list);

    s->rare_state |= count > 2 ? 2 : 0;
    s->vp_count = viewports != nullptr ? (std::min)(count, MAX_VIEWPORTS) : 0;
    std::copy_n(viewports != nullptr ? viewports : s->vps.data(), s->vp_count, s->vps.data());
    s->dirty_vps = true;
    s->set_kinds |= K_VPS;
    s->fresh |= K_VPS;
}

void on_topology(ID3D12GraphicsCommandList* list, D3D12_PRIMITIVE_TOPOLOGY topology) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::topology};
    auto* s = timer.state(list);
    s->topology = topology;
    s->dirty_topology = true;
    s->set_kinds |= K_TOPOLOGY;
    s->fresh |= K_TOPOLOGY;
}

void on_blend_factor(ID3D12GraphicsCommandList* list, const FLOAT* factor) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::blend};
    auto* s = timer.state(list);
    s->blend = factor != nullptr ? std::array<float, 4>{factor[0], factor[1], factor[2], factor[3]} : std::array<float, 4>{1, 1, 1, 1};
    s->dirty_blend = true;
    s->set_kinds |= K_BLEND;
    s->fresh |= K_BLEND;
}

void on_stencil_ref(ID3D12GraphicsCommandList* list, UINT ref) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::stencil};
    auto* s = timer.state(list);
    s->stencil_ref = ref;
    s->dirty_stencil = true;
    s->set_kinds |= K_STENCIL;
    s->fresh |= K_STENCIL;
}

void on_descriptor_heaps(ID3D12GraphicsCommandList* list, UINT count, ID3D12DescriptorHeap* const* heaps) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::heaps};
    auto* s = timer.state(list);
    s->heap_count = heaps != nullptr ? (std::min)(count, 2u) : 0;
    s->heaps[0] = s->heap_count > 0 ? heaps[0] : nullptr;
    s->heaps[1] = s->heap_count > 1 ? heaps[1] : nullptr;
    s->dirty_heaps = true;
    s->set_kinds |= K_HEAPS;
    s->fresh |= K_HEAPS;
}

void on_root_table(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table) {
    if (!active() || list == nullptr || index >= MAX_ROOT) {
        return;
    }

    CaptureTimer timer{Hook::table};
    set_arg(*timer.state(list), index, arg_table, table.ptr);
}

void on_root_constants(ID3D12GraphicsCommandList* list, UINT index, UINT count, const void* data, UINT offset) {
    if (!active() || list == nullptr || index >= MAX_ROOT) {
        return;
    }

    CaptureTimer timer{Hook::constants};
    auto* s = timer.state(list);
    auto& g = s->args[index];

    if (data == nullptr || offset + count > MAX_ARG_CONSTANTS) {
        return;  // past the D3D12 limit (the debug layer rejects it)
    }

    const auto bit = 1ull << index;
    s->rare_state |= offset + count > 16 ? 1 : 0;

    if ((s->args_set & bit) == 0 || g.kind != arg_constants) {
        g.kind = arg_constants;
        g.n = 0;
        s->args_set |= bit;
    }

    std::memcpy(s->consts[index].data() + offset, data, sizeof(uint32_t) * count);
    g.n = (std::max)(g.n, offset + count);
    s->dirty_args |= bit;
    s->fresh_args |= bit;
}

void on_root_srv(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!active() || list == nullptr || index >= MAX_ROOT) {
        return;
    }

    CaptureTimer timer{Hook::srv};
    set_arg(*timer.state(list), index, arg_srv, va);
}

void on_root_uav(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    if (!active() || list == nullptr || index >= MAX_ROOT) {
        return;
    }

    CaptureTimer timer{Hook::uav};
    set_arg(*timer.state(list), index, arg_uav, va);
}

void on_clear_rtv(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT* color, UINT count, const D3D12_RECT* rects) {
    if (!active() || list == nullptr || color == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::clear};
    const auto ui = g_ui.load(std::memory_order_relaxed);

    if (ui == nullptr || rtv_resource(rtv.ptr) != ui) {
        return;
    }

    if (count == 0 || rects == nullptr) {
        std::scoped_lock _{g_clear_mutex};
        g_ui_clear = {color[0], color[1], color[2], color[3]};
        g_ui_clear_known = true;
    }

    // in a recording: a clear of the UI between its draws is replayed in place
    auto* s = state_for(list);

    if (!s->valid || s->epoch != g_epoch.load(std::memory_order_relaxed)) {
        return;  // a list the replay does not know from its reset: if it draws into the UI too, that drops the frame
    }

    const auto n = rects != nullptr ? count : 0;
    const auto off = (uint32_t)s->blob.size();

    if (n != 0) {
        s->blob.resize(off + n * (sizeof(D3D12_RECT) / 4));
        std::memcpy(s->blob.data() + off, rects, sizeof(D3D12_RECT) * n);
    }

    auto& o = s->ops.emplace_back(Op{OpType::clear});
    o.a = n;
    o.off = off;
    std::memcpy(o.k.data(), color, sizeof(float) * 4);
}

void on_dsv_created(ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    auto format = DXGI_FORMAT_UNKNOWN;

    if (resource != nullptr) {
        switch (const auto f = resource->GetDesc().Format) {
        case DXGI_FORMAT_R24G8_TYPELESS: format = DXGI_FORMAT_D24_UNORM_S8_UINT; break;
        case DXGI_FORMAT_R32G8X24_TYPELESS: format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; break;
        case DXGI_FORMAT_R32_TYPELESS: format = DXGI_FORMAT_D32_FLOAT; break;
        case DXGI_FORMAT_R16_TYPELESS: format = DXGI_FORMAT_D16_UNORM; break;
        case DXGI_FORMAT_D24_UNORM_S8_UINT: case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_D16_UNORM:
            format = f;
            break;
        default: break;
        }
    }

    std::unique_lock _{g_dsv_mutex};

    if (format != DXGI_FORMAT_UNKNOWN) {
        g_dsv_format[handle.ptr] = format;
    } else {
        g_dsv_format.erase(handle.ptr);
    }
}

void on_clear_dsv(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil,
    UINT count, const D3D12_RECT* rects) {
    if (!active() || list == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::clear_dsv};
    auto* s = timer.state(list);

    // only the view bound with the UI, in a recording the replay knows from its reset
    if (!s->ui_bound || !s->dsv_bound || dsv.ptr != s->dsv_handle || !s->valid || s->epoch != g_epoch.load(std::memory_order_relaxed)) {
        return;
    }

    const auto format = dsv_format(dsv.ptr);

    if (format == DXGI_FORMAT_UNKNOWN) {
        return;  // not replayable: the draws that test it stay dropped (its content stays unknown)
    }

    const auto n = rects != nullptr ? count : 0;

    if (n == 0) {
        // a full clear: this plane is known from here (a partial one leaves it as it was)
        s->ds_known |= (uint8_t)(((flags & D3D12_CLEAR_FLAG_DEPTH) ? 1 : 0) | ((flags & D3D12_CLEAR_FLAG_STENCIL) ? 2 : 0));
    }

    const auto off = (uint32_t)s->blob.size();

    if (n != 0) {
        s->blob.resize(off + n * (sizeof(D3D12_RECT) / 4));
        std::memcpy(s->blob.data() + off, rects, sizeof(D3D12_RECT) * n);
    }

    auto& o = s->ops.emplace_back(Op{OpType::clear_dsv});
    o.a = n;
    o.b = (uint32_t)flags;
    o.p = (uint64_t)format;
    o.off = off;
    std::memcpy(&o.k[0], &depth, sizeof(depth));
    o.k[1] = stencil;
}

void on_render_pass(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts) {
    if (!active() || list == nullptr || rts == nullptr) {
        return;
    }

    CaptureTimer timer{Hook::render_pass};
    const auto ui = g_ui.load(std::memory_order_relaxed);

    for (UINT i = 0; i < count; ++i) {
        if (ui != nullptr && rtv_resource(rts[i].cpuDescriptor.ptr) == ui) {
            state_for(list)->ui_render_pass = true;  // the UI drawn in a render pass: its draws are not replayed
        }
    }
}

void on_rtv_created(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    const auto format = resource == nullptr ? DXGI_FORMAT_UNKNOWN : desc != nullptr ? desc->Format : resource->GetDesc().Format;
    std::unique_lock _{g_rtv_mutex};

    if (resource != nullptr) {
        g_rtv[handle.ptr] = RtvInfo{resource, format};
    } else {
        g_rtv.erase(handle.ptr);
    }
}

void set_ui(ID3D12Device* device, ID3D12Resource* ui, DXGI_FORMAT typed_format) {
    g_ui.store(ui, std::memory_order_relaxed);

    if (device == nullptr || ui == nullptr) {
        return;
    }

    const auto d = ui->GetDesc();
    // the view format the game draws into the UI with, once seen (a typeless UI may be drawn as sRGB); until then the
    // UI's typed format
    const auto seen = (DXGI_FORMAT)g_ui_rtv_format.load(std::memory_order_relaxed);
    const auto view_format = seen != DXGI_FORMAT_UNKNOWN ? seen : typed_format;
    std::scoped_lock _{g_gpu_mutex};
    const auto frame = g_frame.load();
    std::erase_if(g_retired, [&](const auto& r) { return r.second <= frame; });

    if (g_target.res != nullptr && g_target.ui == ui && g_target.width == d.Width && g_target.height == d.Height && g_target.format == view_format) {
        return;
    }

    if (g_target.res != nullptr) {
        g_retired.emplace_back(std::move(g_target), frame + 120);  // lists recorded for it may still be in flight
        g_target = Target{};
    }

    Target t{};
    t.ui = ui;
    t.width = d.Width;
    t.height = d.Height;
    t.format = view_format;
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = d.Width;
    rd.Height = d.Height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = d.Format;  // the UI's own (typeless or typed): the pass's view and the game's view format both fit
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};

    if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, TARGET_READ_STATE, nullptr, IID_PPV_ARGS(&t.res))) ||
        FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&t.heap)))) {
        spdlog::error("[HUDCutout] Cut out for each eye: the replay target ({}x{}) could not be made", d.Width, d.Height);
        return;  // tried again next present; frames without it are not cut
    }

    t.rtv = t.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC rv{};
    rv.Format = view_format;
    rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView(t.res.Get(), &rv, t.rtv);
    g_target = std::move(t);  // valid_from: not before its first clear (end_frame)
    spdlog::info("[HUDCutout] Cut out for each eye: replay target {}x{} (resource format {}, view format {})", d.Width, d.Height, (int)d.Format,
        (int)view_format);
}

ID3D12Resource* replay_target(uint64_t tag) {
    std::scoped_lock _{g_gpu_mutex};

    if (g_target.res == nullptr || tag == 0) {
        return nullptr;  // tag 0: frame_tag() did not use the frame (counted there under its own cause)
    }

    if (tag < g_target.valid_from || tag == g_target.dirty_frame) {
        g_rdrop_not_cleared.fetch_add(1, std::memory_order_relaxed);  // the frame's replays did not start on a cleared target
        return nullptr;
    }

    return g_target.res.Get();
}

void end_frame(ID3D12CommandQueue* queue) {
    if (!active() || queue == nullptr) {
        return;
    }

    std::array<float, 4> colour{};

    if (REPLAY == Replay::without_flagged) {
        std::scoped_lock _{g_clear_mutex};
        colour = g_ui_clear;  // zero until the game's clear of the UI is seen (frames are not used until then)
    }

    std::scoped_lock _{g_gpu_mutex};
    auto& c = g_clear_list;

    if (g_target.res == nullptr || c.failed) {
        return;
    }

    const auto next = g_frame.load();  // the frame the lists recorded from now on carry

    if (c.list == nullptr) {
        ComPtr<ID3D12Device> device{};
        bool ok = SUCCEEDED(queue->GetDevice(IID_PPV_ARGS(&device))) && device != nullptr &&
                  SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&c.fence)));

        for (auto& a : c.alloc) {
            ok = ok && SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)));
        }

        ok = ok && SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, c.alloc[0].Get(), nullptr, IID_PPV_ARGS(&c.list))) &&
             SUCCEEDED(c.list->Close());

        if (!ok) {
            c = ClearList{};
            c.failed = true;
            spdlog::error("[HUDCutout] Cut out for each eye: the replay target's clear list could not be made; nothing is cut");
            return;
        }
    }

    const auto slot = c.next_slot++ % (uint32_t)c.alloc.size();

    if (c.fence->GetCompletedValue() < c.fence_value[slot] || FAILED(c.alloc[slot]->Reset()) ||
        FAILED(c.list->Reset(c.alloc[slot].Get(), nullptr))) {
        g_target.dirty_frame = next;  // never wait on the present thread: the next frame starts on an uncleared target
        return;
    }

    D3D12_RESOURCE_BARRIER b = transition(g_target.res.Get(), TARGET_READ_STATE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.list->ResourceBarrier(1, &b);
    c.list->ClearRenderTargetView(g_target.rtv, colour.data(), 0, nullptr);
    b = transition(g_target.res.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, TARGET_READ_STATE);
    c.list->ResourceBarrier(1, &b);

    if (FAILED(c.list->Close())) {
        g_target.dirty_frame = next;
        return;
    }

    ID3D12CommandList* ls[]{c.list.Get()};
    queue->ExecuteCommandLists(1, ls);
    c.fence_value[slot] = ++c.next_value;
    queue->Signal(c.fence.Get(), c.fence_value[slot]);
    g_target.valid_from = (std::min)(g_target.valid_from, next);
}

ID3D12Resource* buffer() {
    std::scoped_lock _{g_gpu_mutex};
    return g_rects.ready() ? g_rects.buffer() : nullptr;
}

bool failed() {
    std::scoped_lock _{g_gpu_mutex};
    return g_failed;
}

bool is_flag_pipeline(ID3D12PipelineState* pso) {
    std::shared_lock _{g_pso_mutex};
    return g_psos.contains(pso);
}

bool seen_flag_pipelines() {
    return g_seen_flag.load(std::memory_order_relaxed);
}

bool own_cut_on() {
    return g_uncleared_frames.load(std::memory_order_relaxed) >= UNCLEARED_MAX;
}

uint32_t uncleared_frames() {
    return g_uncleared_frames.load(std::memory_order_relaxed);
}

uint32_t unseen_frames() {
    return g_unseen_frames.load(std::memory_order_relaxed);
}

bool pre_hook_lasting() {
    return g_pre_run.load(std::memory_order_relaxed) >= PRE_HOOK_MAX;
}

double seconds_without_slate() {
    if (!active()) {
        return 0.0;
    }

    const auto since = (std::max)(g_last_slate.load(std::memory_order_relaxed), g_active_since.load(std::memory_order_relaxed));
    return since < 0.0 ? 0.0 : now_s() - since;
}

void log_ps_summary() {
    std::scoped_lock _{g_ps_mutex};
    const auto& a = g_ps_stats;
    auto& b = g_ps_stats_logged;

    if (a.flag == b.flag && a.rejected == b.rejected) {
        return;
    }

    spdlog::info("[HUDCutout] Slate pixel shaders so far: flag {} (offset 116: {}, 68: {}, other: {}), not flag {} | reading {:.1f} ms in "
                 "total, at most {:.2f} ms",
        a.flag, a.flag_116, a.flag_68, a.flag_other, a.rejected, a.parse_ms, a.parse_max_ms);
    b = a;
}

void log_window() {
    log_ps_summary();
    Window w{};
    {
        std::scoped_lock _{g_window_mutex};
        w = g_window;
        g_window = Window{};
    }

    if (w.frames == 0) {
        return;
    }

    spdlog::info("[HUDCutout] Slate scan (10 s): frames {} | replay used {} | no cut: no Slate list {}, split frame {}, incomplete {} "
                 "(dropped draws: over the cap {}, no $Globals {}, layout {}, recorded before activation {}, frames with a pipeline from "
                 "before the hooks {}; UI draws: depth-stencil bound {}, "
                 "render pass {}, state unknown {}, no clear colour {}, no replay target {}, no replay depth-stencil view {}, depth-stencil content from before the recording {}), no UI draw {}, target "
                 "not cleared {} | rects "
                 "over {} {} (max {})",
        w.frames, w.used, w.no_list, w.split, w.incomplete, g_dropped_cap.exchange(0), g_dropped_no_globals.exchange(0),
        g_dropped_layout.exchange(0), g_dropped_unreset.exchange(0), w.pre_frames, g_rdrop_dsv.exchange(0), g_rdrop_render_pass.exchange(0),
        g_rdrop_state.exchange(0), g_rdrop_no_clear.exchange(0), g_rdrop_no_target.exchange(0), g_rdrop_no_dsv.exchange(0), g_rdrop_ds_unknown.exchange(0), w.no_replay, g_rdrop_not_cleared.exchange(0),
        MAX_RECTS, w.overflow, w.rects_max);
    {
        std::string last = "never";

        if (const auto ms = g_pre_last_ms.load(std::memory_order_relaxed); ms != 0) {
            const auto t = (std::time_t)(ms / 1000);
            std::tm local{};
            localtime_s(&local, &t);
            last = fmt::format("{:02}:{:02}:{:02}.{:03}", local.tm_hour, local.tm_min, local.tm_sec, ms % 1000);
        }

        spdlog::info("[HUDCutout] HUD draws on pipelines made before UEVR's hooks (10 s): {} in {} frames, not cut (with fighters {}) | in a "
                     "row with fighters {} (hidden for the session at {}) | this session {}, last seen {}",
            g_pre_draws.exchange(0, std::memory_order_relaxed), w.pre_frames, w.pre_fighter_frames, g_pre_run.load(std::memory_order_relaxed),
            PRE_HOOK_MAX, g_total_pre.load(std::memory_order_relaxed), last);
    }
    spdlog::info("[HUDCutout] HUD lists (10 s): with marked draws {}, of them with other work {} (draws outside the UI target {}, dispatches {}, "
                 "indirect calls {}; what of it reads the custom stencil sees it cleared)",
        g_hud_lists.exchange(0), g_hud_lists_other.exchange(0), g_hud_other_draws.exchange(0), g_hud_dispatches.exchange(0),
        g_hud_indirect.exchange(0));
    spdlog::info("[HUDCutout] Replay state (10 s): lists with UI draws {}; of them with root constants > 16 {}, "
                 "viewports > 2 {}, scissors > 4 {}, a vertex slot >= 4 {} | UI draws with a depth-stencil view bound: pipeline tests depth {}, "
                 "tests stencil {}, use unknown {}, neither (replayed, with our view of its format) {}, testing and replayed (cleared in the "
                 "recording) {}",
        g_ui_lists.exchange(0), g_rare_state[0].exchange(0), g_rare_state[1].exchange(0), g_rare_state[2].exchange(0), g_rare_state[3].exchange(0),
        g_dsv_depth.exchange(0), g_dsv_stencil.exchange(0), g_dsv_unknown.exchange(0), g_dsv_replayed.exchange(0),
        g_dsv_tested_replayed.exchange(0));
    {
        std::string carried{};

        for (uint32_t i = 0; i < CARRIED_KINDS; ++i) {
            carried += fmt::format("{}{} {}", i != 0 ? ", " : "", CARRIED_NAMES[i], g_carried[i].exchange(0, std::memory_order_relaxed));
        }

        spdlog::info("[HUDCutout] Replay carried state (10 s): recorded UI draws {}, of them using state set before the UI target was bound "
                     "{} ({})",
            g_carried_draws.exchange(0, std::memory_order_relaxed), g_carried_any.exchange(0, std::memory_order_relaxed), carried);
    }
    // TSC ticks per ns over the window (the counters are in ticks: one rdtsc per hook, no clock call)
    static uint64_t s_tsc{};
    static Clock::time_point s_at{};
    const auto tsc = __rdtsc();
    const auto at = Clock::now();
    const auto span_ns = (double)std::chrono::duration_cast<std::chrono::nanoseconds>(at - s_at).count();
    const auto per_ns = s_tsc != 0 && span_ns > 0.0 ? (double)(tsc - s_tsc) / span_ns : 0.0;
    s_tsc = tsc;
    s_at = at;

    if (per_ns <= 0.0) {
        return;  // the first window only sets the TSC rate's start
    }

    const auto n = (double)w.frames;
    const auto ms = [&](double ticks) { return ticks / per_ns / 1e6; };
    // what one timed call's figure holds of the timer itself: back-to-back rdtsc pairs on this thread
    uint64_t pair_ticks = UINT64_MAX;

    for (int i = 0; i < 1000; ++i) {
        const auto a = __rdtsc();
        const auto b = __rdtsc();
        pair_ticks = (std::min)(pair_ticks, b - a);
    }

    spdlog::info("[HUDCutout] Replay CPU timer: an rdtsc pair alone {:.1f} ns (fastest of 1000, on the present thread)", ms((double)pair_ticks) * 1e6);
    spdlog::info("[HUDCutout] Replay CPU (10 s, per frame, recording threads): capture (sampled: 1 call in {} timed, scaled to all) "
                 "{:.3f} ms avg / {:.3f} ms max over {:.0f} hooked calls ({:.1f} ns per timed call, {} timed), scan + replay at Close {:.3f} ms avg / {:.3f} ms max | UI draws {:.1f} avg / {} max, flag-shader UI "
                 "draws {:.1f} avg / {} max, replay ops {:.0f} avg",
        CAP_SAMPLE, ms((double)w.cap_ticks / n), ms((double)w.cap_max_ticks), w.cap_calls / n,
        w.cap_sampled != 0 ? ms((double)w.cap_sampled_ticks) * 1e6 / w.cap_sampled : 0.0, w.cap_sampled,
        ms((double)w.close_ticks / n), ms((double)w.close_max_ticks), w.ui_draws / n, w.ui_draws_max, w.flag_ui_draws / n, w.flag_ui_draws_max,
        w.ops / n);
    // counted on the timed calls only (one in CAP_SAMPLE): scaled by all calls / timed calls
    const auto scale = w.cap_sampled != 0 ? (double)w.cap_calls / (double)w.cap_sampled : 0.0;
    std::string mix{};

    for (uint32_t i = 0; i < hook_count; ++i) {
        mix += fmt::format("{}{} {:.0f}", i != 0 ? ", " : "", HOOK_NAMES[i],
            (double)g_hook_calls[i].exchange(0, std::memory_order_relaxed) * scale / n);
    }

    spdlog::info("[HUDCutout] Replay calls (10 s, per frame, by entry point; from the timed calls, scaled): {}", mix);
}
}
