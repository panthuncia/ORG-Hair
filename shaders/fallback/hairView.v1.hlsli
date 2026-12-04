#ifndef HAIR_FALLBACK_VIEW_V1_HLSLI
#define HAIR_FALLBACK_VIEW_V1_HLSLI

// The module's own hair.view.v1 (interfaces/hairView.v1.hlsli), for a host with nothing better (HairFallbackInterfaces.h).
// The main camera is element 0 of the host's camera buffer, HairHost::Camera (StructuredBuffer<OrgCamera>), and the render
// height is that camera's depthResY.

#include "ORGModuleServices/Modules/orgModuleAbi.hlsli"
#include "ORGModuleServices/Modules/orgSceneContracts.hlsli"

OrgCamera HairLoadCamera()
{
    StructuredBuffer<OrgCamera> cameras = ResourceDescriptorHeap[ResourceDescriptorIndex(HairHost::Camera)];
    return cameras[0];
}

uint HairViewScreenHeight()
{
    return HairLoadCamera().depthResY;
}

#endif // HAIR_FALLBACK_VIEW_V1_HLSLI
