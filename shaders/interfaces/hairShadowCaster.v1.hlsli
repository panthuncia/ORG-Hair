#ifndef HAIR_INTERFACE_SHADOW_CASTER_V1_HLSLI
#define HAIR_INTERFACE_SHADOW_CASTER_V1_HLSLI

// Shader interface hair.shadowcaster.v1: hair as a caster in the host's paged shadow map (hairShadow.hlsl). The host's
// shadow map is a set of views (a directional clipmap's levels, for example), each an orthographic or perspective camera
// over a grid of pages, of which only some take depth in a frame. Hair selects the clusters whose bounds lie over such a
// page, then rasterizes their segments into the texels of those pages.
//
// The descriptors these functions take (the views, their cameras, the pages drawn this frame, the page table and the page
// atlases, the shadow map's statistics) reach the shadow passes from the host's caster interface as root constants. The
// host implements the macro, types and functions below in HairHost/hairShadowCaster.v1.hlsli.
//
// HAIR_SHADOW_VIEW_COUNT                 the number of views, at most 32 (a view mask is a uint)
// HairShadowView                         one view's description
// HairShadowCamera                       one view's camera
//
// HairShadowView HairShadowLoadView(uint views, uint viewIndex)
// HairShadowCamera HairShadowLoadCamera(uint cameras, uint viewIndex)
// bool HairShadowViewIsValid(HairShadowView view)
// bool HairShadowViewIsLocal(HairShadowView view)               a local light's face, not the sun's
// bool HairShadowViewUsesDynamicLayer(HairShadowView view)      the view redraws a deformable caster every frame, in a
//                                                               layer of its own
// float HairShadowViewTexelWorldSize(HairShadowView view)       a texel's width in the world
// uint HairShadowViewResolution(HairShadowView view)            the view's texels across
// float4x4 HairShadowCameraViewProjection(HairShadowCamera camera)
// float4x4 HairShadowCameraView(HairShadowCamera camera)        its -z is the depth along the light
//
// bool HairShadowSphereTouchesDrawnPage(float3 center, float radius, HairShadowView view, HairShadowCamera camera,
//     uint viewIndex, uint drawnBlocks)
//     Whether the sphere covers a page the view draws this frame. drawnBlocks: the pages drawn, in the layer hair writes
//     in that view (the dynamic layer's when HairShadowViewUsesDynamicLayer).
// void HairShadowLoadStatistics(uint statistics, out uint admittedPages, out uint invalidatedEntries)
//     The shadow map's own counts this frame: the pages it draws, and the page table entries bounds invalidated.
// bool HairShadowAnyDrawnPageInTexelRect(uint2 minTexel, uint2 maxTexel, HairShadowView view, bool dynamicLayer,
//     uint pageTable)
// bool HairShadowTexelTakesDepth(uint2 texel, HairShadowView view, bool dynamicLayer, uint pageTable)
// bool HairShadowWriteDepth(uint2 texel, float depth, HairShadowView view, bool dynamicLayer, uint pageTable,
//     uint staticPages, uint dynamicPages)
//     Writes `depth` (along the light) at a texel, keeping the nearer of it and what the texel holds; true when it was
//     written: the texel's page takes depth this frame, in that layer, and the depth is a valid one.

#include "HairHost/hairShadowCaster.v1.hlsli"

#endif // HAIR_INTERFACE_SHADOW_CASTER_V1_HLSLI
