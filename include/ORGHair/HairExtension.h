#pragma once

#include "ORGHair/HairRuntime.h"

#include "Render/RenderGraph/ModuleBindings.h"
#include "Render/RenderGraph/RenderGraphExtension.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace org { class Buffer; }
namespace org { class PixelBuffer; }
namespace org { class RenderGraph; }
namespace org { struct IHostExecutionData; }
namespace org::modules {
class IModuleHost;
class IShaderInterfaceService;
struct ComputePipelineDesc;
}

namespace org::hair {

// Step S14a: the compute queue the extension makes for the passes before culling when hair.sim {async} is on.
inline constexpr const char* kHairAsyncQueueName = "Hair.Async";

// The resources hair imports from its host by logical name (HairExtension::GetManifest). A host binds them in the
// ModuleBindings it registers the extension with (BasicRenderer: Integrations/Hair/BrHairBindings.h).
inline constexpr const char* kHairOpaqueVisibility = "HairIn::OpaqueVisibility"; // optional: the opaque visibility buffer (Texture2D<uint64_t>)
inline constexpr const char* kHairSceneColor = "HairIn::SceneColor";             // the lit scene colour the layered path blends over
inline constexpr const char* kHairSceneMotion = "HairIn::SceneMotion";           // the motion vectors the layered path writes
inline constexpr const char* kHairProjectedDepth = "HairIn::ProjectedDepth";     // the projected depth the layered path writes
inline constexpr const char* kHairPresentation = "HairIn::Presentation";         // the presented colour the debug view draws over
// What the host's hair.view and hair.scene HLSL read. Every pass that includes the interface declares them; the host's
// files read them by these names or by the names the host binds them to.
inline constexpr const char* kHairCameras = "HairIn::Cameras";                     // the view's camera
inline constexpr const char* kHairFrame = "HairIn::Frame";                         // optional: per-frame constants (a constant buffer)
inline constexpr const char* kHairInstanceTransforms = "HairIn::InstanceTransforms"; // the entities' model and previous model
inline constexpr const char* kHairSkinningInstances = "HairIn::SkinningInstances"; // the skinning instances
inline constexpr const char* kHairBoneMatrices = "HairIn::BoneMatrices";           // the bone palettes
// What the host's hair.surface.read HLSL reads, with kHairProjectedDepth and kHairSceneMotion. Optional: a host without
// them leaves them unbound; the linear depth is read at mip 0.
inline constexpr const char* kHairLinearDepth = "HairIn::LinearDepth";
inline constexpr const char* kHairDeviceDepth = "HairIn::DeviceDepth";
inline constexpr const char* kHairNormalRoughness = "HairIn::NormalRoughness";
// Optional: a dynamic wind field's frame state and the two slices it names (read through hair.wind, when the host has it).
inline constexpr const char* kHairWindFrameState = "HairIn::WindFrameState";
inline constexpr const char* kHairWindFieldSlice0 = "HairIn::WindFieldSlice0";
inline constexpr const char* kHairWindFieldSlice1 = "HairIn::WindFieldSlice1";

// The prefix hair's shaders are named and included under: its shader root (HairExtensionDesc::shaderDirectory).
inline constexpr std::string_view kHairShaderPrefix = "HairShaders/";
// The prefix of the host's implementations of hair's shader interfaces: the interface headers include them under it, and the
// host registers it for the folder its implementations are in.
inline constexpr std::string_view kHairHostShaderPrefix = "HairHost/";

// The shader interfaces hair's passes include (org::modules::IShaderInterfaceService). The host implements each. The view,
// scene and surface-read interfaces list no resources: they read the imports above, which hair's passes declare. The others
// (lighting, surface write) list what the host's implementation reads.
inline constexpr std::string_view kHairViewInterface = "hair.view";
inline constexpr std::string_view kHairSceneInterface = "hair.scene";
inline constexpr std::string_view kHairLightingInterface = "hair.lighting";
// What hair.lighting's light grid functions read (HairLightGridRange), listed as optional resources: a host whose light grid
// is off, or that registers no such interface, has hair light by the light list. The include is hair.lighting's own.
inline constexpr std::string_view kHairLightGridInterface = "hair.lighting.grid";
inline constexpr std::string_view kHairSurfaceWriteInterface = "hair.surface.write";
inline constexpr std::string_view kHairSurfaceReadInterface = "hair.surface.read";
inline constexpr std::string_view kHairShadowCasterInterface = "hair.shadowcaster";
inline constexpr std::string_view kHairWindInterface = "hair.wind";

// What a frame's host data tells hair's passes beyond its own state, read on the render thread.
struct HairHostFrame {
    std::uint64_t frameNumber = 0u;
    std::uint32_t outputWidth = 0u;  // the debug overlay's target
    std::uint32_t outputHeight = 0u;
    bool imageBasedLighting = false; // the frame lights with its environment (the shade pass's HAIR_SHADE_FLAG_ENVIRONMENT)
    bool punctualLights = true;      // the frame lights its punctual lights (the shade pass's HAIR_SHADE_FLAG_PUNCTUAL_LIGHTS)
};

// Hair's frame: made once per frame by the host and carried in the frame's host data (org::modules::HostFrames, answering
// Get<std::shared_ptr<const HairFrame>>), which hair's passes read with org::modules::ReadHostFrame<HairFrame>. A frame whose
// host data carries none updates and records nothing. BasicRenderer makes it from its UpdateContext
// (Integrations/Hair/BrHairExtension.h).
struct HairFrame {
    HairHostFrame host;
    // What HairRuntime::UpdateFrame takes: the frame, the render size, the main view and the transform rows.
    HairFrameInputs inputs;
};

// The host's virtual shadow map as hair's shadow passes draw into it (BasicRenderer: org::vsm::WriterContext).
struct HairShadowTargets {
    std::shared_ptr<org::PixelBuffer> pageTable;
    std::shared_ptr<org::PixelBuffer> staticPhysicalPages;
    std::shared_ptr<org::PixelBuffer> dynamicPhysicalPages;
    std::shared_ptr<org::Buffer> clipmapInfo;
    std::shared_ptr<org::Buffer> sliceCameras;
    std::shared_ptr<org::Buffer> staticActiveBlockMetadata;
    std::shared_ptr<org::Buffer> dynamicActiveBlockMetadata;
    std::shared_ptr<org::Buffer> statistics;
};

struct HairExtensionDesc {
    // The staged hair shader directory (the one holding hairSimulate.hlsl), registered as the "HairShaders/" shader root.
    // Empty: no root is registered, and the host resolves "HairShaders/" itself.
    std::filesystem::path shaderDirectory;
};

// The hair passes of a frame graph, as a module (docs/hair.md). It names its host's resources by logical name
// (kHairOpaqueVisibility and the rest, GetManifest), places its passes against symbolic anchors (vis.before-culling,
// shading.after-lighting, ...) and epochs (visibility, shading, overlay), and gets every host service from the
// org::modules::IModuleHost it is given. It adds Hair::Select, Hair::RootCheck, Hair::Simulate, Hair::GuideLevels and
// Hair::Evaluate before culling, Hair::Raster once the opaque visibility buffer is complete, Hair::Resolve and Hair::Probe
// after material evaluation, the layered path's passes in the shading epoch and the debug view Hair::DebugOverlay in the
// overlay epoch.
//
// It can cast into the host's virtual shadow map (the sun's clipmaps): a host adapter (BasicRenderer: BrHairExtension)
// forwards its shadow map to GatherShadowRasterPasses, SetShadowInvalidationSink and RequestedDynamicShadowRadius.
class HairExtension : public org::IRenderGraphExtension {
public:
    // host: must outlive the extension. A service it lacks turns off what needs it, with one log line.
    HairExtension(std::shared_ptr<HairRuntime> runtime, org::modules::IModuleHost* host, HairExtensionDesc desc);
    // What the shade pass needs of the shadow map that no name reaches: its cached pages (src/HairExtension.cpp).
    // Filled when the shadow map gathers hair's passes; the shade pass reads it when it declares.
    struct ShadowMap;
    // Hair's context for its passes (src/HairExtension.cpp).
    struct PassHost;

    const org::ModuleManifest* GetManifest() const override { return &m_manifest; }
    void Initialize(org::RenderGraph& rg) override;
    void PrepareForBuild(org::RenderGraph& rg) override;
    void GatherStructuralPasses(org::RenderGraph& rg, std::vector<org::ExternalPassDesc>& out) override;

    // For the host's shadow caster adapter. The distance within which the shadow map should redraw hair every frame (0: no
    // request).
    float RequestedDynamicShadowRadius() const;
    // Where hair's invalidated bounds go (null: no shadow map).
    void SetShadowInvalidationSink(HairShadowInvalidationSink sink);
    // Once the shadow map knows the pages it draws this frame: hair's passes that select against them, evaluate what was
    // kept and draw it, in order, each given to `add`.
    void GatherShadowRasterPasses(const HairShadowTargets& targets, const std::function<void(org::ExternalPassDesc)>& add);

private:
    std::shared_ptr<HairRuntime> m_runtime;
    std::shared_ptr<ShadowMap> m_shadowMap;
    std::shared_ptr<const PassHost> m_host;
    org::ModuleManifest m_manifest;
    org::RenderGraph* m_graph = nullptr; // the graph this instance belongs to (Initialize), for the shadow passes
    // Hair's binding scope and its optional imports the host left unbound, taken in PrepareForBuild, where the graph applies
    // hair's scope. The shadow map gathers hair's shadow passes inside its own scope, so they carry these.
    std::shared_ptr<const org::ModuleBindingScope> m_bindingScope;
    std::shared_ptr<const std::vector<std::string>> m_unboundImports;
};

// The pipeline Hair::Resolve declares, with the defines of the host's interfaces as registered now: the host's surface
// interface may carry a material program's, so a host's offline compile takes the description from here.
org::modules::ComputePipelineDesc HairResolvePipelineDesc(const org::modules::IShaderInterfaceService& interfaces);

} // namespace org::hair
