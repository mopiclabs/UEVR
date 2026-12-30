#pragma once

// HUD character cut-outs "Cut out for each eye" (VR_GameHUDCharacterCutouts 3; TEKKEN 8, which has
// polaris.UICharacterPriority). The game cuts its HUD where the custom stencil shows a fighter, for the elements it
// marks. In VR the stencil is one eye's and the HUD is one quad seen by both eyes, so a single cut is right for at most
// one eye. Here each eye gets its own copy of the UI, cut where THAT eye sees a fighter and only inside the elements the
// game marked this frame:
//  1. the game's own cut is turned off by clearing the stencil plane it reads while the HUD's list runs: at
//     ExecuteCommandLists, the only place where the order the GPU runs the lists in (and so the target and its state) is
//     known, a list with marked HUD draws is submitted between two of ours, which save and clear the plane and put it back.
//     No other list sees the cleared stencil; other work inside that list does (counted in the log).
//     polaris.UICharacterPriority stays as the game set it (so its per-element marks stay). A list whose target or state
//     is not known, or that uses the target itself, is submitted as it is: that frame shows the game's own cut. Only
//     marked elements for many frames in a row with no clear hide the cut-outs for the session (scan::own_cut_on());
//  2. the marked elements' rectangles are built on the GPU at each Slate list's Close (HudCutoutSlateScan.hpp);
//  3. each eye's custom stencil is copied (stencil plane only) right behind the game's own copy of that eye's custom depth
//     target, in the game's list. The eye pair is identified per frame: right = the target the Slate pass reads (its
//     stencil plane goes DEPTH_WRITE -> shader resource), left = the only other copied target of the same size with
//     custom depth drawn that frame; anything else (none, two or more, size change) is not a pair;
//  4. at present, one pass per eye writes that eye's UI copy, cleared where its stencil (through its mapping HUD uv ->
//     eye uv, from the UI quad as composited and that eye's view) shows a fighter inside a marked rectangle; the two
//     copies go to the UI / UI_RIGHT swapchains and are submitted as left / right eye quads.
//
// Any frame without everything in place (no pair, a split or incomplete Slate frame, no mapping yet, the pass not built
// yet, a size or format change, AutoRes changing the eye size) is not cut: the single UI copy is submitted as usual and
// the HUD is whole (as "Hide"). Conditions that make that permanent hide the cut-outs for the session (session_ok()).
// Every cause has one counter; one log line every 10 s while the mode is on.
//
// The Mopic XR runtime draws the UI at the screen's depth, wherever the app put it, and that depth moves (auto-convergence).
// It says neither the depth nor the size it draws the quad at, but both follow from the two eyes' views (place_quad): UEVR
// puts the quad at that depth itself, so nothing is left for the runtime to move and the cut stays on the fighter. How
// another runtime shows a quad is not known, so there the mode is "Hide".
//
// UEVR's UI distance stays in force (in every game, whatever the cut-outs are set to): the UI stands at the screen's distance x
// UI distance / default, so at the default it is on the screen, and at any other as far from it as with a screen that does
// not move. The runtime would bring such a quad to the screen, so it goes out as two, one for each eye: each is scaled about
// its eye until it stands on the screen. That eye sees the same picture, and the runtime has nothing to move.
//
// ASSUMPTION: the views are FOV_MARGIN larger than the screen, both sides together, and the runtime fits a quad that spans
// 1 m at 1 m to the screen's height. At rest the screen is at UEVR's default UI distance.

#include <cstdint>
#include <vector>

#include <d3d12.h>

struct XrCompositionLayerBaseHeader;
struct XrCompositionLayerQuad;
namespace runtimes {
struct OpenXR;
}
namespace vrmod {
struct UILayerPoseBasis;
}

namespace hud_cutout_per_eye {
constexpr float FOV_MARGIN = 0.04f;

// Game thread (CVarManager, every 0.5 s): whether the mode is on now. The first time it turns on, the command list hooks
// it needs are installed (never before: other games and modes pay nothing).
void set_mode(bool on);
bool mode_on();

// False once something makes the mode unusable for the session (hooks, latch, the pass could not be made); the caller
// then hides the cut-outs. `why` gets a short reason.
bool session_ok(const char** why = nullptr);

// DllMain, DLL_PROCESS_DETACH through ExitProcess (the game quit cleanly): a crash latch still armed for this build
// becomes "quit", so a clean quit before the latch cleared is not taken for a crash. Lock-free (loader lock held).
void on_process_exit();

// The process is TEKKEN 8's (full game and demo both run Polaris-Win64-Shipping.exe), decided once from the exe name
// (logged once). Outside it D3D12Hook skips every call below and set_mode(true) fails the session (the cut-outs are
// hidden), so other games pay one static bool per hooked call; CVarManager does not look for polaris.UICharacterPriority
// there either.
bool in_game();

// D3D12 hooks, fed only in_game() (cheap): pipeline creation (custom depth pipelines, Slate flag pixel shaders, every pipeline
// made after injection), depth-stencil views.
void on_graphics_pso_created(ID3D12PipelineState* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc);
void on_stream_pso_created(ID3D12PipelineState* pso, const D3D12_PIPELINE_STATE_STREAM_DESC* desc);
void on_dsv_created(ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE handle);
// Render target views, to tell the UI target's apart.
void on_rtv_created(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle);
// While the mode is on: SetPipelineState with the game's pipeline, and the game's submissions.
void on_pso_bound(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso);
// The game's submissions, while the mode is on: submits the lists itself through `original`, ours around the HUD's.
using ExecuteFn = void(WINAPI*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
void execute(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* lists, ExecuteFn original);

// OpenXR's layouts: XrPosef, and an XrView's pose and field of view (left, right, up, down; radians).
struct Pose {
    float q[4]{0.0f, 0.0f, 0.0f, 1.0f};
    float p[3]{};
};
struct Eye {
    Pose pose{};
    float fov[4]{};
};
struct Quad {
    Pose pose{};
    float size[2]{};
    bool view_space{};  // the pose is relative to the head, else in the space of the head and the eyes
};

// Overlay (present thread, the UI quad's generation), while mode_on() or with a `share` (UI distance / default) other than 1:
// moves the quad to the screen plane x share, along the line from the head and scaled with it, so it looks as large as before.
// `eye`: 0 the left eye's quad, 1 the right eye's (after the left), -1 one for both. For the left and for both the plane is
// taken from the eyes and the quad noted for the cut. With a share other than 1 an eye's own quad then goes on to the plane
// itself (to_plane_for_eye). The eyes and the head: those the submitted frame was drawn for.
void place_quad(Quad& quad, const Pose& head, const Eye (&eyes)[2], int eye, float share);
// place_quad for the UI layer as it is about to be submitted, with the views and the head of the frame it goes out with.
// Nothing while the mode is off and the UI distance is the default, nor outside a Mopic XR session. With another UI distance a
// quad for both eyes is also placed for each eye, for the exchange at the submission (UiQuadPerEye.hpp).
// In mods/MopicVR.cpp, as add_quads: this file's own code stays free of OpenXR (the repro builds it alone).
void place_layer(runtimes::OpenXR& xr, XrCompositionLayerQuad& layer, bool view_space, float share);
// The frame's UI as a quad for each eye, its two cut copies, added to the layers. False: not cut, nothing added.
bool add_quads(std::vector<XrCompositionLayerBaseHeader*>& layers, bool right_acquired, const vrmod::UILayerPoseBasis* pose_basis);

// The same place when the UI goes out as anything but a flat quad (a cylinder): no mapping, so nothing is cut until the next
// noted quad.
void note_no_quad();

// place_quad's parts, without its state (for it and the repro's "plane" test).
// The distance from the eyes at which their two images meet, which is the screen's; `last` where the eyes give none (both at
// one point: no 3D). The margin is the same for both eyes and cancels.
float plane_distance(const Eye (&eyes)[2], float last);
// Moves the quad to that distance x share; by less than 0.1 %, or with no distance (0), it stays as it is, and `exact` is set
// when it stands there. Until then a quad 1 + FOV_MARGIN times as far stays too: on Mopic XR up to 0.1.7 that is its place.
// False: it stayed.
bool to_plane(Quad& quad, const Pose& head, const Eye (&eyes)[2], float distance, float share, bool& exact);
// Then, for a quad only eyes[eye] sees: scales it about that eye until its middle stands at that distance. The eye sees the
// same picture. False: it stayed.
bool to_plane_for_eye(Quad& quad, const Pose& head, const Eye (&eyes)[2], int eye, float distance);
// HUD uv -> eye uv for the quad as the runtime draws it, {A_Rx, B_Rx, A_Ry, B_Ry, A_Lx, B_Lx, A_Ly, B_Ly}.
bool map_quad(const Quad& quad, const Pose& head, const Eye (&eyes)[2], float map[8]);

// Present thread, UEVR's UI copy (UI render target in NPSR|PSR), at every present while mode_on(): renders the two eye copies on UEVR's own list on the
// game's queue. True: *left / *right are ready (NPSR|PSR) for the UI / UI_RIGHT copies and the frame is submitted as
// left / right eye quads (frame()). False: the caller does the usual single UI copy (uncut).
bool render(ID3D12CommandQueue* queue, ID3D12Resource* ui, ID3D12Resource** left, ID3D12Resource** right);
// The last render() returned true and the mode is still on.
bool frame();
}
