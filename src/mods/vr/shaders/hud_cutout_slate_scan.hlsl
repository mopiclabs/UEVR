// HUD character cut-outs "Cut out for each eye": this frame's game-flagged Slate rectangles (mods/vr/HudCutoutSlateScan.hpp).
// reset_main: the frame's slot header {count 0, tag}. scan_main: one Slate draw - the flag word at FlagDw of its own
// $Globals (b0, the draw's root CBV); flag 1 -> the bounds of its vertices (its own index / vertex view only, sizes
// checked here) clipped by its scissor, appended to the slot (count keeps counting past 256; the mask pass then cuts
// nothing that frame). It also writes the draw's 64-bit predicate at pred_off of u1: 0 when flagged (flag 1),
// 1 otherwise; the replay of the UI draws is predicated on it (HudCutoutSlateScan.hpp).
// Compile: fxc /T cs_5_1 /E reset_main /O3 /Vn g_hud_cutout_slate_reset_cs /Fh hud_cutout_slate_reset_cs.h hud_cutout_slate_scan.hlsl
//          fxc /T cs_5_1 /E scan_main /O3 /Vn g_hud_cutout_slate_scan_cs /Fh hud_cutout_slate_scan_cs.h hud_cutout_slate_scan.hlsl

cbuffer G : register(b0) { uint4 g[8]; }
cbuffer P : register(b1) {
    uint slot_off; uint tag; uint flag_dw; uint vb_size;
    uint stride; uint pos_off; uint indexed; uint count;
    uint first; int base_vertex; uint ib_size; uint isz;
    uint has_vb; uint vb_bias; uint ib_bias; uint has_sc;
    int sc_l; int sc_t; int sc_r; int sc_b;
    uint pred_off;
};
ByteAddressBuffer vb : register(t0);
ByteAddressBuffer ib : register(t1);
RWByteAddressBuffer o : register(u0);
RWByteAddressBuffer pr : register(u1);

[numthreads(1, 1, 1)]
void reset_main() {
    o.Store2(slot_off, uint2(0, tag));
}

[numthreads(1, 1, 1)]
void scan_main() {
    const uint4 r = g[flag_dw >> 2];
    const uint flag = r[flag_dw & 3];
    pr.Store2(pred_off, uint2(flag == 1 ? 0u : 1u, 0u));

    if (flag != 1 || has_vb == 0) {
        return;
    }

    float x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
    const uint n = min(count, 6000u);

    for (uint i = 0; i < n; ++i) {
        uint v = first + i;
        if (indexed != 0) {
            const uint a = ib_bias + (first + i) * isz;
            if (a + isz > ib_bias + ib_size) { break; }
            const uint d = ib.Load(a & ~3u);
            const uint raw = isz == 2 ? (((a & 2u) != 0) ? (d >> 16) : (d & 0xffffu)) : d;
            v = uint(int(raw) + base_vertex);
        }
        const uint b = v * stride + pos_off;
        if (b + 8 > vb_size || b > vb_size) { break; }
        const float2 p = asfloat(vb.Load2(vb_bias + b));
        x0 = min(x0, p.x); y0 = min(y0, p.y); x1 = max(x1, p.x); y1 = max(y1, p.y);
    }

    if (!(x1 >= x0) || !(y1 >= y0)) {
        return;
    }

    int l = (int)floor(max(x0, -65536.0)), t = (int)floor(max(y0, -65536.0));
    int rr = (int)ceil(min(x1, 65536.0)), bb = (int)ceil(min(y1, 65536.0));

    if (has_sc != 0) {
        l = max(l, sc_l); t = max(t, sc_t); rr = min(rr, sc_r); bb = min(bb, sc_b);
    }

    if (rr <= l || bb <= t) {
        return;
    }

    uint at;
    o.InterlockedAdd(slot_off, 1, at);

    if (at < 256) {
        o.Store4(slot_off + 16 + at * 16, asuint(int4(l, t, rr, bb)));
    }
}
