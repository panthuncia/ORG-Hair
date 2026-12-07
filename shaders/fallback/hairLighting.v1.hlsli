#ifndef HAIR_FALLBACK_LIGHTING_V1_HLSLI
#define HAIR_FALLBACK_LIGHTING_V1_HLSLI

// The module's own hair.lighting.v1 (interfaces/hairLighting.v1.hlsli), for a host with nothing better
// (HairFallbackInterfaces.h): one directional sun and a constant ambient term, with no shadows. Both come from element 0 of
// HairHost::Lighting (StructuredBuffer<HairFallbackLighting>, 48 bytes, HairFallbackLightingGPU on the CPU). The light
// list and the light grid both hold the sun alone, light index 0. The punctual-lighting and shadowing switches the shade
// pass puts in its root constants are not read: the sun always lights, and nothing shadows it.

#include "ORGModuleServices/Modules/orgModuleAbi.hlsli"
#include "ORGModuleServices/Modules/orgSceneContracts.hlsli"

struct HairFallbackLighting
{
    float4 sunDirection; // xyz: unit, from the scene toward the sun
    float4 sunRadiance;  // rgb: the radiance the sun brings
    float4 ambient;      // rgb: the environment's band-0 irradiance coefficient (the shade pass divides by pi)
};

struct HairLight
{
    float3 direction;
    float3 radiance;
};

struct HairLightSample
{
    float3 direction;
    float3 radiance;
};

struct HairLightingOptions
{
    uint unused;
};

struct HairLightingLookups
{
    uint unused;
};

struct HairLightGridRange
{
    uint count;
};

HairFallbackLighting HairFallbackLoadLighting()
{
    StructuredBuffer<HairFallbackLighting> lighting = ResourceDescriptorHeap[ResourceDescriptorIndex(HairHost::Lighting)];
    return lighting[0];
}

HairLightingOptions HairLightingLoadOptions(bool shadowMaps, bool punctualLights)
{
    return (HairLightingOptions)0;
}

bool HairLightingPunctualLightsEnabled(HairLightingOptions options)
{
    return true;
}

bool HairLightingShadowMapsEnabled(HairLightingOptions options)
{
    return false;
}

HairLightingLookups HairLightingInitLookups()
{
    return (HairLightingLookups)0;
}

void HairLightingLookupOutcome(HairLightingLookups lookups, out bool lookedUp, out bool missing, out bool coarser, out bool cleared)
{
    lookedUp = false;
    missing = false;
    coarser = false;
    cleared = false;
}

HairLightGridRange HairLightingLoadGridRange(float2 pixel, float viewDepthZ, OrgCamera camera)
{
    HairLightGridRange range;
    range.count = 1u;
    return range;
}

uint HairLightGridCount(HairLightGridRange range)
{
    return range.count;
}

uint HairLightGridLight(HairLightGridRange range, uint i)
{
    return 0u;
}

uint HairLightingActiveLightCount()
{
    return 1u;
}

uint HairLightingActiveLight(uint i)
{
    return 0u;
}

HairLight HairLightingLoadLight(uint lightIndex)
{
    const HairFallbackLighting lighting = HairFallbackLoadLighting();
    HairLight light;
    light.direction = normalize(lighting.sunDirection.xyz);
    light.radiance = lighting.sunRadiance.rgb;
    return light;
}

bool HairLightIsDirectional(HairLight light)
{
    return true;
}

bool HairLightingIsSun(uint lightIndex)
{
    return lightIndex == 0u;
}

HairLightSample HairLightingEvaluate(HairLight light, float3 position)
{
    HairLightSample lightSample;
    lightSample.direction = light.direction;
    lightSample.radiance = light.radiance;
    return lightSample;
}

bool HairLightingInRange(HairLight light, HairLightSample lightSample)
{
    return true;
}

float3 HairLightingRadiance(HairLightSample lightSample)
{
    return lightSample.radiance;
}

float3 HairLightSampleDirection(HairLightSample lightSample)
{
    return lightSample.direction;
}

float HairLightSampleDistance(HairLightSample lightSample)
{
    return 0.0f;
}

float HairLightingOcclusion(HairLight light, uint lightIndex, HairLightReceiver receiver, OrgCamera camera, HairLightingOptions options,
    inout HairLightingLookups lookups)
{
    return 0.0f;
}

bool HairLightingOpaqueInsideBox(float3 position, float3 toLight, float exitDistance, float receiverBias, uint staticPages)
{
    return false;
}

HairEnvironmentSH HairLightingLoadEnvironment()
{
    HairEnvironmentSH environment = (HairEnvironmentSH)0;
    environment.coefficients[0] = HairFallbackLoadLighting().ambient.rgb;
    return environment;
}

#endif // HAIR_FALLBACK_LIGHTING_V1_HLSLI
