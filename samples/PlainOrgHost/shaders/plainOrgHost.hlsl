// The sample host's own passes (main.cpp): what a renderer would have around hair, reduced to clears, a background and a
// tonemap. Every pass takes the same root constants: 0 and 1 the descriptor indices of its two targets, 2 and 3 the size.

#include "ORGModuleServices/Modules/orgModuleAbi.hlsli"

// Host::Opaque: no opaque geometry, so nothing moves and every pixel is at infinity (projected depth 0, reverse Z).
[numthreads(8, 8, 1)]
void HostOpaqueCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= UintRootConstant2 || id.y >= UintRootConstant3)
    {
        return;
    }
    RWTexture2D<float2> motion = ResourceDescriptorHeap[UintRootConstant0];
    RWTexture2D<float> projectedDepth = ResourceDescriptorHeap[UintRootConstant1];
    motion[id.xy] = float2(0.0f, 0.0f);
    projectedDepth[id.xy] = 0.0f;
}

// Host::Lighting: the lit frame hair blends over, a vertical gradient.
[numthreads(8, 8, 1)]
void HostLightingCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= UintRootConstant2 || id.y >= UintRootConstant3)
    {
        return;
    }
    RWTexture2D<float4> sceneColor = ResourceDescriptorHeap[UintRootConstant0];
    const float v = ((float)id.y + 0.5f) / (float)UintRootConstant3;
    sceneColor[id.xy] = float4(lerp(float3(0.30f, 0.34f, 0.40f), float3(0.08f, 0.09f, 0.11f), v), 1.0f);
}

// Host::Tonemap: Reinhard and a 2.2 gamma into the presentation target.
[numthreads(8, 8, 1)]
void HostTonemapCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= UintRootConstant2 || id.y >= UintRootConstant3)
    {
        return;
    }
    Texture2D<float4> sceneColor = ResourceDescriptorHeap[UintRootConstant0];
    RWTexture2D<unorm float4> presentation = ResourceDescriptorHeap[UintRootConstant1];
    const float3 color = max(sceneColor[id.xy].rgb, float3(0.0f, 0.0f, 0.0f));
    presentation[id.xy] = float4(pow(color / (1.0f + color), 1.0f / 2.2f), 1.0f);
}
