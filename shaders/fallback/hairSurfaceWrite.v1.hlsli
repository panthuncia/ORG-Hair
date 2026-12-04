#ifndef HAIR_FALLBACK_SURFACE_WRITE_V1_HLSLI
#define HAIR_FALLBACK_SURFACE_WRITE_V1_HLSLI

// The module's own hair.surface.write.v1 (interfaces/hairSurfaceWrite.v1.hlsli), for a host with nothing better
// (HairFallbackInterfaces.h). Such a host has no surface data for the surface path's resolve to write into, so both
// functions do nothing: hair is seen there only through the layered path (HairRenderPath::Layered).

void HairSurfaceWrite(uint2 pixel, HairSurfaceSample surface)
{
}

void HairSurfaceWriteDepth(uint2 pixel, float linearDepth, float deviceDepth)
{
}

#endif // HAIR_FALLBACK_SURFACE_WRITE_V1_HLSLI
