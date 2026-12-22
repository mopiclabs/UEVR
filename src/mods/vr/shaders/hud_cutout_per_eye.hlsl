// HUD character cut-outs "Cut out for each eye" (VR_GameHUDCharacterCutouts 3, mods/vr/HudCutoutPerEye.hpp): one copy
// of the UI image per eye, changed where THAT eye sees a character (its own custom stencil, copied right behind the
// game's copy of each eye's custom depth target, read through that eye's mapping HUD uv -> eye uv = A + B uv per axis).
// What it changes to comes from t3, the replay target of this frame (HudCutoutSlateScan.hpp):
//  Variant 0: the UI redrawn without the Slate draws the game flags for its cut-out: the UI pixel is replaced by it, so
//             only the flagged layers go and whatever the UI has under or over them stays (as the game's own cut, per eye);
//  Variant 1: a mask of the flagged draws alone: the UI pixel is cut to (0, 0, 0, 0) where its alpha >= Threshold.
// One draw per eye, a full-screen triangle; output pixel = UI pixel (same size, no filtering).
// Root signature: b0 = 16 constants, one descriptor table: t0 UI (Texture2D), t1 left stencil, t2 right stencil (raw
// buffers, footprint rows of Pitch bytes), t3 the replay target (Texture2D, the UI's size). Every address is formed from
// clamped coordinates.
// Compile: fxc /T vs_5_0 /E vs_main /O3 /Vn g_hud_cutout_per_eye_vs /Fh hud_cutout_per_eye_vs.h hud_cutout_per_eye.hlsl
//          fxc /T ps_5_0 /E ps_main /O3 /Vn g_hud_cutout_per_eye_ps /Fh hud_cutout_per_eye_ps.h hud_cutout_per_eye.hlsl

cbuffer Constants : register(b0) {
    uint W;      // stencil width / height (that eye's render size) and footprint row pitch
    uint H;
    uint Pitch;
    uint Eye;    // 0 left, 1 right
    float Ax;    // this eye's mapping: eye uv = A + B * HUD uv
    float Bx;
    float Ay;
    float By;
    uint UiW;    // UI image size
    uint UiH;
    uint Variant;     // 0: replace by t3 (UI without the flagged draws), 1: cut where t3's alpha >= Threshold
    float Threshold;
    uint Pad0;
    uint Pad1;
    uint Pad2;
    uint Pad3;
};

Texture2D<float4> Ui : register(t0);
ByteAddressBuffer SL : register(t1);
ByteAddressBuffer SR : register(t2);
Texture2D<float4> Alt : register(t3);

float4 vs_main(uint id : SV_VertexID) : SV_Position {
    const float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);
}

uint stencil_at(int x, int y) {
    const uint cx = (uint)clamp(x, 0, (int)W - 1);
    const uint cy = (uint)clamp(y, 0, (int)H - 1);
    const uint a = cy * Pitch + cx;
    const uint word = Eye == 0u ? SL.Load(a & ~3u) : SR.Load(a & ~3u);
    return (word >> ((a & 3u) * 8u)) & 0xFFu;
}

float4 ps_main(float4 pos : SV_Position) : SV_Target {
    const int2 p = int2(pos.xy);
    const float4 c = Ui.Load(int3(p, 0));

    if (W == 0u || H == 0u || UiW == 0u || UiH == 0u) {
        return c;
    }

    const float u = (p.x + 0.5f) / UiW;
    const float v = (p.y + 0.5f) / UiH;
    const int sx = (int)floor((Ax + Bx * u) * W);
    const int sy = (int)floor((Ay + By * v) * H);
    const uint s = stencil_at(sx, sy);  // always an in-range address
    const bool inside = sx >= 0 && sy >= 0 && sx < (int)W && sy < (int)H;

    if (!inside || s == 0u) {
        return c;
    }

    const float4 alt = Alt.Load(int3(p, 0));

    if (Variant == 0u) {
        return alt;
    }

    return alt.a >= Threshold ? float4(0, 0, 0, 0) : c;
}
