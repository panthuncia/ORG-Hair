#ifndef HAIR_INTERFACE_LIGHTING_HLSLI
#define HAIR_INTERFACE_LIGHTING_HLSLI

// Shader interface hair.lighting: the host's lights, their occlusion and its environment, for the shade pass. Hair runs
// its own light loop (hairShade.hlsl) and its own fibre response; the host says which lights reach a point, how much
// radiance each brings, what of it the host's shadows take away, and what the sky looks like.
//
// The host implements the types and functions below in HairHost/hairLighting.hlsli and lists the resources they read
// with its IShaderInterfaceService; the shade pass declares them.
//
// Types the host defines (the module only passes them back to the functions below):
//     HairLight            one light
//     HairLightSample      a light evaluated at a point
//     HairLightingOptions  the frame's lighting switches
//     HairLightingLookups  what the occlusion lookups of one receiver report, carried across its lights
//     HairLightGridRange   the lights of a receiver's light grid cell
//
// Switches and bookkeeping:
//     HairLightingOptions HairLightingLoadOptions(bool shadowMaps, bool punctualLights)
//                                                     the frame's switches, as the shade pass passes them (HAIR_SHADE_FLAGS)
//     bool HairLightingPunctualLightsEnabled(HairLightingOptions options)   false: no analytic light reaches anything
//     bool HairLightingShadowMapsEnabled(HairLightingOptions options)       the host's shadow map answers occlusion
//     HairLightingLookups HairLightingInitLookups()
//     void HairLightingLookupOutcome(HairLightingLookups lookups, out bool lookedUp, out bool missing, out bool coarser,
//         out bool cleared)
//         Of the shadow lookup the host reports for its debug views, if one was made: whether the map had no page there,
//         answered from a coarser level than the one asked for, or found the texel cleared.
//
// The light loop, two ways (HairFrameGPU::lightLookup). The grid functions are called only while the graph has what the host
// lists under hair.lighting.grid, so the host names those resources with OptionalResourceDescriptorIndex:
//     HairLightGridRange HairLightingLoadGridRange(float2 pixel, float viewDepthZ, OrgCamera camera)
//     uint HairLightGridCount(HairLightGridRange range)
//     uint HairLightGridLight(HairLightGridRange range, uint i)        a light index
//     uint HairLightingActiveLightCount()
//     uint HairLightingActiveLight(uint i)                            a light index
//
// One light:
//     HairLight HairLightingLoadLight(uint lightIndex)
//     bool HairLightIsDirectional(HairLight light)
//     bool HairLightingIsSun(uint lightIndex)
//     HairLightSample HairLightingEvaluate(HairLight light, float3 position)
//     bool HairLightingInRange(HairLight light, HairLightSample lightSample)
//     float3 HairLightingRadiance(HairLightSample lightSample)          incident radiance at the point
//     float3 HairLightSampleDirection(HairLightSample lightSample)      unit, from the point toward the light
//     float HairLightSampleDistance(HairLightSample lightSample)        0 for a directional light
//
// Occlusion, 0 lit and 1 fully shadowed:
//     float HairLightingOcclusion(HairLight light, uint lightIndex, HairLightReceiver receiver, OrgCamera camera,
//         HairLightingOptions options, inout HairLightingLookups lookups)
//     bool HairLightingOpaqueInsideBox(float3 position, float3 toLight, float exitDistance, float receiverBias,
//         uint staticPages)
//         Whether a rigid opaque caster lies between `position` and the point `exitDistance` along `toLight`, in the
//         shadow map's cached pages (descriptor `staticPages`, 0xFFFFFFFF when there are none). False where the host
//         cannot answer. Hair asks it for the sun when hair casts into the sun's shadow map (hairShade.hlsl).
//
// The environment:
//     HairEnvironmentSH HairLightingLoadEnvironment()
//         The active environment's second-order spherical harmonics, convolved with the cosine lobe (irradiance), in
//         the basis HairEnvironmentRadiance (hairShade.hlsl) evaluates.

#include "ORGModuleServices/Modules/orgSceneContracts.hlsli"

// A point the occlusion lookup shades. `direction` is the lookup's normal: hair gives the direction toward the light, so
// the host's receiver offset moves the point toward the light.
struct HairLightReceiver
{
    float3 position;     // world space
    float3 viewPosition; // the main camera's view space
    float2 pixel;        // the point's pixel, or the nearest one on screen
    float3 direction;
};

struct HairEnvironmentSH
{
    float3 coefficients[9];
};

#include "HairHost/hairLighting.hlsli"

#endif // HAIR_INTERFACE_LIGHTING_HLSLI
