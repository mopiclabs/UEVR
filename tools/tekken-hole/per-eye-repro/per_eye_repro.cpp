// Standalone check of VR_GameHUDCharacterCutouts 3 "Cut out for each eye" under the D3D12 debug layer + GPU-based
// validation ("nogbv": debug layer off, timing only). It compiles the product sources themselves:
// src/mods/vr/HudCutoutPerEye.cpp (separate TU: its command-list hooks are installed on this device's lists, as in the
// DLL) and src/mods/vr/HudCutoutSlateScan.cpp (included below, so the game's flag pipeline can be registered without the
// game's shader bytes). stub/ stands in for Framework, D3D12Hook and kananlib's PointerHook; this file makes the calls
// UEVR's own D3D12 hooks make (pipeline / DSV creation feeds, SetPipelineState, ExecuteCommandLists).
//
// A "game" frame = list A (two eye-sized D32S8 custom depth targets drawn with UE's custom depth state, stencil 1 in a
// rect per eye, each copied with CopyResource, the right one moved DEPTH_WRITE -> shader resource as the Slate pass
// reads it) + list B (one Slate draw with the flag word at $Globals byte 116, vertex positions at 24 of a 48-byte vertex,
// 16-bit indices, a root CBV at index 2), both in one ExecuteCommandLists; then hud_cutout_per_eye::render on the UI
// (R8G8B8A8, 1024x576). Stages (each checked by what render returns and the cut pixels of both outputs):
//  1 warm-up (60 presents: no cut)          2 normal, 320 frames (left / right cut by their own stencil; latch -> ok)
//  3 no Slate list (no cut)                 4 two Slate lists submitted out of close order (split: no cut)
//  5 a Slate draw without root CBV 2 (incomplete: no cut)       6 300 flagged draws (over 256: no cut)
//  7 flag 0 (no rect: no cut)               8 right eye moved +0.1 m (right cut follows its own mapping)
//  7b a flagged rect taller than half the UI (not cut), one of exactly half (cut)
//  9 AutoRes: eye targets 1280x720 (new resources; transition frames no cut, then cut at the new scale)
// 10 mode off -> on (no cut while off; warm-up again; cut again)
// 11 empty UI pixels: (0, 0, 0, 0) stays (0, 0, 0, 0) (the pass skips it), alpha 0 with colour is still cut
// 12 the crash latch across sessions: child processes of this exe ("nogbv latch <dir> <frames> <exit|kill>") on their
//    own profile folders: clean quit while armed, killed while armed, one / two unexplained endings, crash.dmp after
//    the latch, a recorded fault, another build's lines, ok
// 13 which pixel shaders are flag shaders, read from their reflection (HudCutoutDxilReflect.hpp), on test shaders
//    build-run.bat compiles with dxc from reflect_test.hlsl: flag word at 116 / 68 taken, a float flag, a renamed field,
//    no or a float stencil SRV, the flag in a cbuffer that is not b0, fxc bytecode rejected; every truncation of the
//    116 shader rejected, random byte changes read without a crash. Pipelines with those shaders on the debug device:
//    taken with the FSlateVertex layout (graphics desc 116, stream 68), not taken without it
// (b2, exp branch) The pass shows the replay target (the UI redrawn at each Slate list's Close without the flagged draws,
// HudCutoutSlateScan.hpp) where an eye's stencil is set. The UI is cleared to (0, 0, 0, 0) here as TEKKEN's is, so a
// "cut" pixel is still an alpha-0 one; pixels are counted inside the flagged quad only. Changed expectations: 6 (300
// flagged draws) and 7b (a rect taller than half the UI) are cut (no rect count or height cap any more); 11's alpha-0
// colour area is replayed as the game cleared it, so it is kept, not cut (and the clear after the flagged draw must not
// be skipped by the draw's predicate: predication reset). New:
// 14 one Slate list with the replay's whole state: a shader-visible heap and a root table (an 8x8 alpha checker or a
//    solid texture), root 32-bit constants (4, then 1 at offset 3), premultiplied blending over an unflagged
//    background, an alpha-shaped flagged quad, a translucent (alpha 0.5) flagged quad, flag 0 on the same flag pipeline,
//    an unflagged quad over the flagged ones drawn with a viewport offset and its own scissor; every pixel of both
//    outputs checked against the CPU picture (UI where the stencil is clear, the UI without the flagged draws where set)
// 15 the same split over two lists in one submission (the second continues the replay target)
// 16 UI resized to 2048x1152 (a new UI resource): no wrong cut while the replay follows, then cut at the new size
// 22 the game's own cut, off: after the frame the stencil the Slate pass reads (the right target's) is what the game drew, as
//    are its depth and the left target's stencil, and both eyes are still cut; the read barrier plain, batched behind the
//    left target's, split (begin / end), and for the stencil plane alone (depth plane written / already read)
// 23 a Slate pixel shader that discards where that stencil is set, as TEKKEN's: the game's UI has the one-eye cut with the
//    mode off and is whole with it on
// 25 scene passes that read that stencil: before the game's copy of it, after the first HUD draw (another render target, same
//    list), by a dispatch right behind a second HUD draw, and in a later list: each sees every fighter pixel, the HUD none.
//    "nogbv" also: the GPU time of one clear and restore, at the test size and at 3840x2160 per eye
// 26 a tracked target's address holds another texture (its description changes to two slices under the component: the
//    runtime cannot be made to reuse an address on demand), then the game transitions it: only that address is dropped, at
//    the first look, the mode stays on and the frames stay cut
// 24 (last) marked HUD draws and no stencil read to clear for 300 frames: the mode fails for the session, nothing is cut or
//    cleared any more
// 28 "pre-hook" (run on its own, debug layer on): a HUD draw on a pipeline the hooks never saw made (made before UEVR was
//    injected), between two marked draws: (a) only that frame is not cut, the next one is, counted with its time; (b) one
//    after the last marked draw does not count; (c) 320 frames in a row without fighters keep the mode; (d) 200 with
//    fighters, one normal frame, 200 more keep it too; (e) the 300th in a row with fighters ends it for the session
// 29 (a) what is submitted follows the mode: after every present frame() says "two eye copies" only if that present made them
//    (checked in every stage; switching the mode off while frames are cut is the case that matters); (b) an eye pair belongs
//    to its own present: a pair of a frame that was not cut (no complete replay) is not used by a later frame without a
//    scene, nor after the mode went off and on; (c) a UI that is not a flat quad (cylinder) has no mapping: not cut
// "menu" (run on its own, no debug layer): 2000 frames of marked HUD draws without a scene from the start (more than a menu
//    showed, UNSEEN_MAX is 1800): the session stays usable, the crash latch is not armed; then a scene: armed, and cut
// "other-game" (run on its own): the process is not TEKKEN 8's: the mode does not turn on, no hook is installed, the stencil
//    keeps its fighters, nothing is cut
// "plane" (run on its own, no D3D): the UI quad on the screen plane, against a model of how the Mopic XR runtime answers the
//    views and draws a quad, on three screens, viewers beside the middle and five strengths: at rest the quad is bit for bit
//    what it was; pulled, and with the UI moved or resized in the settings, the cut stays on the fighter whether the runtime
//    moves the quad or not; views of another frame; no 3D; Mopic XR up to 0.1.7; the mode off; and the frame's layers with that
//    quad exchanged for one for each eye at the submission
// Pass: no debug-layer warning / error, device not removed, every check holds.
#define NOMINMAX
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include <exception>
#include <stdexcept>

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include "../../../src/mods/vr/HudCutoutSlateScan.cpp"
#include "../../../src/mods/vr/HudCutoutCVar.hpp"
#include "../../../src/mods/vr/HudCutoutPerEye.hpp"
#include "../../../src/mods/vr/UiQuadPerEye.hpp"
#include "Framework.hpp"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

// ---- stand-ins ----
std::unique_ptr<Framework> g_framework{std::make_unique<Framework>()};
static std::filesystem::path g_profile{};
std::filesystem::path Framework::get_persistent_dir() { return g_profile; }
D3D12Hook::InternalExecuteScope::InternalExecuteScope() noexcept {}
D3D12Hook::InternalExecuteScope::~InternalExecuteScope() {}

static ID3D12PipelineState* g_slate_pso{};
static ID3D12PipelineState* g_flag_ext_pso{};  // stage 14's flag pipeline
static ID3D12PipelineState* g_slate_ds_pso[2]{};  // stage 19's: a depth-stencil format, testing neither / stencil
static ID3D12PipelineState* g_clip_pso{};         // stage 21's flag pipeline drawing where the stencil equals the ref
static ID3D12PipelineState* g_cut_pso{};          // stage 23's flag pipeline: discards where the stencil it reads is set, as TEKKEN's

namespace pe = hud_cutout_per_eye;
namespace ss = hud_cutout_slate_scan;

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { ++g_fail; std::printf("FAIL: " __VA_ARGS__); std::printf("\n"); } } while (0)

static ID3D12Device4* g_dev{};
static ID3D12CommandQueue* g_queue{};
static ID3D12Fence* g_fence{};
static UINT64 g_fv{};
static ID3D12InfoQueue* g_iq{};

static ID3D12Resource* buffer(D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{heap};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r{};
    g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r));
    return r;
}

static ID3D12Resource* texture(UINT w, UINT h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
    const D3D12_CLEAR_VALUE* clear = nullptr) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = f;
    rd.SampleDesc.Count = 1;
    rd.Flags = flags;
    ID3D12Resource* r{};
    CHECK(SUCCEEDED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, clear, IID_PPV_ARGS(&r))), "texture %ux%u", w, h);
    return r;
}

struct List {
    ID3D12CommandAllocator* a{};
    ID3D12GraphicsCommandList* l{};
    void make() {
        g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a));
        g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a, nullptr, IID_PPV_ARGS(&l));
        l->Close();
    }
    void reset() { a->Reset(); l->Reset(a, nullptr); }
};

static void wait_idle() {
    g_queue->Signal(g_fence, ++g_fv);
    while (g_fence->GetCompletedValue() < g_fv) { Sleep(0); }
}

// the game's submission, as D3D12Hook::execute_command_lists sees it
static void game_execute(std::vector<ID3D12GraphicsCommandList*> lists) {
    std::vector<ID3D12CommandList*> ls(lists.begin(), lists.end());
    const auto submit = [](ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* l) { q->ExecuteCommandLists(n, l); };

    if (pe::mode_on()) {
        pe::execute(g_queue, (UINT)ls.size(), ls.data(), submit);
    } else {
        submit(g_queue, (UINT)ls.size(), ls.data());
    }
}

// SetPipelineState as D3D12Hook::set_pipeline_state does it (the feed sees the game's own pipeline)
static void bind(ID3D12GraphicsCommandList* l, ID3D12PipelineState* pso) {
    if (pe::mode_on()) {
        pe::on_pso_bound(l, pso);
    }

    l->SetPipelineState(pso);
}

static int report_messages() {
    if (g_iq == nullptr) {
        return 0;
    }

    int bad = 0;

    for (UINT64 i = 0, n = g_iq->GetNumStoredMessages(); i < n; ++i) {
        SIZE_T len = 0;
        g_iq->GetMessage(i, nullptr, &len);
        std::vector<char> m(len);
        auto* msg = (D3D12_MESSAGE*)m.data();
        g_iq->GetMessage(i, msg, &len);

        // stage 11's own hole clears (zero / alpha-0 red) differ from the UI target's optimised clear colour: a
        // performance note about the repro's test setup, not about the component
        if (msg->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && msg->ID != D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE) {
            ++bad;
            std::printf("debug layer [%d] %.*s\n", (int)msg->Severity, (int)msg->DescriptionByteLength, msg->pDescription);
        }
    }

    g_iq->ClearStoredMessages();
    return bad;
}

static ID3DBlob* compile(const char* src, const char* entry, const char* target) {
    ID3DBlob* code{};
    ID3DBlob* err{};

    if (FAILED(D3DCompile(src, std::strlen(src), nullptr, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err))) {
        std::printf("compile %s: %s\n", entry, err ? (const char*)err->GetBufferPointer() : "?");
        std::exit(2);
    }

    return code;
}

static const char* GAME_HLSL = R"(
float4 cd_vs(uint id : SV_VertexID) : SV_Position {
    const float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
float4 slate_vs(float2 pos : POSITION) : SV_Position { return float4(pos.x / 512.0 - 1.0, 1.0 - pos.y / 288.0, 0, 1); }
float4 slate_ps() : SV_Target { return float4(1, 1, 1, 1); }
cbuffer K : register(b3) { float4 tint; };
Texture2D<float4> M : register(t0);
Texture2D<uint2> S : register(t0);
float4 cut_ps(float4 pos : SV_Position) : SV_Target {
    if (S.Load(int3(int2(pos.xy), 0)).g != 0) discard;
    return tint;
}
RWByteAddressBuffer U : register(u0);
[numthreads(8, 8, 1)] void count_cs(uint3 id : SV_DispatchThreadID) {
    uint o;
    if (S.Load(int3(id.xy, 0)).g != 0) U.InterlockedAdd(0, 1, o);
}
float4 ext_ps(float4 pos : SV_Position) : SV_Target {
    const float a = M.Load(int3(int2(pos.xy) & 7, 0)).a * tint.a;
    return float4(tint.rgb * a, a);
}
)";

constexpr UINT UI_W = 1024, UI_H = 576;

// stage 26: ID3D12Resource::GetDesc (vtable slot 10) with another answer for one resource
static ID3D12Resource* g_desc_of{};
static int g_desc_asked{};
static void* g_get_desc{};
static D3D12_RESOURCE_DESC* STDMETHODCALLTYPE get_desc_other(ID3D12Resource* self, D3D12_RESOURCE_DESC* out) {
    reinterpret_cast<D3D12_RESOURCE_DESC*(STDMETHODCALLTYPE*)(ID3D12Resource*, D3D12_RESOURCE_DESC*)>(g_get_desc)(self, out);
    if (self == g_desc_of) {
        ++g_desc_asked;
        out->DepthOrArraySize = 2;
    }
    return out;
}
static void set_slot(void** slot, void* fn) {
    DWORD old{};
    VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old);
    *slot = fn;
    VirtualProtect(slot, sizeof(void*), old, &old);
}

struct Eyes {
    UINT w{}, h{};
    ID3D12Resource* cd[2]{};    // L, R custom depth
    ID3D12Resource* copy[2]{};  // the game's copies (COPY_DEST)
    D3D12_CPU_DESCRIPTOR_HANDLE dsv[2]{};
    D3D12_RECT st[2]{};         // stencil 1 rects (eye pixels)
};

// "cvar" (a process of its own, no D3D): "Hide in VR" writes a console variable that UE's rule guards: a Set below the
// priority the value was last set with is ignored. The object has UE's layout (GetFlags in slot 3, flags at 0x18).
struct FakeCVar {
    virtual ~FakeCVar() {}
    virtual const wchar_t* GetHelp() const { return L""; }
    virtual void SetHelp(const wchar_t*) {}
    virtual uint32_t GetFlags() const { return flags; }
    void* help[2]{};
    uint32_t flags{};
    int32_t value{1};
    int sets{};

    void Set(const wchar_t* text, uint32_t set_by = 0x08000000) {
        ++sets;
        if ((set_by & 0xff000000) >= (flags & 0xff000000)) {
            value = std::stoi(text);
            flags = (flags & 0x00ffffff) | (set_by & 0xff000000);
        }
    }
    int32_t GetInt() const { return value; }
};

// The same with another GetFlags: its layout is not the known one, so its flags must not be used.
struct FakeCVarOther : FakeCVar {
    uint32_t GetFlags() const override { return flags | (uint32_t)sets; }
};

static int cvar_stage() {
    namespace priority = uevr::cvar_existing_priority;
    const priority::Memory memory{nullptr,
        [](void*, uintptr_t address, void* out, size_t size) {
            SIZE_T copied{};
            return ReadProcessMemory(GetCurrentProcess(), (const void*)address, out, size, &copied) && copied == size;
        },
        [](void*, uintptr_t address, size_t, bool executable) {
            MEMORY_BASIC_INFORMATION r{};
            return VirtualQuery((const void*)address, &r, sizeof(r)) && r.AllocationBase == GetModuleHandleW(nullptr) &&
                (!executable || (r.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)));
        }};
    const auto write = [&](FakeCVar& var, int32_t v) {
        return uevr::hud_cutout_cvar::set(var, v, [&]() -> std::optional<uint32_t> {
            const auto proof = priority::read_flags(memory, (uintptr_t)&var);
            return proof ? std::optional{proof->flags} : std::nullopt;
        });
    };
    int bad = 0;
    const auto expect = [&](const char* what, const FakeCVar& var, int32_t value, uint32_t by, int sets) {
        const auto ok = var.value == value && (var.flags & 0xff000000) == by && var.sets == sets;
        bad += ok ? 0 : 1;
        std::printf("cvar %s: value %d (want %d), priority 0x%08x (want 0x%08x), writes %d (want %d) %s\n", what, var.value, value,
            var.flags & 0xff000000, by, var.sets, sets, ok ? "ok" : "WRONG");
    };

    FakeCVar low{};
    low.flags = 0x01000020;
    write(low, 0);
    expect("set by the game's settings, hide", low, 0, 0x08000000, 1);

    for (const uint32_t held : {0x09000000u, 0x0a000000u, 0x0d000000u}) {
        FakeCVar var{};
        var.flags = held | 0x20;
        var.Set(L"0");
        const auto refused_default = var.value == 1;
        var.Set(L"0", 0x09000000); // the first try at this fix
        const auto refused_console = var.value == 1;
        bad += refused_default && refused_console == (held > 0x09000000u) ? 0 : 1;
        var = FakeCVar{};
        var.flags = held | 0x20;
        std::printf("cvar held at 0x%08x: a write at 0x08 %s, at 0x09 %s\n", held, refused_default ? "refused" : "taken",
            refused_console ? "refused" : "taken");
        write(var, 0);
        expect("  hide", var, 0, held, 2);
        write(var, 1);
        expect("  put back", var, 1, held, 4);
    }

    FakeCVarOther other{};
    other.flags = 0x0a000020;
    const auto r = write(other, 0);
    bad += r.priority == 0 && r.flags == 0 ? 0 : 1;
    expect("flags not readable: no second write", other, 1, 0x0a000000, 1);

    FakeCVar odd{};
    odd.flags = 0x7f000020;
    write(odd, 0);
    expect("a priority no engine has: no second write", odd, 1, 0x7f000000, 1);

    std::printf("%s\n", bad == 0 ? "REPRO PASS" : "REPRO FAIL");
    return bad == 0 ? 0 : 1;
}

// "plane" (a process of its own, no D3D): the UI quad on the screen plane. A model of the Mopic XR runtime in double
// precision - the two eyes behind a screen at `z0`, the views it answers, where and how large it draws a quad - against what
// place_quad makes of those views.
namespace plane {
struct Rig {
    const char* name;
    double w, h, d;  // the screen and the eyes' distance from it (m)
};
constexpr Rig RIGS[]{{"15.6 inch 16:9", 0.34422, 0.1932, 0.42991}, {"32 inch 16:9", 0.7084, 0.3985, 0.70}, {"16:10", 0.3446, 0.2154, 0.50}};
constexpr double MARGIN = 0.04, UI_PX = 3840.0;

struct Viewer {
    double x{}, y{};  // beside and above the middle (m)
    double rho{0.35}, ipd{0.063};
};

struct Scene {
    pe::Eye eyes[2]{};     // as the app gets them, in the head's space
    double at[2][2]{};     // the eyes' x, y there
    double tan[2][4]{};    // left, right, up, down
    double fit{};          // the runtime's factor for a quad's size
    double z0{};
};

Scene make(const Rig& r, const Viewer& v, double z0, bool scaled_margin = false) {
    const double half = std::tan(30.0 * 3.14159265358979323846 / 180.0);
    const double s = half / (r.w / 2 / r.d), a = s * z0 / r.d, sep = v.rho / s;
    Scene out{};
    out.fit = half / (0.5 * r.w / r.h);
    out.z0 = z0;

    for (int e = 0; e < 2; ++e) {
        const double x = a * sep * (v.x + (e == 0 ? -0.5 : 0.5) * v.ipd), y = a * sep * v.y;
        double t[4]{(-r.w * a / 2 - x) / z0, (r.w * a / 2 - x) / z0, (r.h * a / 2 - y) / z0, (-r.h * a / 2 - y) / z0};
        const double mx = MARGIN / 2 * (t[1] - t[0]), my = MARGIN / 2 * (t[2] - t[3]);

        if (scaled_margin) {  // Mopic XR up to 0.1.7: each side's tangent
            for (auto& i : t) { i *= 1.0 + MARGIN; }
        } else {
            t[0] -= mx; t[1] += mx; t[2] += my; t[3] -= my;
        }

        out.at[e][0] = x;
        out.at[e][1] = y;
        out.eyes[e].pose.p[0] = (float)x;
        out.eyes[e].pose.p[1] = (float)y;

        for (int i = 0; i < 4; ++i) {
            out.eyes[e].fov[i] = (float)std::atan(t[i]);
            out.tan[e][i] = t[i];
        }
    }

    return out;
}

// a rotation and a move applied to a pose
pe::Pose moved(const pe::Pose& by, const pe::Pose& p) {
    const auto &a = by.q, &b = p.q;
    pe::Pose o{};
    o.q[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    o.q[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    o.q[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    o.q[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
    const auto &v = p.p;
    const float t[3]{2 * (a[1] * v[2] - a[2] * v[1]), 2 * (a[2] * v[0] - a[0] * v[2]), 2 * (a[0] * v[1] - a[1] * v[0])};
    o.p[0] = by.p[0] + v[0] + a[3] * t[0] + a[1] * t[2] - a[2] * t[1];
    o.p[1] = by.p[1] + v[1] + a[3] * t[1] + a[2] * t[0] - a[0] * t[2];
    o.p[2] = by.p[2] + v[2] + a[3] * t[2] + a[0] * t[1] - a[1] * t[0];
    return o;
}

pe::Pose inverse(const pe::Pose& p) {
    pe::Pose r{{-p.q[0], -p.q[1], -p.q[2], p.q[3]}, {}};
    const pe::Pose back = moved(r, {{0, 0, 0, 1}, {-p.p[0], -p.p[1], -p.p[2]}});
    std::copy(back.p, back.p + 3, r.p);
    return r;
}

// The largest distance (UI pixels, 3840 wide) between where the runtime draws a point of the HUD in an eye's image and
// where `map` says it is. `follows`: the runtime moves the quad to its screen plane (auto-convergence on).
double off(const Scene& s, const pe::Quad& quad, const pe::Pose& head, const float map[8], bool follows) {
    const auto v = quad.view_space ? quad.pose : moved(inverse(head), quad.pose);
    const double f = follows ? s.z0 / -(double)v.p[2] : 1.0;
    const double q[3]{v.p[0] * f, v.p[1] * f, -v.p[2] * f}, w = quad.size[0] * f * s.fit, h = quad.size[1] * f * s.fit;
    double worst = 0.0;

    for (int e = 0; e < 2; ++e) {
        const auto& t = s.tan[e];
        const auto* m = map + (e == 0 ? 4 : 0);
        const auto image_x = [&](double u) { return ((q[0] + (u - 0.5) * w - s.at[e][0]) / q[2] - t[0]) / (t[1] - t[0]); };
        const auto image_y = [&](double d) { return (t[2] - (q[1] + (0.5 - d) * h - s.at[e][1]) / q[2]) / (t[2] - t[3]); };

        for (double c = 0.0; c <= 1.0; c += 0.125) {
            const double dx = (m[0] + m[1] * c - image_x(c)) / (image_x(1) - image_x(0)) * UI_PX;
            const double dy = (m[2] + m[3] * c - image_y(c)) / (image_y(1) - image_y(0)) * UI_PX * h / w;
            worst = std::max(worst, std::hypot(dx, dy));
        }
    }

    return worst;
}

struct Placed {
    pe::Quad quad{};
    pe::Quad own[2]{};  // the quads that go out when each eye gets one
    float distance{};
    float map[8]{};
    bool moved{}, mapped{}, exact{};
};

pe::Eye in_room(const pe::Pose& head, pe::Eye eye) {
    eye.pose = moved(head, eye.pose);
    return eye;
}

Placed place(const Scene& s, pe::Quad quad, const pe::Pose& head, float last = 0.0f, bool exact = false, float share = 1.0f) {
    const pe::Eye eyes[2]{in_room(head, s.eyes[0]), in_room(head, s.eyes[1])};
    Placed out{quad};
    out.distance = pe::plane_distance(eyes, last);
    out.exact = exact;
    out.moved = pe::to_plane(out.quad, head, eyes, out.distance, share, out.exact);
    out.mapped = pe::map_quad(out.quad, head, eyes, out.map);

    for (int e = 0; e < 2; ++e) {
        out.own[e] = out.quad;

        if (share != 1.0f) {
            pe::to_plane_for_eye(out.own[e], head, eyes, e, out.distance);
        }
    }

    return out;
}

// What the runtime does with a quad's depth: draws it where it is put, brings it to its screen (auto-convergence on), or is
// on the way between the two (the switch just turned).
enum class Runtime { stays, screen, halfway };

struct Seen { double x{}, y{}, w{}, h{}; };  // a quad's picture on the screen, as shares of the screen's width

Seen seen(const Scene& s, int e, const pe::Quad& quad, const pe::Pose& head, Runtime runtime, double width) {
    const auto v = quad.view_space ? quad.pose : moved(inverse(head), quad.pose);
    const double z = -(double)v.p[2], f = runtime == Runtime::stays ? 1.0 : runtime == Runtime::screen ? s.z0 / z : std::sqrt(s.z0 / z);
    const double on = s.z0 / (z * f);  // along this eye's line to the screen
    return {(s.at[e][0] + (v.p[0] * f - s.at[e][0]) * on) / width, (s.at[e][1] + (v.p[1] * f - s.at[e][1]) * on) / width,
        quad.size[0] * f * s.fit * on / width, quad.size[1] * f * s.fit * on / width};
}

// The largest distance (px, the screen 3840 wide) between a point of the HUD as an eye sees it on the screen and where it
// belongs: at the screen's distance x `share`, drawn where it is put. `own`: each eye's quad.
double misplaced(const Rig& r, const Scene& s, const pe::Quad (&own)[2], const pe::Quad& wanted, const pe::Pose& head, Runtime runtime) {
    const double width = 2.0 * std::tan(30.0 * 3.14159265358979323846 / 180.0) * s.z0;
    double worst = 0.0;

    for (int e = 0; e < 2; ++e) {
        const auto a = seen(s, e, own[e], head, runtime, width), b = seen(s, e, wanted, head, Runtime::stays, width);

        for (const double u : {-0.5, 0.0, 0.5}) for (const double d : {-0.5, 0.0, 0.5}) {
            worst = std::max(worst, std::hypot(a.x - b.x + u * (a.w - b.w), a.y - b.y + d * (a.h - b.h)) * UI_PX);
        }
    }

    return worst;
}

// how far apart the two eyes see the HUD's middle on the screen, mm (more: further behind it)
double apart(const Rig& r, const Scene& s, const pe::Quad (&own)[2], const pe::Pose& head, Runtime runtime) {
    const double width = 2.0 * std::tan(30.0 * 3.14159265358979323846 / 180.0) * s.z0;
    return (seen(s, 1, own[1], head, runtime, width).x - seen(s, 0, own[0], head, runtime, width).x) * r.w * 1000.0;
}

// the quad stays where it is, and is cut for there
Placed left_there(const Scene& s, const pe::Quad& quad, const pe::Pose& head) {
    Placed out{quad};
    const pe::Eye eyes[2]{in_room(head, s.eyes[0]), in_room(head, s.eyes[1])};
    out.mapped = pe::map_quad(quad, head, eyes, out.map);
    return out;
}

// the UI quad UEVR makes: `size` high, `distance` ahead of the head, `aside` and `up` from there
pe::Quad ui(const Rig& r, const pe::Pose& head, float distance, float size, bool view_space, float aside = 0.0f, float up = 0.0f) {
    const pe::Pose ahead{{0, 0, 0, 1}, {aside, up, -distance}};
    return {view_space ? ahead : moved(head, ahead), {(float)(size * r.w / r.h), size}, view_space};
}

int stage() {
    int bad = 0;
    const auto check = [&](bool ok, const char* what, double value, double limit) {
        bad += ok ? 0 : 1;
        std::printf("plane %-100s %8.3f (limit %g) %s\n", what, value, limit, ok ? "ok" : "WRONG");
    };
    const auto same = [](const pe::Quad& a, const pe::Quad& b) { return std::memcmp(&a.pose, &b.pose, sizeof(a.pose)) == 0 && std::memcmp(a.size, b.size, sizeof(a.size)) == 0; };
    // the head at the origin, and somewhere in the room looking down to the left
    const pe::Pose left{{0, std::sin(0.4f), 0, std::cos(0.4f)}, {0.4f, 1.6f, -0.7f}}, down{{std::sin(-0.2f), 0, 0, std::cos(-0.2f)}, {}};
    const pe::Pose heads[]{{}, moved(left, down)};
    std::vector<Viewer> viewers{};

    for (const double x : {0.0, 0.05, -0.15}) for (const double y : {0.0, 0.05}) for (const double rho : {0.02, 0.1, 0.25, 0.35, 0.5}) {
        viewers.push_back({x, y, rho});
    }

    for (const auto& r : RIGS) {
        std::printf("%s\n", r.name);
        double rest = 0, rest_moved = 0, pulled = 0, depth = 0, late_map = 0, set = 0, set_map = 0, one_on = 0, one_off = 0, one_map = 0, on_plane = 0, old_map = 0, old_moved = 0, old_set = 0, passing = 0, told = 0;
        double unmoved = 0, told_own = 0;

        for (const auto& v : viewers) for (const auto& head : heads) for (const bool view_space : {false, true}) {
            const auto quad = ui(r, head, 2.0f, 2.0f, view_space);
            // auto-convergence off, or on and at rest: the screen plane is where the UI is
            const auto still = make(r, v, 2.0);
            const auto a = place(still, quad, head);
            rest_moved += !same(a.quad, quad);
            told += !a.exact;
            rest = std::max({rest, off(still, a.quad, head, a.map, false), off(still, a.quad, head, a.map, true)});

            // pulled: the same place whether the runtime moves the quad or not
            for (const double z0 : {1.5, 1.0, 0.61}) {
                const auto near_ = make(r, v, z0);
                const auto b = place(near_, quad, head);
                pulled = std::max({pulled, off(near_, b.quad, head, b.map, false), off(near_, b.quad, head, b.map, true)});
                depth = std::max(depth, std::abs(b.distance / z0 - 1.0));
                late_map = std::max(late_map, off(near_, b.quad, head, a.map, true));  // cut with the map of the frame before
                // the UI left at 2 m and cut for there, as before
                unmoved = std::max(unmoved, off(near_, quad, head, left_there(near_, quad, head).map, true));
                told_own += !same(b.own[0], b.quad) || !same(b.own[1], b.quad);
            }

            // other UI distances in UEVR's settings, with a size and an offset: as far from the screen as at rest, whatever
            // the runtime does with a quad's depth
            for (const float distance : {0.5f, 1.0f, 1.5f, 3.0f, 5.0f, 10.0f}) for (const double z0 : {2.0, 1.5, 1.0, 0.61}) {
                const auto scene = make(r, v, z0);
                const float share = distance / 2.0f, by = (float)(z0 / 2.0);
                const auto c = place(scene, ui(r, head, distance, 2.4f, view_space, 0.3f, -0.2f), head, 0.0f, false, share);
                const auto wanted = ui(r, head, distance * by, 2.4f * by, view_space, 0.3f * by, -0.2f * by);
                const pe::Quad one[2]{c.quad, c.quad};

                for (const auto runtime : {Runtime::stays, Runtime::screen, Runtime::halfway}) {
                    set = std::max(set, misplaced(r, scene, c.own, wanted, head, runtime));
                }

                set_map = std::max(set_map, off(scene, wanted, head, c.map, false));
                one_off = std::max(one_off, misplaced(r, scene, one, wanted, head, Runtime::stays));
                one_map = std::max(one_map, off(scene, c.quad, head, c.map, true));
                one_on = std::max(one_on, std::abs(apart(r, scene, one, head, Runtime::screen)));

                for (const auto& q : c.own) {
                    const auto in_view = q.view_space ? q.pose : moved(inverse(head), q.pose);
                    on_plane = std::max(on_plane, std::abs(-(double)in_view.p[2] / z0 - 1.0));
                }
            }

            // Mopic XR up to 0.1.7: it draws the UI where it is put, and its screen stays at 2 m
            const auto old = make(r, v, 2.0, true);
            const auto e = place(old, quad, head);
            old_map = std::max(old_map, off(old, e.quad, head, e.map, false));
            old_moved += !same(e.quad, quad) || e.exact;

            for (const float distance : {1.0f, 3.0f, 5.0f}) {
                const auto set_at = ui(r, head, distance, 2.4f, view_space);
                const auto g = place(old, set_at, head, 0.0f, false, distance / 2.0f);
                old_moved += !same(g.quad, set_at) || g.exact;
                old_map = std::max(old_map, off(old, g.quad, head, g.map, false));
                old_set = std::max(old_set, misplaced(r, old, g.own, set_at, head, Runtime::stays));
            }

            // a pull that passes the distance Mopic XR 0.1.7 answers at rest
            const auto by = make(r, v, 2.0 / (1.0 + MARGIN));
            const auto h = place(by, quad, head, 0.0f, a.exact);
            passing = std::max({passing, off(by, h.quad, head, h.map, false), off(by, h.quad, head, h.map, true)});
        }

        check(rest_moved == 0, "at rest: quads that are not bit for bit what they were", rest_moved, 0);
        check(rest < 0.1, "at rest: the cut beside the fighter, UI px", rest, 0.1);
        check(depth < 5e-4, "pulled to 1.5, 1.0, 0.61 m: the plane's distance off by, share", depth, 5e-4);
        check(pulled < 0.1, "pulled: the cut beside the fighter, UI px", pulled, 0.1);
        check(unmoved > 20.0, "pulled, the UI and its cut left at 2 m (before; more than the limit): UI px", unmoved, 20.0);
        check(late_map < 0.1, "pulled at once, cut with the frame before's map, UI px", late_map, 0.1);
        check(told_own == 0, "the default UI distance: an eye's own quad that is not bit for bit the one for both", told_own, 0);
        check(set < 0.1, "UI distance 0.5 to 10 m, at rest and pulled, any runtime: each eye's HUD beside its place, px", set, 0.1);
        check(set_map < 0.1, "UI distance 0.5 to 10 m: the cut beside the fighter, UI px", set_map, 0.1);
        check(on_plane < 5e-4, "UI distance 0.5 to 10 m: an eye's own quad off the screen by, share", on_plane, 5e-4);
        check(one_off < 0.1, "one quad for both eyes, the runtime leaves it: the HUD beside its place, px", one_off, 0.1);
        check(one_on < 0.05 && one_map > 20.0, "one quad for both eyes, the runtime brings it to the screen (why there are two): the cut off by, more than", one_map, 20.0);
        check(old_map < 0.1, "Mopic XR 0.1.7: the cut beside the fighter, UI px", old_map, 0.1);
        check(told == 0, "at rest: the views not known as the screen's own", told, 0);
        check(old_moved == 0, "Mopic XR 0.1.7: quads that are not bit for bit what they were", old_moved, 0);
        check(old_set < 0.1, "Mopic XR 0.1.7, UI distance 1, 3, 5 m: each eye's HUD beside its place, px", old_set, 0.1);
        check(passing < 0.1, "pulled to 1.923 m, where Mopic XR 0.1.7's screen looks to be: UI px", passing, 0.1);

        // the views of the frame before or after, while the plane moves by 1, 5 and 10 %
        for (const double step : {0.01, 0.05, 0.10}) {
            const Viewer v{};
            const auto now = make(r, v, 1.4), other = make(r, v, 1.4 * std::exp(-step));
            const auto quad = ui(r, {}, 2.0f, 2.0f, false);
            const auto a = place(other, quad, {});
            const double parallax = 0.5 * v.rho * v.ipd / r.w * UI_PX;  // one eye, something far away
            const double follows = off(now, a.quad, {}, a.map, true), stays = off(now, a.quad, {}, a.map, false);
            char what[128];
            std::snprintf(what, sizeof(what), "views a frame off, the plane %.0f %% further: UI px (cut only / UI and cut %.1f)", step * 100, stays);
            check(follows < parallax * step * 1.2 && stays < parallax * step * 1.2, what, follows, parallax * step * 1.2);
        }

        // no 3D: both eyes at one point; the plane stays the last one, and nothing is off whatever it is
        for (const float last : {0.0f, 1.2f}) {
            const Viewer v{0.05, 0.0, 0.0};
            const auto flat = make(r, v, 1.0);
            const auto a = place(flat, ui(r, {}, 2.0f, 2.0f, false), {}, last);
            check(a.distance == last && a.moved == (last != 0.0f), last == 0.0f ? "no 3D, no plane yet: the UI stays" : "no 3D: the last plane", a.distance, last);
            check(off(flat, a.quad, {}, a.map, true) < 0.1, "no 3D: the cut beside the fighter, UI px", off(flat, a.quad, {}, a.map, true), 0.1);
        }
    }

    // views that are not of one screen: nothing is made up
    pe::Eye eyes[2]{{{}, {-0.9f, 0.8f, 0.8f, -0.9f}}, {{}, {-0.8f, 0.9f, 0.8f, -0.9f}}};
    eyes[1].pose.p[0] = 0.063f;
    check(pe::plane_distance(eyes, 0.0f) == 0.0f, "eyes that diverge: no plane", pe::plane_distance(eyes, 0.0f), 0);
    // the mode is off (any other game or runtime, or another choice in the menu): the quad stays as it is
    const auto s = make(RIGS[0], {}, 1.0);
    const auto quad = ui(RIGS[0], {}, 2.0f, 2.0f, false);
    auto other = quad;
    pe::place_quad(other, {}, s.eyes, -1, 1.0f);
    check(!pe::mode_on() && same(other, quad), "the mode off: the quad is bit for bit what it was", 0, 0);

    // the same with another UI distance ("Hide"): the left eye's quad, then the right eye's
    const auto far_ = ui(RIGS[0], {}, 3.0f, 2.0f, false);
    const auto both = place(s, far_, {}, 0.0f, false, 1.5f);
    pe::Quad own[2]{far_, far_};
    pe::place_quad(own[0], {}, s.eyes, 0, 1.5f);
    pe::place_quad(own[1], {}, s.eyes, 1, 1.5f);
    check(same(own[0], both.own[0]) && same(own[1], both.own[1]) && !same(own[0], own[1]), "the mode off, UI distance 3 m: a quad for each eye", 0, 0);
    auto single = far_;
    pe::place_quad(single, {}, s.eyes, -1, 1.5f);
    check(same(single, both.quad), "the mode off, UI distance 3 m, one quad for both eyes", 0, 0);
    const double mm = apart(RIGS[0], make(RIGS[0], {}, 1.0), both.own, {}, Runtime::screen), far_mm = 0.35 * 63.0 / (std::tan(30.0 * 3.14159265358979323846 / 180.0) / (RIGS[0].w / 2 / RIGS[0].d));
    check(std::abs(mm - far_mm / 3.0) < 0.01, "UI distance 3 m, pulled to 1 m: a third as far behind the screen as something far away, mm", mm, far_mm / 3.0);

    // the exchange in the frame's layers: the scene, the UI for both eyes, UEVR's own menu
    ui_quad_per_eye::Exchange ex{};
    XrCompositionLayerProjection scene{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerQuad shared{XR_TYPE_COMPOSITION_LAYER_QUAD}, menu{XR_TYPE_COMPOSITION_LAYER_QUAD};
    shared.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    shared.subImage.imageRect.extent = {3840, 2160};
    const auto layer = [](const auto& l) { return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&l); };
    const XrCompositionLayerBaseHeader* const all[]{layer(scene), layer(shared), layer(menu)};
    const XrCompositionLayerBaseHeader* const no_ui[]{layer(scene), layer(menu)};
    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    info.displayTime = 7;
    info.layerCount = 3;
    info.layers = all;
    check(ex.apply(&info) == &info, "the layers, the default UI distance: the frame itself", 0, 0);

    ex.shared = &shared;
    for (int i = 0; i < 2; ++i) {
        ex.pose[i] = {{0, 0, 0, 1}, {(float)i, 0, -1}};
        ex.size[i] = {1.0f + i, 1.0f};
    }

    for (int again = 0; again < 2; ++again) {  // the frame is submitted once more when the runtime refuses its scene
        const auto* out = ex.apply(&info);
        bool ok = out != &info && out->displayTime == 7 && out->layerCount == 4 && out->layers[0] == all[0] && out->layers[3] == all[2];

        for (int i = 0; ok && i < 2; ++i) {
            auto want = shared;
            want.eyeVisibility = i == 0 ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT;
            want.pose = ex.pose[i];
            want.size = ex.size[i];
            ok = std::memcmp(out->layers[1 + i], &want, sizeof(want)) == 0;
        }

        check(ok && info.layerCount == 3 && info.layers == all, "the layers, another UI distance: a quad for each eye in the place of the one", again, 0);
    }

    {  // a frame cut for each eye: the right eye's quad has its own image, also where both quads stand at one place
        ex.right_image = reinterpret_cast<XrSwapchain>(uintptr_t{2});
        shared.subImage.swapchain = reinterpret_cast<XrSwapchain>(uintptr_t{1});
        const auto* out = ex.apply(&info);
        const auto quad = [&](int i) { return *reinterpret_cast<const XrCompositionLayerQuad*>(out->layers[1 + i]); };
        const bool ok = out->layerCount == 4 && quad(0).subImage.swapchain == shared.subImage.swapchain && quad(1).subImage.swapchain == ex.right_image &&
                        quad(0).eyeVisibility == XR_EYE_VISIBILITY_LEFT && quad(1).eyeVisibility == XR_EYE_VISIBILITY_RIGHT &&
                        quad(1).subImage.imageRect.extent.width == 3840;
        check(ok, "the layers of a cut frame: each eye's quad with its own image", 0, 0);
        ex.right_image = XR_NULL_HANDLE;
        out = ex.apply(&info);
        check(quad(1).subImage.swapchain == shared.subImage.swapchain, "the next frame, not cut: both quads with the one image", 0, 0);
    }

    info.layerCount = 2;
    info.layers = no_ui;
    check(ex.apply(&info) == &info, "the layers without the UI quad (a cylinder, the UI off): the frame itself", 0, 0);
    info.layerCount = 0;
    info.layers = nullptr;
    check(ex.apply(&info) == &info, "no layers: the frame itself", 0, 0);

    std::printf("%s\n", bad == 0 ? "REPRO PASS" : "REPRO FAIL");
    return bad == 0 ? 0 : 1;
}
}  // namespace plane

int main(int argc, char** argv) {
    if (argc > 1 && std::string{argv[1]} == "cvar") {
        return cvar_stage();
    }

    if (argc > 1 && std::string{argv[1]} == "plane") {
        return plane::stage();
    }

    const bool menu = argc > 1 && std::string{argv[1]} == "menu";
    const bool gbv = !(argc > 1 && std::string{argv[1]} == "nogbv") && !menu;
    // stage 12's child sessions: "nogbv latch <profile dir> <frames> <exit|kill|menu-kill>"; exit code =
    // frames cut
    const bool other_game = argc > 1 && std::string{argv[1]} == "other-game";
    const bool pre_hook = argc > 1 && std::string{argv[1]} == "pre-hook";
    const bool latch_child = argc >= 6 && !gbv && std::string{argv[2]} == "latch";
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::set_terminate([] {
        try {
            if (auto e = std::current_exception()) { std::rethrow_exception(e); }
            std::printf("terminate without an exception\n");
        } catch (const std::exception& e) {
            std::printf("terminate: %s\n", e.what());
        } catch (...) {
            std::printf("terminate: unknown exception\n");
        }
        std::_Exit(3);
    });
    _set_invalid_parameter_handler([](const wchar_t* expr, const wchar_t* fn, const wchar_t* file, unsigned line, uintptr_t) {
        std::printf("invalid parameter %ls %ls %ls:%u\n", expr ? expr : L"", fn ? fn : L"", file ? file : L"", line);
        std::_Exit(4);
    });

    if (gbv) {
        ID3D12Debug* dbg{};
        ID3D12Debug1* dbg1{};
        if (FAILED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) { std::printf("no debug layer\n"); return 2; }
        dbg->EnableDebugLayer();
        if (FAILED(dbg->QueryInterface(IID_PPV_ARGS(&dbg1)))) { std::printf("no GBV\n"); return 2; }
        dbg1->SetEnableGPUBasedValidation(TRUE);
        dbg1->SetEnableSynchronizedCommandQueueValidation(TRUE);
    }

    // a fresh profile folder per run (the latch file lives there)
    g_profile = latch_child ? std::filesystem::path{argv[3]}
                            : std::filesystem::path{argv[0]}.parent_path() / ("profile-" + std::to_string(GetTickCount64()));
    std::filesystem::create_directories(g_profile);

    IDXGIFactory4* factory{};
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    IDXGIAdapter1* adapter{};
    factory->EnumAdapters1(0, &adapter);
    DXGI_ADAPTER_DESC1 ad{};
    adapter->GetDesc1(&ad);
    std::printf("adapter: %ls, %s\n", ad.Description, gbv ? "debug layer + GBV" : "no debug layer (timing only)");

    if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g_dev)))) { std::printf("no device\n"); return 2; }

    if (gbv) { g_dev->QueryInterface(IID_PPV_ARGS(&g_iq)); }
    g_framework->m_d3d12_hook->m_device = g_dev;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue));
    g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence));

    // ---- the game's pipelines ----
    auto* cd_vs = compile(GAME_HLSL, "cd_vs", "vs_5_0");
    auto* slate_vs = compile(GAME_HLSL, "slate_vs", "vs_5_0");
    auto* slate_ps = compile(GAME_HLSL, "slate_ps", "ps_5_0");

    auto make_rs = [](const D3D12_ROOT_SIGNATURE_DESC& d) {
        ID3DBlob* b{};
        ID3DBlob* e{};
        D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &b, &e);
        ID3D12RootSignature* rs{};
        g_dev->CreateRootSignature(0, b->GetBufferPointer(), b->GetBufferSize(), IID_PPV_ARGS(&rs));
        return rs;
    };

    D3D12_ROOT_SIGNATURE_DESC cd_rsd{};
    auto* cd_rs = make_rs(cd_rsd);
    D3D12_ROOT_PARAMETER sp[3]{};
    for (UINT i = 0; i < 3; ++i) {
        sp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        sp[i].Descriptor.ShaderRegister = (i + 1) % 3;
        sp[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    D3D12_ROOT_SIGNATURE_DESC slate_rsd{3, sp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    auto* slate_rs = make_rs(slate_rsd);
    // another root signature (an identical blob would give back the same object): binding it invalidates the root arguments
    D3D12_ROOT_SIGNATURE_DESC slate_rsd2 = slate_rsd;
    slate_rsd2.Flags |= D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS;
    auto* slate_rs2 = make_rs(slate_rsd2);
    CHECK(slate_rs2 != slate_rs, "second root signature is a separate object");
    // stage 17: a scene root signature with 20 root constants (more than the old replay kept)
    D3D12_ROOT_PARAMETER scp{};
    scp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    scp.Constants.Num32BitValues = 20;
    scp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    auto* scene_rs = make_rs({1, &scp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});

    D3D12_GRAPHICS_PIPELINE_STATE_DESC cdd{};
    cdd.pRootSignature = cd_rs;
    cdd.VS = {cd_vs->GetBufferPointer(), cd_vs->GetBufferSize()};
    cdd.SampleMask = UINT_MAX;
    cdd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    cdd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    cdd.RasterizerState.DepthClipEnable = TRUE;
    cdd.DepthStencilState.DepthEnable = TRUE;
    cdd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    cdd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    cdd.DepthStencilState.StencilEnable = TRUE;
    cdd.DepthStencilState.StencilReadMask = 0xFF;
    cdd.DepthStencilState.StencilWriteMask = 0xFF;
    cdd.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS};
    cdd.DepthStencilState.BackFace = cdd.DepthStencilState.FrontFace;
    cdd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    cdd.NumRenderTargets = 0;
    cdd.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    cdd.SampleDesc.Count = 1;
    ID3D12PipelineState* cd_pso{};
    CHECK(SUCCEEDED(g_dev->CreateGraphicsPipelineState(&cdd, IID_PPV_ARGS(&cd_pso))), "custom depth pipeline");
    pe::on_graphics_pso_created(cd_pso, &cdd);  // D3D12Hook::create_graphics_pipeline_state's feed

    const D3D12_INPUT_ELEMENT_DESC il[]{{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC sd{};
    sd.pRootSignature = slate_rs;
    sd.VS = {slate_vs->GetBufferPointer(), slate_vs->GetBufferSize()};
    sd.PS = {slate_ps->GetBufferPointer(), slate_ps->GetBufferSize()};
    sd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    sd.SampleMask = UINT_MAX;
    sd.RasterizerState = cdd.RasterizerState;
    sd.InputLayout = {il, 1};
    sd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    sd.NumRenderTargets = 1;
    sd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    CHECK(SUCCEEDED(g_dev->CreateGraphicsPipelineState(&sd, IID_PPV_ARGS(&g_slate_pso))), "Slate pipeline");
    pe::on_graphics_pso_created(g_slate_pso, &sd);
    {
        // one of TEKKEN's flag pixel shaders (recognised from its DXIL reflection in the DLL; this pipeline's shaders are
        // fxc bytecode, so it is registered directly here)
        std::unique_lock _{ss::g_pso_mutex};
        CHECK(!ss::g_psos.contains(g_slate_pso), "fxc Slate pixel shader not taken as a flag shader");
        ss::g_psos[g_slate_pso] = ss::PsoInfo{116, 24};
    }
    // stage 28: the same pipeline without the creation feed: the hooks never saw it made
    ID3D12PipelineState* pre_hook_pso{};
    CHECK(SUCCEEDED(g_dev->CreateGraphicsPipelineState(&sd, IID_PPV_ARGS(&pre_hook_pso))), "stage 28 pipeline");

    // stage 19: the Slate pipeline with a depth-stencil format (D24S8), testing neither depth nor stencil / testing stencil
    // (always passing: the game's picture is the normal one)
    for (int i = 0; i < 2; ++i) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC dd = sd;
        dd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dd.DepthStencilState.DepthEnable = FALSE;
        dd.DepthStencilState.StencilEnable = i == 1;
        dd.DepthStencilState.StencilReadMask = dd.DepthStencilState.StencilWriteMask = 0xFF;
        dd.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
        dd.DepthStencilState.BackFace = dd.DepthStencilState.FrontFace;
        CHECK(SUCCEEDED(g_dev->CreateGraphicsPipelineState(&dd, IID_PPV_ARGS(&g_slate_ds_pso[i]))), "stage 19 pipeline %d", i);
        pe::on_graphics_pso_created(g_slate_ds_pso[i], &dd);
        std::unique_lock _{ss::g_pso_mutex};
        ss::g_psos[g_slate_ds_pso[i]] = ss::PsoInfo{116, 24};
    }

    // stage 21: Slate's stencil clipping: a mask pipeline (no colour, stencil := ref) and the flag pipeline drawing only
    // where the stencil equals the ref
    ID3D12PipelineState* clip_mask_pso{};
    for (int i = 0; i < 2; ++i) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC dd = sd;
        dd.DSVFormat = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dd.DepthStencilState.DepthEnable = FALSE;
        dd.DepthStencilState.StencilEnable = TRUE;
        dd.DepthStencilState.StencilReadMask = dd.DepthStencilState.StencilWriteMask = 0xFF;
        dd.DepthStencilState.FrontFace = i == 0
            ? D3D12_DEPTH_STENCILOP_DESC{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS}
            : D3D12_DEPTH_STENCILOP_DESC{D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_EQUAL};
        dd.DepthStencilState.BackFace = dd.DepthStencilState.FrontFace;
        dd.BlendState.RenderTarget[0].RenderTargetWriteMask = i == 0 ? 0 : D3D12_COLOR_WRITE_ENABLE_ALL;
        auto*& pso = i == 0 ? clip_mask_pso : g_clip_pso;
        CHECK(SUCCEEDED(g_dev->CreateGraphicsPipelineState(&dd, IID_PPV_ARGS(&pso))), "stage 21 pipeline %d", i);
        pe::on_graphics_pso_created(pso, &dd);
    }
    {
        std::unique_lock _{ss::g_pso_mutex};
        ss::g_psos[g_clip_pso] = ss::PsoInfo{116, 24};
    }

    // stage 14's pipelines: root CBVs 0, 1, $Globals at 2, 4 root constants (b3), a table of one SRV (t0); premultiplied
    // blending. The flag one is registered as a flag pipeline, the plain one (same description) is not.
    auto* ext_ps = compile(GAME_HLSL, "ext_ps", "ps_5_0");
    D3D12_DESCRIPTOR_RANGE ext_range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER ep[5]{};
    for (UINT i = 0; i < 3; ++i) {
        ep[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        ep[i].Descriptor.ShaderRegister = (i + 1) % 3;
        ep[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    ep[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    ep[3].Constants = {3, 0, 4};
    ep[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    ep[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    ep[4].DescriptorTable = {1, &ext_range};
    ep[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC ext_rsd{5, ep, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    auto* ext_rs = make_rs(ext_rsd);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC ed = sd;
    ed.pRootSignature = ext_rs;
    ed.PS = {ext_ps->GetBufferPointer(), ext_ps->GetBufferSize()};
    auto& bt = ed.BlendState.RenderTarget[0];
    bt.BlendEnable = TRUE;
    bt.SrcBlend = D3D12_BLEND_ONE;
    bt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    bt.BlendOp = D3D12_BLEND_OP_ADD;
    bt.SrcBlendAlpha = D3D12_BLEND_ONE;
    bt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    bt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    ID3D12PipelineState* plain_ext_pso{};
    CHECK(SUCCEEDED(g_dev->CreateGraphicsPipelineState(&ed, IID_PPV_ARGS(&g_flag_ext_pso))), "stage 14 flag pipeline");
    CHECK(SUCCEEDED(g_dev->CreateGraphicsPipelineState(&ed, IID_PPV_ARGS(&plain_ext_pso))), "stage 14 plain pipeline");
    pe::on_graphics_pso_created(g_flag_ext_pso, &ed);
    pe::on_graphics_pso_created(plain_ext_pso, &ed);
    {
        std::unique_lock _{ss::g_pso_mutex};
        ss::g_psos[g_flag_ext_pso] = ss::PsoInfo{116, 24};
    }

    auto* cut_ps = compile(GAME_HLSL, "cut_ps", "ps_5_0");
    ed.PS = {cut_ps->GetBufferPointer(), cut_ps->GetBufferSize()};
    CHECK(SUCCEEDED(g_dev->CreateGraphicsPipelineState(&ed, IID_PPV_ARGS(&g_cut_pso))), "stage 23 pipeline");
    pe::on_graphics_pso_created(g_cut_pso, &ed);
    {
        std::unique_lock _{ss::g_pso_mutex};
        ss::g_psos[g_cut_pso] = ss::PsoInfo{116, 24};
    }

    // ---- the game's resources ----
    D3D12_DESCRIPTOR_HEAP_DESC dh{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 7, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    ID3D12DescriptorHeap* dsv_heap{};
    g_dev->CreateDescriptorHeap(&dh, IID_PPV_ARGS(&dsv_heap));
    D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    ID3D12DescriptorHeap* rtv_heap{};
    g_dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&rtv_heap));
    const auto dsv_inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    const auto ui_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    D3D12_CLEAR_VALUE ui_clear{DXGI_FORMAT_R8G8B8A8_UNORM};  // (0, 0, 0, 0), as TEKKEN's UI target
    auto* ui1 = texture(UI_W, UI_H, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, ui_state, &ui_clear);
    auto* ui2 = texture(UI_W * 2, UI_H * 2, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, ui_state, &ui_clear);
    auto ui_rtv1 = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    auto ui_rtv2 = ui_rtv1;
    ui_rtv2.ptr += g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    g_dev->CreateRenderTargetView(ui1, nullptr, ui_rtv1);
    g_dev->CreateRenderTargetView(ui2, nullptr, ui_rtv2);
    pe::on_rtv_created(ui1, nullptr, ui_rtv1);  // D3D12Hook::create_render_target_view's feed
    pe::on_rtv_created(ui2, nullptr, ui_rtv2);
    // the UI in use (stage 16 switches to the 2x one) and the flagged quad in its pixels (where cut pixels are counted)
    ID3D12Resource* ui = ui1;
    auto ui_rtv = ui_rtv1;
    UINT cur_w = UI_W, cur_h = UI_H;
    int qx0 = 150, qy0 = 150, qx1 = 350, qy1 = 350;

    // stage 14's textures: an 8x8 alpha checker and a solid one (alpha 1), in a shader-visible heap
    D3D12_DESCRIPTOR_HEAP_DESC sh{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    ID3D12DescriptorHeap* srv_heap{};
    g_dev->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&srv_heap));
    const auto srv_inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    ID3D12Resource* tex8[2]{
        texture(8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST),
        texture(8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST),
    };
    D3D12_GPU_DESCRIPTOR_HANDLE checker_table = srv_heap->GetGPUDescriptorHandleForHeapStart(), solid_table = checker_table;
    solid_table.ptr += srv_inc;
    {
        auto* up = buffer(D3D12_HEAP_TYPE_UPLOAD, 2 * 8 * 256, D3D12_RESOURCE_STATE_GENERIC_READ);
        uint8_t* m{};
        up->Map(0, nullptr, (void**)&m);
        for (int t = 0; t < 2; ++t) for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            uint8_t* q = m + t * 8 * 256 + y * 256 + x * 4;
            q[0] = q[1] = q[2] = 255;
            q[3] = t == 1 || ((x + y) & 1) ? 255 : 0;
        }
        up->Unmap(0, nullptr);
        List lu{};
        lu.make();
        lu.reset();
        for (int t = 0; t < 2; ++t) {
            D3D12_TEXTURE_COPY_LOCATION d{tex8[t], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            D3D12_TEXTURE_COPY_LOCATION src{up, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            src.PlacedFootprint.Offset = UINT64(t) * 8 * 256;
            src.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 8, 8, 1, 256};
            lu.l->CopyTextureRegion(&d, 0, 0, 0, &src, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = tex8[t];
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            lu.l->ResourceBarrier(1, &b);
            auto h = srv_heap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += SIZE_T(t) * srv_inc;
            g_dev->CreateShaderResourceView(tex8[t], nullptr, h);
        }
        lu.l->Close();
        ID3D12CommandList* ls[]{lu.l};
        g_queue->ExecuteCommandLists(1, ls);  // not a Slate list: before the mode is on
        wait_idle();
    }

    auto make_eyes = [&](UINT w, UINT h, UINT dsv_base) {
        Eyes e{};
        e.w = w;
        e.h = h;
        const float s = (float)w / 1024.0f;
        e.st[0] = {(LONG)(100 * s), (LONG)(100 * s), (LONG)(300 * s), (LONG)(400 * s)};
        e.st[1] = {(LONG)(250 * s), (LONG)(100 * s), (LONG)(450 * s), (LONG)(400 * s)};

        for (int i = 0; i < 2; ++i) {
            D3D12_CLEAR_VALUE dc{DXGI_FORMAT_D32_FLOAT_S8X24_UINT};
            dc.DepthStencil = {1.0f, 0};
            e.cd[i] = texture(w, h, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc);
            e.copy[i] = texture(w, h, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_COPY_DEST);
            e.dsv[i] = dsv_heap->GetCPUDescriptorHandleForHeapStart();
            e.dsv[i].ptr += (SIZE_T)(dsv_base + i) * dsv_inc;
            D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
            dv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
            dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            g_dev->CreateDepthStencilView(e.cd[i], &dv, e.dsv[i]);
            pe::on_dsv_created(e.cd[i], e.dsv[i]);  // D3D12Hook::create_depth_stencil_view's feed
        }

        return e;
    };

    Eyes eyes = make_eyes(1024, 576, 0);
    // stage 19: a depth-stencil target of the UI's size (slot 4), bound with the UI by the game's Slate draws
    D3D12_CPU_DESCRIPTOR_HANDLE ui_dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
    ui_dsv.ptr += (SIZE_T)4 * dsv_inc;
    {
        D3D12_CLEAR_VALUE dc{DXGI_FORMAT_D24_UNORM_S8_UINT};
        dc.DepthStencil = {1.0f, 0};
        auto* ui_ds = texture(UI_W, UI_H, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc);
        g_dev->CreateDepthStencilView(ui_ds, nullptr, ui_dsv);
        pe::on_dsv_created(ui_ds, ui_dsv);
    }

    // upload page: $Globals at 0 (byte 116 = 1), at 256 (116 = 0); vertices at 4096 (48-byte vertex, position at 24):
    // quad [150,350) x [150,350); at 4352 [150,350) x [0,576) (taller than half the UI); at 4608 [150,350) x [62,350)
    // (exactly half: 288 of 576); 16-bit indices at 8192
    auto* page = buffer(D3D12_HEAP_TYPE_UPLOAD, 65536, D3D12_RESOURCE_STATE_GENERIC_READ);
    uint8_t* cpu{};
    page->Map(0, nullptr, (void**)&cpu);
    std::memset(cpu, 0, 65536);
    const uint32_t one = 1;
    std::memcpy(cpu + 116, &one, 4);
    const float quad[4][2] = {{150, 150}, {350, 150}, {150, 350}, {350, 350}};
    for (int i = 0; i < 4; ++i) { std::memcpy(cpu + 4096 + i * 48 + 24, quad[i], 8); }
    const float tall[4][2] = {{150, 0}, {350, 0}, {150, 576}, {350, 576}};
    for (int i = 0; i < 4; ++i) { std::memcpy(cpu + 4352 + i * 48 + 24, tall[i], 8); }
    const float half[4][2] = {{150, 62}, {350, 62}, {150, 350}, {350, 350}};
    for (int i = 0; i < 4; ++i) { std::memcpy(cpu + 4608 + i * 48 + 24, half[i], 8); }
    // stage 14's quads (x0, y0, x1, y1) at 4864 + 256 i: background, checker (flagged), translucent (flagged), over, flag 0
    const float ext_quads[5][4] = {{120, 120, 380, 380}, {150, 150, 250, 350}, {250, 150, 350, 350}, {200, 200, 300, 260}, {120, 150, 150, 350}};
    for (int q = 0; q < 5; ++q) {
        const auto& e = ext_quads[q];
        const float v[4][2] = {{e[0], e[1]}, {e[2], e[1]}, {e[0], e[3]}, {e[2], e[3]}};
        for (int i = 0; i < 4; ++i) { std::memcpy(cpu + 4864 + q * 256 + i * 48 + 24, v[i], 8); }
    }
    // stage 21's quads: the clip mask [150,250) x [150,350) at 6144, an unflagged one [120,380) x [150,350) at 6400
    const float clip_quads[2][4] = {{150, 150, 250, 350}, {120, 150, 380, 350}};
    for (int q = 0; q < 2; ++q) {
        const auto& e = clip_quads[q];
        const float v[4][2] = {{e[0], e[1]}, {e[2], e[1]}, {e[0], e[3]}, {e[2], e[3]}};
        for (int i = 0; i < 4; ++i) { std::memcpy(cpu + 6144 + q * 256 + i * 48 + 24, v[i], 8); }
    }
    const uint16_t idx[6] = {0, 1, 2, 2, 1, 3};
    std::memcpy(cpu + 8192, idx, sizeof(idx));
    const auto va = page->GetGPUVirtualAddress();

    List la{}, lb{}, lb2{}, lr{};
    la.make(); lb.make(); lb2.make(); lr.make();
    // stage 18's baseline: the command list's vtable before the per-eye hooks replace its slots
    std::array<void*, 48> raw_vt{};  // up to IASetVertexBuffers (44)
    std::memcpy(raw_vt.data(), *reinterpret_cast<void***>(lb.l), sizeof(raw_vt));
    auto* rb = buffer(D3D12_HEAP_TYPE_READBACK, UINT64(UI_W * 2) * 4 * (UI_H * 2) * 2, D3D12_RESOURCE_STATE_COPY_DEST);  // both eyes, up to the 2x UI

    // how the right eye's stencil read is transitioned: 0 plain, 1 in one call behind the left eye's target's,
    // 2 split (begin, end), 3 the stencil plane alone, 4 the same with the depth plane already in a read state; keep_read:
    // left in the read state (stage 23's Slate list reads it)
    int read_kind = 0;
    bool read_stencil = true, keep_read = false;
    const auto read_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

    // stage 25: a scene pass that reads the right eye's stencil before the game's copy of it
    std::function<void(ID3D12GraphicsCommandList*)> before_copy{};

    // list A: both eyes' custom depth, copies, the right eye's stencil read state
    auto record_scene = [&](bool read_right) {
        la.reset();
        auto* l = la.l;

        for (int i = 0; i < 2; ++i) {
            l->OMSetRenderTargets(0, nullptr, FALSE, &eyes.dsv[i]);
            l->ClearDepthStencilView(eyes.dsv[i], D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
            bind(l, cd_pso);
            l->SetGraphicsRootSignature(cd_rs);
            const D3D12_VIEWPORT vp{0, 0, (float)eyes.w, (float)eyes.h, 0, 1};
            l->RSSetViewports(1, &vp);
            l->RSSetScissorRects(1, &eyes.st[i]);
            l->OMSetStencilRef(1);
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            l->DrawInstanced(3, 1, 0, 0);
            if (i == 1 && before_copy) { before_copy(l); }
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = eyes.cd[i];
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            l->ResourceBarrier(1, &b);
            l->CopyResource(eyes.copy[i], eyes.cd[i]);  // hooked: our stencil-plane copy follows
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            l->ResourceBarrier(1, &b);
        }

        if (read_right && read_kind != 0) {
            auto t = [&](UINT sub, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to, D3D12_RESOURCE_BARRIER_FLAGS flags = D3D12_RESOURCE_BARRIER_FLAG_NONE,
                         int eye = 1) {
                D3D12_RESOURCE_BARRIER b{D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, flags};
                b.Transition = {eyes.cd[eye], sub, from, to};
                return b;
            };
            const auto all = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            const auto dw = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            if (read_kind == 1) {
                const D3D12_RESOURCE_BARRIER bs[]{t(all, dw, read_state, D3D12_RESOURCE_BARRIER_FLAG_NONE, 0), t(all, dw, read_state)};
                l->ResourceBarrier(2, bs);
                const auto left_back = t(all, read_state, dw, D3D12_RESOURCE_BARRIER_FLAG_NONE, 0);
                l->ResourceBarrier(1, &left_back);
            } else if (read_kind == 2) {
                const auto b0 = t(all, dw, read_state, D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY);
                const auto b1 = t(all, dw, read_state, D3D12_RESOURCE_BARRIER_FLAG_END_ONLY);
                l->ResourceBarrier(1, &b0);
                l->ResourceBarrier(1, &b1);
            } else {
                const auto bd = t(0, dw, read_state | D3D12_RESOURCE_STATE_DEPTH_READ);
                if (read_kind == 4) { l->ResourceBarrier(1, &bd); }
                const auto b0 = t(1, dw, read_state);
                l->ResourceBarrier(1, &b0);
                const auto b1 = t(1, read_state, dw);
                l->ResourceBarrier(1, &b1);
                const auto be = t(0, read_state | D3D12_RESOURCE_STATE_DEPTH_READ, dw);
                if (read_kind == 4) { l->ResourceBarrier(1, &be); }
            }
            if (read_kind <= 2) {
                const auto b = t(all, read_state, dw);
                l->ResourceBarrier(1, &b);
            }
        } else if (read_right) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = eyes.cd[1];
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            l->ResourceBarrier(1, &b);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            if (!keep_read) { l->ResourceBarrier(1, &b); }
        }

        l->Close();
    };

    // stage 11: after the Slate draws, UI x 150..249 (y 150..349) is cleared to (0, 0, 0, 0) and x 250..349 to
    // (1, 0, 0, 0): alpha 0 but colour, which a premultiplied compositor still shows, so it must still be cut
    bool ui_holes = false;
    const D3D12_RECT hole_zero{150, 150, 250, 350}, hole_colour{250, 150, 350, 350};

    // a Slate list: `draws` flagged draws (globals at `globals`), `cbv2`: whether root CBV 2 is set for them
    // ds: 0 no depth-stencil view, 1 / 2 the UI's view bound and cleared, stage 19's pipeline testing neither / stencil, 3 the
    // stencil one with the view not cleared in this recording; carry: all of
    // the Slate state (pipeline, root signature and arguments, buffers, viewport, scissor, topology) set before the UI target
    // is bound, only the draws after it (stage 20: state carried into the UI pass, as a state cache leaves it)
    auto record_slate = [&](List& lst, int draws, UINT64 globals, bool cbv2, UINT64 vb = 4096, bool scene = false, int ds = 0,
                            bool carry = false) {
        lst.reset();
        auto* l = lst.l;

        if (scene) {
            // stage 17: the game records scene draws in the same list before the UI; their state stays bound where the
            // UI's own draws do not set it again (16 vertex slots, 20 root constants, 6 viewports and scissors)
            l->SetGraphicsRootSignature(scene_rs);
            uint32_t k20[20]{};
            for (uint32_t i = 0; i < 20; ++i) { k20[i] = i; }
            l->SetGraphicsRoot32BitConstants(0, 20, k20, 0);
            D3D12_VERTEX_BUFFER_VIEW v16[16]{};
            for (auto& v : v16) { v = {va + 4096, 4 * 48, 48}; }
            l->IASetVertexBuffers(0, 16, v16);
            D3D12_VIEWPORT vp6[6]{};
            D3D12_RECT sc6[6]{};
            for (int i = 0; i < 6; ++i) { vp6[i] = {0, 0, 64, 64, 0, 1}; sc6[i] = {0, 0, 64, 64}; }
            l->RSSetViewports(6, vp6);
            l->RSSetScissorRects(6, sc6);
        }

        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = ui;
        b.Transition.StateBefore = ui_state;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        l->ResourceBarrier(1, &b);
        const auto bind_ui = [&] {
            l->OMSetRenderTargets(1, &ui_rtv, FALSE, ds != 0 ? &ui_dsv : nullptr);
            const float zero4[4]{0, 0, 0, 0};
            l->ClearRenderTargetView(ui_rtv, zero4, 0, nullptr);

            if (ds == 1 || ds == 2) {
                l->ClearDepthStencilView(ui_dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
            }
        };

        if (!carry) {
            bind_ui();
        }

        bind(l, ds != 0 ? g_slate_ds_pso[ds == 1 ? 0 : 1] : g_slate_pso);
        l->SetGraphicsRootSignature(slate_rs);
        l->SetGraphicsRootConstantBufferView(0, va + 512);
        l->SetGraphicsRootConstantBufferView(1, va + 512);

        if (cbv2) {
            l->SetGraphicsRootConstantBufferView(2, va + globals);
        } else {
            // CBV 2 never set in this recording (the repro's shaders do not read it): the scan cannot read the flag word,
            // drops the draw and the frame is not cut. Then the same with a root signature change after it was set.
            l->SetGraphicsRootSignature(slate_rs2);
            l->SetGraphicsRootConstantBufferView(2, va + globals);
            l->SetGraphicsRootSignature(slate_rs);  // a different root signature again: the root arguments are gone
            l->SetGraphicsRootConstantBufferView(0, va + 512);
            l->SetGraphicsRootConstantBufferView(1, va + 512);
        }

        D3D12_VERTEX_BUFFER_VIEW vbv{va + vb, 4 * 48, 48};
        D3D12_INDEX_BUFFER_VIEW ibv{va + 8192, sizeof(idx), DXGI_FORMAT_R16_UINT};
        l->IASetVertexBuffers(0, 1, &vbv);
        l->IASetIndexBuffer(&ibv);
        const D3D12_VIEWPORT vp{0, 0, (float)cur_w, (float)cur_h, 0, 1};
        const D3D12_RECT sc{0, 0, (LONG)cur_w, (LONG)cur_h};
        l->RSSetViewports(1, &vp);
        l->RSSetScissorRects(1, &sc);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        if (carry) {
            bind_ui();
        }

        for (int i = 0; i < draws; ++i) {
            l->DrawIndexedInstanced(6, 1, 0, 0, 0);
        }

        if (ui_holes) {
            const float zero[4]{0, 0, 0, 0}, red_a0[4]{1, 0, 0, 0};
            l->ClearRenderTargetView(ui_rtv, zero, 1, &hole_zero);
            l->ClearRenderTargetView(ui_rtv, red_a0, 1, &hole_colour);
        }

        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
        l->Close();
    };

    // stage 21: Slate's stencil clipping in the UI pass: stencil cleared, a mask writes 1 over [150,250) (no colour), then
    // an unflagged quad [120,380) and the flagged one [150,350) drawn where the stencil is 1. Only [150,250) shows; the
    // replay (without the flagged draw) keeps the unflagged quad there and nothing in [250,350) (if the clip is replayed)
    auto record_clip = [&](List& lst) {
        lst.reset();
        auto* l = lst.l;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = ui;
        b.Transition.StateBefore = ui_state;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        l->ResourceBarrier(1, &b);
        l->OMSetRenderTargets(1, &ui_rtv, FALSE, &ui_dsv);
        const float zero4[4]{0, 0, 0, 0};
        l->ClearRenderTargetView(ui_rtv, zero4, 0, nullptr);
        l->ClearDepthStencilView(ui_dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
        bind(l, clip_mask_pso);
        l->SetGraphicsRootSignature(slate_rs);
        l->SetGraphicsRootConstantBufferView(0, va + 512);
        l->SetGraphicsRootConstantBufferView(1, va + 512);
        l->SetGraphicsRootConstantBufferView(2, va + 256);
        D3D12_INDEX_BUFFER_VIEW ibv{va + 8192, sizeof(idx), DXGI_FORMAT_R16_UINT};
        l->IASetIndexBuffer(&ibv);
        const D3D12_VIEWPORT vp{0, 0, (float)UI_W, (float)UI_H, 0, 1};
        const D3D12_RECT sc{0, 0, (LONG)UI_W, (LONG)UI_H};
        l->RSSetViewports(1, &vp);
        l->RSSetScissorRects(1, &sc);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        l->OMSetStencilRef(1);
        const auto quad = [&](UINT64 off) {
            D3D12_VERTEX_BUFFER_VIEW vbv{va + off, 4 * 48, 48};
            l->IASetVertexBuffers(0, 1, &vbv);
            l->DrawIndexedInstanced(6, 1, 0, 0, 0);
        };
        quad(6144);  // the mask
        bind(l, g_clip_pso);
        quad(6400);  // unflagged ($Globals flag 0), clipped
        l->SetGraphicsRootConstantBufferView(2, va + 0);
        quad(4096);  // flagged, clipped
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
        l->Close();
    };

    // stage 28: the marked quad, a quad left of it on the pre-hook pipeline, then (between) the marked quad again
    auto record_pre_hook = [&](List& lst, bool between) {
        lst.reset();
        auto* l = lst.l;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = ui;
        b.Transition.StateBefore = ui_state;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        l->ResourceBarrier(1, &b);
        l->OMSetRenderTargets(1, &ui_rtv, FALSE, nullptr);
        const float zero4[4]{0, 0, 0, 0};
        l->ClearRenderTargetView(ui_rtv, zero4, 0, nullptr);
        l->SetGraphicsRootSignature(slate_rs);
        l->SetGraphicsRootConstantBufferView(0, va + 512);
        l->SetGraphicsRootConstantBufferView(1, va + 512);
        l->SetGraphicsRootConstantBufferView(2, va + 0);
        D3D12_INDEX_BUFFER_VIEW ibv{va + 8192, sizeof(idx), DXGI_FORMAT_R16_UINT};
        l->IASetIndexBuffer(&ibv);
        const D3D12_VIEWPORT vp{0, 0, (float)UI_W, (float)UI_H, 0, 1};
        const D3D12_RECT sc{0, 0, (LONG)UI_W, (LONG)UI_H};
        l->RSSetViewports(1, &vp);
        l->RSSetScissorRects(1, &sc);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const auto quad = [&](ID3D12PipelineState* pso, UINT64 off) {
            bind(l, pso);
            D3D12_VERTEX_BUFFER_VIEW vbv{va + off, 4 * 48, 48};
            l->IASetVertexBuffers(0, 1, &vbv);
            l->DrawIndexedInstanced(6, 1, 0, 0, 0);
        };
        quad(g_slate_pso, 4096);
        quad(pre_hook_pso, 4864 + 4 * 256);
        if (between) { quad(g_slate_pso, 4096); }
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
        l->Close();
    };

    // stage 14 / 15: part 0 = everything in one list; part 1 = background + checker, part 2 = the rest (its own state)
    auto record_rich = [&](List& lst, int part) {
        lst.reset();
        auto* l = lst.l;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = ui;
        b.Transition.StateBefore = ui_state;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        l->ResourceBarrier(1, &b);
        l->OMSetRenderTargets(1, &ui_rtv, FALSE, nullptr);

        if (part != 2) {
            const float zero4[4]{0, 0, 0, 0};
            l->ClearRenderTargetView(ui_rtv, zero4, 0, nullptr);
        }

        l->SetDescriptorHeaps(1, &srv_heap);
        l->SetGraphicsRootSignature(ext_rs);
        l->SetGraphicsRootConstantBufferView(0, va + 512);
        l->SetGraphicsRootConstantBufferView(1, va + 512);
        const D3D12_VIEWPORT vp{0, 0, (float)UI_W, (float)UI_H, 0, 1};
        const D3D12_RECT sc{0, 0, (LONG)UI_W, (LONG)UI_H};
        l->RSSetViewports(1, &vp);
        l->RSSetScissorRects(1, &sc);
        l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        D3D12_INDEX_BUFFER_VIEW ibv{va + 8192, sizeof(idx), DXGI_FORMAT_R16_UINT};
        l->IASetIndexBuffer(&ibv);
        auto quad = [&](int q) {
            D3D12_VERTEX_BUFFER_VIEW vbv{va + 4864 + q * 256, 4 * 48, 48};
            l->IASetVertexBuffers(0, 1, &vbv);
            l->DrawIndexedInstanced(6, 1, 0, 0, 0);
        };

        if (part != 2) {
            bind(l, plain_ext_pso);  // background: green, solid
            l->SetGraphicsRootConstantBufferView(2, va + 256);
            const float green[4]{0, 1, 0, 1};
            l->SetGraphicsRoot32BitConstants(3, 4, green, 0);
            l->SetGraphicsRootDescriptorTable(4, solid_table);
            quad(0);
            bind(l, g_flag_ext_pso);  // flagged, alpha checker
            l->SetGraphicsRootConstantBufferView(2, va + 0);
            const float white[4]{1, 1, 1, 1};
            l->SetGraphicsRoot32BitConstants(3, 4, white, 0);
            l->SetGraphicsRootDescriptorTable(4, checker_table);
            quad(1);
        }

        if (part != 1) {
            if (part == 2) {
                bind(l, g_flag_ext_pso);
                const float white[4]{1, 1, 1, 1};
                l->SetGraphicsRoot32BitConstants(3, 4, white, 0);
            }

            l->SetGraphicsRootConstantBufferView(2, va + 0);  // flagged, translucent: alpha 0.5 through one constant
            const float half = 0.5f;
            uint32_t half_bits{};
            std::memcpy(&half_bits, &half, 4);
            l->SetGraphicsRoot32BitConstant(3, half_bits, 3);
            l->SetGraphicsRootDescriptorTable(4, solid_table);
            quad(2);
            l->SetGraphicsRootConstantBufferView(2, va + 256);  // flag 0 on the flag pipeline: red, stays
            const float red[4]{1, 0, 0, 1};
            l->SetGraphicsRoot32BitConstants(3, 4, red, 0);
            quad(4);
            bind(l, plain_ext_pso);  // over the flagged ones: blue, viewport +16 px in x, its own scissor
            const float blue[4]{0, 0, 1, 1};
            l->SetGraphicsRoot32BitConstants(3, 4, blue, 0);
            const D3D12_VIEWPORT vp2{16, 0, (float)UI_W, (float)UI_H, 0, 1};
            const D3D12_RECT sc2{200, 0, 280, (LONG)UI_H};
            l->RSSetViewports(1, &vp2);
            l->RSSetScissorRects(1, &sc2);
            quad(3);
        }

        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        l->ResourceBarrier(1, &b);
        l->Close();
    };

    // stage 14's picture on the CPU (premultiplied "over"), with or without the flagged draws (flag 0 stays)
    auto rich_picture = [&](bool with_flagged) {
        std::vector<std::array<float, 4>> img(size_t(UI_W) * UI_H, std::array<float, 4>{0, 0, 0, 0});
        auto over = [&](int x0, int y0, int x1, int y1, auto colour) {
            for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
                const auto c = colour(x, y);
                auto& d = img[size_t(y) * UI_W + x];
                for (int i = 0; i < 4; ++i) { d[i] = c[i] + d[i] * (1.0f - c[3]); }
            }
        };
        over(120, 120, 380, 380, [](int, int) { return std::array<float, 4>{0, 1, 0, 1}; });
        if (with_flagged) {
            over(150, 150, 250, 350, [](int x, int y) {
                const float a = (((x & 7) + (y & 7)) & 1) ? 1.0f : 0.0f;
                return std::array<float, 4>{a, a, a, a};
            });
            over(250, 150, 350, 350, [](int, int) { return std::array<float, 4>{0.5f, 0.5f, 0.5f, 0.5f}; });
        }
        over(120, 150, 150, 350, [](int, int) { return std::array<float, 4>{1, 0, 0, 1}; });
        over(216, 200, 280, 260, [](int, int) { return std::array<float, 4>{0, 0, 1, 1}; });  // [200,300) + 16, scissor [200,280)
        return img;
    };

    // eye positions for the mapping (the overlay's note): quad 1 m ahead, identity mapping at the size the runtime draws it
    float right_x = 0.0f;
    bool flat_quad = true;  // stage 29c: false = the overlay submits the UI as a cylinder
    auto note_views = [&] {
        if (!flat_quad) {
            pe::note_no_quad();
            return;
        }

        const float tw = std::atan(1.0f), th = std::atan(0.5625f);
        const float fit = 1.125f / (1.0f + pe::FOV_MARGIN);
        pe::Eye left{{}, {-tw, tw, th, -th}}, right{left};
        right.pose.p[0] = right_x;
        pe::Quad quad{{{0, 0, 0, 1}, {0, 0, -1}}, {2.0f / fit, 1.125f / fit}, false};
        pe::place_quad(quad, {}, {left, right}, -1, 1.0f);
    };

    // px: alpha-0 output pixels per eye; zero_nonzero: pixels in hole_zero that are not (0, 0, 0, 0); colour_cut /
    // colour_kept: pixels in hole_colour written (0, 0, 0, 0) / kept (255, 0, 0, 0)
    struct Result { bool cut{}; int px[2]{}; int zero_nonzero[2]{}; int colour_cut[2]{}; int colour_kept[2]{}; std::vector<uint8_t> img[2]; };

    // one present: render, then the two outputs' cut (alpha 0) pixels
    int submitted_wrong = 0;  // stage 29a
    auto present = [&]() {
        Result r{};
        note_views();
        ID3D12Resource* out[2]{};
        r.cut = pe::mode_on() && pe::render(g_queue, ui, &out[0], &out[1]);  // as D3D12Component::on_frame's UI copy
        submitted_wrong += pe::frame() != r.cut;                             // what its layer submission reads

        if (r.cut) {
            lr.reset();
            for (int e = 0; e < 2; ++e) {
                D3D12_RESOURCE_BARRIER b{};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = out[e];
                b.Transition.StateBefore = ui_state;
                b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                lr.l->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION d{rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                d.PlacedFootprint.Offset = UINT64(e) * cur_w * 4 * cur_h;
                d.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, cur_w, cur_h, 1, cur_w * 4};
                D3D12_TEXTURE_COPY_LOCATION s{out[e], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                lr.l->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                lr.l->ResourceBarrier(1, &b);
            }
            lr.l->Close();
            ID3D12CommandList* ls[]{lr.l};
            g_queue->ExecuteCommandLists(1, ls);  // UEVR's own copy (not the game's)
        }

        wait_idle();

        if (r.cut) {
            uint8_t* px{};
            rb->Map(0, nullptr, (void**)&px);
            for (int e = 0; e < 2; ++e) {
                const uint8_t* p = px + size_t(e) * cur_w * 4 * cur_h;
                r.img[e].assign(p, p + size_t(cur_w) * 4 * cur_h);
                for (int y = qy0; y < qy1; ++y) for (int x = qx0; x < qx1; ++x) { r.px[e] += p[(size_t(y) * cur_w + x) * 4 + 3] == 0; }
                for (LONG y = hole_zero.top; y < hole_zero.bottom && cur_w == UI_W; ++y) {
                    for (LONG x = hole_zero.left; x < hole_zero.right; ++x) {
                        const uint8_t* q = p + (size_t(y) * UI_W + x) * 4;
                        r.zero_nonzero[e] += (q[0] | q[1] | q[2] | q[3]) != 0;
                    }
                    for (LONG x = hole_colour.left; x < hole_colour.right; ++x) {
                        const uint8_t* q = p + (size_t(y) * UI_W + x) * 4;
                        r.colour_cut[e] += (q[0] | q[1] | q[2] | q[3]) == 0;
                        r.colour_kept[e] += q[0] == 255 && q[1] == 0 && q[2] == 0 && q[3] == 0;
                    }
                }
            }
            D3D12_RANGE none{0, 0};
            rb->Unmap(0, &none);
        }

        return r;
    };

    // expected cut of one eye: CPU version of the mask shader for an affine mapping (Ax, Bx) and identity in y, over UI
    // x in [x0, x1) of the flagged rect (150..349 square)
    auto expect = [&](int eye, float ax, float bx, int x0 = -1, int x1 = -1) {
        int n = 0;
        const auto& st = eyes.st[eye];
        if (x0 < 0) { x0 = qx0; x1 = qx1; }
        for (int y = qy0; y < qy1; ++y) for (int x = x0; x < x1; ++x) {
            const int sx = (int)std::floor((ax + bx * ((x + 0.5f) / cur_w)) * eyes.w);
            const int sy = (int)std::floor(((y + 0.5f) / cur_h) * eyes.h);
            n += sx >= st.left && sx < st.right && sy >= st.top && sy < st.bottom;
        }
        return n;
    };

    auto close_to = [](int got, int want, int tol) { return std::abs(got - want) <= tol; };
    int bad = 0;
    int frames = 0;

    auto frame = [&](int slate_mode) {
        // 0 normal, 1 no Slate list, 2 two Slate lists submitted out of close order, 3 no CBV 2, 4 300 draws, 5 flag 0,
        // 6 a rect taller than half the UI, 7 a rect of exactly half, 8 stage 14 (one list), 9 stage 15 (two),
        // 10 stage 17 (scene state before the UI in the same list), 11 / 12 stage 19 (a depth-stencil view bound: the
        // pipeline tests neither / stencil), 13 stage 20 (all Slate state set before the UI target is bound, 14 stage 21 (stencil clipping), 15 stage 19c),
        // 16 / 17 / 18 stage 28 (a pre-hook pipeline between two marked draws / after the last one / between, no fighters),
        // 19 the marked HUD without a scene (a menu)
        record_scene(read_stencil);

        switch (slate_mode) {
        case 0: record_slate(lb, 1, 0, true); game_execute({la.l, lb.l}); break;
        case 1: game_execute({la.l}); break;
        case 2:
            record_slate(lb, 1, 0, true);
            record_slate(lb2, 1, 0, true);
            game_execute({la.l, lb2.l, lb.l});
            break;
        case 3: record_slate(lb, 1, 0, false); game_execute({la.l, lb.l}); break;
        case 4: record_slate(lb, 300, 0, true); game_execute({la.l, lb.l}); break;
        case 5: record_slate(lb, 1, 256, true); game_execute({la.l, lb.l}); break;
        case 6: record_slate(lb, 1, 0, true, 4352); game_execute({la.l, lb.l}); break;
        case 7: record_slate(lb, 1, 0, true, 4608); game_execute({la.l, lb.l}); break;
        case 8: record_rich(lb, 0); game_execute({la.l, lb.l}); break;
        case 9: record_rich(lb, 1); record_rich(lb2, 2); game_execute({la.l, lb.l, lb2.l}); break;
        case 10: record_slate(lb, 1, 0, true, 4096, true); game_execute({la.l, lb.l}); break;
        case 11: record_slate(lb, 1, 0, true, 4096, false, 1); game_execute({la.l, lb.l}); break;
        case 12: record_slate(lb, 1, 0, true, 4096, false, 2); game_execute({la.l, lb.l}); break;
        case 13: record_slate(lb, 1, 0, true, 4096, false, 0, true); game_execute({la.l, lb.l}); break;
        case 14: record_clip(lb); game_execute({la.l, lb.l}); break;
        case 15: record_slate(lb, 1, 0, true, 4096, false, 3); game_execute({la.l, lb.l}); break;
        case 16: record_pre_hook(lb, true); game_execute({la.l, lb.l}); break;
        case 17: record_pre_hook(lb, false); game_execute({la.l, lb.l}); break;
        case 18: record_pre_hook(lb, true); game_execute({lb.l}); break;
        case 19: record_slate(lb, 1, 0, true); game_execute({lb.l}); break;
        }

        ++frames;
        return present();
    };

    if (latch_child) {
        // one session for stage 12: the frames it cut (as expected) is the exit code; "exit" records a clean quit as
        // UEVR's DllMain does on ExitProcess, "kill" ends without it (as TerminateProcess); "menu-kill": the same without a
        // scene in any frame
        pe::set_mode(true);
        const int frames_n = std::atoi(argv[4]);
        int cut_frames = 0;
        for (int i = 0; i < frames_n; ++i) {
            const auto r = frame(std::string{argv[5]} == "menu-kill" ? 19 : 0);
            cut_frames += r.cut && close_to(r.px[0], expect(0, 0, 1), 2) && close_to(r.px[1], expect(1, 0, 1), 2);
        }
        if (std::string{argv[5]} == "exit") { pe::on_process_exit(); }
        std::fflush(stdout);
        return cut_frames;
    }

    // both eyes' stencil planes and the right eye's depth plane after a frame: pixels set / pixels at the drawn depth
    struct Planes { int st[2]{}; int depth{}; };
    auto read_planes = [&]() {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpd{}, fps{};
        UINT64 sz_d{}, sz_s{};
        const auto cd_desc = eyes.cd[0]->GetDesc();
        g_dev->GetCopyableFootprints(&cd_desc, 0, 1, 0, &fpd, nullptr, nullptr, &sz_d);
        g_dev->GetCopyableFootprints(&cd_desc, 1, 1, 0, &fps, nullptr, nullptr, &sz_s);
        const UINT64 off[2]{(sz_d + 511) & ~UINT64(511), (((sz_d + 511) & ~UINT64(511)) + sz_s + 511) & ~UINT64(511)};
        auto* srb = buffer(D3D12_HEAP_TYPE_READBACK, off[1] + sz_s, D3D12_RESOURCE_STATE_COPY_DEST);
        lr.reset();
        for (int i = 0; i < 2; ++i) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {eyes.cd[i], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE};
            lr.l->ResourceBarrier(1, &b);
            for (int plane = i == 1 ? 0 : 1; plane < 2; ++plane) {
                D3D12_TEXTURE_COPY_LOCATION s{eyes.cd[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                s.SubresourceIndex = (UINT)plane;
                D3D12_TEXTURE_COPY_LOCATION d{srb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                d.PlacedFootprint = plane == 0 ? fpd : fps;
                d.PlacedFootprint.Offset = plane == 0 ? 0 : off[i];
                lr.l->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
            }
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            lr.l->ResourceBarrier(1, &b);
        }
        lr.l->Close();
        ID3D12CommandList* ls[]{lr.l};
        g_queue->ExecuteCommandLists(1, ls);  // a check of ours, not the game's
        wait_idle();
        Planes p{};
        uint8_t* m{};
        srb->Map(0, nullptr, (void**)&m);
        for (UINT y = 0; y < eyes.h; ++y) for (UINT x = 0; x < eyes.w; ++x) {
            for (int i = 0; i < 2; ++i) { p.st[i] += m[off[i] + size_t(y) * fps.Footprint.RowPitch + x] != 0; }
            p.depth += reinterpret_cast<const float*>(m + size_t(y) * fpd.Footprint.RowPitch)[x] == 0.5f;
        }
        D3D12_RANGE none{0, 0};
        srb->Unmap(0, &none);
        srb->Release();
        return p;
    };
    auto st_area = [&](int i) { return (int)((eyes.st[i].right - eyes.st[i].left) * (eyes.st[i].bottom - eyes.st[i].top)); };

    if (other_game) {
        pe::set_mode(true);
        const char* why = nullptr;
        const bool ok = pe::session_ok(&why);
        int cut = 0, kept = 0;
        for (int i = 0; i < 80; ++i) {
            cut += frame(0).cut;
            const auto p = read_planes();
            kept += p.st[0] == st_area(0) && p.st[1] == st_area(1) && p.depth == st_area(1);
        }
        const bool unhooked = std::memcmp(raw_vt.data(), *reinterpret_cast<void***>(lb.l), sizeof(raw_vt)) == 0;
        bad += report_messages();
        std::printf("other game: mode on %d (want 0; %s), frames cut %d / 80 (want 0), stencil and depth kept %d / 80, command list "
                    "methods untouched %d\n", (int)pe::mode_on(), why ? why : "?", cut, kept, (int)unhooked);
        CHECK(!ok && !pe::mode_on() && cut == 0 && kept == 80 && unhooked, "other game");
        std::printf("%s\n", bad == 0 && g_fail == 0 ? "REPRO PASS" : "REPRO FAIL");
        return bad == 0 && g_fail == 0 ? 0 : 1;
    }

    // ---- "menu". (a process of its own: the session's first frames) a long menu before the first fight ----
    if (menu) {
        const auto latch_line = [&] {
            std::ifstream f{g_profile / "hud_cutout_per_eye_latch.txt"};
            std::string word{};
            f >> word;
            return word.empty() ? std::string{"none"} : word;
        };
        pe::set_mode(true);
        int cut = 0;
        for (int i = 0; i < 2000; ++i) { cut += frame(19).cut; }
        const char* why = nullptr;
        const bool ok = pe::session_ok(&why) && pe::mode_on();
        const auto in_menu = latch_line();
        frame(0);
        const auto in_fight = latch_line();
        int first = 0, fight_cut = 0;
        while (first < 200 && !frame(0).cut) { ++first; }
        for (int i = 0; i < 20; ++i) {
            const auto r = frame(0);
            fight_cut += r.cut && close_to(r.px[0], expect(0, 0, 1), 2) && close_to(r.px[1], expect(1, 0, 1), 2);
        }
        std::printf("menu 2000 marked frames without a scene: cut %d (want 0), session %s (%s), latch %s (want none); then a scene: latch %s "
                    "(want pending), cut %d / 20\n", cut, ok ? "ok" : "off", why ? why : "-", in_menu.c_str(), in_fight.c_str(), fight_cut);
        CHECK(cut == 0 && ok && in_menu == "none" && in_fight == "pending" && fight_cut == 20, "menu");
        CHECK(submitted_wrong == 0, "29a submitted as eye copies without them, or not with them: %d frames", submitted_wrong);
        CHECK(g_dev->GetDeviceRemovedReason() == S_OK, "device removed");
        std::printf("%s\n", g_fail == 0 ? "REPRO PASS" : "REPRO FAIL");
        return g_fail == 0 ? 0 : 1;
    }

    // ---- 28. (a process of its own: the session ends in it) HUD draws on a pipeline made before the hooks ----
    if (pre_hook) {
        pe::set_mode(true);
        const int wl = expect(0, 0, 1), wr = expect(1, 0, 1);
        const auto cut_right = [&](const Result& r) { return r.cut && close_to(r.px[0], wl, 2) && close_to(r.px[1], wr, 2); };
        const auto uncut = [](const Result& r) { return r.px[0] + r.px[1] == 0; };
        const auto total = [] { return ss::g_total_pre.load(); };
        int warm = 0;
        while (warm < 200 && !cut_right(frame(0))) { ++warm; }  // warm-up, and the pass made on its own thread
        CHECK(warm < 200, "28 never cut before");

        int skipped = 0, next_cut = 0;
        for (int i = 0; i < 6; ++i) {
            skipped += uncut(frame(16));
            next_cut += cut_right(frame(0));
        }
        const auto age_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() -
                            ss::g_pre_last_ms.load();
        std::printf("28a one frame at a time: not cut %d / 6, the next one cut %d / 6, draws counted %llu (want 6), last seen %lld ms ago, "
                    "mode on %d\n", skipped, next_cut, (unsigned long long)total(), (long long)age_ms, (int)pe::mode_on());
        CHECK(skipped == 6 && next_cut == 6 && total() == 6 && age_ms >= 0 && age_ms < 10000 && pe::session_ok() && pe::mode_on(), "28a");
        ss::log_window();  // the 10 s line, as in the game's log

        int trailing = 0;
        for (int i = 0; i < 6; ++i) { trailing += cut_right(frame(17)); }
        std::printf("28b after the last marked draw: cut %d / 6, draws counted %llu (want 6)\n", trailing, (unsigned long long)total());
        CHECK(trailing == 6 && total() == 6, "28b");

        int no_fighters = 0;
        for (int i = 0; i < 320; ++i) { no_fighters += uncut(frame(18)); }
        const bool c_ok = pe::session_ok();
        const auto run_c = ss::g_pre_run.load();
        int back = 0;  // the first frame with fighters again may still have no eye pair
        for (int i = 0; i < 6; ++i) { back += cut_right(frame(0)); }
        std::printf("28c 320 in a row without fighters: not cut %d, session %s, counted towards the end %u (want 0), then cut %d / 6\n",
            no_fighters, c_ok ? "ok" : "off", run_c, back);
        CHECK(no_fighters == 320 && c_ok && run_c == 0 && back >= 5, "28c");

        for (int i = 0; i < 200; ++i) { frame(16); }
        const auto run_d = ss::g_pre_run.load();
        const bool between_cut = cut_right(frame(0));
        const auto run_reset = ss::g_pre_run.load();
        for (int i = 0; i < 200; ++i) { frame(16); }
        const bool d_ok = pe::session_ok() && pe::mode_on();
        const bool d_cut = cut_right(frame(0));
        std::printf("28d 200 + 1 normal + 200 with fighters: in a row %u, after the normal frame %u (want 0), it was cut %d, session %s, then cut %d\n",
            run_d, run_reset, (int)between_cut, d_ok ? "ok" : "off", (int)d_cut);
        CHECK(run_d == 200 && run_reset == 0 && between_cut && d_ok && d_cut, "28d");

        int until = 0;
        while (until < 400 && pe::session_ok()) { frame(16); ++until; }
        const char* why = nullptr;
        const bool e_ok = pe::session_ok(&why);
        int cut = 0, kept = 0;
        for (int i = 0; i < 6; ++i) {
            cut += frame(0).cut;
            const auto p = read_planes();
            kept += p.st[0] == st_area(0) && p.st[1] == st_area(1) && p.depth == st_area(1);
        }
        std::printf("28e in a row with fighters: session off after %d frames (want %u; %s), then cut %d / 6 (want 0), stencil and depth kept %d / 6\n",
            until, ss::PRE_HOOK_MAX, why ? why : "?", cut, kept);
        CHECK(!e_ok && until == (int)ss::PRE_HOOK_MAX && why != nullptr && std::strstr(why, "before UEVR's hooks") != nullptr && cut == 0 && kept == 6,
            "28e");

        const auto removed28 = g_dev->GetDeviceRemovedReason();
        CHECK(removed28 == S_OK, "device removed 0x%08x", (unsigned)removed28);
        bad += report_messages();
        std::printf("frames %d, debug-layer warnings/errors: %d, check failures: %d\n", frames, bad, g_fail);
        std::printf("%s\n", bad == 0 && g_fail == 0 ? "REPRO PASS" : "REPRO FAIL");
        return bad == 0 && g_fail == 0 ? 0 : 1;
    }

    // ---- 1. warm-up ----
    pe::set_mode(true);
    CHECK(pe::mode_on(), "mode on (hooks installed)");
    int warm_cut = 0;
    for (int i = 0; i < 60; ++i) { warm_cut += frame(0).cut ? 1 : 0; }
    CHECK(warm_cut == 0, "warm-up frames cut: %d (want 0)", warm_cut);
    bad += report_messages();

    // ---- 2. normal ----
    const int want_l = expect(0, 0, 1), want_r = expect(1, 0, 1);
    int ok_frames = 0, first_bad = -1, startup = 0;
    for (int i = 0; i < 320; ++i) {
        const auto r = frame(0);
        const bool ok = r.cut && close_to(r.px[0], want_l, 2) && close_to(r.px[1], want_r, 2);
        ok_frames += ok;
        if (!ok && !r.cut && ok_frames == 0) {
            ++startup;  // the pass is still being made on its own thread: not cut (whole HUD)
            continue;
        }
        if (!ok && first_bad < 0) {
            first_bad = i;
            std::printf("  normal frame %d: cut %d, L %d (want %d), R %d (want %d)\n", i, (int)r.cut, r.px[0], want_l, r.px[1], want_r);
        }
    }
    std::printf("2 normal: %d / 320 frames cut as expected (L %d px, R %d px), %d start-up frames not cut\n", ok_frames, want_l, want_r, startup);
    {
        std::scoped_lock _{ss::g_window_mutex};
        const auto& w = ss::g_window;
        std::printf("  window so far: frames %llu, used %llu, no list %llu, split %llu, incomplete %llu, no replay %llu\n",
            (unsigned long long)w.frames, (unsigned long long)w.used, (unsigned long long)w.no_list, (unsigned long long)w.split,
            (unsigned long long)w.incomplete, (unsigned long long)w.no_replay);
    }
    // start-up (wall-clock: the pass is made on its own thread) only before the first cut frame, every later frame right
    CHECK(ok_frames + startup == 320 && startup <= 40, "normal frames %d, start-up %d", ok_frames, startup);
    bad += report_messages();
    {
        std::ifstream f{g_profile / "hud_cutout_per_eye_latch.txt"};
        std::string word{};
        f >> word;
        std::printf("latch after 320 frames: %s\n", word.c_str());
        CHECK(word == "ok", "latch file says '%s' (want ok)", word.c_str());
    }

    // ---- 3..7 fallbacks: no cut (render false, or true with nothing cut) ----
    auto stage_no_cut = [&](const char* name, int mode) {
        int cut_frames = 0, cut_px = 0, rendered = 0;
        for (int i = 0; i < 6; ++i) {
            const auto r = frame(mode);
            rendered += r.cut;
            cut_px += r.px[0] + r.px[1];
            cut_frames += (r.px[0] + r.px[1]) > 0;
        }
        std::printf("%s: rendered %d / 6, frames with cut pixels %d\n", name, rendered, cut_frames);
        CHECK(cut_px == 0, "%s: %d pixels cut (want 0)", name, cut_px);
        frame(0);  // back to normal between stages
    };
    stage_no_cut("3 no Slate list", 1);
    stage_no_cut("5 no root CBV 2", 3);
    stage_no_cut("7 flag 0", 5);
    // no rect count or height cap: cut as the normal frame
    auto stage_cut = [&](const char* name, int mode) {
        int ok = 0;
        Result last{};
        for (int i = 0; i < 6; ++i) {
            last = frame(mode);
            ok += last.cut && close_to(last.px[0], want_l, 2) && close_to(last.px[1], want_r, 2);
        }
        std::printf("%s: %d / 6 frames cut as the normal frame (last L %d, R %d)\n", name, ok, last.px[0], last.px[1]);
        CHECK(ok == 6, "%s: %d / 6 frames cut", name, ok);
        frame(0);
    };
    stage_cut("6 300 flagged draws", 4);
    stage_cut("7b rect taller than half the UI", 6);
    stage_cut("7b rect of half the UI height", 7);
    // each list's replay runs right after that list on the GPU (the target is cleared at the present): the game's
    // close order does not matter
    stage_cut("4 two Slate lists submitted out of close order", 2);
    stage_cut("17 scene state before the UI in the same list (16 vertex slots, 20 root constants, 6 viewports / scissors)", 10);
    bad += report_messages();
    // a depth-stencil view bound with the UI: a pipeline that tests neither is replayed (with our own view of its format);
    // one that tests stencil is replayed when the view was cleared in the recording, else it drops the frame
    {
        const auto replayed0 = ss::g_dsv_totals[3].load(), tested0 = ss::g_dsv_totals[4].load(), stencil0 = ss::g_dsv_totals[1].load();
        stage_cut("19 depth-stencil view bound, pipeline tests neither", 11);
        const auto replayed = ss::g_dsv_totals[3].load() - replayed0;
        stage_cut("19b depth-stencil view bound and cleared, pipeline tests stencil", 12);
        const auto tested = ss::g_dsv_totals[4].load() - tested0;
        const auto stencil_mid = ss::g_dsv_totals[4].load();
        stage_no_cut("19c depth-stencil view bound, not cleared in the recording, pipeline tests stencil", 15);
        const auto stencil = ss::g_dsv_totals[1].load() - stencil0;
        const auto tested_19c = ss::g_dsv_totals[4].load() - stencil_mid;
        std::printf("19 counted: replayed with our view %llu (want >= 6), testing stencil and replayed %llu (want >= 6), 19c replayed %llu "
                    "(want 0), testing stencil in all %llu (want >= 12)\n",
            (unsigned long long)replayed, (unsigned long long)tested, (unsigned long long)tested_19c, (unsigned long long)stencil);
        CHECK(replayed >= 6 && tested >= 6 && tested_19c == 0 && stencil >= 12, "19 counters: replayed %llu, tested %llu, 19c %llu, stencil %llu",
            (unsigned long long)replayed, (unsigned long long)tested, (unsigned long long)tested_19c, (unsigned long long)stencil);
    }
    bad += report_messages();
    // every hook keeps the list's state; the pipeline bound before the UI bind is resolved at the first draw into the UI
    {
        // the carried-state count: none in normal frames (all state set after the UI bind); in stage 20's, every kind the
        // Slate draw uses (PSO, root signature and arguments, buffers, viewport, scissor, topology), never heaps, blend
        // factor or stencil ref (not set there)
        auto total = [] {
            std::array<uint64_t, ss::CARRIED_KINDS> t{};
            for (uint32_t i = 0; i < ss::CARRIED_KINDS; ++i) { t[i] = ss::g_carried_totals[i].load(); }
            return t;
        };
        const auto n0 = total();
        for (int i = 0; i < 6; ++i) { frame(0); }
        const auto n1 = total();
        stage_cut("20 all Slate state (pipeline included) set before the UI target is bound", 13);
        const auto n2 = total();
        uint64_t normal = 0;
        std::string carried{};
        bool all = true;
        for (uint32_t i = 0; i < ss::CARRIED_KINDS; ++i) {
            normal += n1[i] - n0[i];
            const auto d = n2[i] - n1[i];
            carried += std::string(i != 0 ? ", " : "") + ss::CARRIED_NAMES[i] + " " + std::to_string(d);
            const bool used = i != 2 && i != 7 && i != 8;
            all = all && (used ? d >= 6 : d == 0);
        }
        std::printf("20 carried state: normal frames %llu (want 0); stage 20: %s\n", (unsigned long long)normal, carried.c_str());
        CHECK(normal == 0 && all, "20 carried-state counts");
    }
    bad += report_messages();
    // in the clip, alpha-0 pixels of the flagged quad's area are [250,350) x [150,350) in both eyes (outside the
    // clip nothing is drawn, inside it the replay keeps the unflagged quad); an unclipped replay would show it in [250,350)
    // inside the eye's area, a dropped frame cuts nothing
    {
        const auto tested0 = ss::g_dsv_totals[4].load();
        int ok = 0;
        Result last{};
        for (int i = 0; i < 6; ++i) {
            last = frame(14);
            ok += last.cut && last.px[0] == 100 * 200 && last.px[1] == 100 * 200;
        }
        const auto tested = ss::g_dsv_totals[4].load() - tested0;
        std::printf("21 stencil clipping (clear, mask, clipped unflagged + flagged): %d / 6 frames right (last cut %d, L %d, R %d, want %d), "
                    "stencil-testing draws replayed %llu (want 18)\n",
            ok, (int)last.cut, last.px[0], last.px[1], 100 * 200, (unsigned long long)tested);
        CHECK(ok == 6 && tested == 18, "21: %d / 6 frames, %llu replayed", ok, (unsigned long long)tested);
        frame(0);
    }
    bad += report_messages();

    // ---- 8. right eye 0.1 m to the right ----
    right_x = 0.1f;
    {
        frame(0);  // the mapping is read at present: one frame to settle
        const auto r = frame(0);
        const int wl = expect(0, 0, 1), wr = expect(1, -0.05f, 1);
        std::printf("8 right eye moved: cut %d, L %d (want %d), R %d (want ~%d)\n", (int)r.cut, r.px[0], wl, r.px[1], wr);
        CHECK(r.cut && close_to(r.px[0], wl, 2) && close_to(r.px[1], wr, 400), "moved right eye");
    }
    right_x = 0.0f;
    bad += report_messages();

    // ---- 9. AutoRes: new eye targets ----
    {
        Eyes old = eyes;
        eyes = make_eyes(1280, 720, 2);
        int transition_cut = 0, ok = 0;
        Result last{};
        for (int i = 0; i < 12; ++i) {
            last = frame(0);
            ok += last.cut && close_to(last.px[0], expect(0, 0, 1), 2) && close_to(last.px[1], expect(1, 0, 1), 2);
            transition_cut += last.cut && !(close_to(last.px[0], expect(0, 0, 1), 2) && close_to(last.px[1], expect(1, 0, 1), 2));
        }
        std::printf("9 AutoRes 1280x720: %d / 12 frames cut at the new scale, %d frames cut otherwise, last L %d (want %d) R %d (want %d)\n",
            ok, transition_cut, last.px[0], expect(0, 0, 1), last.px[1], expect(1, 0, 1));
        CHECK(ok >= 10 && transition_cut == 0, "AutoRes frames");
        wait_idle();
        for (int i = 0; i < 2; ++i) { old.cd[i]->Release(); old.copy[i]->Release(); }  // the game frees its old targets
        for (int i = 0; i < 20; ++i) { frame(0); }
        bad += report_messages();
    }

    // ---- 10. mode off -> on ----
    {
        pe::set_mode(false);
        int off_cut = 0;
        for (int i = 0; i < 5; ++i) { off_cut += frame(0).cut; }
        pe::set_mode(true);
        int warm = 0, after = 0;
        for (int i = 0; i < 60; ++i) { warm += frame(0).cut; }
        for (int i = 0; i < 10; ++i) {
            const auto r = frame(0);
            after += r.cut && close_to(r.px[0], expect(0, 0, 1), 2) && close_to(r.px[1], expect(1, 0, 1), 2);
        }
        std::printf("10 off -> on: cut while off %d, during warm-up %d, after %d / 10\n", off_cut, warm, after);
        CHECK(off_cut == 0 && warm == 0 && after >= 9, "mode off -> on");
        bad += report_messages();
    }

    // ---- 29. what is submitted follows the mode; an eye pair belongs to its own present; no mapping without a flat quad ----
    {
        const auto before = submitted_wrong;
        CHECK(frame(0).cut, "29a cut before");
        pe::set_mode(false);
        const bool at_once = !pe::frame();
        for (int i = 0; i < 5; ++i) { frame(0); }
        pe::set_mode(true);
        for (int i = 0; i < 70; ++i) { frame(0); }
        const auto wrong = submitted_wrong - before;
        std::printf("29a mode off while frames are cut: single UI at once %d, presents submitted wrong %d (want 0)\n", (int)at_once, wrong);
        CHECK(at_once && wrong == 0, "29a");

        int stale = 0, own = 0;
        for (int i = 0; i < 6; ++i) {
            CHECK(!frame(3).cut, "29b the frame without a complete replay");
            stale += frame(19).cut;  // no scene in it: only the last frame's pair could cut it
            own += frame(0).cut;
        }
        frame(3);
        pe::set_mode(false);
        frame(19);
        pe::set_mode(true);
        int stale_on = 0;
        for (int i = 0; i < 70; ++i) { stale_on += frame(19).cut; }
        std::printf("29b a pair of an earlier frame used: %d / 6, after off -> on %d / 70 (want 0), frames with their own pair cut %d / 6\n",
            stale, stale_on, own);
        CHECK(stale == 0 && stale_on == 0 && own == 6, "29b");

        CHECK(frame(0).cut, "29c cut before");
        flat_quad = false;
        int cylinder = 0;
        for (int i = 0; i < 6; ++i) { cylinder += frame(0).cut; }
        flat_quad = true;
        const bool again = frame(0).cut;
        std::printf("29c UI on a cylinder: cut %d / 6 (want 0), on a quad again %d\n", cylinder, (int)again);
        CHECK(cylinder == 0 && again, "29c");
        bad += report_messages();
    }

    // ---- 11. clears of the UI after the flagged draw: replayed in place, never skipped by the draw's predicate.
    // (0, 0, 0, 0) stays 0; the alpha-0 colour area is what the UI shows there (the flagged draw is gone under it), kept ----
    {
        ui_holes = true;
        int frames_ok = 0;
        Result last{};
        for (int i = 0; i < 10; ++i) {
            const auto r = frame(0);
            last = r;
            bool ok = r.cut;
            for (int e = 0; e < 2; ++e) {
                ok = ok && r.zero_nonzero[e] == 0 && r.colour_cut[e] == 0 && r.colour_kept[e] == 100 * 200;
            }
            frames_ok += ok;
        }
        ui_holes = false;
        std::printf("11 clears after the flagged draw: %d / 10 frames right | zero area non-zero px L %d R %d (want 0) | alpha-0 colour "
                    "area cut L %d R %d (want 0), kept L %d R %d (want 20000)\n", frames_ok, last.zero_nonzero[0], last.zero_nonzero[1],
            last.colour_cut[0], last.colour_cut[1], last.colour_kept[0], last.colour_kept[1]);
        CHECK(frames_ok == 10, "empty UI pixels: %d / 10 frames right", frames_ok);
        bad += report_messages();
    }

    // ---- 14 / 15. the replay's whole state, one list and two ----
    {
        const auto with = rich_picture(true), without = rich_picture(false);
        auto in_stencil = [&](int e, int x, int y) {
            const int sx = (int)std::floor(((x + 0.5f) / cur_w) * eyes.w);
            const int sy = (int)std::floor(((y + 0.5f) / cur_h) * eyes.h);
            const auto& st = eyes.st[e];
            return sx >= st.left && sx < st.right && sy >= st.top && sy < st.bottom;
        };
        auto check_rich = [&](const char* name, int mode) {
            int frames_ok = 0, worst = 0, changed = 0;
            for (int i = 0; i < 6; ++i) {
                const auto r = frame(mode);
                int bad_px = 0, diff = 0;
                for (int e = 0; e < 2 && r.cut; ++e) {
                    for (int y = 100; y < 460; ++y) for (int x = 100; x < 460; ++x) {
                        const bool st = in_stencil(e, x, y);
                        const auto& want = (st ? without : with)[size_t(y) * UI_W + x];
                        const uint8_t* got = r.img[e].data() + (size_t(y) * UI_W + x) * 4;
                        bool same = true;
                        for (int c = 0; c < 4; ++c) { same = same && std::abs((int)got[c] - (int)std::lround(want[c] * 255.0f)) <= 2; }
                        bad_px += !same;
                        diff += st && with[size_t(y) * UI_W + x] != without[size_t(y) * UI_W + x];
                    }
                }
                frames_ok += r.cut && bad_px == 0;
                worst = (std::max)(worst, bad_px);
                changed = diff;
            }
            std::printf("%s: %d / 6 frames match the CPU picture (worst frame %d wrong px; %d px of both eyes changed by the cut)\n", name,
                frames_ok, worst, changed);
            CHECK(frames_ok == 6 && changed > 1000, "%s", name);
            frame(0);
        };
        check_rich("14 one list: heaps, root table, root constants, blending, alpha-shaped / translucent / flag 0, viewport, scissor", 8);
        check_rich("15 the same over two lists", 9);
        bad += report_messages();
    }

    // ---- 16. UI resized (a new 2048x1152 UI resource): no wrong cut while the replay follows, then cut at the new size ----
    {
        ui = ui2;
        ui_rtv = ui_rtv2;
        cur_w = UI_W * 2;
        cur_h = UI_H * 2;
        qx0 = qy0 = 300;
        qx1 = qy1 = 700;
        const int wl = expect(0, 0, 1), wr = expect(1, 0, 1);
        int ok = 0, wrong = 0, first_ok = -1;
        for (int i = 0; i < 12; ++i) {
            const auto r = frame(0);
            const bool good = r.cut && close_to(r.px[0], wl, 4) && close_to(r.px[1], wr, 4);
            ok += good;
            wrong += r.cut && !good;
            if (good && first_ok < 0) { first_ok = i; }
        }
        std::printf("16 UI 2048x1152: %d / 12 frames cut at the new size (first at frame %d), %d cut otherwise (want L %d, R %d)\n", ok,
            first_ok, wrong, wl, wr);
        CHECK(wrong == 0 && ok >= 9 && first_ok >= 0 && ok == 12 - first_ok, "UI resize");
        ui = ui1;
        ui_rtv = ui_rtv1;
        cur_w = UI_W;
        cur_h = UI_H;
        qx0 = qy0 = 150;
        qx1 = qy1 = 350;
        for (int i = 0; i < 6; ++i) { frame(0); }
        const auto r = frame(0);
        CHECK(r.cut && close_to(r.px[0], want_l, 2) && close_to(r.px[1], want_r, 2), "UI back to 1024x576");
        bad += report_messages();
    }

    // ---- 22. the stencil the Slate pass reads is cleared for its draws and put back, nothing else is touched ----
    {
        const char* names[5]{"plain", "batched", "split", "stencil plane", "stencil plane, depth plane read"};
        for (read_kind = 0; read_kind < 5; ++read_kind) {
            int ok = 0;
            Planes p{};
            Result r{};
            for (int i = 0; i < 6; ++i) {
                r = frame(0);
                p = read_planes();
                ok += r.cut && close_to(r.px[0], expect(0, 0, 1), 2) && close_to(r.px[1], expect(1, 0, 1), 2) && p.st[1] == st_area(1) &&
                    p.st[0] == st_area(0) && p.depth == st_area(1);
            }
            std::printf("22 stencil clear, %s barrier: %d / 6 frames right | read stencil %d px (want %d), its depth %d (want %d), other "
                        "eye's stencil %d (want %d), cut L %d R %d\n", names[read_kind], ok, p.st[1], st_area(1), p.depth, st_area(1), p.st[0], st_area(0),
                r.px[0], r.px[1]);
            CHECK(ok == 6, "22 %s: %d / 6 frames", names[read_kind], ok);
            bad += report_messages();
        }
        read_kind = 0;
    }

    // ---- 23. a pixel shader that cuts with that stencil: the game's own UI target, mode off (one-eye cut) and on (whole) ----
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC vd{};
        vd.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
        vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        vd.Texture2D.MipLevels = 1;
        vd.Texture2D.PlaneSlice = 1;
        auto ch = srv_heap->GetCPUDescriptorHandleForHeapStart();
        ch.ptr += SIZE_T(2) * srv_inc;
        g_dev->CreateShaderResourceView(eyes.cd[1], &vd, ch);
        auto stencil_table = checker_table;
        stencil_table.ptr += UINT64(2) * srv_inc;
        keep_read = true;
        // stage 27: the engine's order. The HUD's list is recorded first, then the scene, and last a small list with the
        // barrier that readies the read target, submitted right before the HUD's.
        struct EngineOrder {
            D3D12_RESOURCE_STATES state{};
            int eye{1};
            bool own_batch{};  // the barrier list goes in an ExecuteCommandLists of its own
            bool back{};       // the target back to its write state by the game's next list of the batch, not after the frame
            bool own_barrier{};  // the barrier is in the HUD's own list: nothing of ours can go between them
        };
        auto cut_frame = [&](int& holes, const EngineOrder* e = nullptr, List* after = nullptr) {
            if (e == nullptr) { record_scene(true); }
            const int read_eye = e != nullptr ? e->eye : 1;
            const auto left_in = e != nullptr ? e->state : read_state;
            lb.reset();
            auto* l = lb.l;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            if (e != nullptr && e->own_barrier) {
                b.Transition = {eyes.cd[read_eye], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE, left_in};
                l->ResourceBarrier(1, &b);
            }
            b.Transition = {ui, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, ui_state, D3D12_RESOURCE_STATE_RENDER_TARGET};
            l->ResourceBarrier(1, &b);
            l->OMSetRenderTargets(1, &ui_rtv, FALSE, nullptr);
            const float zero4[4]{0, 0, 0, 0}, white[4]{1, 1, 1, 1};
            l->ClearRenderTargetView(ui_rtv, zero4, 0, nullptr);
            l->SetDescriptorHeaps(1, &srv_heap);
            bind(l, g_cut_pso);
            l->SetGraphicsRootSignature(ext_rs);
            l->SetGraphicsRootConstantBufferView(0, va + 512);
            l->SetGraphicsRootConstantBufferView(1, va + 512);
            l->SetGraphicsRootConstantBufferView(2, va + 0);
            l->SetGraphicsRoot32BitConstants(3, 4, white, 0);
            l->SetGraphicsRootDescriptorTable(4, stencil_table);
            const D3D12_VERTEX_BUFFER_VIEW vbv{va + 4096, 4 * 48, 48};
            const D3D12_INDEX_BUFFER_VIEW ibv{va + 8192, sizeof(idx), DXGI_FORMAT_R16_UINT};
            const D3D12_VIEWPORT vp{0, 0, (float)UI_W, (float)UI_H, 0, 1};
            const D3D12_RECT sc{0, 0, (LONG)UI_W, (LONG)UI_H};
            l->IASetVertexBuffers(0, 1, &vbv);
            l->IASetIndexBuffer(&ibv);
            l->RSSetViewports(1, &vp);
            l->RSSetScissorRects(1, &sc);
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            l->DrawIndexedInstanced(6, 1, 0, 0, 0);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            l->ResourceBarrier(1, &b);
            l->Close();
            if (e == nullptr) {
                game_execute({la.l, lb.l});
            } else {
                record_scene(false);
                D3D12_RESOURCE_BARRIER t{};
                t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                t.Transition = {eyes.cd[read_eye], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE, left_in};
                lb2.reset();
                lb2.l->ResourceBarrier(1, &t);
                lb2.l->Close();
                std::swap(t.Transition.StateBefore, t.Transition.StateAfter);
                game_execute({la.l});
                if (e->own_batch) { game_execute({lb2.l}); }
                std::vector<ID3D12GraphicsCommandList*> batch{lb.l};
                if (!e->own_batch && !e->own_barrier) { batch.insert(batch.begin(), lb2.l); }
                if (e->back) {
                    after->reset();
                    after->l->ResourceBarrier(1, &t);
                    after->l->Close();
                    batch.push_back(after->l);
                }
                game_execute(batch);
            }
            ++frames;
            const auto r = present();
            // the game's UI itself, and the stencil target back to its write state
            lr.reset();
            b.Transition = {ui, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, ui_state, D3D12_RESOURCE_STATE_COPY_SOURCE};
            lr.l->ResourceBarrier(1, &b);
            D3D12_TEXTURE_COPY_LOCATION d{rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            d.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, UI_W, UI_H, 1, UI_W * 4};
            D3D12_TEXTURE_COPY_LOCATION s{ui, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            lr.l->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            lr.l->ResourceBarrier(1, &b);
            b.Transition = {eyes.cd[read_eye], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, left_in, D3D12_RESOURCE_STATE_DEPTH_WRITE};
            if (e == nullptr || !e->back) { lr.l->ResourceBarrier(1, &b); }
            lr.l->Close();
            ID3D12CommandList* ls[]{lr.l};
            g_queue->ExecuteCommandLists(1, ls);
            wait_idle();
            uint8_t* px{};
            rb->Map(0, nullptr, (void**)&px);
            holes = 0;
            for (int y = 150; y < 350; ++y) for (int x = 150; x < 350; ++x) { holes += px[(size_t(y) * UI_W + x) * 4 + 3] == 0; }
            D3D12_RANGE none{0, 0};
            rb->Unmap(0, &none);
            return r;
        };
        const auto& st = eyes.st[1];
        const int own = (int)((std::max)(0L, (std::min)(350L, st.right) - (std::max)(150L, st.left)) *
            (std::max)(0L, (std::min)(350L, st.bottom) - (std::max)(150L, st.top)));
        int on_ok = 0, holes_on = -1, holes_off = -1;
        Result r{};
        for (int i = 0; i < 6; ++i) {
            r = cut_frame(holes_on);
            on_ok += holes_on == 0 && r.cut && close_to(r.px[0], expect(0, 0, 1), 2) && close_to(r.px[1], expect(1, 0, 1), 2);
        }
        pe::set_mode(false);
        cut_frame(holes_off);
        keep_read = false;
        std::printf("23 the game's own cut: mode on %d / 6 frames right (its UI has %d px cut, want 0; per eye L %d R %d), mode off its UI "
                    "has %d px cut (want %d)\n", on_ok, holes_on, r.px[0], r.px[1], holes_off, own);
        CHECK(on_ok == 6 && own > 0 && holes_off == own, "23 the game's own cut");
        bad += report_messages();
        pe::set_mode(true);
        for (int i = 0; i < 70; ++i) { frame(0); }
        CHECK(frame(0).cut, "23 mode back on");

        // ---- 27. the engine's order: the HUD's list recorded before the barrier list that is submitted in front of it ----
        {
            List lb3{};
            lb3.make();
            const auto with_depth = read_state | D3D12_RESOURCE_STATE_DEPTH_READ;
            const char* names[6]{"same state each frame", "another state each frame", "barrier list in an earlier batch",
                                 "put back by the next list, another state each frame", "another target each frame",
                                 "the barrier in the HUD's own list"};
            for (int kind = 0; kind < 6; ++kind) {
                int ok = 0, holes = -1;
                Planes p{};
                for (int i = 0; i < 6; ++i) {
                    EngineOrder e{};
                    e.state = (kind == 1 || kind == 3) && i % 2 != 0 ? read_state : with_depth;
                    e.own_batch = kind == 2;
                    e.back = kind == 3;
                    e.eye = kind == 4 ? i % 2 : 1;
                    e.own_barrier = kind == 5;
                    if (kind == 4) { g_dev->CreateShaderResourceView(eyes.cd[e.eye], &vd, ch); }
                    const auto r = cut_frame(holes, &e, &lb3);
                    p = read_planes();
                    // kind 4: the eye pair changes with the target, so only the game's UI and the stencils are looked at; kind 5:
                    // the game's own cut stays, and nothing else is touched
                    const bool hud = kind == 5 ? holes == own : holes == 0 && (kind == 4 || r.cut && close_to(r.px[0], expect(0, 0, 1), 2) && close_to(r.px[1], expect(1, 0, 1), 2));
                    ok += hud && p.st[0] == st_area(0) && p.st[1] == st_area(1) && p.depth == st_area(1) && pe::session_ok();
                }
                const char* why{};
                const bool alive = pe::session_ok(&why);
                std::printf("27 engine order, %s: %d / 6 frames right | its UI has %d px cut, stencil L %d (want %d) R %d (want %d), session %s\n",
                    names[kind], ok, holes, p.st[0], st_area(0), p.st[1], st_area(1), alive ? "ok" : why);
                CHECK(ok == 6, "27 %s: %d / 6 frames", names[kind], ok);
                bad += report_messages();
            }
            g_dev->CreateShaderResourceView(eyes.cd[1], &vd, ch);
            for (int i = 0; i < 6; ++i) { frame(0); }
        }

        // ---- 25. scene passes that read the same stencil around the HUD, in the same frame ----
        ID3D12PipelineState* probe_pso{};
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = ed;
            pd.VS = {cd_vs->GetBufferPointer(), cd_vs->GetBufferSize()};
            pd.InputLayout = {};
            pd.BlendState.RenderTarget[0].BlendEnable = FALSE;
            CHECK(SUCCEEDED(g_dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&probe_pso))), "25 probe pipeline");
            pe::on_graphics_pso_created(probe_pso, &pd);
        }
        D3D12_DESCRIPTOR_RANGE cr{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER cp[2]{};
        cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cp[0].DescriptorTable = {1, &cr};
        cp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        auto* count_rs = make_rs({2, cp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE});
        auto* count_cs = compile(GAME_HLSL, "count_cs", "cs_5_0");
        D3D12_COMPUTE_PIPELINE_STATE_DESC ccd{};
        ccd.pRootSignature = count_rs;
        ccd.CS = {count_cs->GetBufferPointer(), count_cs->GetBufferSize()};
        ID3D12PipelineState* count_pso{};
        CHECK(SUCCEEDED(g_dev->CreateComputePipelineState(&ccd, IID_PPV_ARGS(&count_pso))), "25 count pipeline");
        D3D12_HEAP_PROPERTIES chp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC cbd{};
        cbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        cbd.Width = 256;
        cbd.Height = cbd.DepthOrArraySize = cbd.MipLevels = 1;
        cbd.SampleDesc.Count = 1;
        cbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        cbd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ID3D12Resource* counter{};
        g_dev->CreateCommittedResource(&chp, D3D12_HEAP_FLAG_NONE, &cbd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&counter));
        D3D12_DESCRIPTOR_HEAP_DESC prh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
        ID3D12DescriptorHeap* probe_heap{};
        g_dev->CreateDescriptorHeap(&prh, IID_PPV_ARGS(&probe_heap));
        ID3D12Resource* probe_tex[3]{};
        D3D12_CPU_DESCRIPTOR_HANDLE probe_rtv[3]{};
        D3D12_CLEAR_VALUE pcv{DXGI_FORMAT_R8G8B8A8_UNORM};
        const UINT pw = eyes.w, ph = eyes.h, ppitch = (pw * 4 + 255) & ~255u;
        for (int i = 0; i < 3; ++i) {
            probe_tex[i] = texture(pw, ph, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &pcv);
            probe_rtv[i] = probe_heap->GetCPUDescriptorHandleForHeapStart();
            probe_rtv[i].ptr += SIZE_T(i) * g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            g_dev->CreateRenderTargetView(probe_tex[i], nullptr, probe_rtv[i]);
            pe::on_rtv_created(probe_tex[i], nullptr, probe_rtv[i]);
        }
        // alpha 0 where the pass saw a fighter
        auto probe = [&](ID3D12GraphicsCommandList* l, int i) {
            const float zero4[4]{0, 0, 0, 0}, white[4]{1, 1, 1, 1};
            l->OMSetRenderTargets(1, &probe_rtv[i], FALSE, nullptr);
            l->ClearRenderTargetView(probe_rtv[i], zero4, 0, nullptr);
            l->SetDescriptorHeaps(1, &srv_heap);
            bind(l, probe_pso);
            l->SetGraphicsRootSignature(ext_rs);
            l->SetGraphicsRoot32BitConstants(3, 4, white, 0);
            l->SetGraphicsRootDescriptorTable(4, stencil_table);
            const D3D12_VIEWPORT vp{0, 0, (float)pw, (float)ph, 0, 1};
            const D3D12_RECT sc{0, 0, (LONG)pw, (LONG)ph};
            l->RSSetViewports(1, &vp);
            l->RSSetScissorRects(1, &sc);
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            l->DrawInstanced(3, 1, 0, 0);
        };
        auto cd_barrier = [&](ID3D12GraphicsCommandList* l, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {eyes.cd[1], D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
            l->ResourceBarrier(1, &b);
        };
        auto ui_barrier = [&](ID3D12GraphicsCommandList* l, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {ui, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
            l->ResourceBarrier(1, &b);
        };
        auto hud_draw = [&](ID3D12GraphicsCommandList* l) {
            const float white[4]{1, 1, 1, 1};
            l->OMSetRenderTargets(1, &ui_rtv, FALSE, nullptr);
            l->SetDescriptorHeaps(1, &srv_heap);
            bind(l, g_cut_pso);
            l->SetGraphicsRootSignature(ext_rs);
            l->SetGraphicsRootConstantBufferView(0, va + 512);
            l->SetGraphicsRootConstantBufferView(1, va + 512);
            l->SetGraphicsRootConstantBufferView(2, va + 0);
            l->SetGraphicsRoot32BitConstants(3, 4, white, 0);
            l->SetGraphicsRootDescriptorTable(4, stencil_table);
            const D3D12_VERTEX_BUFFER_VIEW vbv{va + 4096, 4 * 48, 48};
            const D3D12_INDEX_BUFFER_VIEW ibv{va + 8192, sizeof(idx), DXGI_FORMAT_R16_UINT};
            const D3D12_VIEWPORT vp{0, 0, (float)UI_W, (float)UI_H, 0, 1};
            const D3D12_RECT sc{0, 0, (LONG)UI_W, (LONG)UI_H};
            l->IASetVertexBuffers(0, 1, &vbv);
            l->IASetIndexBuffer(&ibv);
            l->RSSetViewports(1, &vp);
            l->RSSetScissorRects(1, &sc);
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            l->DrawIndexedInstanced(6, 1, 0, 0, 0);
        };
        auto* prb = buffer(D3D12_HEAP_TYPE_READBACK, UINT64(ppitch) * ph * 3 + UINT64(UI_W) * 4 * UI_H + 256, D3D12_RESOURCE_STATE_COPY_DEST);
        keep_read = true;
        before_copy = [&](ID3D12GraphicsCommandList* l) {
            cd_barrier(l, D3D12_RESOURCE_STATE_DEPTH_WRITE, read_state);
            probe(l, 0);
            cd_barrier(l, read_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        };
        // the scene's work in other lists sees the game's stencil; inside the HUD's list (after a HUD draw, by a dispatch) it sees
        // it cleared: known, and counted in the log line "HUD lists"
        int ok25 = 0, seen[3]{}, ui_holes25 = -1;
        uint32_t cs_total = 0;
        for (int f = 0; f < 6; ++f) {
            record_scene(true);
            lb.reset();
            const float zero4[4]{0, 0, 0, 0};
            ui_barrier(lb.l, ui_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            lb.l->OMSetRenderTargets(1, &ui_rtv, FALSE, nullptr);
            lb.l->ClearRenderTargetView(ui_rtv, zero4, 0, nullptr);
            hud_draw(lb.l);
            probe(lb.l, 1);
            hud_draw(lb.l);
            lb.l->SetPipelineState(count_pso);
            lb.l->SetComputeRootSignature(count_rs);
            lb.l->SetComputeRootDescriptorTable(0, stencil_table);
            lb.l->SetComputeRootUnorderedAccessView(1, counter->GetGPUVirtualAddress());
            lb.l->Dispatch((pw + 7) / 8, (ph + 7) / 8, 1);
            ui_barrier(lb.l, D3D12_RESOURCE_STATE_RENDER_TARGET, ui_state);
            lb.l->Close();
            lb2.reset();
            probe(lb2.l, 2);
            lb2.l->Close();
            game_execute({la.l, lb.l, lb2.l});
            ++frames;
            const auto r = present();
            lr.reset();
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            for (int i = 0; i < 4; ++i) {
                auto* t = i < 3 ? probe_tex[i] : ui;
                const auto from = i < 3 ? D3D12_RESOURCE_STATE_RENDER_TARGET : ui_state;
                b.Transition = {t, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, D3D12_RESOURCE_STATE_COPY_SOURCE};
                lr.l->ResourceBarrier(1, &b);
                D3D12_TEXTURE_COPY_LOCATION d{prb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                d.PlacedFootprint.Offset = UINT64(ppitch) * ph * i;
                d.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, i < 3 ? pw : UI_W, i < 3 ? ph : UI_H, 1, i < 3 ? ppitch : UI_W * 4};
                D3D12_TEXTURE_COPY_LOCATION src{t, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                lr.l->CopyTextureRegion(&d, 0, 0, 0, &src, nullptr);
                std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                lr.l->ResourceBarrier(1, &b);
            }
            const UINT64 at_count = UINT64(ppitch) * ph * 3 + UINT64(UI_W) * 4 * UI_H;
            lr.l->CopyBufferRegion(prb, at_count, counter, 0, 4);
            cd_barrier(lr.l, read_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            lr.l->Close();
            ID3D12CommandList* ls[]{lr.l};
            g_queue->ExecuteCommandLists(1, ls);
            wait_idle();
            uint8_t* px{};
            prb->Map(0, nullptr, (void**)&px);
            for (int i = 0; i < 3; ++i) {
                seen[i] = 0;
                for (UINT y = 0; y < ph; ++y) for (UINT x = 0; x < pw; ++x) {
                    seen[i] += px[UINT64(ppitch) * (UINT64(ph) * i + y) + x * 4 + 3] == 0;
                }
            }
            ui_holes25 = 0;
            for (int y = 150; y < 350; ++y) for (int x = 150; x < 350; ++x) {
                ui_holes25 += px[UINT64(ppitch) * ph * 3 + (size_t(y) * UI_W + x) * 4 + 3] == 0;
            }
            const auto before = cs_total;
            std::memcpy(&cs_total, px + at_count, 4);
            D3D12_RANGE none{0, 0};
            prb->Unmap(0, &none);
            const int want = st_area(1);
            ok25 += seen[0] == want && seen[1] == 0 && seen[2] == want && cs_total == before && ui_holes25 == 0 && r.cut &&
                close_to(r.px[0], expect(0, 0, 1), 2) && close_to(r.px[1], expect(1, 0, 1), 2);
        }
        std::printf("25 scene reads of the HUD's stencil: %d / 6 frames right | fighter pixels seen before the copy %d, in a later list %d (want "
                    "%d each); inside the HUD's list after a HUD draw %d, by the dispatches %u (0 each: cleared there); the game's UI has %d px cut "
                    "(want 0)\n",
            ok25, seen[0], seen[2], st_area(1), seen[1], cs_total, ui_holes25);
        CHECK(ok25 == 6, "25 scene reads: %d / 6 frames", ok25);
        bad += report_messages();
        before_copy = nullptr;

        if (!gbv && !latch_child) {
            // GPU time from the end of the list before the HUD's to the start of the one behind it, mode on and off
            List lq0{}, lq1{};
            lq0.make();
            lq1.make();
            D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
            ID3D12QueryHeap* qh{};
            g_dev->CreateQueryHeap(&qd, IID_PPV_ARGS(&qh));
            auto* qb = buffer(D3D12_HEAP_TYPE_READBACK, 16, D3D12_RESOURCE_STATE_COPY_DEST);
            UINT64 freq{};
            g_queue->GetTimestampFrequency(&freq);
            const Eyes small_eyes = eyes;
            for (int size = 0; size < 2; ++size) {
                if (size == 1) {
                    eyes = make_eyes(3840, 2160, 5);
                    g_dev->CreateShaderResourceView(eyes.cd[1], &vd, ch);
                }
                double med[2]{};
                for (int on = 0; on < 2; ++on) {
                    pe::set_mode(on == 1);
                    std::vector<double> us{};
                    for (int f = 0; f < 140; ++f) {
                        record_scene(true);
                        lb.reset();
                        const float zero4[4]{0, 0, 0, 0};
                        ui_barrier(lb.l, ui_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
                        lb.l->OMSetRenderTargets(1, &ui_rtv, FALSE, nullptr);
                        lb.l->ClearRenderTargetView(ui_rtv, zero4, 0, nullptr);
                        hud_draw(lb.l);
                        ui_barrier(lb.l, D3D12_RESOURCE_STATE_RENDER_TARGET, ui_state);
                        lb.l->Close();
                        lq0.reset();
                        lq0.l->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, 0);
                        lq0.l->Close();
                        lq1.reset();
                        lq1.l->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, 1);
                        lq1.l->ResolveQueryData(qh, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, qb, 0);
                        lq1.l->Close();
                        game_execute({la.l, lq0.l, lb.l, lq1.l});
                        ++frames;
                        present();
                        lr.reset();
                        cd_barrier(lr.l, read_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
                        lr.l->Close();
                        ID3D12CommandList* ls[]{lr.l};
                        g_queue->ExecuteCommandLists(1, ls);
                        wait_idle();
                        UINT64* t{};
                        qb->Map(0, nullptr, (void**)&t);
                        if (f >= 80) { us.push_back(double(t[1] - t[0]) * 1e6 / double(freq)); }
                        D3D12_RANGE none{0, 0};
                        qb->Unmap(0, &none);
                    }
                    std::sort(us.begin(), us.end());
                    med[on] = us[us.size() / 2];
                }
                std::printf("25 GPU time of a list with one HUD draw at %ux%u per eye: mode on %.2f us, off %.2f us (median of 60)\n", eyes.w, eyes.h,
                    med[1], med[0]);
            }
            eyes = small_eyes;
            qh->Release();
            qb->Release();
        }
        keep_read = false;
        pe::set_mode(true);
        for (int i = 0; i < 70; ++i) { frame(0); }
        CHECK(frame(0).cut, "25 cut after");
        bad += report_messages();
    }

    // ---- 26. a tracked target's address holds another texture ----
    {
        const auto rd = eyes.cd[1]->GetDesc();
        D3D12_CLEAR_VALUE dc{DXGI_FORMAT_D32_FLOAT_S8X24_UINT};
        dc.DepthStencil = {1.0f, 0};
        D3D12_DESCRIPTOR_HEAP_DESC h26{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
        ID3D12DescriptorHeap* heap26{};
        g_dev->CreateDescriptorHeap(&h26, IID_PPV_ARGS(&heap26));
        auto* other = texture((UINT)rd.Width, rd.Height, rd.Format, rd.Flags, D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc);
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        g_dev->CreateDepthStencilView(other, &dv, heap26->GetCPUDescriptorHandleForHeapStart());
        const auto dsv26 = heap26->GetCPUDescriptorHandleForHeapStart();
        pe::on_dsv_created(other, dsv26);
        before_copy = [&](ID3D12GraphicsCommandList* l) {  // a custom depth pass into it: tracked, it still fits
            l->OMSetRenderTargets(0, nullptr, FALSE, &dsv26);
            bind(l, cd_pso);
        };
        frame(0);
        auto** slot = *reinterpret_cast<void***>(other) + 10;
        g_get_desc = *slot;
        g_desc_of = other;
        set_slot(slot, reinterpret_cast<void*>(&get_desc_other));
        CHECK(other->GetDesc().DepthOrArraySize == 2 && eyes.cd[1]->GetDesc().DepthOrArraySize == 1, "26 the other description");
        g_desc_asked = 0;
        before_copy = [&](ID3D12GraphicsCommandList* l) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {other, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE, read_state};
            l->ResourceBarrier(1, &b);
            std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
            l->ResourceBarrier(1, &b);
        };
        int ok = 0;
        for (int i = 0; i < 6; ++i) {
            const auto r = frame(0);
            ok += r.cut && close_to(r.px[0], expect(0, 0, 1), 2) && close_to(r.px[1], expect(1, 0, 1), 2) && pe::session_ok() && pe::mode_on();
        }
        before_copy = nullptr;
        set_slot(slot, g_get_desc);
        g_desc_of = nullptr;
        std::printf("26 another texture at a tracked target's address: %d / 6 frames cut, looked at %d time(s) (want 1: dropped), mode on %d, "
                    "session %s\n", ok, g_desc_asked, (int)pe::mode_on(), pe::session_ok() ? "ok" : "off");
        CHECK(ok == 6 && g_desc_asked == 1, "26 another texture: %d / 6 frames, looked at %d", ok, g_desc_asked);
        other->Release();
        heap26->Release();
        bad += report_messages();
    }

    // ---- 12. the crash latch across sessions: each case a child process of this exe on its own profile folder ----
    if (!latch_child) {
        std::string build{};
        {
            std::ifstream f{g_profile / "hud_cutout_per_eye_latch.txt"};
            std::string word{};
            f >> word;
            std::getline(f, build);
            if (!build.empty() && build.front() == ' ') { build.erase(0, 1); }
            // "pending <n> <build>" / "quit <n> <build>" (e.g. stage 2 still warming up): drop the count
            if (word != "ok" && word != "fault") {
                const auto sp = build.find(' ');
                if (sp != std::string::npos && sp > 0 && build.find_first_not_of("0123456789") == sp) { build.erase(0, sp + 1); }
            }
        }
        CHECK(!build.empty(), "no build id in the latch file");
        const auto exe = std::filesystem::absolute(argv[0]);
        int case_no = 0;

        // one child session: `frames` frames (60 of them warm-up), then "exit" (on_process_exit, as ExitProcess does) or
        // "kill" (the process just ends, as TerminateProcess); returns the frames it cut and the latch line after it
        auto child = [&](const std::filesystem::path& dir, int frames_n, const char* end, int& cut_frames, std::string& line) {
            const auto cmd = "\"" + exe.string() + "\" nogbv latch \"" + dir.string() + "\" " + std::to_string(frames_n) + " " + end;
            STARTUPINFOA si{sizeof(si)};
            PROCESS_INFORMATION pi{};
            std::vector<char> buf(cmd.begin(), cmd.end());
            buf.push_back('\0');
            cut_frames = -1;
            if (!CreateProcessA(nullptr, buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) { return; }
            WaitForSingleObject(pi.hProcess, 120000);
            DWORD code{};
            GetExitCodeProcess(pi.hProcess, &code);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            cut_frames = (int)code;
            std::ifstream f{dir / "hud_cutout_per_eye_latch.txt"};
            std::getline(f, line);
        };
        auto latch_case = [&](const char* name, const std::string& before, bool dump_after, int frames_n, const char* end,
                              bool want_cut, const std::string& want_line) {
            const auto dir = g_profile / ("latch-" + std::to_string(++case_no));
            std::filesystem::create_directories(dir);
            if (!before.empty()) { std::ofstream{dir / "hud_cutout_per_eye_latch.txt"} << before << "\n"; }
            if (dump_after) {
                Sleep(50);  // a later write time than the latch file
                std::ofstream{dir / "crash.dmp"} << "dump\n";
            }
            int cut_frames{};
            std::string line{};
            child(dir, frames_n, end, cut_frames, line);
            std::printf("12.%d %s: frames cut %d, latch now '%s'\n", case_no, name, cut_frames, line.c_str());
            CHECK(cut_frames >= 0 && (cut_frames > 0) == want_cut && line == want_line, "latch case %s (want cut %d, latch '%s')",
                name, (int)want_cut, want_line.c_str());
        };

        const auto B = build;
        // a clean quit during warm-up: "quit 0", nothing blamed
        latch_case("clean quit while armed", "", false, 30, "exit", false, "quit 0 " + B);
        // the next launch after a quit arms with the same count and clears normally
        latch_case("after a quit", "quit 0 " + B, false, 600, "exit", true, "ok " + B);
        // killed while armed: "pending 0" stays (the child's own line)
        latch_case("killed while armed", "", false, 30, "kill", false, "pending 0 " + B);
        // one ending without exit or evidence: one more try ("pending 1"), and it clears
        latch_case("one unexplained ending", "pending 0 " + B, false, 600, "exit", true, "ok " + B);
        // the second: off for this build, the line left as it was
        latch_case("two unexplained endings", "pending 1 " + B, false, 600, "exit", false, "pending 1 " + B);
        // crash evidence (crash.dmp after the latch): off at once
        latch_case("crash dump after the latch", "pending 0 " + B, true, 600, "exit", false, "pending 0 " + B);
        // a recorded GPU fault: off
        latch_case("fault", "fault " + B, false, 600, "exit", false, "fault " + B);
        // another build's lines (old format too) do not count
        latch_case("another build's pending", "pending 1 Jan  1 2026 00:00:00", false, 600, "exit", true, "ok " + B);
        latch_case("old format pending", "pending " + B, false, 600, "exit", true, "ok " + B);
        // killed in the menus, before any clear or per-eye pass: nothing to blame; an earlier unexplained ending stays counted
        // and the next launch does not count this one too
        latch_case("killed in the menus", "", false, 90, "menu-kill", false, "");
        latch_case("killed in the menus after an unexplained ending", "pending 0 " + B, false, 90, "menu-kill", false, "quit 1 " + B);
        latch_case("killed in the menus after a quit", "quit 1 " + B, false, 90, "menu-kill", false, "quit 1 " + B);
        // already ok: stays ok, exit writes nothing
        latch_case("ok", "ok " + B, false, 600, "exit", true, "ok " + B);
    }

    // ---- 13 flag pixel shaders from their reflection; the $Globals root index from the root signature ----
    if (!latch_child) {
        namespace dx = hud_cutout_dxil;
        const auto dir = std::filesystem::path{argv[0]}.parent_path();
        auto load = [&](const std::string& name) {
            std::ifstream f{dir / name, std::ios::binary};
            return std::vector<uint8_t>{std::istreambuf_iterator<char>{f}, {}};
        };

        struct Case {
            const char* file;
            dx::Verdict want;
            uint32_t offset;
        };
        const Case cases[]{
            {"reflect-flag116.cso", dx::Verdict::flag, 116},
            {"reflect-OFF68.cso", dx::Verdict::flag, 68},
            {"reflect-FLOAT_FLAG.cso", dx::Verdict::field_not_uint, 0},
            {"reflect-RENAMED.cso", dx::Verdict::no_field, 0},
            {"reflect-NO_STENCIL.cso", dx::Verdict::no_stencil_srv, 0},
            {"reflect-FLOAT_STENCIL.cso", dx::Verdict::no_stencil_srv, 0},
            {"reflect-OTHER_B0.cso", dx::Verdict::no_field, 0},
        };

        for (const auto& c : cases) {
            const auto b = load(c.file);
            const auto r = dx::read_flag_shader(b.data(), b.size());
            std::printf("13 %s (%zu bytes): %s, offset %u, from %s\n", c.file, b.size(), dx::to_string(r.verdict), r.offset,
                r.from_stat ? "STAT" : "DXIL");
            CHECK(!b.empty() && r.verdict == c.want && r.offset == c.offset, "13 %s: want '%s' at %u", c.file, dx::to_string(c.want), c.offset);
        }

        {
            const auto r = dx::read_flag_shader(slate_ps->GetBufferPointer(), slate_ps->GetBufferSize());
            CHECK(r.verdict == dx::Verdict::not_dxil, "13 fxc bytecode: want 'not a DXIL container', got '%s'", dx::to_string(r.verdict));
        }

        // malformed input: every truncation (an exact-size heap copy) is rejected; random changes never crash
        const auto good = load("reflect-flag116.cso");
        int trunc_taken = 0, flips_taken = 0;

        for (size_t len = 0; len < good.size(); ++len) {
            std::vector<uint8_t> c(good.begin(), good.begin() + len);
            trunc_taken += dx::read_flag_shader(c.data(), c.size()).verdict == dx::Verdict::flag ? 1 : 0;
        }

        uint64_t seed = 0x243F6A8885A308D3ull;
        auto rnd = [&] { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; };

        for (int i = 0; i < 3000 && !good.empty(); ++i) {
            auto c = good;

            for (int k = 0, n = 1 + (int)(rnd() % 8); k < n; ++k) {
                c[rnd() % c.size()] ^= (uint8_t)(1u + rnd() % 255);
            }

            flips_taken += dx::read_flag_shader(c.data(), c.size()).verdict == dx::Verdict::flag ? 1 : 0;
        }

        std::printf("13 malformed: %zu truncations, taken %d; 3000 random changes read, taken %d\n", good.size(), trunc_taken, flips_taken);
        CHECK(trunc_taken == 0, "13 a truncated shader was taken as a flag shader");

        // pipelines on a root signature as the game's (CBV b1, b2, b0 = $Globals at 2, the SRVs in a table, a static sampler)
        const auto vs = load("reflect-vs.cso");
        D3D12_DESCRIPTOR_RANGE srv{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
        D3D12_STATIC_SAMPLER_DESC smp{};
        smp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        smp.AddressU = smp.AddressV = smp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        smp.MaxLOD = D3D12_FLOAT32_MAX;
        smp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_PARAMETER pa[4]{};
        for (UINT i = 0; i < 3; ++i) {
            pa[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            pa[i].Descriptor.ShaderRegister = (i + 1) % 3;
            pa[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }
        pa[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        pa[3].DescriptorTable = {1, &srv};
        pa[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        auto* rs13 = make_rs({4, pa, 1, &smp, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT});
        CHECK(rs13 != nullptr, "13 root signature");

        const D3D12_INPUT_ELEMENT_DESC il13[]{{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
        const D3D12_INPUT_ELEMENT_DESC il13_other[]{{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC gd{};
        gd.pRootSignature = rs13;
        gd.VS = {vs.data(), vs.size()};
        gd.PS = {good.data(), good.size()};
        gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gd.SampleMask = UINT_MAX;
        gd.RasterizerState = cdd.RasterizerState;
        gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gd.NumRenderTargets = 1;
        gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        gd.SampleDesc.Count = 1;

        auto info_of = [](ID3D12PipelineState* pso, ss::PsoInfo& out) {
            std::shared_lock _{ss::g_pso_mutex};
            const auto it = ss::g_psos.find(pso);
            if (it == ss::g_psos.end()) { return false; }
            out = it->second;
            return true;
        };

        // 0: the FSlateVertex layout (taken)    1: Position at 0 (not a Slate candidate: not read, not taken)
        ID3D12PipelineState* psos[2]{};
        for (int i = 0; i < 2; ++i) {
            gd.InputLayout = i == 0 ? D3D12_INPUT_LAYOUT_DESC{il13, 1} : D3D12_INPUT_LAYOUT_DESC{il13_other, 1};
            CHECK(SUCCEEDED(g_dev->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&psos[i]))), "13 pipeline %d", i);
            pe::on_graphics_pso_created(psos[i], &gd);
        }

        ss::PsoInfo info{};
        CHECK(info_of(psos[0], info) && info.offset == 116 && info.pos_offset == 24, "13 Slate-layout pipeline: taken, offset 116");
        CHECK(!info_of(psos[1], info), "13 pipeline without the FSlateVertex layout: not taken");

        // the same through a pipeline state stream (CreatePipelineState), OFF68 shader
        const auto ps68 = load("reflect-OFF68.cso");
        struct alignas(void*) SubRs { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE}; ID3D12RootSignature* v{}; };
        struct alignas(void*) SubBc { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{}; D3D12_SHADER_BYTECODE v{}; };
        struct alignas(void*) SubIl { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT}; D3D12_INPUT_LAYOUT_DESC v{}; };
        struct alignas(void*) SubTopo { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY}; D3D12_PRIMITIVE_TOPOLOGY_TYPE v{}; };
        struct alignas(void*) SubRts { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS}; D3D12_RT_FORMAT_ARRAY v{}; };
        struct alignas(void*) SubDs { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE t{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL}; D3D12_DEPTH_STENCIL_DESC v{}; };
        struct Stream { SubRs rs; SubBc vs; SubBc ps; SubIl il; SubTopo topo; SubRts rts; SubDs ds; } st{};
        st.rs.v = rs13;
        st.vs.t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS;
        st.vs.v = {vs.data(), vs.size()};
        st.ps.t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS;
        st.ps.v = {ps68.data(), ps68.size()};
        st.il.v = {il13, 1};
        st.topo.v = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        st.rts.v.NumRenderTargets = 1;
        st.rts.v.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        st.ds.v.DepthEnable = FALSE;
        st.ds.v.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        const D3D12_PIPELINE_STATE_STREAM_DESC sdesc{sizeof(st), &st};
        ID3D12PipelineState* spso{};
        CHECK(SUCCEEDED(g_dev->CreatePipelineState(&sdesc, IID_PPV_ARGS(&spso))), "13 stream pipeline");
        pe::on_stream_pso_created(spso, &sdesc);
        CHECK(info_of(spso, info) && info.offset == 68, "13 stream pipeline: taken, offset 68");

        {
            std::scoped_lock _{ss::g_ps_mutex};
            const auto& s = ss::g_ps_stats;
            std::printf("13 summary: flag %llu (116: %llu, 68: %llu), not flag %llu, reading %.2f ms in total\n", (unsigned long long)s.flag,
                (unsigned long long)s.flag_116, (unsigned long long)s.flag_68, (unsigned long long)s.rejected, s.parse_ms);
            // flag: the 116 and 68 shaders; not flag: the three fxc Slate pixel shaders (stages 1, 14 and 23; the
            // other-layout pipeline is never read)
            CHECK(s.flag == 2 && s.flag_116 == 1 && s.flag_68 == 1 && s.rejected == 3, "13 summary counts");
        }

        for (auto* p : psos) { if (p != nullptr) { p->Release(); } }
        if (spso != nullptr) { spso->Release(); }
        if (rs13 != nullptr) { rs13->Release(); }
        bad += report_messages();
    }

    // ---- 18. hook cost (no debug layer only): ns per hooked state call while recording, mode on against mode off ----
    if (!gbv && !latch_child) {
        D3D12_VERTEX_BUFFER_VIEW vbv{va + 4096, 4 * 48, 48};
        D3D12_INDEX_BUFFER_VIEW ibv{va + 8192, sizeof(idx), DXGI_FORMAT_R16_UINT};
        const D3D12_VIEWPORT vp{0, 0, (float)UI_W, (float)UI_H, 0, 1};
        const D3D12_RECT sc{0, 0, (LONG)UI_W, (LONG)UI_H};
        const float c4[4]{1, 1, 1, 1};
        constexpr int ITER = 20000, CALLS = 16;  // a root signature change twice per iteration
        auto bench = [&] {
            lb.reset();
            auto* l = lb.l;
            l->SetDescriptorHeaps(1, &srv_heap);
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < ITER; ++i) {
                l->SetPipelineState(plain_ext_pso);
                l->SetGraphicsRootSignature(slate_rs);
                l->SetGraphicsRootConstantBufferView(0, va + 512);
                l->SetGraphicsRootConstantBufferView(1, va + 512);
                l->SetGraphicsRootConstantBufferView(2, va + 0);
                l->SetGraphicsRootSignature(ext_rs);
                l->SetGraphicsRootConstantBufferView(0, va + 512);
                l->SetGraphicsRootConstantBufferView(1, va + 512);
                l->SetGraphicsRootConstantBufferView(2, va + 256);
                l->SetGraphicsRoot32BitConstants(3, 4, c4, 0);
                l->SetGraphicsRootDescriptorTable(4, solid_table);
                l->IASetVertexBuffers(0, 1, &vbv);
                l->IASetIndexBuffer(&ibv);
                l->RSSetViewports(1, &vp);
                l->RSSetScissorRects(1, &sc);
                l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            }
            const auto t1 = std::chrono::steady_clock::now();
            l->Close();
            return std::chrono::duration<double, std::nano>(t1 - t0).count() / (double(ITER) * CALLS);
        };
        // the same calls straight to D3D12's originals (no detour): the driver's own cost
        auto bench_raw = [&] {
            using F0 = void(WINAPI*)(ID3D12GraphicsCommandList*, ID3D12RootSignature*);
            using F1 = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
            using F2 = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT);
            using F3 = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
            using F4 = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
            using F5 = void(WINAPI*)(ID3D12GraphicsCommandList*, const D3D12_INDEX_BUFFER_VIEW*);
            using F6 = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
            using F7 = void(WINAPI*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*);
            using F8 = void(WINAPI*)(ID3D12GraphicsCommandList*, D3D12_PRIMITIVE_TOPOLOGY);
            lb.reset();
            auto* l = lb.l;
            l->SetDescriptorHeaps(1, &srv_heap);
            const auto rs_fn = reinterpret_cast<F0>(raw_vt[30]);  // SET_GRAPHICS_ROOT_SIGNATURE
            const auto cbv_fn = reinterpret_cast<F1>(raw_vt[38]);  // SET_GRAPHICS_ROOT_CBV
            const auto k_fn = reinterpret_cast<F2>(raw_vt[36]);  // SET_GRAPHICS_ROOT_32BIT_CONSTANTS
            const auto t_fn = reinterpret_cast<F3>(raw_vt[32]);  // SET_GRAPHICS_ROOT_DESCRIPTOR_TABLE
            const auto vb_fn = reinterpret_cast<F4>(raw_vt[44]);  // IA_SET_VERTEX_BUFFERS
            const auto ib_fn = reinterpret_cast<F5>(raw_vt[43]);  // IA_SET_INDEX_BUFFER
            const auto vp_fn = reinterpret_cast<F6>(raw_vt[21]);  // RS_SET_VIEWPORTS
            const auto sc_fn = reinterpret_cast<F7>(raw_vt[22]);  // RS_SET_SCISSOR_RECTS
            const auto tp_fn = reinterpret_cast<F8>(raw_vt[20]);  // IA_SET_PRIMITIVE_TOPOLOGY
            if (rs_fn == nullptr || cbv_fn == nullptr || k_fn == nullptr || t_fn == nullptr || vb_fn == nullptr || ib_fn == nullptr ||
                vp_fn == nullptr || sc_fn == nullptr || tp_fn == nullptr) {
                l->Close();
                return -1.0;
            }
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < ITER; ++i) {
                l->SetPipelineState(plain_ext_pso);  // not hooked by the per-eye hooks
                rs_fn(l, slate_rs);
                cbv_fn(l, 0, va + 512);
                cbv_fn(l, 1, va + 512);
                cbv_fn(l, 2, va + 0);
                rs_fn(l, ext_rs);
                cbv_fn(l, 0, va + 512);
                cbv_fn(l, 1, va + 512);
                cbv_fn(l, 2, va + 256);
                k_fn(l, 3, 4, c4, 0);
                t_fn(l, 4, solid_table);
                vb_fn(l, 0, 1, &vbv);
                ib_fn(l, &ibv);
                vp_fn(l, 1, &vp);
                sc_fn(l, 1, &sc);
                tp_fn(l, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            }
            const auto t1 = std::chrono::steady_clock::now();
            l->Close();
            return std::chrono::duration<double, std::nano>(t1 - t0).count() / (double(ITER) * CALLS);
        };
        bench();  // warm
        double on = 1e9, off = 1e9, raw = 1e9;
        for (int k = 0; k < 3; ++k) { on = (std::min)(on, bench()); }
        pe::set_mode(false);
        for (int k = 0; k < 3; ++k) { off = (std::min)(off, bench()); }
        for (int k = 0; k < 3; ++k) { raw = (std::min)(raw, bench_raw()); }
        std::printf("18 hook cost: %.1f ns per state call with the capture on, %.1f ns with the mode off (%d calls per run, best of 3)\n", on, off,
            ITER * CALLS);
        std::printf("18 split: the D3D12 calls alone (originals, no detour) %.1f ns; the detour with the mode off adds %.1f ns, the capture "
                    "%.1f ns more\n",
            raw, off - raw, on - off);
        CHECK(raw > 0, "18 originals found");
        // a per-call steady_clock timer (two steady_clock reads and a fetch_add on one shared atomic), alone on one
        // thread (uncontended: a lower bound), to compare with
        std::atomic<uint64_t> shared{0};
        double old_timer = 1e9;
        for (int k = 0; k < 3; ++k) {
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < ITER * CALLS; ++i) {
                const auto a = std::chrono::steady_clock::now();
                shared.fetch_add((uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - a).count(),
                    std::memory_order_relaxed);
            }
            const auto t1 = std::chrono::steady_clock::now();
            old_timer = (std::min)(old_timer, std::chrono::duration<double, std::nano>(t1 - t0).count() / (double(ITER) * CALLS));
        }
        std::printf("18 a steady_clock timer alone: %.1f ns per call (uncontended)\n", old_timer);
    }

    CHECK(submitted_wrong == 0, "29a submitted as eye copies without them, or not with them: %d frames", submitted_wrong);
    const auto removed = g_dev->GetDeviceRemovedReason();
    CHECK(removed == S_OK, "device removed 0x%08x", (unsigned)removed);
    const char* why = nullptr;
    CHECK(pe::session_ok(&why), "session failed: %s", why ? why : "?");

    // ---- 24. (last: the session stays failed) marked HUD draws, no stencil read to clear ----
    {
        pe::set_mode(true);
        for (int i = 0; i < 70; ++i) { frame(0); }
        CHECK(frame(0).cut, "24 cut before");
        read_stencil = false;
        int until = 0;
        while (until < 400 && pe::session_ok()) { frame(0); ++until; }
        read_stencil = true;
        const bool ok = pe::session_ok(&why);
        int cut = 0, kept = 0;
        for (int i = 0; i < 6; ++i) {
            cut += frame(0).cut;
            kept += read_planes().st[1] == st_area(1);
        }
        std::printf("24 no stencil read: session off after %d frames (want 300 to 310; %s), then cut %d / 6 (want 0), stencil kept %d / 6\n",
            until, why ? why : "?", cut, kept);
        CHECK(!ok && until >= 300 && until <= 310 && cut == 0 && kept == 6, "24 no stencil read");
        bad += report_messages();
    }
    std::printf("frames %d, debug-layer warnings/errors: %d, check failures: %d\n", frames, bad, g_fail);
    std::printf("%s\n", bad == 0 && g_fail == 0 ? "REPRO PASS" : "REPRO FAIL");
    return bad == 0 && g_fail == 0 ? 0 : 1;
}
