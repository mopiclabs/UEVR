// Test shaders for the repro's stage 13 (HudCutoutDxilReflect.hpp): written for the repro in the shape of TEKKEN 8's
// Slate cut-out pixel shaders (a uint flag word in $Globals, a uint2 custom stencil SRV, a discard), not taken from the
// game. build-run.bat compiles one variant per define with dxc (SM 6.0):
//   (none)        flag word at byte 116                      OFF68        flag word at byte 68
//   FLOAT_FLAG    the flag word is a float                   RENAMED      the field has another name
//   NO_STENCIL    no *CustomStencilTexture SRV               FLOAT_STENCIL the stencil SRV has float elements
//   OTHER_B0      another cbuffer takes b0 ($Globals moves to b1)
// and slate_vs as the vertex shader for the stage's pipelines.

#ifdef OTHER_B0
cbuffer Other : register(b0) { float4 OtherValue; };
#endif

#ifdef OFF68
float4 Pad[4];
#else
float4 Pad[7];
#endif
float PadF;
#if defined(FLOAT_FLAG)
float bEnableCustomStencil;
#define FLAG_ON (bEnableCustomStencil != 0.0)
#elif defined(RENAMED)
uint bEnableSomethingElse;
#define FLAG_ON (bEnableSomethingElse != 0)
#else
uint bEnableCustomStencil;
#define FLAG_ON (bEnableCustomStencil != 0)
#endif

#if defined(NO_STENCIL)
Texture2D<uint2> SceneTexturesStruct_OtherTexture : register(t0);
#define STENCIL SceneTexturesStruct_OtherTexture
#elif defined(FLOAT_STENCIL)
Texture2D<float4> SceneTexturesStruct_CustomStencilTexture : register(t0);
#define STENCIL SceneTexturesStruct_CustomStencilTexture
#else
Texture2D<uint2> SceneTexturesStruct_CustomStencilTexture : register(t0);
#define STENCIL SceneTexturesStruct_CustomStencilTexture
#endif
Texture2D<float4> ElementTexture : register(t1);
SamplerState ElementSampler : register(s0);

float4 slate_ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
    float4 c = ElementTexture.Sample(ElementSampler, uv);

    if (FLAG_ON) {
        if (STENCIL.Load(int3(pos.xy, 0)).y != 0) {
            discard;
        }
    }

#ifdef OTHER_B0
    c += OtherValue;
#endif
    return c * Pad[2] + PadF;
}

void slate_vs(float2 pos : POSITION, out float4 o : SV_Position, out float2 uv : TEXCOORD0) {
    o = float4(pos.x / 512.0 - 1.0, 1.0 - pos.y / 288.0, 0, 1);
    uv = pos / float2(1024.0, 576.0);
}
