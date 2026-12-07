#ifndef HAIR_INTERFACE_SURFACE_READ_V1_HLSLI
#define HAIR_INTERFACE_SURFACE_READ_V1_HLSLI

// Shader interface hair.surface.read.v1: reads back what hair.surface.write.v1 wrote, for hair.probe (HairProbeCS,
// hairResolve.hlsl), which checks the frame's targets at hair pixels.
//
// The host implements the functions below in HairHost/hairSurfaceRead.v1.hlsli. They read hair's imports
// HairIn::ProjectedDepth and HairIn::SceneMotion and, when the host binds them, HairIn::LinearDepth (mip 0),
// HairIn::DeviceDepth and HairIn::NormalRoughness (HairExtension.h); the probe pass declares them.
//
// float HairSurfaceReadLinearDepth(uint2 pixel)
// float HairSurfaceReadProjectedDepth(uint2 pixel)   the device depth the host's later passes read
// float HairSurfaceReadDeviceDepth(uint2 pixel)      the device depth the host's surface data keeps
// float2 HairSurfaceReadMotion(uint2 pixel)
// float3 HairSurfaceReadNormal(uint2 pixel)          as stored: unit where hair wrote it
// float HairSurfaceReadRoughness(uint2 pixel)

#include "HairHost/hairSurfaceRead.v1.hlsli"

#endif // HAIR_INTERFACE_SURFACE_READ_V1_HLSLI
