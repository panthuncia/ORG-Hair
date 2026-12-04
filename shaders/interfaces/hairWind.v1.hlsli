#ifndef HAIR_INTERFACE_WIND_V1_HLSLI
#define HAIR_INTERFACE_WIND_V1_HLSLI

// Shader interface hair.wind.v1, optional: a host wind field, the air hair's drag moves through (hairDrag.hlsli) when the
// field is present and blowing. A host that implements it sets HAIR_HOST_HAS_WIND among the interface's defines; without
// it hair's drag uses hair.sim's own wind only, and this header declares nothing.
//
// The field's frame state reaches the simulate and grid passes as a descriptor in a root constant (HAIR_WIND_FRAME,
// HAIR_INVALID_INDEX when the field is not in the frame). The host implements, in HairHost/hairWind.v1.hlsli:
//
// HairWindFrame                          the field's state for the frame
// HairWindFrame HairWindLoadFrame(uint frameState)
// float HairWindFrameStrength(HairWindFrame frame)        0: not blowing
// float HairWindPhase(uint seed)                          a consumer's gust phase, from a seed
// float3 HairWindSampleVelocity(float3 position, HairWindFrame frame)
//     The field's velocity direction and exposure at a world position, before strength and gust.
// float HairWindGust(HairWindFrame frame, float frameShare, float phase)
//     The gust factor `frameShare` of the way from the field's previous frame to this one, for a consumer's phase.

#if defined(HAIR_HOST_HAS_WIND)
#include "HairHost/hairWind.v1.hlsli"
#endif

#endif // HAIR_INTERFACE_WIND_V1_HLSLI
