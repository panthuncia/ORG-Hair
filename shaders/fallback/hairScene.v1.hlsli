#ifndef HAIR_FALLBACK_SCENE_V1_HLSLI
#define HAIR_FALLBACK_SCENE_V1_HLSLI

// The module's own hair.scene.v1 (interfaces/hairScene.v1.hlsli), for a host with nothing better (HairFallbackInterfaces.h).
// The host binds hair's imports to buffers in the contract shapes: HairIn::InstanceTransforms
// (StructuredBuffer<OrgInstanceTransform>, a row per transform row), HairIn::SkinningInstances
// (StructuredBuffer<OrgSkinningInstanceInfo>) and HairIn::BoneMatrices (StructuredBuffer<OrgBoneMatrix>, the palettes the
// skinning instances' offsets index).

#include "ORGModuleServices/Modules/orgModuleAbi.hlsli"
#include "ORGModuleServices/Modules/orgSceneContracts.hlsli"

OrgInstanceTransform HairLoadInstanceTransform(uint row)
{
    StructuredBuffer<OrgInstanceTransform> transforms = ResourceDescriptorHeap[ResourceDescriptorIndex(HairIn::InstanceTransforms)];
    return transforms[row];
}

OrgSkinningInstanceInfo HairLoadSkinningInstance(uint slot)
{
    StructuredBuffer<OrgSkinningInstanceInfo> infos = ResourceDescriptorHeap[ResourceDescriptorIndex(HairIn::SkinningInstances)];
    return infos[slot];
}

float4x4 HairLoadBoneMatrix(uint index)
{
    StructuredBuffer<OrgBoneMatrix> bones = ResourceDescriptorHeap[ResourceDescriptorIndex(HairIn::BoneMatrices)];
    return bones[index];
}

#endif // HAIR_FALLBACK_SCENE_V1_HLSLI
