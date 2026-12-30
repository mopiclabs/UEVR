// HUD character cut-outs "Cut out for each eye": see HudCutoutPerEye.hpp.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <spdlog/spdlog.h>
#include <wrl/client.h>
#include <utility/PointerHook.hpp>

#include "Framework.hpp"
#include "hooks/D3D12Hook.hpp"

#include "HudCutoutPerEye.hpp"
#include "HudCutoutSlateScan.hpp"
#include "shaders/hud_cutout_per_eye_vs.h"  // fxc of shaders/hud_cutout_per_eye.hlsl (commands there)
#include "shaders/hud_cutout_per_eye_ps.h"

namespace hud_cutout_per_eye {
namespace {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
namespace scan = hud_cutout_slate_scan;

std::atomic<bool> g_mode{false};
std::atomic<bool> g_session_failed{false};
std::atomic<const char*> g_session_why{""};
thread_local bool t_internal{false};  // our own recording on this thread: the hooks feed nothing (g_mutex may be held)

// Every D3D12 call made while holding g_mutex (or from inside a hook) runs inside one: D3D12 itself may come back through
// the hooked command-list methods (the debug layer resets its own lists inside CreateCommittedResource).
struct Internal {
    bool previous{t_internal};
    Internal() { t_internal = true; }
    ~Internal() { t_internal = previous; }
    Internal(const Internal&) = delete;
    Internal& operator=(const Internal&) = delete;
};

void fail_session(const char* why) {
    if (!g_session_failed.exchange(true)) {
        g_session_why.store(why);
        spdlog::error("[HUDCutout] Cut out for each eye is off for this session ({}); the cut-outs are hidden", why);
    }
}

// ---- custom depth pipelines (UE's custom depth-stencil state: no colour target, depth written, stencil ALWAYS /
// REPLACE with mask 0xFF) and depth-stencil views ----
std::shared_mutex g_cd_mutex{};
std::unordered_set<ID3D12PipelineState*> g_cd_psos{};
std::unordered_map<SIZE_T, ID3D12Resource*> g_dsv{};  // DSV descriptor -> depth-stencil texture (under g_cd_mutex)

bool custom_depth_signature(UINT num_rt, const D3D12_DEPTH_STENCIL_DESC& ds) {
    return num_rt == 0 && ds.DepthEnable && ds.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL && ds.StencilEnable &&
        ds.StencilWriteMask == 0xFF && ds.FrontFace.StencilFunc == D3D12_COMPARISON_FUNC_ALWAYS &&
        ds.FrontFace.StencilPassOp == D3D12_STENCIL_OP_REPLACE;
}

void note_cd_pso(ID3D12PipelineState* pso, bool custom_depth) {
    std::unique_lock _{g_cd_mutex};

    if (custom_depth) {
        g_cd_psos.insert(pso);
    } else {
        g_cd_psos.erase(pso);  // an address that held a custom depth pipeline before
    }
}

bool depth_stencil_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return true;
    default:
        return false;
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

// ---- the eye pair: events per command list recording, put in queue order at ExecuteCommandLists ----
// STATE: a barrier left the stencil plane of a tracked target in `state`
enum class Ev : uint8_t { CD, READ, CAPTURE, SLATE, STATE };

// no single D3D12 state: the plane is between the halves of a split barrier
constexpr auto STATE_UNKNOWN = static_cast<D3D12_RESOURCE_STATES>(-1);

struct Event {
    Ev kind{};
    ID3D12Resource* res{};
    ID3D12Resource* buffer{};  // CAPTURE: our buffer
    D3D12_RESOURCE_STATES state{STATE_UNKNOWN};
};

struct ListRec {
    std::vector<Event> ev{};
    ID3D12Resource* last_cd{};
    SIZE_T bound_dsv{};  // the depth-stencil view
    bool slate_seen{};
    bool render_pass{};  // the recording has a render pass (it may be suspended or resumed): no list of ours goes beside it
};

// only eye-sized depth-stencil targets are tracked (a small target with the same pipeline signature is not an eye)
constexpr uint64_t MIN_TRACKED_SIZE = 512;
constexpr uint64_t GRAVE_PRESENTS = 16;  // a buffer our or the game's recorded commands may reference lives this long

struct Buf {
    ComPtr<ID3D12Resource> res{};
    uint64_t size{};
    uint32_t pending{};   // copies into it recorded in a game list not submitted yet
    uint64_t last_use{};  // present count of the last command that referenced it
};

struct Retired {
    ComPtr<ID3D12Resource> res{};
    uint64_t release_at{};
};

struct FrameRes {
    uint32_t w{}, h{};
    bool cd{};
};

std::mutex g_mutex{};
std::unordered_map<ID3D12GraphicsCommandList*, ListRec> g_lists{};
std::array<std::atomic<ID3D12Resource*>, 16> g_tracked{};
size_t g_tracked_next{0};
uint64_t g_present_count{};
std::vector<Retired> g_graveyard{};
std::unordered_map<ID3D12Resource*, Buf> g_capture{};      // by source custom depth target
std::unordered_map<ID3D12Resource*, FrameRes> g_frame{};    // this frame's custom depth targets
std::unordered_set<ID3D12Resource*> g_frame_capture{};      // this frame's captured sources
ID3D12Resource* g_read{};                                   // this frame's Slate stencil read target
ID3D12Resource* g_slate_read{};                             // the same, kept from the first Slate draw to the present

// ---- the stencil clear for the HUD, all in queue order ----
std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES> g_queue_state{};  // stencil plane state
ComPtr<ID3D12Resource> g_hud_read{};  // the last target read since the last present (a reference: used until then only)
std::unordered_map<ID3D12Resource*, Buf> g_save{};  // the stencil plane while it is cleared, by target

// the eye pair of the submissions since the last present: taken (or dropped) by every render(), so it never outlives its own
// present; `right` is a reference because render() reads its description, `left` is only a key into g_capture
struct Pair {
    ID3D12Resource* left{};
    ComPtr<ID3D12Resource> right{};
};
Pair g_pair{};

// counters of the 10 s log line (under g_mutex)
struct Counters {
    uint64_t rendered{}, warmup{}, no_mapping{}, no_pair{}, no_rects{}, size_mismatch{}, not_ready{};
    uint64_t pair_ok{}, pair_no_read{}, pair_read_not_captured{}, pair_no_other{}, pair_many_others{};
    uint64_t capture_skipped{}, retired_in_use{};
    // HUD lists submitted between a clear and a restore of ours; left as the game has them: no read since the last present /
    // the plane's state not known / the list itself moves, draws or copies the target / a render pass or not a direct list /
    // no buffer, view or list of ours; targets dropped
    uint64_t hud_cleared{}, no_hud_read{}, no_state{}, own_use{}, no_place{}, no_objects{}, dropped{};
};
Counters g_count{};
Clock::time_point g_next_log{};
// what the game submitted since the last present (under g_mutex): a HUD list's stencil read was cleared, one's was not although
// the game had read a target, custom depth drawn
bool g_read_cleared{}, g_read_left{}, g_cd_drawn{};

bool is_tracked(ID3D12Resource* r) {
    if (r == nullptr) {
        return false;
    }

    for (const auto& t : g_tracked) {
        if (t.load(std::memory_order_relaxed) == r) {
            return true;
        }
    }

    return false;
}

// why this texture cannot be an eye's custom depth target (nullptr: it can)
const char* unfit(const D3D12_RESOURCE_DESC& d) {
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) { return "not a 2D texture"; }
    if (!depth_stencil_format(d.Format)) { return "format without a stencil plane"; }
    if (d.Width < MIN_TRACKED_SIZE || d.Height < MIN_TRACKED_SIZE) { return "small"; }
    if (d.SampleDesc.Count != 1) { return "multisampled"; }
    if (d.DepthOrArraySize != 1) { return "array"; }
    if (d.MipLevels != 1) { return "mips"; }
    if ((d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) { return "no depth-stencil use"; }
    return nullptr;
}

void track_locked(ID3D12Resource* r) {
    if (r == nullptr || is_tracked(r) || unfit(r->GetDesc()) != nullptr) {
        return;
    }

    g_tracked[g_tracked_next % g_tracked.size()].store(r, std::memory_order_relaxed);
    ++g_tracked_next;
}

ListRec& rec_for(ID3D12GraphicsCommandList* list) {
    return g_lists[list];
}

void retire(ComPtr<ID3D12Resource>&& r, uint32_t pending, uint64_t last_use) {
    if (r == nullptr) {
        return;
    }

    if (pending > 0 || g_present_count - last_use < 3) {
        ++g_count.retired_in_use;
    }

    g_graveyard.push_back(Retired{std::move(r), g_present_count + GRAVE_PRESENTS});
}

// A tracked address the game just used (so it is alive): the target may be gone and another texture made at its address.
// False: it is one that cannot be an eye's target, and the address is dropped.
bool still_fits_locked(ID3D12Resource* r) {
    const auto d = r->GetDesc();
    const auto* why = unfit(d);

    if (why == nullptr) {
        return true;
    }

    for (auto& t : g_tracked) {
        if (t.load(std::memory_order_relaxed) == r) {
            t.store(nullptr, std::memory_order_relaxed);
        }
    }

    for (auto* m : {&g_capture, &g_save}) {
        if (const auto it = m->find(r); it != m->end()) {
            retire(std::move(it->second.res), it->second.pending, it->second.last_use);
            m->erase(it);
        }
    }

    g_queue_state.erase(r);

    if (g_hud_read.Get() == r) {
        g_hud_read.Reset();
    }

    ++g_count.dropped;
    static uint32_t s_logged = 0;

    if (s_logged < 8) {
        ++s_logged;
        spdlog::info("[HUDCutout] Cut out for each eye: a custom depth target's address now holds another texture ({}: {}x{}, format {}, {} "
                     "samples, {} slices, {} mips); no longer followed",
            why, (uint64_t)d.Width, d.Height, (int)d.Format, d.SampleDesc.Count, d.DepthOrArraySize, d.MipLevels);
    }

    return false;
}

// the stencil plane (subresource 1) of a single-mip D32S8 / D24S8 texture as a buffer footprint; the buffer covers
// whole rows (H x RowPitch) because the mask pass reads 4-byte groups
bool stencil_footprint(ID3D12Device* dev, ID3D12Resource* r, D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, uint64_t& total) {
    const auto desc = r->GetDesc();

    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.MipLevels != 1 || desc.DepthOrArraySize != 1 ||
        !depth_stencil_format(desc.Format)) {
        return false;
    }

    UINT rows{};
    UINT64 row_size{};
    total = 0;
    dev->GetCopyableFootprints(&desc, 1, 1, 0, &fp, &rows, &row_size, &total);

    if (total > 0) {
        total = std::max<uint64_t>(total, (uint64_t)fp.Footprint.Height * fp.Footprint.RowPitch);
    }

    return total > 0;
}

bool ensure_buffer(ID3D12Device* dev, Buf& b, uint64_t size) {
    if (b.res != nullptr && b.size == size) {
        return true;
    }

    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    retire(std::move(b.res), b.pending, b.last_use);
    b.pending = 0;
    b.size = 0;

    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b.res)))) {
        b.res.Reset();
        return false;
    }

    b.size = size;
    return true;
}

// the end of the game frame's scene part (the first cut-out Slate draw): identify this frame's eye pair
void frame_finish() {
    if (std::none_of(g_frame.begin(), g_frame.end(), [](const auto& kv) { return kv.second.cd; })) {
        return;  // a later Slate list of the same frame: nothing drawn since the last finish
    }

    const auto read_it = g_read != nullptr ? g_frame.find(g_read) : g_frame.end();
    ID3D12Resource* other{};
    int others = 0;

    if (g_read == nullptr) {
        ++g_count.pair_no_read;
    } else if (!g_frame_capture.contains(g_read) || read_it == g_frame.end()) {
        ++g_count.pair_read_not_captured;
    } else {
        for (auto* src : g_frame_capture) {
            const auto fi = g_frame.find(src);

            if (src == g_read || fi == g_frame.end() || !fi->second.cd || fi->second.w != read_it->second.w || fi->second.h != read_it->second.h) {
                continue;
            }

            ++others;
            other = src;
        }

        if (others == 0) {
            ++g_count.pair_no_other;
        } else if (others > 1) {
            ++g_count.pair_many_others;
        } else {
            g_pair = Pair{other, g_read};
            ++g_count.pair_ok;
        }
    }

    g_frame.clear();
    g_frame_capture.clear();
    g_read = nullptr;
}

void process_event(const Event& e) {
    switch (e.kind) {
    case Ev::CD: {
        const auto d = e.res->GetDesc();
        auto& f = g_frame[e.res];
        f.w = (uint32_t)d.Width;
        f.h = d.Height;
        f.cd = true;
        g_cd_drawn = true;
        break;
    }
    case Ev::READ:
        g_read = e.res;
        g_hud_read = e.res;
        break;
    case Ev::STATE:
        g_queue_state[e.res] = e.state;
        break;
    case Ev::CAPTURE:
        g_frame_capture.insert(e.res);

        for (auto& [s, b] : g_capture) {
            if (b.res.Get() == e.buffer && b.pending > 0) {
                --b.pending;
                b.last_use = g_present_count;
                break;
            }
        }

        break;
    case Ev::SLATE:
        g_slate_read = g_read != nullptr ? g_read : g_slate_read;
        frame_finish();
        break;
    }
}

// ---- eye mappings (HUD uv -> eye uv = A + B uv per axis) ----
std::mutex g_map_mutex{};
float g_map[8]{};  // {A_Rx, B_Rx, A_Ry, B_Ry, A_Lx, B_Lx, A_Ly, B_Ly}
bool g_map_ok{};
float g_plane{};       // the screen plane's distance from the eyes (0: not known yet)
bool g_plane_exact{};  // the views gave a quad's own distance once: the runtime is later than Mopic XR 0.1.7 (to_plane)
float g_plane_move{1.0f};  // the last quad's distance over the one it came with, for the log
float g_share{1.0f};       // and its UI distance over the default

void quat_mul(const float a[4], const float b[4], float out[4]) {
    out[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    out[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    out[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    out[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}

void quat_rotate(const float q[4], const float v[3], float out[3]) {
    const float qx = q[0], qy = q[1], qz = q[2], qw = q[3];
    const float tx = 2.0f * (qy * v[2] - qz * v[1]);
    const float ty = 2.0f * (qz * v[0] - qx * v[2]);
    const float tz = 2.0f * (qx * v[1] - qy * v[0]);
    out[0] = v[0] + qw * tx + (qy * tz - qz * ty);
    out[1] = v[1] + qw * ty + (qz * tx - qx * tz);
    out[2] = v[2] + qw * tz + (qx * ty - qy * tx);
}

// UI uv (u, v; v down) -> the eye's image uv, for the quad as the runtime composites it
bool quad_to_eye(const float quad_pos[3], const float quad_rot[4], float w, float h, const float eye_pos[3], const float eye_rot[4],
    const float fov[4], float u, float v, float& eu, float& ev) {
    const float inv_eye[4]{-eye_rot[0], -eye_rot[1], -eye_rot[2], eye_rot[3]};
    const auto tl = std::tan(fov[0]), tr = std::tan(fov[1]), tu = std::tan(fov[2]), td = std::tan(fov[3]);
    const float local[3]{(u - 0.5f) * w, (0.5f - v) * h, 0.0f};
    float p[3]{};
    quat_rotate(quad_rot, local, p);
    const float rel[3]{p[0] + quad_pos[0] - eye_pos[0], p[1] + quad_pos[1] - eye_pos[1], p[2] + quad_pos[2] - eye_pos[2]};
    float e[3]{};
    quat_rotate(inv_eye, rel, e);
    const auto z = -e[2];

    if (z <= 1e-4f || tr - tl <= 0.0f || tu - td <= 0.0f) {
        return false;
    }

    eu = (e[0] / z - tl) / (tr - tl);
    ev = (tu - e[1] / z) / (tu - td);
    return std::isfinite(eu) && std::isfinite(ev);
}

bool eye_mapping(const float quad_pos[3], const float quad_rot[4], float w, float h, const float eye_pos[3], const float eye_rot[4],
    const float fov[4], float out[4]) {
    float u0{}, u1{}, v0{}, v1{}, um{}, vm{};

    if (!quad_to_eye(quad_pos, quad_rot, w, h, eye_pos, eye_rot, fov, 0.0f, 0.5f, u0, vm) ||
        !quad_to_eye(quad_pos, quad_rot, w, h, eye_pos, eye_rot, fov, 1.0f, 0.5f, u1, vm) ||
        !quad_to_eye(quad_pos, quad_rot, w, h, eye_pos, eye_rot, fov, 0.5f, 0.0f, um, v0) ||
        !quad_to_eye(quad_pos, quad_rot, w, h, eye_pos, eye_rot, fov, 0.5f, 1.0f, um, v1)) {
        return false;
    }

    out[0] = u0;
    out[1] = u1 - u0;
    out[2] = v0;
    out[3] = v1 - v0;
    return true;
}

// ---- crash latch: "<profile>\hud_cutout_per_eye_latch.txt", one line per build:
//   "pending <n> <build>"  armed: from this build's first frame with a stencil clear to make or an eye pair (the first scene
//                          with fighters, just before the first clear and the first per-eye pass; not in the menus before
//                          it) until LATCH_FRAMES passes have completed on the GPU (n = earlier sessions of this build that
//                          ended without a clean exit)
//   "ok <build>"           LATCH_FRAMES passes completed once: never checked again for this build
//   "quit <n> <build>"     the session quit cleanly before that (ExitProcess reached DllMain): proves nothing, blames
//                          nothing; the next launch arms again with the same n. Also written over a "pending" left behind
//                          when that session gets another try, so an ending before it is armed again is not counted
//   "fault <build>"        the GPU device was removed while armed: the mode stays off for this build
// A launch that finds "pending" left behind (the session ended without ExitProcess: UE's crash and device-removed
// paths, a hang killed from outside) keeps the mode off for this build when there is crash evidence (UEVR's crash.dmp
// written after the latch was armed), or when it is the second such ending of this build; the first one without
// evidence is given one more try. So a GPU fault the session sees costs one session, one it does not see at most two;
// a clean quit costs none. ----
constexpr uint64_t LATCH_FRAMES = 300;
constexpr uint32_t LATCH_UNEXPLAINED_MAX = 2;  // endings without a clean exit or evidence before the mode stays off
const std::string BUILD_ID = std::string{__DATE__} + " " + __TIME__;
int g_latch_state{0};  // 0 not checked, 1 armed, 2 cleared, 3 blocked, 4 checked, not armed yet (under g_mutex)
bool g_latch_wanted{};  // a stencil clear was due while the latch was not armed (under g_mutex)
uint64_t g_latch_fence{0};
uint32_t g_latch_unexplained{0};

// For on_process_exit (DllMain, loader lock held, other threads gone: no g_mutex, no allocation, no C++ streams):
// the state as an atomic, the file path and the "quit" line made when the latch was armed.
std::atomic<int> g_latch_state_exit{0};
wchar_t g_latch_file[MAX_PATH]{};
char g_latch_quit_line[128]{};
std::atomic<uint32_t> g_latch_quit_len{0};

std::filesystem::path latch_path() {
    return Framework::get_persistent_dir() / "hud_cutout_per_eye_latch.txt";
}

void write_latch(const std::string& line) {
    std::ofstream{latch_path(), std::ios::trunc} << line << "\n";
}

void set_latch_state(int state) {
    g_latch_state = state;
    g_latch_state_exit.store(state);
}

// UEVR's own crash dump (ExceptionHandler.cpp) written after the latch file was last written: crash evidence.
bool crash_dump_after_latch() {
    std::error_code ec{};
    const auto latch_time = std::filesystem::last_write_time(latch_path(), ec);

    if (ec) {
        return false;
    }

    const auto dump_time = std::filesystem::last_write_time(Framework::get_persistent_dir() / "crash.dmp", ec);
    return !ec && dump_time > latch_time;
}

// "pending <n> <build>", and the "quit" line on_process_exit writes if the session exits cleanly while armed
void arm_latch(uint32_t unexplained) {
    g_latch_unexplained = unexplained;
    write_latch("pending " + std::to_string(unexplained) + " " + BUILD_ID);

    const auto path = latch_path().wstring();
    const auto quit = "quit " + std::to_string(unexplained) + " " + BUILD_ID + "\n";

    if (path.size() < std::size(g_latch_file) && quit.size() < sizeof(g_latch_quit_line)) {
        std::copy(path.begin(), path.end(), g_latch_file);
        g_latch_file[path.size()] = L'\0';
        std::memcpy(g_latch_quit_line, quit.data(), quit.size());
        g_latch_quit_len.store((uint32_t)quit.size());
    }

    set_latch_state(1);
}

// ---- the per-eye pass ----
struct Slot {
    ComPtr<ID3D12CommandAllocator> alloc{};
    uint64_t fence_value{};
};

struct Pass {
    std::atomic<int> pipeline{0};  // 0 not started, 1 being made, 2 ready, 3 failed
    DXGI_FORMAT rtv_format{DXGI_FORMAT_UNKNOWN};
    ComPtr<ID3D12RootSignature> rs{};
    ComPtr<ID3D12PipelineState> pso{};
    ComPtr<ID3D12DescriptorHeap> srv_heap{};  // 4 views per slot: t0 UI, t1 left, t2 right, t3 rects
    ComPtr<ID3D12DescriptorHeap> rtv_heap{};  // 2 RTVs: left, right output
    UINT srv_inc{}, rtv_inc{};
    ComPtr<ID3D12Resource> out[2]{};
    uint64_t out_w{}, out_h{};
    DXGI_FORMAT out_format{DXGI_FORMAT_UNKNOWN};
    ComPtr<ID3D12GraphicsCommandList> list{};
    ComPtr<ID3D12Fence> fence{};
    std::array<Slot, 4> slots{};
    size_t slot_next{};
    uint64_t fence_value{};
    HANDLE event{};
    uint64_t frames_done{};
    uint64_t last_render{};
    uint64_t mode_on_present{};  // present count when the mode last turned on (warm-up)
};

Pass g_pass{};
std::atomic<bool> g_frame_per_eye{false};
constexpr uint64_t WARMUP_PRESENTS = 60;

DXGI_FORMAT typed_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = 0;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

// root signature (b0: 16 constants; one table: t0..t3), graphics pipeline for the UI's format, descriptor heaps: once,
// on its own thread (off the present path)
void start_pipeline(ID3D12Device* device, DXGI_FORMAT rtv_format) {
    int expected = 0;

    if (!g_pass.pipeline.compare_exchange_strong(expected, 1)) {
        return;
    }

    ComPtr<ID3D12Device> dev{device};
    std::thread{[dev, rtv_format] {
        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 4;
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.Num32BitValues = 16;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &range;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 2;
        rsd.pParameters = params;
        ComPtr<ID3DBlob> blob{}, error{};
        ComPtr<ID3D12RootSignature> rs{};
        ComPtr<ID3D12PipelineState> pso{};
        ComPtr<ID3D12DescriptorHeap> srv_heap{}, rtv_heap{};
        auto hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);

        if (SUCCEEDED(hr)) {
            hr = dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs));
        }

        if (SUCCEEDED(hr)) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = rs.Get();
            pd.VS = {g_hud_cutout_per_eye_vs, sizeof(g_hud_cutout_per_eye_vs)};
            pd.PS = {g_hud_cutout_per_eye_ps, sizeof(g_hud_cutout_per_eye_ps)};
            pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            pd.SampleMask = UINT_MAX;
            pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            pd.RasterizerState.DepthClipEnable = TRUE;
            pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            pd.NumRenderTargets = 1;
            pd.RTVFormats[0] = rtv_format;
            pd.SampleDesc.Count = 1;
            hr = dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso));
        }

        if (SUCCEEDED(hr)) {
            D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, (UINT)(4 * g_pass.slots.size()), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
            hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srv_heap));
        }

        if (SUCCEEDED(hr)) {
            D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
            hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap));
        }

        std::scoped_lock _{g_mutex};

        if (FAILED(hr)) {
            spdlog::error("[HUDCutout] Cut out for each eye: the per-eye pass could not be made (0x{:08x})", (uint32_t)hr);
            g_pass.pipeline = 3;
            fail_session("per-eye pass not made");
            return;
        }

        g_pass.rs = rs;
        g_pass.pso = pso;
        g_pass.srv_heap = srv_heap;
        g_pass.rtv_heap = rtv_heap;
        g_pass.srv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g_pass.rtv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        g_pass.rtv_format = rtv_format;
        g_pass.pipeline = 2;
        spdlog::info("[HUDCutout] Cut out for each eye: per-eye pass ready (format {})", (int)rtv_format);
    }}.detach();
}

bool ensure_outputs(ID3D12Device* dev, const D3D12_RESOURCE_DESC& ui_desc) {
    if (g_pass.out[0] != nullptr && g_pass.out_w == ui_desc.Width && g_pass.out_h == ui_desc.Height && g_pass.out_format == ui_desc.Format) {
        return true;
    }

    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = ui_desc.Width;
    rd.Height = ui_desc.Height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = ui_desc.Format;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const auto state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    g_pass.out_w = 0;

    for (auto& o : g_pass.out) {
        retire(std::move(o), 0, g_pass.last_render);  // UEVR's UI copy lists may still read it

        if (const auto hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&o)); FAILED(hr)) {
            spdlog::error("[HUDCutout] Cut out for each eye: per-eye UI copy not made (0x{:08x})", (uint32_t)hr);
            fail_session("per-eye UI copy not made");
            return false;
        }
    }

    auto rtv = g_pass.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC rv{};
    rv.Format = g_pass.rtv_format;
    rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;

    for (auto& o : g_pass.out) {
        dev->CreateRenderTargetView(o.Get(), &rv, rtv);
        rtv.ptr += g_pass.rtv_inc;
    }

    g_pass.out_w = ui_desc.Width;
    g_pass.out_h = ui_desc.Height;
    g_pass.out_format = ui_desc.Format;
    spdlog::info("[HUDCutout] Cut out for each eye: per-eye UI copies {}x{} (format {})", ui_desc.Width, ui_desc.Height, (int)ui_desc.Format);
    return true;
}

bool ensure_list(ID3D12Device* dev) {
    if (g_pass.list != nullptr) {
        return true;
    }

    HRESULT hr = S_OK;

    for (auto& s : g_pass.slots) {
        if (SUCCEEDED(hr)) {
            hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.alloc));
        }
    }

    ComPtr<ID3D12GraphicsCommandList> list{};

    if (SUCCEEDED(hr)) {
        hr = dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_pass.slots[0].alloc.Get(), nullptr, IID_PPV_ARGS(&list));
    }

    if (SUCCEEDED(hr)) {
        hr = list->Close();
    }

    if (SUCCEEDED(hr)) {
        hr = dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_pass.fence));
    }

    if (SUCCEEDED(hr)) {
        g_pass.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hr = g_pass.event != nullptr ? S_OK : E_FAIL;
    }

    if (FAILED(hr)) {
        spdlog::error("[HUDCutout] Cut out for each eye: command list / fence not made (0x{:08x})", (uint32_t)hr);
        fail_session("command list not made");
        return false;
    }

    g_pass.list = list;
    return true;
}

// ---- the game's own cut, off: the stencil the HUD reads, cleared while the HUD's list runs ----
// The game's Slate pixel shaders discard where the custom stencil they look up is not 0. At ExecuteCommandLists a list with
// marked HUD draws goes to the queue between two short lists of ours: the first copies that target's stencil plane to a buffer
// and clears it to 0, the second puts it back. Only there is the order the GPU runs the lists in known, and with it the
// target and its state: the engine makes the barrier that readies the plane at submission, in a small list recorded after
// the HUD's and submitted in front of it (243 of 243 TEKKEN frames looked at), so nothing seen while the HUD is recorded
// tells either. Depth is untouched (stencil flag only, read-only depth view), and the per-eye copy of the target is in an
// earlier list. Other work inside the same list that reads that stencil sees 0 too; the scan counts what could
// (HudCutoutSlateScan, "HUD lists").
ComPtr<ID3D12DescriptorHeap> g_clear_dsv_heap{};  // one CPU-only view, rewritten per clear (under g_mutex)

DXGI_FORMAT dsv_format_for(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
        return DXGI_FORMAT_D24_UNORM_S8_UINT;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// up to two transitions in one call, those that change nothing left out
void move_states(ID3D12GraphicsCommandList* list, ID3D12Resource* tex, D3D12_RESOURCE_STATES tex_from, D3D12_RESOURCE_STATES tex_to,
    ID3D12Resource* buf = nullptr, D3D12_RESOURCE_STATES buf_from = {}, D3D12_RESOURCE_STATES buf_to = {}) {
    D3D12_RESOURCE_BARRIER b[2]{};
    UINT n = 0;

    if (tex_from != tex_to) {
        b[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[n++].Transition = {tex, 1, tex_from, tex_to};  // the stencil plane only
    }

    if (buf != nullptr && buf_from != buf_to) {
        b[n].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b[n++].Transition = {buf, 0, buf_from, buf_to};
    }

    if (n != 0) {
        list->ResourceBarrier(n, b);
    }
}

// two lists per HUD list, used again (and their references dropped) when the GPU is past them
struct ClearSlot {
    ComPtr<ID3D12CommandAllocator> alloc{};
    ComPtr<ID3D12GraphicsCommandList> clear{}, restore{};
    ComPtr<ID3D12Resource> target{}, buffer{};
    uint64_t value{};
};
std::vector<std::unique_ptr<ClearSlot>> g_clear_slots{};
ComPtr<ID3D12Fence> g_clear_fence{};
uint64_t g_clear_value{};
std::mutex g_submit_mutex{};  // one submission at a time, from the decision to the queue
thread_local bool t_submitting{false};  // inside execute()'s own call: a layer that submits again gets it passed through

ClearSlot* free_clear_slot(ID3D12Device* dev) {
    if (g_clear_fence == nullptr && FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_clear_fence)))) {
        return nullptr;
    }

    const auto done = g_clear_fence->GetCompletedValue();

    for (auto& s : g_clear_slots) {
        if (s->value <= done) {
            return s.get();
        }
    }

    auto s = std::make_unique<ClearSlot>();

    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s->alloc)))) {
        return nullptr;
    }

    for (auto* l : {std::addressof(s->clear), std::addressof(s->restore)}) {
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s->alloc.Get(), nullptr, IID_PPV_ARGS(l->GetAddressOf()))) ||
            FAILED((*l)->Close())) {
            return nullptr;
        }
    }

    return g_clear_slots.emplace_back(std::move(s)).get();
}

// The two lists for a HUD list that runs with `res`'s stencil plane in `state` (under g_mutex, inside an Internal);
// nullptr: not made, nothing to submit.
ClearSlot* make_clear_locked(ID3D12CommandQueue* queue, ID3D12Resource* res, D3D12_RESOURCE_STATES state) {
    ComPtr<ID3D12Device> dev{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    uint64_t total{};

    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev))) || !stencil_footprint(dev.Get(), res, fp, total)) {
        return nullptr;
    }

    if (g_clear_dsv_heap == nullptr) {
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};

        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_clear_dsv_heap)))) {
            return nullptr;
        }
    }

    if (g_save.size() > 4 && !g_save.contains(res)) {
        for (auto& [t, old] : g_save) {  // targets of earlier eye sizes
            retire(std::move(old.res), old.pending, old.last_use);
        }

        g_save.clear();
    }

    auto& save = g_save[res];  // sized from this target now, never from an earlier frame's
    auto* const s = ensure_buffer(dev.Get(), save, total) ? free_clear_slot(dev.Get()) : nullptr;

    if (s == nullptr || FAILED(s->alloc->Reset()) || FAILED(s->clear->Reset(s->alloc.Get(), nullptr))) {
        return nullptr;
    }

    D3D12_TEXTURE_COPY_LOCATION plane{}, bytes{};
    plane.pResource = res;
    plane.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    plane.SubresourceIndex = 1;
    bytes.pResource = save.res.Get();
    bytes.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    bytes.PlacedFootprint = fp;
    // the buffer: COMMON before the first and after the second list (promoted to COPY_DEST by the copy)
    move_states(s->clear.Get(), res, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    s->clear->CopyTextureRegion(&bytes, 0, 0, 0, &plane, nullptr);
    move_states(s->clear.Get(), res, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE, save.res.Get(),
        D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
    dv.Format = dsv_format_for(res->GetDesc().Format);
    dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    dv.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
    // the view is read when the clear is recorded, so one descriptor serves every clear
    const auto h = g_clear_dsv_heap->GetCPUDescriptorHandleForHeapStart();
    dev->CreateDepthStencilView(res, &dv, h);
    s->clear->ClearDepthStencilView(h, D3D12_CLEAR_FLAG_STENCIL, 0.0f, 0, 0, nullptr);
    move_states(s->clear.Get(), res, D3D12_RESOURCE_STATE_DEPTH_WRITE, state);

    if (FAILED(s->clear->Close()) || FAILED(s->restore->Reset(s->alloc.Get(), nullptr))) {
        return nullptr;
    }

    move_states(s->restore.Get(), res, state, D3D12_RESOURCE_STATE_COPY_DEST);
    s->restore->CopyTextureRegion(&plane, 0, 0, 0, &bytes, nullptr);
    move_states(s->restore.Get(), res, D3D12_RESOURCE_STATE_COPY_DEST, state, save.res.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
        D3D12_RESOURCE_STATE_COMMON);

    if (FAILED(s->restore->Close())) {
        return nullptr;
    }

    save.last_use = g_present_count;
    s->target = res;
    s->buffer = save.res;
    s->value = g_clear_value + 1;  // signalled behind this submission
    return s;
}

// A list with marked HUD draws, about to be submitted with every list before it already taken: our two lists for it, or
// nullptr, which leaves this one list (so this frame) with the game's own cut. Counted; the cut-outs are hidden for the
// session only when it lasts (scan::own_cut_on()).
ClearSlot* clear_for_list_locked(ID3D12CommandQueue* queue, ID3D12CommandList* list, const ListRec& rec) {
    if (g_session_failed.load() || g_latch_state == 3) {
        return nullptr;
    }

    auto* const res = g_hud_read.Get();
    const auto uses = [&](const Event& e) { return e.kind == Ev::READ || (res != nullptr && e.res == res); };

    if (std::any_of(rec.ev.begin(), rec.ev.end(), uses)) {
        ++g_count.own_use;
        g_read_left = true;
        return nullptr;
    }

    if (res == nullptr) {
        ++g_count.no_hud_read;  // menus and loading screens: marked draws, no fighters
        return nullptr;
    }

    g_read_left = true;  // until it is cleared below

    if (g_latch_state != 1 && g_latch_state != 2) {
        g_latch_wanted = true;  // armed at this frame's present, so the clears start with the next one
        return nullptr;
    }

    if (rec.render_pass || list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
        ++g_count.no_place;
        return nullptr;
    }

    const auto state = g_queue_state.find(res);

    if (state == g_queue_state.end() || state->second == STATE_UNKNOWN) {
        ++g_count.no_state;
        return nullptr;
    }

    auto* const s = make_clear_locked(queue, res, state->second);

    if (s == nullptr) {
        ++g_count.no_objects;
        return nullptr;
    }

    return s;
}

// The game's lists as they go to the queue, ours around those with marked HUD draws. Every list's events are taken in
// this order.
void prepare_locked(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, std::vector<ID3D12CommandList*>& out) {
    for (UINT i = 0; i < count; ++i) {
        const auto it = g_lists.find(reinterpret_cast<ID3D12GraphicsCommandList*>(lists[i]));
        ClearSlot* s{};

        if (it != g_lists.end()) {
            auto& ev = it->second.ev;

            if (std::any_of(ev.begin(), ev.end(), [](const Event& e) { return e.kind == Ev::SLATE; })) {
                const bool left = g_read_left;
                s = clear_for_list_locked(queue, lists[i], it->second);

                if (s != nullptr) {
                    g_read_left = left;
                    g_read_cleared = true;
                    ++g_count.hud_cleared;
                }
            }

            for (const auto& e : ev) {
                process_event(e);
            }

            ev.clear();
        }

        if (s != nullptr) { out.push_back(s->clear.Get()); }
        out.push_back(lists[i]);
        if (s != nullptr) { out.push_back(s->restore.Get()); }
    }
}

// false: the mode stays off for this session (under g_mutex). `work`: this frame had a stencil clear due or an eye pair: the
// latch is armed before the first of either is done
bool latch_allows(bool work) {
    if (g_latch_state == 0) {
        std::string word{}, rest{};
        uint32_t unexplained{};
        {
            std::ifstream f{latch_path()};
            f >> word;

            if ((word == "pending" || word == "quit") && !(f >> unexplained)) {
                word.clear();  // the format of an earlier build: not this build's line
            }

            std::getline(f, rest);
        }

        if (!rest.empty() && rest.front() == ' ') {
            rest.erase(0, 1);
        }

        const bool same = rest == BUILD_ID;

        if (same && word == "ok") {
            set_latch_state(2);
        } else if (same && word == "fault") {
            set_latch_state(3);
            fail_session("the GPU device was removed during this build's first per-eye frames");
        } else if (same && word == "pending" && crash_dump_after_latch()) {
            set_latch_state(3);
            fail_session("the last session of this build crashed during its first per-eye frames (crash.dmp)");
        } else if (same && word == "pending" && unexplained + 1 >= LATCH_UNEXPLAINED_MAX) {
            set_latch_state(3);
            fail_session("sessions of this build ended twice without a clean exit during their first per-eye frames");
        } else if (same && word == "pending") {
            spdlog::warn("[HUDCutout] Cut out for each eye: the last session of this build ended during its first per-eye "
                         "frames without a clean exit or a crash record; trying once more");
            g_latch_unexplained = unexplained + 1;
            write_latch("quit " + std::to_string(g_latch_unexplained) + " " + BUILD_ID);
            set_latch_state(4);
        } else {
            g_latch_unexplained = same && word == "quit" ? unexplained : 0;
            set_latch_state(4);
        }
    }

    if (work && g_latch_state == 4) {
        arm_latch(g_latch_unexplained);
    }

    if (g_latch_state == 1 && g_latch_fence != 0 && g_pass.fence != nullptr && g_pass.fence->GetCompletedValue() >= g_latch_fence) {
        write_latch("ok " + BUILD_ID);
        spdlog::info("[HUDCutout] Cut out for each eye: {} frames completed on this build", LATCH_FRAMES);
        set_latch_state(2);
    }

    return g_latch_state != 3;
}

void log_locked() {
    const auto now = Clock::now();

    if (now < g_next_log) {
        return;
    }

    const bool first = g_next_log == Clock::time_point{};
    g_next_log = now + std::chrono::seconds{10};

    if (first) {
        return;
    }

    float plane{}, plane_move{}, share{};
    {
        std::scoped_lock _{g_map_mutex};
        plane = g_plane;
        plane_move = g_plane_move;
        share = g_share;
    }

    const auto& c = g_count;
    spdlog::info("[HUDCutout] Cut out for each eye (10 s): cut {} | not cut: warm-up {}, no mapping {}, no fresh eye pair {}, no usable "
                 "rects {}, size / format change {}, pass not ready {} | eye pairs: found {}, no Slate read {}, read not copied {}, "
                 "no left eye {}, two or more {} | captures skipped {} | buffers released while referenced (deferred) {} | HUD lists run with "
                 "the stencil they read cleared {}; left with the game's own cut: no read since the last present {}, state not known {}, the "
                 "list uses the target itself {}, render pass or not a direct list {}, no buffer or list {} | marked HUD frames without a clear {} "
                 "(hidden for the session at {} in a row with fighters) | marked HUD frames before any fighters {} | targets dropped {} | screen plane at {:.3f}, the UI quad moved there x{:.3f} (UI distance x{:.3f} the default)",
        c.rendered, c.warmup, c.no_mapping, c.no_pair, c.no_rects, c.size_mismatch, c.not_ready, c.pair_ok, c.pair_no_read,
        c.pair_read_not_captured, c.pair_no_other, c.pair_many_others, c.capture_skipped, c.retired_in_use, c.hud_cleared, c.no_hud_read,
        c.no_state, c.own_use, c.no_place, c.no_objects, scan::uncleared_frames(), scan::UNCLEARED_MAX, scan::unseen_frames(), c.dropped,
        plane, plane_move, share);
    g_count = Counters{};
    scan::log_window();
}

// ---- command list hooks, installed the first time the mode turns on ----
namespace hooks {
constexpr size_t CLOSE = 9;
constexpr size_t RESET = 10;
constexpr size_t DRAW_INSTANCED = 12;
constexpr size_t DRAW_INDEXED_INSTANCED = 13;
constexpr size_t DISPATCH = 14;
constexpr size_t COPY_RESOURCE = 17;
constexpr size_t RS_SET_SCISSOR_RECTS = 22;
constexpr size_t RESOURCE_BARRIER = 26;
constexpr size_t SET_GRAPHICS_ROOT_SIGNATURE = 30;
constexpr size_t SET_GRAPHICS_ROOT_CBV = 38;
constexpr size_t IA_SET_INDEX_BUFFER = 43;
constexpr size_t IA_SET_VERTEX_BUFFERS = 44;
constexpr size_t OM_SET_RENDER_TARGETS = 46;
// the replay's state
constexpr size_t IA_SET_PRIMITIVE_TOPOLOGY = 20;
constexpr size_t RS_SET_VIEWPORTS = 21;
constexpr size_t OM_SET_BLEND_FACTOR = 23;
constexpr size_t OM_SET_STENCIL_REF = 24;
constexpr size_t SET_DESCRIPTOR_HEAPS = 28;
constexpr size_t SET_GRAPHICS_ROOT_DESCRIPTOR_TABLE = 32;
constexpr size_t SET_GRAPHICS_ROOT_32BIT_CONSTANT = 34;
constexpr size_t SET_GRAPHICS_ROOT_32BIT_CONSTANTS = 36;
constexpr size_t SET_GRAPHICS_ROOT_SRV = 40;
constexpr size_t SET_GRAPHICS_ROOT_UAV = 42;
constexpr size_t CLEAR_DEPTH_STENCIL_VIEW = 47;
constexpr size_t CLEAR_RENDER_TARGET_VIEW = 48;
constexpr size_t EXECUTE_INDIRECT = 59;
constexpr size_t BEGIN_RENDER_PASS = 68;  // ID3D12GraphicsCommandList4

struct SlotEntry {
    uintptr_t slot{};
    size_t index{};
    void* original{};
};

constexpr size_t MAX_SLOTS = 128;
std::array<SlotEntry, MAX_SLOTS> g_slots{};
std::atomic<size_t> g_slot_count{0};
std::mutex g_install_mutex{};
std::vector<std::unique_ptr<PointerHook>> g_hooks{};

// per vtable index: the entry (+ 1) the last call through that index found (every hooked call looks its original up:
// the walk below only when the cached entry is another vtable's)
constexpr size_t MAX_INDEX = 80;
std::array<std::atomic<uint32_t>, MAX_INDEX> g_last_hit{};

// the original of the slot this call came through (written before the slot was swapped, so always found; the
// per-index fallback only guards against a vtable we never saw)
void* original_for(void* iface, size_t index) {
    const auto slot = reinterpret_cast<uintptr_t>(&(*(void***)iface)[index]);

    if (index < MAX_INDEX) {
        // entries never change once published (g_slot_count's release store), so a cached one is read as written
        if (const auto hit = g_last_hit[index].load(std::memory_order_acquire); hit != 0 && g_slots[hit - 1].slot == slot) {
            return g_slots[hit - 1].original;
        }
    }

    const auto n = g_slot_count.load(std::memory_order_acquire);
    void* fallback = nullptr;

    for (size_t i = 0; i < n; ++i) {
        if (g_slots[i].slot == slot) {
            if (index < MAX_INDEX) {
                g_last_hit[index].store((uint32_t)i + 1, std::memory_order_release);
            }

            return g_slots[i].original;
        }

        if (fallback == nullptr && g_slots[i].index == index) {
            fallback = g_slots[i].original;
        }
    }

    return fallback;
}

bool add(IUnknown* iface, size_t index, void* detour) {
    if (iface == nullptr) {
        return true;
    }

    auto** slot = &(*(void***)iface)[index];
    const auto n = g_slot_count.load(std::memory_order_relaxed);

    for (size_t i = 0; i < n; ++i) {
        if (g_slots[i].slot == reinterpret_cast<uintptr_t>(slot)) {
            return true;
        }
    }

    if (n >= MAX_SLOTS) {
        return false;
    }

    if (*slot == detour) {
        return true;
    }

    g_slots[n] = SlotEntry{reinterpret_cast<uintptr_t>(slot), index, *slot};
    g_slot_count.store(n + 1, std::memory_order_release);
    g_hooks.emplace_back(std::make_unique<PointerHook>(slot, detour));
    return true;
}

template <typename Fn>
Fn original(void* iface, size_t index) {
    return reinterpret_cast<Fn>(original_for(iface, index));
}

bool feeding() {
    return g_mode.load(std::memory_order_relaxed) && !t_internal;
}

HRESULT WINAPI close(ID3D12GraphicsCommandList* list) {
    const auto fn = original<HRESULT(WINAPI*)(ID3D12GraphicsCommandList*)>(list, CLOSE);

    if (feeding()) {
        Internal internal{};  // the rect dispatches it appends go through these hooks too: they feed nothing
        scan::on_close(list);
    }

    return fn != nullptr ? fn(list) : E_FAIL;
}

HRESULT WINAPI reset(ID3D12GraphicsCommandList* list, ID3D12CommandAllocator* allocator, ID3D12PipelineState* pso) {
    const auto fn = original<HRESULT(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*)>(list, RESET);
    const auto hr = fn != nullptr ? fn(list, allocator, pso) : E_FAIL;

    if (SUCCEEDED(hr) && feeding()) {
        scan::on_list_reset(list);

        std::scoped_lock _{g_mutex};
        auto& rec = rec_for(list);
        auto ev = std::move(rec.ev);
        ev.clear();  // keeps its capacity
        rec = ListRec{};
        rec.ev = std::move(ev);
    }

    return hr;
}

void WINAPI draw_instanced(ID3D12GraphicsCommandList* list, UINT vertex_count, UINT instances, UINT start_vertex, UINT start_instance) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT)>(list, DRAW_INSTANCED);

    if (feeding()) {
        scan::on_draw(list, false, vertex_count, 0, 0, start_vertex, instances, start_instance);
    }

    if (fn != nullptr) {
        fn(list, vertex_count, instances, start_vertex, start_instance);
    }
}

void WINAPI draw_indexed_instanced(ID3D12GraphicsCommandList* list, UINT index_count, UINT instances, UINT start_index, INT base_vertex,
    UINT start_instance) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT)>(list, DRAW_INDEXED_INSTANCED);

    if (feeding()) {
        scan::on_draw(list, true, index_count, start_index, base_vertex, 0, instances, start_instance);
    }

    if (fn != nullptr) {
        fn(list, index_count, instances, start_index, base_vertex, start_instance);
    }
}

// counted only: work inside a HUD list that could read the stencil while it is cleared
void WINAPI dispatch(ID3D12GraphicsCommandList* list, UINT x, UINT y, UINT z) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT)>(list, DISPATCH);
    if (feeding()) { scan::on_dispatch(list, false); }
    if (fn != nullptr) { fn(list, x, y, z); }
}

void WINAPI execute_indirect(ID3D12GraphicsCommandList* list, ID3D12CommandSignature* sig, UINT max_count, ID3D12Resource* args, UINT64 args_offset,
    ID3D12Resource* count, UINT64 count_offset) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*,
        UINT64)>(list, EXECUTE_INDIRECT);
    if (feeding()) { scan::on_dispatch(list, true); }
    if (fn != nullptr) { fn(list, sig, max_count, args, args_offset, count, count_offset); }
}

void WINAPI copy_resource(ID3D12GraphicsCommandList* list, ID3D12Resource* dst, ID3D12Resource* src) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*)>(list, COPY_RESOURCE);
    bool feed = feeding() && list != nullptr && src != nullptr && dst != nullptr && is_tracked(src);

    if (feed) {
        // a copy of a tracked custom depth target: follow the destination too
        Internal internal{};
        std::scoped_lock _{g_mutex};
        feed = still_fits_locked(src);

        if (feed) {
            track_locked(dst);
        }
    }

    if (fn != nullptr) {
        fn(list, dst, src);
    }

    if (!feed || !is_tracked(dst)) {
        return;
    }

    Internal internal{};

    // the game's CopyResource just ran: the source is in COPY_SOURCE (both planes). Copy its stencil plane into our
    // buffer (COMMON, promoted to COPY_DEST) in the same list.
    ComPtr<ID3D12Device> dev{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    uint64_t total{};
    ID3D12Resource* buffer{};

    {
        std::scoped_lock _{g_mutex};

        if (FAILED(list->GetDevice(IID_PPV_ARGS(&dev))) || !stencil_footprint(dev.Get(), src, fp, total)) {
            ++g_count.capture_skipped;
            return;
        }

        if (g_capture.size() > 8 && !g_capture.contains(src)) {
            // new targets (AutoRes changed the eye size): drop the old captures, deferred
            for (auto& [s, old] : g_capture) {
                retire(std::move(old.res), old.pending, old.last_use);
            }

            g_capture.clear();
        }

        auto& b = g_capture[src];

        if (!ensure_buffer(dev.Get(), b, total)) {
            ++g_count.capture_skipped;
            return;
        }

        buffer = b.res.Get();
        ++b.pending;  // until this list's CAPTURE event is processed at its ExecuteCommandLists
        b.last_use = g_present_count;
        rec_for(list).ev.push_back(Event{Ev::CAPTURE, src, buffer});
    }

    D3D12_TEXTURE_COPY_LOCATION d{};
    d.pResource = buffer;
    d.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    d.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION s{};
    s.pResource = src;
    s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.SubresourceIndex = 1;
    list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
}

void WINAPI rs_set_scissor_rects(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RECT* rects) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*)>(list, RS_SET_SCISSOR_RECTS);

    if (feeding()) {
        scan::on_scissor(list, count, rects);
    }

    if (fn != nullptr) {
        fn(list, count, rects);
    }
}

void WINAPI resource_barrier(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*)>(list, RESOURCE_BARRIER);

    if (feeding() && list != nullptr && barriers != nullptr) {
        // lock-free filter: the stencil plane (or the whole resource) of a tracked target
        for (UINT i = 0; i < count; ++i) {
            const auto& b = barriers[i];

            if (b.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !is_tracked(b.Transition.pResource)) {
                continue;
            }

            const auto& t = b.Transition;
            Internal internal{};
            std::scoped_lock _{g_mutex};

            if (!still_fits_locked(t.pResource) || (t.Subresource != 1 && t.Subresource != D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)) {
                continue;
            }

            auto& rec = rec_for(list);
            const bool begin_only = (b.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY) != 0;
            const auto state = begin_only ? STATE_UNKNOWN : t.StateAfter;
            rec.ev.push_back(Event{Ev::STATE, t.pResource, nullptr, state});

            // a read: DEPTH_WRITE into a shader-resource state. The last one in front of the HUD's list, in queue order, is
            // what the HUD reads
            if ((t.StateBefore & D3D12_RESOURCE_STATE_DEPTH_WRITE) != 0 &&
                (t.StateAfter & (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)) != 0) {
                rec.ev.push_back(Event{Ev::READ, t.pResource});
            }
        }
    }

    if (fn != nullptr) {
        fn(list, count, barriers);
    }
}

void WINAPI set_graphics_root_signature(ID3D12GraphicsCommandList* list, ID3D12RootSignature* rs) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*)>(list, SET_GRAPHICS_ROOT_SIGNATURE);

    if (feeding()) {
        scan::on_root_signature_bound(list, rs);
    }

    if (fn != nullptr) {
        fn(list, rs);
    }
}

void WINAPI set_graphics_root_cbv(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(list, SET_GRAPHICS_ROOT_CBV);

    if (feeding()) {
        scan::on_root_cbv(list, index, va);
    }

    if (fn != nullptr) {
        fn(list, index, va);
    }
}

void WINAPI ia_set_index_buffer(ID3D12GraphicsCommandList* list, const D3D12_INDEX_BUFFER_VIEW* view) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*)>(list, IA_SET_INDEX_BUFFER);

    if (feeding()) {
        scan::on_index_buffer(list, view);
    }

    if (fn != nullptr) {
        fn(list, view);
    }
}

void WINAPI ia_set_vertex_buffers(ID3D12GraphicsCommandList* list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*)>(list, IA_SET_VERTEX_BUFFERS);

    if (feeding()) {
        scan::on_vertex_buffers(list, start, count, views);
    }

    if (fn != nullptr) {
        fn(list, start, count, views);
    }
}

void WINAPI om_set_render_targets(ID3D12GraphicsCommandList* list, UINT num_rtvs, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single,
    const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
        const D3D12_CPU_DESCRIPTOR_HANDLE*)>(list, OM_SET_RENDER_TARGETS);

    if (feeding() && list != nullptr) {
        scan::on_render_targets(list, num_rtvs, rtvs, single, dsv);
        std::scoped_lock _{g_mutex};
        rec_for(list).bound_dsv = dsv != nullptr ? dsv->ptr : 0;
    }

    if (fn != nullptr) {
        fn(list, num_rtvs, rtvs, single, dsv);
    }
}

// the rest of the replay's state: each feeds the Slate scan, then calls the original
void WINAPI ia_set_primitive_topology(ID3D12GraphicsCommandList* list, D3D12_PRIMITIVE_TOPOLOGY t) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY)>(list, IA_SET_PRIMITIVE_TOPOLOGY);
    if (feeding()) { scan::on_topology(list, t); }
    if (fn != nullptr) { fn(list, t); }
}

void WINAPI rs_set_viewports(ID3D12GraphicsCommandList* list, UINT count, const D3D12_VIEWPORT* vps) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*)>(list, RS_SET_VIEWPORTS);
    if (feeding()) { scan::on_viewports(list, count, vps); }
    if (fn != nullptr) { fn(list, count, vps); }
}

void WINAPI om_set_blend_factor(ID3D12GraphicsCommandList* list, const FLOAT* factor) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, const FLOAT*)>(list, OM_SET_BLEND_FACTOR);
    if (feeding()) { scan::on_blend_factor(list, factor); }
    if (fn != nullptr) { fn(list, factor); }
}

void WINAPI om_set_stencil_ref(ID3D12GraphicsCommandList* list, UINT ref) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT)>(list, OM_SET_STENCIL_REF);
    if (feeding()) { scan::on_stencil_ref(list, ref); }
    if (fn != nullptr) { fn(list, ref); }
}

void WINAPI set_descriptor_heaps(ID3D12GraphicsCommandList* list, UINT count, ID3D12DescriptorHeap* const* heaps) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*)>(list, SET_DESCRIPTOR_HEAPS);
    if (feeding()) { scan::on_descriptor_heaps(list, count, heaps); }
    if (fn != nullptr) { fn(list, count, heaps); }
}

void WINAPI set_graphics_root_descriptor_table(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE)>(list, SET_GRAPHICS_ROOT_DESCRIPTOR_TABLE);
    if (feeding()) { scan::on_root_table(list, index, table); }
    if (fn != nullptr) { fn(list, index, table); }
}

void WINAPI set_graphics_root_32bit_constant(ID3D12GraphicsCommandList* list, UINT index, UINT value, UINT offset) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT)>(list, SET_GRAPHICS_ROOT_32BIT_CONSTANT);
    if (feeding()) { scan::on_root_constants(list, index, 1, &value, offset); }
    if (fn != nullptr) { fn(list, index, value, offset); }
}

void WINAPI set_graphics_root_32bit_constants(ID3D12GraphicsCommandList* list, UINT index, UINT count, const void* data, UINT offset) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT)>(list, SET_GRAPHICS_ROOT_32BIT_CONSTANTS);
    if (feeding()) { scan::on_root_constants(list, index, count, data, offset); }
    if (fn != nullptr) { fn(list, index, count, data, offset); }
}

void WINAPI set_graphics_root_srv(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(list, SET_GRAPHICS_ROOT_SRV);
    if (feeding()) { scan::on_root_srv(list, index, va); }
    if (fn != nullptr) { fn(list, index, va); }
}

void WINAPI set_graphics_root_uav(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(list, SET_GRAPHICS_ROOT_UAV);
    if (feeding()) { scan::on_root_uav(list, index, va); }
    if (fn != nullptr) { fn(list, index, va); }
}

void WINAPI clear_depth_stencil_view(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth,
    UINT8 stencil, UINT count, const D3D12_RECT* rects) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT,
        const D3D12_RECT*)>(list, CLEAR_DEPTH_STENCIL_VIEW);
    if (feeding()) { scan::on_clear_dsv(list, dsv, flags, depth, stencil, count, rects); }
    if (fn != nullptr) { fn(list, dsv, flags, depth, stencil, count, rects); }
}

void WINAPI clear_render_target_view(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT* color, UINT count,
    const D3D12_RECT* rects) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*)>(
        list, CLEAR_RENDER_TARGET_VIEW);
    if (feeding()) { scan::on_clear_rtv(list, rtv, color, count, rects); }
    if (fn != nullptr) { fn(list, rtv, color, count, rects); }
}

void WINAPI begin_render_pass(ID3D12GraphicsCommandList4* list, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts,
    const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC* ds, D3D12_RENDER_PASS_FLAGS flags) {
    const auto fn = original<void(WINAPI*)(ID3D12GraphicsCommandList4*, UINT, const D3D12_RENDER_PASS_RENDER_TARGET_DESC*,
        const D3D12_RENDER_PASS_DEPTH_STENCIL_DESC*, D3D12_RENDER_PASS_FLAGS)>(list, BEGIN_RENDER_PASS);
    if (feeding()) {
        scan::on_render_pass(list, count, rts);
        std::scoped_lock _{g_mutex};
        rec_for(list).render_pass = true;
    }
    if (fn != nullptr) { fn(list, count, rts, ds, flags); }
}

// from the game thread; the vtables are D3D12's own (shared by every command list of the device). Each slot's
// original is stored before the slot is swapped, so a call racing the install always finds it.
bool install() {
    std::scoped_lock _{g_install_mutex};
    static int s_state = 0;  // 0 not tried, 1 installed, 2 failed

    if (s_state != 0) {
        return s_state == 1;
    }

    s_state = 2;
    auto& hook = g_framework->get_d3d12_hook();
    auto* device = hook != nullptr ? hook->get_device() : nullptr;

    if (device == nullptr) {
        s_state = 0;  // not hooked yet: try again later
        return false;
    }

    ComPtr<ID3D12CommandAllocator> allocator{};
    ComPtr<ID3D12GraphicsCommandList> list{};

    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)))) {
        fail_session("no command list to hook");
        return false;
    }

    list->Close();
    std::vector<ComPtr<IUnknown>> ifaces{};
    ifaces.emplace_back(list);
    const IID iids[] = {__uuidof(ID3D12GraphicsCommandList1), __uuidof(ID3D12GraphicsCommandList2), __uuidof(ID3D12GraphicsCommandList3),
        __uuidof(ID3D12GraphicsCommandList4), __uuidof(ID3D12GraphicsCommandList5), __uuidof(ID3D12GraphicsCommandList6),
        __uuidof(ID3D12GraphicsCommandList7)};

    for (const auto& iid : iids) {
        ComPtr<IUnknown> q{};

        if (SUCCEEDED(list->QueryInterface(iid, (void**)q.GetAddressOf())) && q != nullptr) {
            ifaces.emplace_back(q);
        }
    }

    bool ok = true;
    ComPtr<ID3D12GraphicsCommandList4> list4{};
    list.As(&list4);

    try {
        for (auto& i : ifaces) {
            ok &= add(i.Get(), IA_SET_PRIMITIVE_TOPOLOGY, reinterpret_cast<void*>(&ia_set_primitive_topology));
            ok &= add(i.Get(), RS_SET_VIEWPORTS, reinterpret_cast<void*>(&rs_set_viewports));
            ok &= add(i.Get(), OM_SET_BLEND_FACTOR, reinterpret_cast<void*>(&om_set_blend_factor));
            ok &= add(i.Get(), OM_SET_STENCIL_REF, reinterpret_cast<void*>(&om_set_stencil_ref));
            ok &= add(i.Get(), SET_DESCRIPTOR_HEAPS, reinterpret_cast<void*>(&set_descriptor_heaps));
            ok &= add(i.Get(), SET_GRAPHICS_ROOT_DESCRIPTOR_TABLE, reinterpret_cast<void*>(&set_graphics_root_descriptor_table));
            ok &= add(i.Get(), SET_GRAPHICS_ROOT_32BIT_CONSTANT, reinterpret_cast<void*>(&set_graphics_root_32bit_constant));
            ok &= add(i.Get(), SET_GRAPHICS_ROOT_32BIT_CONSTANTS, reinterpret_cast<void*>(&set_graphics_root_32bit_constants));
            ok &= add(i.Get(), SET_GRAPHICS_ROOT_SRV, reinterpret_cast<void*>(&set_graphics_root_srv));
            ok &= add(i.Get(), SET_GRAPHICS_ROOT_UAV, reinterpret_cast<void*>(&set_graphics_root_uav));
            ok &= add(i.Get(), CLEAR_DEPTH_STENCIL_VIEW, reinterpret_cast<void*>(&clear_depth_stencil_view));
            ok &= add(i.Get(), CLEAR_RENDER_TARGET_VIEW, reinterpret_cast<void*>(&clear_render_target_view));

            if (list4 != nullptr) {
                ok &= add(i.Get(), BEGIN_RENDER_PASS, reinterpret_cast<void*>(&begin_render_pass));
            }

            ok &= add(i.Get(), CLOSE, reinterpret_cast<void*>(&close));
            ok &= add(i.Get(), RESET, reinterpret_cast<void*>(&reset));
            ok &= add(i.Get(), DRAW_INSTANCED, reinterpret_cast<void*>(&draw_instanced));
            ok &= add(i.Get(), DRAW_INDEXED_INSTANCED, reinterpret_cast<void*>(&draw_indexed_instanced));
            ok &= add(i.Get(), COPY_RESOURCE, reinterpret_cast<void*>(&copy_resource));
            ok &= add(i.Get(), DISPATCH, reinterpret_cast<void*>(&dispatch));
            ok &= add(i.Get(), EXECUTE_INDIRECT, reinterpret_cast<void*>(&execute_indirect));
            ok &= add(i.Get(), RS_SET_SCISSOR_RECTS, reinterpret_cast<void*>(&rs_set_scissor_rects));
            ok &= add(i.Get(), RESOURCE_BARRIER, reinterpret_cast<void*>(&resource_barrier));
            ok &= add(i.Get(), SET_GRAPHICS_ROOT_SIGNATURE, reinterpret_cast<void*>(&set_graphics_root_signature));
            ok &= add(i.Get(), SET_GRAPHICS_ROOT_CBV, reinterpret_cast<void*>(&set_graphics_root_cbv));
            ok &= add(i.Get(), IA_SET_INDEX_BUFFER, reinterpret_cast<void*>(&ia_set_index_buffer));
            ok &= add(i.Get(), IA_SET_VERTEX_BUFFERS, reinterpret_cast<void*>(&ia_set_vertex_buffers));
            ok &= add(i.Get(), OM_SET_RENDER_TARGETS, reinterpret_cast<void*>(&om_set_render_targets));
        }
    } catch (const std::exception& e) {
        spdlog::error("[HUDCutout] Cut out for each eye: hooking failed: {}", e.what());
        ok = false;
    }

    if (!ok) {
        fail_session("command list hooks not installed");
        return false;
    }

    s_state = 1;
    spdlog::info("[HUDCutout] Cut out for each eye: command list hooks installed ({} slots)", g_slot_count.load());
    return true;
}
} // namespace hooks
} // namespace

bool in_game() {
    static const bool yes = [] {
        wchar_t path[MAX_PATH]{};
        const auto n = GetModuleFileNameW(nullptr, path, MAX_PATH);
        const auto name = n > 0 && n < MAX_PATH ? std::filesystem::path{path}.filename().wstring() : std::wstring{};
#ifdef HUD_CUTOUT_ANY_PROCESS  // tools/tekken-hole/per-eye-repro only
        const auto match = wcsstr(GetCommandLineW(), L"other-game") == nullptr;  // "other-game": as in any other process
#else
        const auto match = _wcsicmp(name.c_str(), L"Polaris-Win64-Shipping.exe") == 0;
#endif
        spdlog::info("[HUDCutout] {}: the per-eye cut-out path is {}", match ? "TEKKEN 8 process" : "not TEKKEN 8's process name",
            match ? "fed" : "skipped (no pipeline, view or submission hook work)");
        return match;
    }();

    return yes;
}

void set_mode(bool on) {
    if (on && !in_game()) {
        fail_session("not TEKKEN 8's process (Polaris-Win64-Shipping.exe)");
    }

    if (on && !g_session_failed.load() && !hooks::install()) {
        on = false;
    }

    on = on && !g_session_failed.load();

    if (g_mode.exchange(on) == on) {
        return;
    }

    scan::set_active(on);
    g_frame_per_eye = false;  // off: render() is not called any more; the UI goes out as one quad from now on

    {
        std::scoped_lock _{g_mutex};
        g_pass.mode_on_present = g_present_count;
        g_lists.clear();  // recordings seen before are incomplete
        g_frame.clear();
        g_frame_capture.clear();
        g_read = g_slate_read = nullptr;
        g_queue_state.clear();  // barriers are not followed while the mode is off
        g_hud_read.Reset();
        g_pair = Pair{};
        g_read_cleared = g_read_left = g_cd_drawn = g_latch_wanted = false;
        g_next_log = Clock::time_point{};
    }

    {
        std::scoped_lock _{g_map_mutex};
        g_map_ok = false;
        g_plane = 0.0f;
    }

    spdlog::info("[HUDCutout] Cut out for each eye {}", on ? "on" : "off");
}

bool mode_on() {
    return g_mode.load(std::memory_order_relaxed);
}

bool session_ok(const char** why) {
    const auto failed = g_session_failed.load();

    if (why != nullptr) {
        *why = g_session_why.load();
    }

    return !failed;
}

void on_process_exit() {
    // DllMain (DLL_PROCESS_DETACH through ExitProcess): loader lock held, the game's other threads already gone (one
    // may have died holding g_mutex), so only the atomics and the buffers arm_latch prepared, and Win32 file calls.
    const auto len = g_latch_quit_len.load();

    if (g_latch_state_exit.load() != 1 || len == 0 || g_latch_file[0] == L'\0') {
        return;  // not armed (never on, already ok, blocked, or faulted): nothing to record
    }

    const auto f = CreateFileW(g_latch_file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

    if (f == INVALID_HANDLE_VALUE) {
        return;
    }

    DWORD written{};
    WriteFile(f, g_latch_quit_line, len, &written, nullptr);
    CloseHandle(f);
}

void on_graphics_pso_created(ID3D12PipelineState* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc) {
    if (pso == nullptr || desc == nullptr) {
        return;
    }

    note_cd_pso(pso, custom_depth_signature(desc->NumRenderTargets, desc->DepthStencilState));
    scan::on_graphics_pso_created(pso, desc);
}

void on_stream_pso_created(ID3D12PipelineState* pso, const D3D12_PIPELINE_STATE_STREAM_DESC* desc) {
    if (pso == nullptr || desc == nullptr || desc->pPipelineStateSubobjectStream == nullptr) {
        return;
    }

    const auto* base = static_cast<const uint8_t*>(desc->pPipelineStateSubobjectStream);
    const auto size = desc->SizeInBytes;
    D3D12_DEPTH_STENCIL_DESC ds{};
    D3D12_RT_FORMAT_ARRAY rts{};
    bool has_ds = false, has_rts = false, is_graphics = false;
    size_t offset = 0;

    while (offset + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= size) {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
        std::memcpy(&type, base + offset, sizeof(type));
        size_t advance = 0;
        bool ok = true;

        switch ((int)type) {
        case 0: { ID3D12RootSignature* v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 1: case 2: case 3: case 4: case 5: case 6: case 24: case 25: {
            D3D12_SHADER_BYTECODE v{};
            ok = read_payload(base, size, offset, v, advance);
            is_graphics |= ok && (int)type == 1 && v.pShaderBytecode != nullptr;
            break;
        }
        case 7: { D3D12_STREAM_OUTPUT_DESC v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 8: { D3D12_BLEND_DESC v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 9: case 18: { UINT v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 10: { D3D12_RASTERIZER_DESC v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 11: { ok = read_payload(base, size, offset, ds, advance); has_ds = ok; break; }
        case 12: { D3D12_INPUT_LAYOUT_DESC v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 13: { D3D12_INDEX_BUFFER_STRIP_CUT_VALUE v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 14: { D3D12_PRIMITIVE_TOPOLOGY_TYPE v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 15: { ok = read_payload(base, size, offset, rts, advance); has_rts = ok; break; }
        case 16: { DXGI_FORMAT v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 17: { DXGI_SAMPLE_DESC v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 19: { D3D12_CACHED_PIPELINE_STATE v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 20: { D3D12_PIPELINE_STATE_FLAGS v{}; ok = read_payload(base, size, offset, v, advance); break; }
        case 21: {
            D3D12_DEPTH_STENCIL_DESC1 v{};
            ok = read_payload(base, size, offset, v, advance);

            if (ok) {
                has_ds = true;
                ds.DepthEnable = v.DepthEnable;
                ds.DepthWriteMask = v.DepthWriteMask;
                ds.DepthFunc = v.DepthFunc;
                ds.StencilEnable = v.StencilEnable;
                ds.StencilReadMask = v.StencilReadMask;
                ds.StencilWriteMask = v.StencilWriteMask;
                ds.FrontFace = v.FrontFace;
                ds.BackFace = v.BackFace;
            }

            break;
        }
        case 22: { D3D12_VIEW_INSTANCING_DESC v{}; ok = read_payload(base, size, offset, v, advance); break; }
        default: ok = false; break;
        }

        if (!ok || advance == 0) {
            break;
        }

        offset += advance;
    }

    note_cd_pso(pso, is_graphics && has_ds && custom_depth_signature(has_rts ? rts.NumRenderTargets : 0, ds));
    scan::on_stream_pso_created(pso, desc);
}

void on_rtv_created(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    scan::on_rtv_created(resource, desc, handle);
}

void on_dsv_created(ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE handle) {
    if (t_internal) {
        return;  // our own view (the stencil clear makes one under g_mutex)
    }

    scan::on_dsv_created(resource, handle);
    const bool ds = resource != nullptr && [&] {
        const auto d = resource->GetDesc();
        return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && depth_stencil_format(d.Format);
    }();
    std::unique_lock _{g_cd_mutex};

    if (ds) {
        g_dsv[handle.ptr] = resource;
    } else {
        g_dsv.erase(handle.ptr);
    }
}

void on_pso_bound(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso) {
    if (!hooks::feeding() || list == nullptr || pso == nullptr) {
        return;
    }

    scan::on_pso_bound(list, pso);
    bool cd = false;
    {
        std::shared_lock _{g_cd_mutex};
        cd = g_cd_psos.contains(pso);
    }

    const bool flag = !cd && scan::is_flag_pipeline(pso);

    if (!cd) {
        // the first cut-out Slate draw of this recording ends the frame's scene part (in queue order)
        if (flag) {
            std::scoped_lock _{g_mutex};
            auto& rec = rec_for(list);

            if (!rec.slate_seen) {
                rec.slate_seen = true;
                rec.ev.push_back(Event{Ev::SLATE});
            }
        }

        return;
    }

    std::scoped_lock _{g_mutex};
    auto& rec = rec_for(list);
    ID3D12Resource* target{};

    if (rec.bound_dsv != 0) {
        std::shared_lock __{g_cd_mutex};

        if (const auto it = g_dsv.find(rec.bound_dsv); it != g_dsv.end()) {
            target = it->second;
        }
    }

    if (target == nullptr) {
        return;
    }

    track_locked(target);

    if (is_tracked(target) && rec.last_cd != target) {
        rec.last_cd = target;
        rec.ev.push_back(Event{Ev::CD, target});
    }
}

void execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, ExecuteFn original) {
    if (t_submitting || queue == nullptr || lists == nullptr || count == 0) {
        original(queue, count, lists);
        return;
    }

    std::scoped_lock _{g_submit_mutex};
    std::vector<ID3D12CommandList*> out{};
    out.reserve(count + 2);
    uint64_t signal{};
    {
        Internal internal{};
        std::scoped_lock __{g_mutex};
        prepare_locked(queue, count, lists, out);

        if (out.size() != count) {
            signal = ++g_clear_value;
        }
    }

    t_submitting = true;
    original(queue, (UINT)out.size(), out.data());
    t_submitting = false;

    if (signal != 0) {
        queue->Signal(g_clear_fence.Get(), signal);
    }

    scan::on_execute(count, lists);
}

float plane_distance(const Eye (&eyes)[2], float last) {
    const auto& [l, r] = eyes;
    const float to_left[4]{-l.pose.q[0], -l.pose.q[1], -l.pose.q[2], l.pose.q[3]};
    const float between[3]{r.pose.p[0] - l.pose.p[0], r.pose.p[1] - l.pose.p[1], r.pose.p[2] - l.pose.p[2]};
    float apart[3]{};
    quat_rotate(to_left, between, apart);
    // how much further left the right eye's image lies on a plane at 1 m
    const auto shift = 0.5f * (std::tan(l.fov[0]) - std::tan(r.fov[0]) + std::tan(l.fov[1]) - std::tan(r.fov[1]));
    const auto distance = apart[0] / shift;
    return apart[0] > 1e-3f && shift > 0.0f && std::isfinite(distance) ? distance : last;
}

namespace {
// How far ahead of the head the eyes and the quad's middle are, and the head in the quad's space.
struct Ahead {
    float eyes{}, quad{};
    float from[3]{};
};

Ahead ahead_of_head(const Quad& quad, const Pose& head, const Eye (&eyes)[2]) {
    const float ahead[3]{0.0f, 0.0f, -1.0f};
    float forward[3]{};
    quat_rotate(eyes[0].pose.q, ahead, forward);
    // the head and the view's direction, in the quad's space
    Ahead out{0.0f, 0.0f, {head.p[0], head.p[1], head.p[2]}};
    float quad_forward[3]{forward[0], forward[1], forward[2]};

    if (quad.view_space) {
        const float to_head[4]{-head.q[0], -head.q[1], -head.q[2], head.q[3]};
        quat_rotate(to_head, forward, quad_forward);
        std::fill(out.from, out.from + 3, 0.0f);
    }

    for (int i = 0; i < 3; ++i) {
        out.eyes += forward[i] * (0.5f * (eyes[0].pose.p[i] + eyes[1].pose.p[i]) - head.p[i]);
        out.quad += quad_forward[i] * (quad.pose.p[i] - out.from[i]);
    }

    return out;
}

// The quad `by` times as far from a point of its space, and as large: seen from there it is the same.
void scale_about(Quad& quad, const float from[3], float by) {
    for (int i = 0; i < 3; ++i) {
        quad.pose.p[i] = from[i] + (quad.pose.p[i] - from[i]) * by;
    }

    quad.size[0] *= by;
    quad.size[1] *= by;
}
} // namespace

bool to_plane(Quad& quad, const Pose& head, const Eye (&eyes)[2], float distance, float share, bool& exact) {
    if (!(distance > 0.0f)) {
        return false;
    }

    const auto at = ahead_of_head(quad, head, eyes);
    const auto move = (distance + at.eyes) * share / at.quad;

    if (at.quad < 0.05f || !(move > 0.0f)) {
        return false;
    }

    // on_plane(FOV_MARGIN) is only for Mopic XR up to 0.1.7 and can go, with `exact`, once those are no longer in use. They
    // scale each side's tangent by the margin, so their screen looks nearer than it is by just that (1 / 1.04). They draw the
    // quad where it is put and never move the screen: a quad in its place stays there. A later Mopic XR answers the screen
    // itself, at the latest while it is at rest: from then on 1 / 1.04 is a distance like any other.
    const auto on_plane = [move](float margin) { return std::abs(move * (1.0f + margin) - 1.0f) < 1e-3f; };
    exact = exact || on_plane(0.0f);

    if (on_plane(0.0f) || (!exact && on_plane(FOV_MARGIN))) {
        return false;
    }

    scale_about(quad, at.from, move);
    return true;
}

bool to_plane_for_eye(Quad& quad, const Pose& head, const Eye (&eyes)[2], int eye, float distance) {
    const auto at = ahead_of_head(quad, head, eyes);
    const auto depth = at.quad - at.eyes;  // from the eyes, as `distance`

    if (!(distance > 0.0f) || !(depth >= 0.05f)) {
        return false;
    }

    const auto& p = eyes[eye].pose.p;
    float from[3]{p[0], p[1], p[2]};

    if (quad.view_space) {
        const float to_head[4]{-head.q[0], -head.q[1], -head.q[2], head.q[3]};
        const float rel[3]{p[0] - head.p[0], p[1] - head.p[1], p[2] - head.p[2]};
        quat_rotate(to_head, rel, from);
    }

    scale_about(quad, from, distance / depth);
    return true;
}

bool map_quad(const Quad& quad, const Pose& head, const Eye (&eyes)[2], float map[8]) {
    Pose at = quad.pose;

    if (quad.view_space) {
        quat_mul(head.q, quad.pose.q, at.q);
        quat_rotate(head.q, quad.pose.p, at.p);

        for (int i = 0; i < 3; ++i) {
            at.p[i] += head.p[i];
        }
    }

    // the height of the screen at 1 m: the runtime's factor for the size
    const auto& fov = eyes[0].fov;
    const auto fit = (std::tan(fov[2]) - std::tan(fov[3])) / (1.0f + FOV_MARGIN);
    const auto w = quad.size[0] * fit;
    const auto h = quad.size[1] * fit;
    const auto& [l, r] = eyes;
    return eye_mapping(at.p, at.q, w, h, r.pose.p, r.pose.q, r.fov, map) && eye_mapping(at.p, at.q, w, h, l.pose.p, l.pose.q, l.fov, map + 4);
}

void place_quad(Quad& quad, const Pose& head, const Eye (&eyes)[2], int eye, float share) {
    if (!g_mode.load(std::memory_order_relaxed) && share == 1.0f) {
        return;
    }

    const auto note = eye != 1;
    std::scoped_lock _{g_map_mutex};

    if (note) {
        g_plane = plane_distance(eyes, g_plane);
    }

    const auto height = quad.size[1];
    to_plane(quad, head, eyes, g_plane, share, g_plane_exact);

    if (note) {
        float map[8]{};
        g_plane_move = height > 0.0f ? quad.size[1] / height : 1.0f;
        g_share = share;
        g_map_ok = map_quad(quad, head, eyes, map);

        if (g_map_ok) {
            std::copy(map, map + 8, g_map);
        }
    }

    if (share != 1.0f && eye >= 0) {
        to_plane_for_eye(quad, head, eyes, eye, g_plane);  // after the map: each eye sees the same HUD, at the same place
    }
}

void note_no_quad() {
    std::scoped_lock _{g_map_mutex};
    g_map_ok = false;
}

bool frame() {
    // the mode may have gone off (game thread) while the last render() ran
    return g_mode.load() && g_frame_per_eye.load();
}

bool render(ID3D12CommandQueue* queue, ID3D12Resource* ui, ID3D12Resource** left, ID3D12Resource** right) {
    g_frame_per_eye = false;
    bool cleared{}, fighters{}, latch_wanted{};
    Pair pair{};  // released after g_mutex
    {
        Internal internal{};
        std::scoped_lock _{g_mutex};
        cleared = std::exchange(g_read_cleared, false) && !g_read_left;
        g_read_left = false;
        g_hud_read.Reset();

        for (auto& s : g_clear_slots) {
            if (s->target != nullptr && s->value <= g_clear_fence->GetCompletedValue()) {
                s->target.Reset();
                s->buffer.Reset();
            }
        }

        fighters = std::exchange(g_cd_drawn, false);
        latch_wanted = std::exchange(g_latch_wanted, false);
        std::swap(pair, g_pair);
        g_slate_read = nullptr;
    }

    const auto tag = scan::frame_tag(cleared, fighters);  // every present while on: advances the Slate frame
    // on every way out, after the pass (if any) was submitted: clear the replay target for the next frame's replays
    struct EndFrame {
        ID3D12CommandQueue* queue;
        ~EndFrame() {
            Internal internal{};
            D3D12Hook::InternalExecuteScope execute{};
            scan::end_frame(queue);
        }
    } end_frame{queue};

    {
        std::scoped_lock _{g_mutex};
        ++g_present_count;

        std::erase_if(g_graveyard, [](const Retired& g) { return g.release_at <= g_present_count; });
    }

    if (!g_mode.load() || g_session_failed.load() || queue == nullptr || ui == nullptr || left == nullptr || right == nullptr) {
        return false;
    }

    // the eye pair and the Slate frame tags are read from the game's submissions on this queue
    if (auto& hook = g_framework->get_d3d12_hook(); hook == nullptr || !hook->hook_execute_command_lists(queue)) {
        fail_session("ExecuteCommandLists not hooked");
        return false;
    }

    if (const bool own_cut = scan::own_cut_on(); own_cut || scan::pre_hook_lasting()) {
        // the game's own (one-eye) cut stays on / the HUD keeps draws that may be marked and cannot be told
        static const auto why = fmt::format("no clear of the stencil the marked HUD draws read, for {} frames in a row with fighters",
                                            scan::UNCLEARED_MAX);
        static const auto why_pre = fmt::format("HUD draws on pipelines made before UEVR's hooks, in {} frames in a row with fighters",
                                                scan::PRE_HOOK_MAX);
        {
            std::scoped_lock _{g_mutex};
            g_next_log = Clock::now() - std::chrono::seconds{1};  // the counters that led here
            log_locked();
        }

        fail_session(own_cut ? why.c_str() : why_pre.c_str());
        return false;
    }

    std::unique_lock lk{g_mutex};
    Internal internal{};  // every D3D12 call below (resource / list creation, our recording) feeds nothing
    log_locked();

    if (!latch_allows(latch_wanted || pair.right != nullptr)) {
        return false;
    }

    if (g_present_count - g_pass.mode_on_present <= WARMUP_PRESENTS) {  // the first WARMUP_PRESENTS presents
        ++g_count.warmup;
        return false;
    }

    ComPtr<ID3D12Device> dev{};

    if (FAILED(queue->GetDevice(IID_PPV_ARGS(&dev)))) {
        return false;
    }

    if (g_latch_state == 1 && dev->GetDeviceRemovedReason() != S_OK) {
        // a GPU fault while armed: whatever way the process ends now, this build stays off
        write_latch("fault " + BUILD_ID);
        set_latch_state(3);
        fail_session("the GPU device was removed during this build's first per-eye frames");
        return false;
    }

    const auto ui_desc = ui->GetDesc();
    // the UI target the replay follows (makes its replay target); then this frame's replay target
    lk.unlock();  // scan's lock is never taken inside ours
    scan::set_ui(dev.Get(), ui, typed_format(ui_desc.Format));
    auto* const alt = scan::replay_target(tag);
    lk.lock();
    const auto pipeline = g_pass.pipeline.load();

    if (pipeline != 2) {
        if (pipeline == 0) {
            start_pipeline(dev.Get(), typed_format(ui_desc.Format));
        }

        ++g_count.not_ready;
        return false;
    }

    if (ui_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || typed_format(ui_desc.Format) != g_pass.rtv_format) {
        ++g_count.size_mismatch;  // the pass is made for the UI's first format
        return false;
    }

    float map[8]{};
    {
        std::scoped_lock _{g_map_mutex};

        if (!g_map_ok) {
            ++g_count.no_mapping;
            return false;
        }

        std::copy(g_map, g_map + 8, map);
    }

    if (pair.right == nullptr) {  // no eye pair in this frame
        ++g_count.no_pair;
        return false;
    }

    if (tag == 0 || alt == nullptr || alt->GetDesc().Width != ui_desc.Width || alt->GetDesc().Height != ui_desc.Height) {
        ++g_count.no_rects;  // no complete replay of this frame
        return false;
    }

    const auto li = g_capture.find(pair.left);
    const auto ri = g_capture.find(pair.right.Get());
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    uint64_t total{};

    if (li == g_capture.end() || ri == g_capture.end() || li->second.res == nullptr || ri->second.res == nullptr ||
        !stencil_footprint(dev.Get(), pair.right.Get(), fp, total) || li->second.size != total || ri->second.size != total ||
        total / 4 > UINT_MAX) {
        ++g_count.size_mismatch;
        return false;
    }

    if (!ensure_outputs(dev.Get(), ui_desc) || !ensure_list(dev.Get())) {
        return false;
    }

    auto& slot = g_pass.slots[g_pass.slot_next++ % g_pass.slots.size()];
    const auto slot_index = (UINT)(&slot - g_pass.slots.data());

    if (g_pass.fence->GetCompletedValue() < slot.fence_value) {
        g_pass.fence->SetEventOnCompletion(slot.fence_value, g_pass.event);
        WaitForSingleObject(g_pass.event, 1000);

        if (g_pass.fence->GetCompletedValue() < slot.fence_value) {
            ++g_count.not_ready;  // the slot's last pass has not completed: never reuse its allocator or views
            return false;
        }
    }

    auto cpu = g_pass.srv_heap->GetCPUDescriptorHandleForHeapStart();
    auto gpu = g_pass.srv_heap->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr += (SIZE_T)slot_index * 4 * g_pass.srv_inc;
    gpu.ptr += (UINT64)slot_index * 4 * g_pass.srv_inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC tv{};
    tv.Format = g_pass.rtv_format;
    tv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    tv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    tv.Texture2D.MipLevels = 1;
    auto view = cpu;
    dev->CreateShaderResourceView(ui, &tv, view);
    D3D12_SHADER_RESOURCE_VIEW_DESC bv{};
    bv.Format = DXGI_FORMAT_R32_TYPELESS;
    bv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    bv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    bv.Buffer.NumElements = (UINT)(total / 4);
    bv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    view.ptr += g_pass.srv_inc;
    dev->CreateShaderResourceView(li->second.res.Get(), &bv, view);  // t1 left
    view.ptr += g_pass.srv_inc;
    dev->CreateShaderResourceView(ri->second.res.Get(), &bv, view);  // t2 right
    view.ptr += g_pass.srv_inc;
    dev->CreateShaderResourceView(alt, &tv, view);  // t3 the replay target (same size and typed format as the UI)

    auto fail_record = [&](const char* what, HRESULT hr) {
        spdlog::error("[HUDCutout] Cut out for each eye: {} failed (0x{:08x})", what, (uint32_t)hr);
        fail_session(what);
        return false;
    };

    if (const auto hr = slot.alloc->Reset(); FAILED(hr)) {
        return fail_record("allocator Reset", hr);
    }

    if (const auto hr = g_pass.list->Reset(slot.alloc.Get(), nullptr); FAILED(hr)) {
        return fail_record("list Reset", hr);
    }

    auto* list = g_pass.list.Get();
    const auto read_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    D3D12_RESOURCE_BARRIER to_rt[2]{
        transition(g_pass.out[0].Get(), read_state, D3D12_RESOURCE_STATE_RENDER_TARGET),
        transition(g_pass.out[1].Get(), read_state, D3D12_RESOURCE_STATE_RENDER_TARGET),
    };
    list->ResourceBarrier(2, to_rt);
    ID3D12DescriptorHeap* heaps[]{g_pass.srv_heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetGraphicsRootSignature(g_pass.rs.Get());
    list->SetPipelineState(g_pass.pso.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT vp{0.0f, 0.0f, (float)ui_desc.Width, (float)ui_desc.Height, 0.0f, 1.0f};
    const D3D12_RECT sc{0, 0, (LONG)ui_desc.Width, (LONG)ui_desc.Height};
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->SetGraphicsRootDescriptorTable(1, gpu);
    auto rtv = g_pass.rtv_heap->GetCPUDescriptorHandleForHeapStart();

    for (uint32_t eye = 0; eye < 2; ++eye) {
        struct {
            uint32_t w, h, pitch, eye;
            float ax, bx, ay, by;
            uint32_t ui_w, ui_h, variant;
            float threshold;
            uint32_t pad0, pad1, pad2, pad3;
        } c{fp.Footprint.Width, fp.Footprint.Height, fp.Footprint.RowPitch, eye,
            map[eye == 0 ? 4 : 0], map[eye == 0 ? 5 : 1], map[eye == 0 ? 6 : 2], map[eye == 0 ? 7 : 3],
            (uint32_t)ui_desc.Width, ui_desc.Height, scan::REPLAY == scan::Replay::without_flagged ? 0u : 1u, 0.5f, 0, 0, 0, 0};
        static_assert(sizeof(c) == 16 * 4);
        auto target = rtv;
        target.ptr += (SIZE_T)eye * g_pass.rtv_inc;
        list->OMSetRenderTargets(1, &target, FALSE, nullptr);
        list->SetGraphicsRoot32BitConstants(0, 16, &c, 0);
        list->DrawInstanced(3, 1, 0, 0);
    }

    D3D12_RESOURCE_BARRIER to_read[2]{
        transition(g_pass.out[0].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, read_state),
        transition(g_pass.out[1].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, read_state),
    };
    list->ResourceBarrier(2, to_read);

    if (const auto hr = list->Close(); FAILED(hr)) {
        return fail_record("list Close", hr);
    }

    slot.fence_value = ++g_pass.fence_value;

    if (++g_pass.frames_done == LATCH_FRAMES && g_latch_state == 1) {
        g_latch_fence = slot.fence_value;  // the latch clears once this pass has completed
    }

    g_pass.last_render = g_present_count;
    li->second.last_use = g_present_count;
    ri->second.last_use = g_present_count;
    ++g_count.rendered;
    auto* fence = g_pass.fence.Get();
    const auto fv = slot.fence_value;
    ID3D12CommandList* ls[]{list};
    *left = g_pass.out[0].Get();
    *right = g_pass.out[1].Get();
    lk.unlock();  // the ExecuteCommandLists hook can reach on_execute, which takes g_mutex

    {
        D3D12Hook::InternalExecuteScope internal{};  // UEVR's own submission
        queue->ExecuteCommandLists(1, ls);
        queue->Signal(fence, fv);
    }

    g_frame_per_eye = true;
    return true;
}
}
