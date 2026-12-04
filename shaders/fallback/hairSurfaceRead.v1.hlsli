#ifndef HAIR_FALLBACK_SURFACE_READ_V1_HLSLI
#define HAIR_FALLBACK_SURFACE_READ_V1_HLSLI

// The module's own hair.surface.read.v1 (interfaces/hairSurfaceRead.v1.hlsli), for a host with nothing better
// (HairFallbackInterfaces.h). Its hair.surface.write.v1 writes nothing, so there is nothing to read: every function returns
// zero, and the probe finds no surface at hair pixels.

float HairSurfaceReadLinearDepth(uint2 pixel)
{
    return 0.0f;
}

float HairSurfaceReadProjectedDepth(uint2 pixel)
{
    return 0.0f;
}

float HairSurfaceReadDeviceDepth(uint2 pixel)
{
    return 0.0f;
}

float2 HairSurfaceReadMotion(uint2 pixel)
{
    return float2(0.0f, 0.0f);
}

float3 HairSurfaceReadNormal(uint2 pixel)
{
    return float3(0.0f, 0.0f, 0.0f);
}

float HairSurfaceReadRoughness(uint2 pixel)
{
    return 0.0f;
}

#endif // HAIR_FALLBACK_SURFACE_READ_V1_HLSLI
