#ifndef HAIR_FULLSCREEN_HLSL
#define HAIR_FULLSCREEN_HLSL

// Hair's full-screen triangle, the vertex shader of the debug overlay's draw (HairFullscreenVS): one triangle over the
// whole target from three vertex ids, no buffers. The output is BasicRenderer's FULLSCREEN_VS_OUTPUT, as its
// FullscreenVSNoViewRayMain writes it (fullscreenVS.hlsli), so the pixel shaders read the same inputs: viewRayVS is
// declared for the layout and left unwritten.

struct HairFullscreenVSOutput
{
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD1;
    float3 viewRayVS : TEXCOORD2;
};

HairFullscreenVSOutput HairFullscreenVS(uint vid : SV_VertexID)
{
    HairFullscreenVSOutput o;
    float2 pos = 0;
    pos.x = (vid == 1) ? +3.0 : -1.0;
    pos.y = (vid == 2) ? +3.0 : -1.0;

    o.position = float4(pos, 1.0f, 1);
    o.uv = pos * 0.5 + 0.5;

    return o;
}

#endif // HAIR_FULLSCREEN_HLSL
