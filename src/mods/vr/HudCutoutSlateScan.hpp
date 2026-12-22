#pragma once

// HUD character cut-outs "Cut out for each eye" (mods/vr/HudCutoutPerEye.hpp), part 1: which UI pixels the game wants
// cut this frame.
//
// TEKKEN 8's Slate pixel shaders cut the HUD where the custom stencil is set, but only for the elements the game marks:
// a per-draw word in the pixel shader's $Globals. Which pixel shaders those are, and the word's byte offset (116, or 68
// in 3 of the demo's 106), is read from each shader's own reflection when its pipeline is made (HudCutoutDxilReflect.hpp:
// a uint bEnableCustomStencil in the b0 cbuffer and a uint *CustomStencilTexture SRV), only for pipelines with the
// FSlateVertex input layout; $Globals is root CBV 2 (measured; the Slate root signatures predate injection). The game writes its constants before UEVR could read them on the CPU (its upload pages are
// mapped before injection), so they are read on the GPU: at the Close of every command list that drew with one of
// those pixel shaders, one 1-thread compute dispatch per such draw is appended. It reads the flag word from the draw's
// own root CBV; for a flagged draw it walks the draw's own index / vertex view (reads stay inside them) for its screen
// bounds, clips them by the draw's scissor and appends the rectangle to this frame's slot of a buffer of ours.
//
// Frame slots: slot f % SLOTS holds {count, tag f} and up to MAX_RECTS int4 rects (UI target pixels, half-open). The
// first Slate list closed in frame f also resets the slot. Each list carries the tag it was closed with; at
// ExecuteCommandLists the tags of the game's Slate lists are collected in queue order, and the per-eye pass of the
// next present uses a tag only when (frame_tag()):
//  - exactly one tag was submitted since the last present, and the first list submitted with it is the one that reset
//    the slot (else a list's rects could be reset away, or two frames mixed): "split frame";
//  - none of that frame's Slate draws was dropped (more than MAX_DRAWS draws, or a list never closed), and none between
//    two recognised ones used a pipeline made before the hooks (not known to be marked or not): "incomplete".
// Otherwise the frame gets tag 0, which never matches: nothing is cut in that frame. More than MAX_RECTS flagged rects:
// the count stays past MAX_RECTS and the pass cuts nothing in that frame either.

#include <cstdint>

#include <d3d12.h>

namespace hud_cutout_slate_scan {
// The UI without the flagged layers: every draw the game makes into the UI target (and every clear of
// it) is recorded with its full state while the game records it (pipeline, root signature and
// arguments, descriptor heaps, viewports, scissors, topology, vertex / index views, blend factor, stencil reference) and
// replayed at the list's Close, after the scan dispatches, into a second target of the UI's size and format (replay
// target). Each flag-pixel-shader draw is predicated on its scan result (the scan writes one 64-bit predicate per draw):
//  - Replay::without_flagged: flagged draws are skipped; the per-eye pass shows the replay target where that eye's
//    stencil is set, the UI elsewhere (the game's own cut, per eye: only the flagged pixels go, the UI under and over
//    them stays). The replay target starts each frame with the UI's last clear colour.
//  - Replay::flagged_mask: only the flagged draws are replayed, into a target cleared to 0; the pass cuts where the
//    stencil is set and the mask's alpha is at least 0.5.
// A frame is cut only when every UI draw of it was recorded (no depth-stencil view bound, no render pass, root constants /
// viewports / scissors / vertex slots within the kept counts, the list reset while active) and its replaying lists were
// submitted together after the one that started the target; otherwise it gets the uncut UI.
enum class Replay { without_flagged, flagged_mask };
constexpr Replay REPLAY = Replay::without_flagged;

constexpr uint32_t SLOTS = 8;
constexpr uint32_t MAX_RECTS = 256;
constexpr uint32_t SLOT_BYTES = 16 + 16 * MAX_RECTS;
constexpr uint32_t MAX_DRAWS = 512;  // Slate draws scanned per frame
inline uint32_t slot_offset(uint64_t tag) { return (uint32_t)(tag % SLOTS) * SLOT_BYTES; }

// Turned on by the per-eye component while the mode is active (the hooks feed nothing otherwise).
void set_active(bool on);
bool active();

// Pipeline creation (always fed, from injection on): the flag pixel shaders, and every pipeline made after the hooks.
void on_graphics_pso_created(ID3D12PipelineState* pso, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc);
void on_stream_pso_created(ID3D12PipelineState* pso, const D3D12_PIPELINE_STATE_STREAM_DESC* desc);

// Command list hooks (installed by the per-eye component).
void on_list_reset(ID3D12GraphicsCommandList* list);
void on_pso_bound(ID3D12GraphicsCommandList* list, ID3D12PipelineState* original_pso);
void on_root_signature_bound(ID3D12GraphicsCommandList* list, ID3D12RootSignature* rs);
void on_root_cbv(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va);
void on_scissor(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RECT* rects);
void on_vertex_buffers(ID3D12GraphicsCommandList* list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views);
void on_index_buffer(ID3D12GraphicsCommandList* list, const D3D12_INDEX_BUFFER_VIEW* view);
void on_draw(ID3D12GraphicsCommandList* list, bool indexed, UINT count, UINT start_index, INT base_vertex, UINT start_vertex,
    UINT instances = 1, UINT start_instance = 0);
void on_close(ID3D12GraphicsCommandList* list);  // before the game's Close
// the replay's state: render targets, and the rest of the draw state
void on_render_targets(ID3D12GraphicsCommandList* list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs, BOOL single,
    const D3D12_CPU_DESCRIPTOR_HANDLE* dsv);
void on_viewports(ID3D12GraphicsCommandList* list, UINT count, const D3D12_VIEWPORT* viewports);
void on_topology(ID3D12GraphicsCommandList* list, D3D12_PRIMITIVE_TOPOLOGY topology);
void on_blend_factor(ID3D12GraphicsCommandList* list, const FLOAT* factor);
void on_stencil_ref(ID3D12GraphicsCommandList* list, UINT ref);
void on_descriptor_heaps(ID3D12GraphicsCommandList* list, UINT count, ID3D12DescriptorHeap* const* heaps);
void on_root_table(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table);
void on_root_constants(ID3D12GraphicsCommandList* list, UINT index, UINT count, const void* data, UINT offset);
void on_root_srv(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va);
void on_root_uav(ID3D12GraphicsCommandList* list, UINT index, D3D12_GPU_VIRTUAL_ADDRESS va);
void on_dispatch(ID3D12GraphicsCommandList* list, bool indirect);  // counted in the lists with marked HUD draws
void on_clear_rtv(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const FLOAT* color, UINT count, const D3D12_RECT* rects);
// a depth-stencil clear: recorded when it clears the view bound with the UI (its depth / stencil is then known)
void on_clear_dsv(ID3D12GraphicsCommandList* list, D3D12_CPU_DESCRIPTOR_HANDLE dsv, D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil,
    UINT count, const D3D12_RECT* rects);
// depth-stencil views -> their format (device feed; a typeless resource's view without a description: the depth format)
void on_dsv_created(ID3D12Resource* resource, D3D12_CPU_DESCRIPTOR_HANDLE handle);
void on_render_pass(ID3D12GraphicsCommandList* list, UINT count, const D3D12_RENDER_PASS_RENDER_TARGET_DESC* rts);
// device feed (always): render target views, to tell the UI target's apart
void on_rtv_created(ID3D12Resource* resource, const D3D12_RENDER_TARGET_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE handle);
// Present thread, before the per-eye pass: the UI target this frame (makes the replay target on a new UI resource / size)
// and the replay target to read for the frame `tag` frame_tag() returned (nullptr: none, or that frame's replays did not
// start on a cleared target). After the per-eye pass, at every present while active: end_frame clears the replay target
// with the UI's clear colour in a list of ours on the game's queue (the caller makes it an internal submission), so the
// next frame's replays start from it.
void set_ui(ID3D12Device* device, ID3D12Resource* ui, DXGI_FORMAT typed_format);
ID3D12Resource* replay_target(uint64_t tag);
void end_frame(ID3D12CommandQueue* queue);
void on_execute(UINT count, ID3D12CommandList* const* lists);  // the game's submissions, after they ran

// Present thread, once per frame before the per-eye pass: this frame's tag (0 = no usable rects) and advances the frame.
// `stencil_cleared`: a stencil read of the game was cleared in it; `fighters`: custom depth was drawn in it (own_cut_on()).
uint64_t frame_tag(bool stencil_cleared, bool fighters);
ID3D12Resource* buffer();  // nullptr until made

// Session-long fallback (the caller hides the cut-outs): the rect builder could not be made.
bool failed();
// Draws inside a Slate pass on a pipeline made before the hooks (a Slate pipeline UEVR never saw: whether they are marked
// is unknown). Only the frames with such a draw are not cut; the caller hides the cut-outs for the session when they came
// in PRE_HOOK_MAX frames in a row with fighters. (TEKKEN 8 Demo, 2026-12-22: seen in 1 of 35 sessions.)
constexpr uint32_t PRE_HOOK_MAX = 300;
bool pre_hook_lasting();
// A pipeline with one of the game's cut-out ("flag") pixel shaders; whether any was made this session.
bool is_flag_pipeline(ID3D12PipelineState* pso);
bool seen_flag_pipelines();
// The game's own cut is on: it flagged HUD draws but no stencil read of it was cleared, for UNCLEARED_MAX frames in a row
// with fighters drawn. Frames without fighters never count: the stencil is empty in them, so nothing is cut, and a menu can
// flag draws for as long as the player stays in it. unseen_frames() counts them until the first cleared read, for the log
// only (one line at UNSEEN_LOG: after a fight it means the fighters' draws are no longer recognised).
constexpr uint32_t UNCLEARED_MAX = 300, UNSEEN_LOG = 1800;
bool own_cut_on();
uint32_t uncleared_frames();
uint32_t unseen_frames();
// Seconds since the last recognised Slate draw while active (the caller hides the cut-outs past 10 s).
double seconds_without_slate();
// One line every 10 s while active: frames used, frames skipped per cause; a second line with the replay's CPU
// cost per frame (state capture in the hooks, the appended scan + replay at Close) and its draw counts.
void log_window();
}
