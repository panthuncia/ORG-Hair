#include "Hair/HairFallbackInterfaces.h"

#include "Hair/HairExtension.h"

#include <ORGModuleServices/Modules/ShaderInterfaceService.h>
#include <ORGModuleServices/Programs/ShaderIncludePrefixes.h>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace br::hair {

namespace {

using org::modules::ShaderInterface;
using org::modules::ShaderInterfaceAccess;
using org::modules::ShaderInterfaceResource;

ShaderInterfaceResource Srv(std::string_view name)
{
    ShaderInterfaceResource resource;
    resource.name = std::string(name);
    resource.access = ShaderInterfaceAccess::ShaderResource;
    return resource;
}

bool HasIncludePrefix(std::string_view prefix)
{
    for (const auto& entry : org::services::ShaderIncludePrefixes()) {
        if (entry.prefix == prefix) return true;
    }
    return false;
}

void Register(org::modules::IShaderInterfaceService& interfaces, std::string_view id, std::string include,
    std::vector<ShaderInterfaceResource> resources)
{
    ShaderInterface shaderInterface;
    shaderInterface.id = std::string(id);
    shaderInterface.include = std::move(include);
    shaderInterface.resources = std::move(resources);
    interfaces.RegisterInterface(std::move(shaderInterface));
}

} // namespace

void RegisterFallbackHairShaderInterfaces(org::modules::IShaderInterfaceService& interfaces, const std::filesystem::path& shaderDir)
{
    // The interface headers include "HairHost/<file>": the fallbacks have those file names.
    org::services::RegisterShaderIncludePrefix("HairHost/", shaderDir / "fallback");
    if (!HasIncludePrefix("ORGModuleServices/")) {
        org::services::RegisterShaderIncludePrefix("ORGModuleServices/", shaderDir / "ORGModuleServices");
    }

    Register(interfaces, kHairViewInterface, "HairHost/hairView.v1.hlsli", { Srv(kHairFallbackCamera) });
    Register(interfaces, kHairSceneInterface, "HairHost/hairScene.v1.hlsli",
        { Srv(kHairFallbackInstanceTransforms), Srv(kHairFallbackSkinningInstances), Srv(kHairFallbackBoneMatrices) });
    Register(interfaces, kHairLightingInterface, "HairHost/hairLighting.v1.hlsli", { Srv(kHairFallbackLighting) });
    Register(interfaces, kHairSurfaceWriteInterface, "HairHost/hairSurfaceWrite.v1.hlsli", {});
    Register(interfaces, kHairSurfaceReadInterface, "HairHost/hairSurfaceRead.v1.hlsli", {});
}

} // namespace br::hair
