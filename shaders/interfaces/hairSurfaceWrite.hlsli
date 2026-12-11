#ifndef HAIR_INTERFACE_SURFACE_WRITE_HLSLI
#define HAIR_INTERFACE_SURFACE_WRITE_HLSLI

// Shader interface hair.surface.write: hair's resolve writes a pixel into the host's surface data, so that the host's
// passes after it treat the pixel as an ordinary opaque surface (hairResolve.hlsl).
//
// The host implements the functions below in HairHost/hairSurfaceWrite.hlsli and lists the resources they write with
// its IShaderInterfaceService; the resolve pass declares them.
//
// void HairSurfaceWrite(uint2 pixel, HairSurfaceSample surface)
//     The pixel's surface: material, normal, motion vector and identity, in whatever form the host keeps them.
// void HairSurfaceWriteDepth(uint2 pixel, float linearDepth, float deviceDepth)
//     The pixel's depth: linear view depth, and the device depth of the main camera's unjittered projection.

// One resolved pixel.
struct HairSurfaceSample
{
    float3 position;        // world space, the point the pixel shows
    float3 tangent;         // world space, unit, along the strand (for a host whose surface or material uses it)
    float3 baseColor;
    float opacity;
    float3 normal;          // world space, unit
    float roughness;
    float3 specularColor;   // reflectance at normal incidence
    float ambientOcclusion;
    float3 emissive;
    float2 motion;          // OrgMotionVector's convention: current minus previous unjittered NDC
    uint recordIndex;       // the pixel's index in the row-major target (y * width + x), for a host with a record per pixel
    uint2 objectId;         // who drew the pixel
    uint2 materialId;
};

#include "HairHost/hairSurfaceWrite.hlsli"

#endif // HAIR_INTERFACE_SURFACE_WRITE_HLSLI
