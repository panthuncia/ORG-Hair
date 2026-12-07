#pragma once

// The module's own implementations of the shader interfaces hair includes (HairExtension.h: hair.view.v1 and the rest), for
// a host that has nothing better: a plain-ORG host, a test, a sample (samples/PlainOrgHost). Their HLSL is in
// shaders/fallback/, staged as <shader dir>/fallback/ (hair_stage_module_shaders). They read these buffers, in the shapes
// orgSceneContracts.hlsli gives them:
// - hair.view.v1: element 0 of hair's import kHairCameras (org::modules::scene::Camera), whose depthResY is the render
//   height. kHairFrame is not read;
// - hair.scene.v1: the imports kHairInstanceTransforms (a scene::InstanceTransformPrefix per transform row),
//   kHairSkinningInstances (scene::SkinningInstanceInfo) and kHairBoneMatrices (scene::BoneMatrix);
// - hair.lighting.v1: element 0 of kHairFallbackLighting (HairFallbackLightingGPU), which the host registers under that
//   name: one directional sun and a constant ambient term, unshadowed;
// - hair.surface.write.v1 and hair.surface.read.v1: nothing is written or read, so hair shows only on the layered path
//   (HairRenderPath::Layered).
// hair.shadowcaster.v1 and hair.wind.v1 have no fallback: hair then casts no shadow and feels no wind field.
// Each buffer is a structured buffer with a shader resource view of its element size. The host binds the imports in its
// ModuleBindings, for instance to the kHairFallback* names below (samples/PlainOrgHost does).

#include <cstdint>
#include <filesystem>

namespace org::modules { class IShaderInterfaceService; }

namespace br::hair {

inline constexpr const char* kHairFallbackCamera = "HairHost::Camera";
inline constexpr const char* kHairFallbackInstanceTransforms = "HairHost::InstanceTransforms";
inline constexpr const char* kHairFallbackSkinningInstances = "HairHost::SkinningInstances";
inline constexpr const char* kHairFallbackBoneMatrices = "HairHost::BoneMatrices";
inline constexpr const char* kHairFallbackLighting = "HairHost::Lighting";

// Element 0 of kHairFallbackLighting (HLSL HairFallbackLighting, shaders/fallback/hairLighting.v1.hlsli).
struct HairFallbackLightingGPU {
    float sunDirection[4]; // xyz: unit, from the scene toward the sun
    float sunRadiance[4];  // rgb: the radiance the sun brings
    float ambient[4];      // rgb: the environment's band-0 irradiance coefficient (the shade pass divides it by pi)
};
static_assert(sizeof(HairFallbackLightingGPU) == 48u);

// Registers the fallbacks with `interfaces`, replacing what is registered for those ids. `shaderDir` is the staged hair
// shader directory (HairExtensionDesc::shaderDirectory): the include prefix "HairHost/" is pointed at its fallback/ folder,
// replacing the host's own HairHost/ folder if it had one, and "ORGModuleServices/" at its ORGModuleServices/ folder unless
// the host registered that prefix already. Call it at setup, before the hair extension builds its graph.
void RegisterFallbackHairShaderInterfaces(org::modules::IShaderInterfaceService& interfaces, const std::filesystem::path& shaderDir);

} // namespace br::hair
