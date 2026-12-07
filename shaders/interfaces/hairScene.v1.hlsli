#ifndef HAIR_INTERFACE_SCENE_V1_HLSLI
#define HAIR_INTERFACE_SCENE_V1_HLSLI

// Shader interface hair.scene.v1: the host's object transforms and skinning, for the passes that place roots, colliders and
// mesh fields on the entities they follow. IHairSceneSource gives the CPU the row and slot these functions take.
//
// The host implements the functions below in HairHost/hairScene.v1.hlsli. They read hair's imports
// HairIn::InstanceTransforms, HairIn::SkinningInstances and HairIn::BoneMatrices (HairExtension.h), by those names or by
// the names the host binds them to; a pass whose shader includes this header declares them.
//
// OrgInstanceTransform HairLoadInstanceTransform(uint row)
//     Row `row` of the host's per-instance transforms (HairInstanceGPU::perObjectIndex,
//     HairSceneColliderGPU::objectIndex): this frame's model matrix and the previous frame's (orgSceneContracts.hlsli).
// OrgSkinningInstanceInfo HairLoadSkinningInstance(uint slot)
//     Row `slot` of the host's skinning instances (HairInstanceGPU::skinningInstanceSlot): the offsets of this frame's and
//     the previous frame's bone palettes, and the bone count.
// float4x4 HairLoadBoneMatrix(uint index)
//     Entry `index` of the bone palettes (OrgBoneMatrix: row-vector inverseBind * animatedGlobal), at a skinning
//     instance's offset plus a bone.

#include "ORGModuleServices/Modules/orgSceneContracts.hlsli"
#include "HairHost/hairScene.v1.hlsli"

#endif // HAIR_INTERFACE_SCENE_V1_HLSLI
