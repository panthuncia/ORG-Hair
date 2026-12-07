#ifndef HAIR_FALLBACK_VIEW_HLSLI
#define HAIR_FALLBACK_VIEW_HLSLI

// The module's own hair.view (interfaces/hairView.hlsli), for a host with nothing better (HairFallbackInterfaces.h).
// The main camera is element 0 of hair's camera import, HairIn::Cameras (StructuredBuffer<OrgCamera>), and the render
// height is that camera's depthResY.

#include "ORGModuleServices/Modules/orgModuleAbi.hlsli"
#include "ORGModuleServices/Modules/orgSceneContracts.hlsli"

OrgCamera HairLoadCamera()
{
    StructuredBuffer<OrgCamera> cameras = ResourceDescriptorHeap[ResourceDescriptorIndex(HairIn::Cameras)];
    return cameras[0];
}

uint HairViewScreenHeight()
{
    return HairLoadCamera().depthResY;
}

#endif // HAIR_FALLBACK_VIEW_HLSLI
