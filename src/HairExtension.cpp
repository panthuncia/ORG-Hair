#include "ORGHair/HairExtension.h"

#include "HairGpuBuffers.h"

#include "Interfaces/IDynamicDeclaredResources.h"
#include "Render/PassBuilders.h"
#include "Render/PassExecutionContext.h"
#include "Render/RenderGraph/RenderGraph.h"
#include "RenderPasses/Base/RenderPass.h"
#include "RenderPasses/Base/TypedRenderGraphPass.h"
#include "Resources/DynamicResource.h"

#include <ORGModuleServices/Modules/HostFrame.h>
#include <ORGModuleServices/Modules/ModuleHost.h>
#include <ORGModuleServices/Modules/ModulePipelineService.h>
#include <ORGModuleServices/Modules/PassRevision.h>
#include <ORGModuleServices/Modules/RecordHelpers.h>
#include <ORGModuleServices/Modules/SettingsService.h>
#include <ORGModuleServices/Modules/ShaderInterfaceService.h>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>

namespace org::hair {

struct HairExtension::ShadowMap {
    std::shared_ptr<org::PixelBuffer> staticPages;
};

// What hair's passes take from the host, shared by every pass of the extension instance. The services are the host's,
// null for one it does not offer.
struct HairExtension::PassHost {
    org::modules::IModulePipelineService* pipelines = nullptr;
    org::modules::IShaderInterfaceService* interfaces = nullptr;
};

namespace {

using PassHost = HairExtension::PassHost;

constexpr std::uint32_t kThreadsPerGroup = 64u;     // every hair compute shader's numthreads
constexpr std::uint32_t kRasterGroupsPerRow = 1024u; // hairRaster.hlsl: a dispatch dimension stays under 65536

// The symbolic anchors and epochs hair places its passes against; the host binds them (ModuleBindings).
constexpr const char* kAnchorBeforeCulling = "vis.before-culling";
constexpr const char* kAnchorStreamingBegin = "vis.streaming-begin";
constexpr const char* kAnchorAfterMaterialHistogram = "vis.after-material-histogram";
constexpr const char* kAnchorBeforeMaterialEvaluation = "vis.before-material-evaluation";
constexpr const char* kAnchorAfterMaterialEvaluation = "vis.after-material-evaluation";
constexpr const char* kAnchorAfterDepthCopy = "vis.after-depth-copy";
constexpr const char* kAnchorBeforeDepthDownsample = "vis.before-depth-downsample";
constexpr const char* kAnchorAfterLighting = "shading.after-lighting";
constexpr const char* kAnchorAfterSsr = "shading.after-ssr";
constexpr const char* kAnchorAfterSsrComposite = "shading.after-ssr-composite";
constexpr const char* kAnchorAfterRtr = "shading.after-rtr";
constexpr const char* kAnchorAfterRtrComposite = "shading.after-rtr-composite";
constexpr const char* kAnchorAfterTonemap = "post.after-tonemap";
constexpr const char* kEpochShading = "shading";
constexpr const char* kEpochOverlay = "overlay";

std::uint32_t Groups(std::uint32_t threads) { return (threads + kThreadsPerGroup - 1u) / kThreadsPerGroup; }

// One warning per key for the life of the process: a missing service or interface is reported once, not every rebuild.
void WarnOnce(const std::string& key, const std::string& message)
{
    static std::mutex mutex;
    static std::set<std::string> warned;
    std::scoped_lock lock(mutex);
    if (warned.insert(key).second) spdlog::warn("Hair: {}", message);
}

std::wstring Widen(const std::string& text) { return std::wstring(text.begin(), text.end()); }

// What a pass's declaration takes from the host: its shader interfaces, whose defines go to every pipeline it declares
// after Begin, and the pipelines themselves.
// What the view, scene and surface-read interfaces read: hair's imports, declared by hair under its own names (the host binds
// them to its resources). An optional one is declared only when the host bound it. Null for an interface whose resources the
// host lists (lighting, surface write).
const std::vector<org::modules::ShaderInterfaceResource>* HairImportsOf(std::string_view id)
{
    using Access = org::modules::ShaderInterfaceAccess;
    const auto make = [](const char* name, Access access, bool optional = false,
                          std::optional<std::pair<std::uint32_t, std::uint32_t>> mips = std::nullopt) {
        org::modules::ShaderInterfaceResource resource;
        resource.name = name;
        resource.access = access;
        resource.optional = optional;
        resource.mips = mips;
        return resource;
    };
    static const std::vector<org::modules::ShaderInterfaceResource> view = {
        make(kHairCameras, Access::ShaderResource),
        make(kHairFrame, Access::ConstantBuffer, true),
    };
    static const std::vector<org::modules::ShaderInterfaceResource> scene = {
        make(kHairInstanceTransforms, Access::ShaderResource),
        make(kHairSkinningInstances, Access::ShaderResource),
        make(kHairBoneMatrices, Access::ShaderResource),
    };
    static const std::vector<org::modules::ShaderInterfaceResource> surfaceRead = {
        make(kHairLinearDepth, Access::ShaderResource, true, std::pair<std::uint32_t, std::uint32_t>{ 0u, 1u }),
        make(kHairProjectedDepth, Access::ShaderResource),
        make(kHairDeviceDepth, Access::ShaderResource, true),
        make(kHairSceneMotion, Access::ShaderResource),
        make(kHairNormalRoughness, Access::ShaderResource, true),
    };
    if (id == kHairViewInterface) return &view;
    if (id == kHairSceneInterface) return &scene;
    if (id == kHairSurfaceReadInterface) return &surfaceRead;
    return nullptr;
}

// Adds an interface's defines to a pipeline's, each name once: the first interface that has it gives its value.
void AddInterfaceDefines(std::vector<org::modules::PipelineShaderDefine>& defines, const org::modules::ShaderInterface& shaderInterface)
{
    for (const auto& [name, value] : shaderInterface.defines) {
        const std::wstring wideName = Widen(name);
        const bool known = std::ranges::any_of(defines, [&](const auto& define) { return define.name == wideName; });
        if (!known) defines.push_back({ wideName, Widen(value) });
    }
}

// Hair::Resolve's shader (HairResolvePipelineDesc).
constexpr const wchar_t* kResolveShader = L"HairShaders/hairResolve.hlsl";
constexpr const wchar_t* kResolveEntry = L"HairResolveCS";
constexpr const char* kResolvePipelineName = "Hair.Resolve";

class HairPassDeclarer {
public:
    HairPassDeclarer(std::shared_ptr<const PassHost> host, org::RenderGraph* graph,
        std::shared_ptr<const std::vector<std::string>> unboundImports)
        : m_host(std::move(host)), m_graph(graph), m_unboundImports(std::move(unboundImports)) {}

    const PassHost& Host() const { return *m_host; }
    org::RenderGraph* Graph() const { return m_graph; }

    // Finds the interfaces a pass uses. hair.view's defines go to every hair pipeline (hairCommon.hlsli includes it);
    // the interfaces listed add theirs. False when a required one is missing: the pass then declares nothing of the host's
    // and records nothing (logged once).
    bool Begin(std::initializer_list<std::string_view> required, std::initializer_list<std::string_view> optional = {})
    {
        m_defines.clear();
        m_found.clear();
        m_declaredNames.clear();
        bool complete = true;
        const auto add = [&](std::string_view id, bool isRequired) {
            const org::modules::ShaderInterface* found = m_host->interfaces ? m_host->interfaces->FindInterface(id) : nullptr;
            if (!found && isRequired) {
                complete = false;
                WarnOnce(std::string("interface ") + std::string(id),
                    std::string("the host has no shader interface ") + std::string(id) + ": the hair passes that need it record nothing");
            }
            if (found) AddInterfaceDefines(m_defines, *found);
            m_found.emplace_back(std::string(id), found);
        };
        add(kHairViewInterface, false);
        for (const std::string_view id : required) add(id, true);
        for (const std::string_view id : optional) add(id, false);
        return complete;
    }

    const org::modules::ShaderInterface* Find(std::string_view id) const
    {
        for (const auto& [name, found] : m_found) {
            if (name == id) return found;
        }
        return nullptr;
    }

    // Whether the graph has every resource that an interface found by Begin lists as optional. Those belong to a host
    // feature that only some builds run, so this says whether this build runs it. False when the interface lists none.
    bool HasOptionalResources(std::string_view id) const
    {
        const org::modules::ShaderInterface* shaderInterface = Find(id);
        if (!shaderInterface || !m_graph) return false;
        bool any = false;
        for (const auto& resource : shaderInterface->resources) {
            if (!resource.optional) continue;
            if (!m_graph->RequestCurrentResource(org::ResourceIdentifier{ resource.name }, true)) return false;
            any = true;
        }
        return any;
    }

    org::modules::ModulePipeline Compute(std::wstring path, std::wstring entry, std::string name,
        std::vector<org::modules::PipelineShaderDefine> defines = {}) const
    {
        if (!m_host->pipelines) return {};
        auto desc = org::modules::ComputePipeline(std::move(path), std::move(entry), std::move(name), std::move(defines));
        desc.defines.insert(desc.defines.end(), m_defines.begin(), m_defines.end());
        return m_host->pipelines->DeclarePipeline(desc);
    }

    org::modules::ModulePipeline Graphics(org::modules::GraphicsPipelineDesc desc) const
    {
        if (!m_host->pipelines) return {};
        desc.defines.insert(desc.defines.end(), m_defines.begin(), m_defines.end());
        return m_host->pipelines->DeclarePipeline(desc);
    }

    org::modules::ModuleCommandSignature Signature(const org::modules::CommandSignatureDesc& desc) const
    {
        return m_host->pipelines ? m_host->pipelines->DeclareCommandSignature(desc) : org::modules::ModuleCommandSignature{};
    }

    // Declares what an interface found by Begin reads, each with its access and mips: hair's imports for the view, scene and
    // surface-read interfaces (HairImportsOf), the host's list for the others. An optional one (every one, with allOptional)
    // is declared only when the graph has it. Nothing takes a view of them: the host's HLSL names them. includeOptional false
    // leaves out the optional ones (a pass that reads them only while a host feature is on). A resource two interfaces of the
    // pass list is declared once, by the first.
    void Declare(org::PassBuilder& builder, std::string_view id, bool allOptional = false,
        bool includeOptional = true) const
    {
        const org::modules::ShaderInterface* shaderInterface = Find(id);
        if (!shaderInterface) return;
        const auto* imports = HairImportsOf(id);
        const auto& resources = imports ? *imports : shaderInterface->resources;
        for (std::size_t index = 0u; index < resources.size(); ++index) {
            const auto& resource = resources[index];
            const org::ResourceIdentifier identifier{ resource.name };
            if (resource.optional && !includeOptional) continue;
            // An optional import the host left unbound cannot be looked up.
            if (imports && resource.optional && m_unboundImports && std::ranges::find(*m_unboundImports, resource.name) != m_unboundImports->end())
                continue;
            if ((resource.optional || allOptional) && (!m_graph || !m_graph->RequestCurrentResource(identifier, true))) continue;
            if (std::ranges::find(m_declaredNames, resource.name) != m_declaredNames.end()) continue;
            m_declaredNames.push_back(resource.name);
            switch (resource.access) {
            case org::modules::ShaderInterfaceAccess::ShaderResource:
                if (resource.mips) builder.ShaderResource(org::Subresources(identifier, org::Mip{ resource.mips->first, resource.mips->second }));
                else if (resource.viewType) builder.ShaderResource(identifier, org::SrvView{ *resource.viewType });
                else builder.ShaderResource(identifier);
                break;
            case org::modules::ShaderInterfaceAccess::UnorderedAccess:
                if (resource.mips) builder.UnorderedAccess(org::Subresources(identifier, org::Mip{ resource.mips->first, resource.mips->second }));
                else if (resource.viewType) builder.UnorderedAccess(identifier, org::UavView{ *resource.viewType });
                else builder.UnorderedAccess(identifier);
                break;
            case org::modules::ShaderInterfaceAccess::ConstantBuffer:
                builder.ConstantBuffer(identifier);
                break;
            }
        }
    }

private:
    std::shared_ptr<const PassHost> m_host;
    org::RenderGraph* m_graph = nullptr;
    std::shared_ptr<const std::vector<std::string>> m_unboundImports; // HairPassContext::unboundImports
    std::vector<org::modules::PipelineShaderDefine> m_defines;
    std::vector<std::pair<std::string, const org::modules::ShaderInterface*>> m_found;
    mutable std::vector<std::string> m_declaredNames;  // this pass's, so far
};

// What every hair pass is made with.
struct HairPassContext {
    std::shared_ptr<HairRuntime> runtime;
    std::shared_ptr<const PassHost> host;
    org::RenderGraph* graph = nullptr;   // the graph the pass is built for, which owns it
    bool opaqueVisibility = false;       // kHairOpaqueVisibility is bound (RenderGraph::IsModuleImportBound)
    std::shared_ptr<const std::vector<std::string>> unboundImports; // the optional imports of HairImportsOf the host left unbound
};

// The optional imports HairImportsOf lists that `graph` has no binding for, for HairPassContext::unboundImports.
std::shared_ptr<const std::vector<std::string>> UnboundHairImports(const org::RenderGraph* graph, const org::IRenderGraphExtension& extension)
{
    auto unbound = std::make_shared<std::vector<std::string>>();
    for (const std::string_view id : { kHairViewInterface, kHairSceneInterface, kHairSurfaceReadInterface }) {
        for (const auto& resource : *HairImportsOf(id)) {
            if (resource.optional && (!graph || !graph->IsModuleImportBound(extension, resource.name))) unbound->push_back(resource.name);
        }
    }
    return unbound;
}

// What a frame's Record needs from the runtime. The passes take it in Prepare, after every pass's Update.
struct HairPassFrame {
    HairFramePlan plan;
    std::uint32_t outputWidth = 0u; // the debug overlay's target
    std::uint32_t outputHeight = 0u;
    bool operator==(const HairPassFrame&) const = default;
};

void AppendPlanRevision(std::vector<uint64_t>& out, const HairFramePlan& plan)
{
    org::modules::AppendRevisionRows(out, plan.instances.data(), plan.instances.size());
    org::modules::AppendRevision(out, plan.select);
    org::modules::AppendRevision(out, plan.simulate);
    org::modules::AppendRevision(out, plan.simulateGroups);
    org::modules::AppendRevision(out, plan.fastGroups);
    org::modules::AppendRevision(out, plan.fastLanesLog2); // step S17h
    org::modules::AppendRevision(out, plan.mainLanesLog2); // step S18b
    org::modules::AppendRevision(out, plan.gatherPoints); // step S18d
    org::modules::AppendRevision(out, plan.restInline);
    org::modules::AppendRevision(out, plan.team);
    org::modules::AppendRevision(out, plan.teamCooperative);
    org::modules::AppendRevision(out, plan.teamOrder); // step S16c
    org::modules::AppendRevision(out, plan.split); // step S15a
    org::modules::AppendRevision(out, plan.splitRounds);
    org::modules::AppendRevision(out, plan.splitRows);
    org::modules::AppendRevision(out, plan.rod);
    org::modules::AppendRevision(out, plan.cosserat);
    org::modules::AppendRevisionRows(out, plan.levelGroupFirst.data(), plan.levelGroupFirst.size());
    org::modules::AppendRevision(out, plan.evaluateGroups);
    org::modules::AppendRevision(out, plan.evaluatePgi); // step S14b
    org::modules::AppendRevision(out, plan.rasterRows);
    org::modules::AppendRevision(out, plan.debugView);
    org::modules::AppendRevision(out, plan.renderPath);
    org::modules::AppendRevision(out, plan.reactiveMask);
    org::modules::AppendRevision(out, plan.rasterCulled);
    org::modules::AppendRevision(out, plan.volumeVoxels);
    org::modules::AppendRevision(out, plan.volumeRows);
    org::modules::AppendRevision(out, plan.shadows);
    org::modules::AppendRevision(out, plan.shadowEvaluateGroups);
    org::modules::AppendRevision(out, plan.shadowRasterRows);
    org::modules::AppendRevision(out, plan.probe);
    org::modules::AppendRevision(out, plan.grid);
    org::modules::AppendRevision(out, plan.gridGroupFirst);
    org::modules::AppendRevision(out, plan.gridGroups);
    org::modules::AppendRevision(out, plan.rootCheckCount);
    org::modules::AppendRevisionRows(out, plan.meshFields.data(), plan.meshFields.size());
    org::modules::AppendRevision(out, plan.colliderRows); // step S11d
}

// A hair pass declares the plugin's buffers, which appear with the first groom and whose visibility target is made
// again at a new resolution. Until then it declares nothing of the plugin's and records nothing.
template<class Derived, class Bindings>
class HairPass : public org::TypedRenderGraphPass<Derived, HairPassFrame, Bindings>, public org::IDynamicDeclaredResources {
public:
    explicit HairPass(HairPassContext context)
        : m_runtime(std::move(context.runtime)), m_declarer(std::move(context.host), context.graph, std::move(context.unboundImports)), m_opaqueVisibility(context.opaqueVisibility) {}
    void Initialize() {}

    bool DeclaredResourcesChanged() const override { return m_declared != m_runtime->GpuBuffers(); }

    // What Record bakes in: the frame's plan. Everything else the shaders read from GPU memory.
    void Revision(std::vector<uint64_t>& out) const
    {
        org::modules::AppendPipelineRevision(out, m_pipeline);
        AppendPlanRevision(out, m_runtime->FramePlan());
    }

    HairPassFrame Prepare(const Bindings& bindings, const org::PassPrepareContext& preparation) const
    {
        HairPassFrame frame;
        if (!bindings.hasBuffers) return frame;
        frame.plan = m_runtime->FramePlan();
        if (const auto hairFrame = org::modules::ReadHostFrame<HairFrame>(preparation.preparationData)) {
            const HairHostFrame& host = hairFrame->host;
            frame.outputWidth = host.outputWidth;
            frame.outputHeight = host.outputHeight;
        }
        return frame;
    }

protected:
    // Stage 4 M0: the dynamic wind field where its producer (the ProceduralWind plugin) is in this graph and the host
    // implements hair.wind. Hair links no wind plugin: it finds the field's resources by its optional imports
    // (kHairWindFrameState, whose descriptor the shaders take as a root constant, and the slices the frame state names,
    // declared so that their descriptors are readable) and reads them through the interface (hairDrag.hlsli). The frame
    // state's token, and whether it was declared.
    bool DeclareWind(org::PassBuilder& builder, org::DeclaredViewToken& frameState) const
    {
        org::RenderGraph* graph = m_declarer.Graph();
        if (!graph || !m_declarer.Find(kHairWindInterface)) return false;
        m_declarer.Declare(builder, kHairWindInterface, true);
        const auto state = graph->RequestResourcePtr(org::ResourceIdentifier{ kHairWindFrameState }, true);
        if (!state) return false;
        frameState = builder.ShaderResource(state).View();
        for (const char* slice : { kHairWindFieldSlice0, kHairWindFieldSlice1 }) {
            if (const auto resource = graph->RequestResourcePtr(org::ResourceIdentifier{ slice }, true)) builder.ShaderResource(resource);
        }
        return true;
    }

    // A pass whose host interfaces are missing: it keeps following the buffers (DeclaredResourcesChanged) but declares
    // nothing and records nothing.
    template<class B>
    B Unavailable(B bindings)
    {
        m_declared = m_runtime->GpuBuffers();
        return bindings;
    }

    // The buffers this declaration uses, or null before the first groom and before the first frame's target.
    const HairGpuBuffers* DeclareBuffers()
    {
        m_declared = m_runtime->GpuBuffers();
        return m_declared && m_declared->visibility ? m_declared.get() : nullptr;
    }

    std::shared_ptr<HairRuntime> m_runtime;
    HairPassDeclarer m_declarer;
    bool m_opaqueVisibility = false;
    std::shared_ptr<const HairGpuBuffers> m_declared;
    org::modules::ModulePipeline m_pipeline;
};

struct HairRootCheckBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken instances, rootBindings, rootCheck, rootCheckList, frameState;
    bool hasBuffers = false;
};

// The plugin's per-frame work on the render thread, in its Update: it makes the buffers at the first groom, uploads new
// grooms and changed instance rows, resolves each instance's entity, lends guide rows and decides the frame's plan for
// every hair pass. What it records is the self-check's (hair.selfcheck, hairRootCheck.hlsl): in a frame that samples,
// the root frames of the listed roots into the check buffer. No buffer holds root frames otherwise: each pass works out
// the ones it needs.
class HairRootCheckPass final : public HairPass<HairRootCheckPass, HairRootCheckBindings> {
public:
    using HairPass::HairPass;

    HairRootCheckBindings Declare(org::PassBuilder& builder)
    {
        HairRootCheckBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairSceneInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairRootCheck.hlsl", L"HairRootCheckCS", "Hair.RootCheck");
        if (!interfaces) return Unavailable(std::move(bindings));
        // Read by name in the shader (hair.scene): the entities' transforms and the bone palettes.
        m_declarer.Declare(builder, kHairSceneInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.rootBindings = builder.ShaderResource(buffers->rootBindings).View();
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.rootCheckList = builder.ShaderResource(buffers->rootCheckList).View();
            bindings.rootCheck = builder.UnorderedAccess(buffers->rootCheck).View();
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    void Update(const org::UpdateExecutionContext& execution) override
    {
        // The frame, the render size, the main view (as the select pass's frustum test reads it from the camera) and the
        // transform rows this frame binds, as the host published them.
        const auto hairFrame = org::modules::ReadHostFrame<HairFrame>(execution.hostData);
        if (!hairFrame) return;
        m_runtime->UpdateFrame(hairFrame->inputs,
            [this](const std::shared_ptr<org::Buffer>& buffer, std::size_t byteOffset, const void* data, std::size_t byteCount) {
                UploadBufferData(data, byteCount, org::runtime::UploadTarget::FromShared(buffer), byteOffset);
            });
    }

    static void Record(const HairRootCheckBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || frame.plan.rootCheckCount == 0u) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.instances);
        constants[1] = recording.Index(bindings.rootBindings);
        constants[2] = recording.Index(bindings.rootCheck);
        constants[3] = recording.Index(bindings.rootCheckList);
        constants[4] = recording.Index(bindings.frameState);
        constants[5] = frame.plan.rootCheckCount;
        org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, Groups(frame.plan.rootCheckCount));
    }
};

struct HairSimulateBindings {
    org::modules::ModulePipeline pipeline;
    org::modules::ModulePipeline pipelineRod; // the simulate pass's rod solver
    org::modules::ModulePipeline pipelineCosserat; // and its cosserat solver
    org::modules::ModulePipeline pipelineRodTeam; // step S12d: the rod solver's team kernel (hair.sim dispatch "team")
    org::modules::ModulePipeline pipelineSort; // step S16c: its guides' order (hair.sim team_order)
    org::modules::ModulePipeline pipelineGather; // step S18d: the frame start's grid gather, every guide point at once
    // Step S15a: the split kernels (hair.sim dispatch "split"): frame start, the part's four phases, the parts left, frame end.
    struct SplitPipelines { org::modules::ModulePipeline clear, beginStart, solve, solveSerial, tail, finish, end; };
    SplitPipelines split;
    org::DeclaredViewToken splitThreads, splitThreads3, splitGroups, splitRounds, splitArgs0, splitArgs1, splitLists;
    org::modules::ModuleCommandSignature splitSignature;
    org::DeclaredViewToken instances, clusters, strands, rootBindings, points, guideStrandIndices, guidePointRanges,
        guidePoints, colliders, colliderLists, simFrame, simMetrics, guideBindings, simGroups, simPrevious, simScratch, guideFrames, guideRodRest,
        simTrace, guideDebug, guideRestPoints, simGrid, gridState, guideConstraints, ties, meshColliders, meshFields, meshSkinned, meshTriangles,
        gridAir, contactLoad, coverPins, simOrder;
    // Stage 4 M0: the ProceduralWind plugin's frame state (Extensions/DynamicWindField.h), when it is in the graph.
    org::DeclaredViewToken windFrame;
    bool hasWind = false;
    bool hasBuffers = false;
};

// Guide simulation (HairSimulateCS): one dispatch over the frame's simulation thread groups (HairSimGroup), which cover
// the guides of every simulated instance that can have work; one thread per guide. The frame's steps, every control
// and each instance's simulation level are in GPU memory.
class HairSimulatePass final : public HairPass<HairSimulatePass, HairSimulateBindings> {
public:
    using HairPass::HairPass;

    HairSimulateBindings Declare(org::PassBuilder& builder)
    {
        HairSimulateBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairSceneInterface }, { kHairWindInterface });
        // (Step S17f: with HAIR_SIM_FAST_KERNEL, for the fast solver's own code in the shared body; hairSimulateBegin.hlsli.)
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairSimulate.hlsl", L"HairSimulateCS", "Hair.Simulate", { { L"HAIR_SIM_FAST_KERNEL", L"1" } });
        bindings.pipelineRod = m_declarer.Compute(
            L"HairShaders/hairSimulate.hlsl", L"HairSimulateRodCS", "Hair.SimulateRod");
        bindings.pipelineCosserat = m_declarer.Compute(
            L"HairShaders/hairSimulate.hlsl", L"HairSimulateCosseratCS", "Hair.SimulateCosserat");
        bindings.pipelineRodTeam = m_declarer.Compute(
            L"HairShaders/hairSimulate.hlsl", L"HairSimulateRodTeamCS", "Hair.SimulateRodTeam");
        bindings.pipelineSort = m_declarer.Compute(
            L"HairShaders/hairSimulate.hlsl", L"HairSimulateSortCS", "Hair.SimulateSort");
        bindings.pipelineGather = m_declarer.Compute(
            L"HairShaders/hairSimulate.hlsl", L"HairSimulateGatherCS", "Hair.SimulateGather");
        // Step S15a: the split kernels (hairSimulateSplitKernels.hlsli), compiled with HAIR_SIM_SPLIT.
        {
            const auto split = [this](const wchar_t* entry, const char* name) {
                return m_declarer.Compute(L"HairShaders/hairSimulate.hlsl", entry, name, { { L"HAIR_SIM_SPLIT", L"1" } });
            };
            auto& kernels = bindings.split;
            kernels.clear = split(L"HairSimulateSplitClearCS", "Hair.SimulateSplitClear");
            kernels.beginStart = split(L"HairSimulateSplitBeginStartCS", "Hair.SimulateSplitBeginStart");
            kernels.solve = split(L"HairSimulateSplitSolveCS", "Hair.SimulateSplitSolve");
            kernels.solveSerial = split(L"HairSimulateSplitSolveSerialCS", "Hair.SimulateSplitSolveSerial");
            kernels.tail = split(L"HairSimulateSplitTailCS", "Hair.SimulateSplitTail");
            kernels.finish = split(L"HairSimulateSplitFinishCS", "Hair.SimulateSplitFinish");
            kernels.end = split(L"HairSimulateSplitEndCS", "Hair.SimulateSplitEnd");
        }
        bindings.splitSignature = m_declarer.Signature(org::modules::RawDispatchCommandSignature());
        if (!interfaces) return Unavailable(std::move(bindings));
        bindings.hasWind = DeclareWind(builder, bindings.windFrame);
        // For the guides' root frames and the colliders: the entities' transforms and the bone palettes.
        m_declarer.Declare(builder, kHairSceneInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.clusters = builder.ShaderResource(buffers->clusters).View();
            bindings.strands = builder.ShaderResource(buffers->strands).View();
            bindings.rootBindings = builder.ShaderResource(buffers->rootBindings).View();
            bindings.points = builder.ShaderResource(buffers->points).View();
            bindings.guideStrandIndices = builder.ShaderResource(buffers->guideStrandIndices).View();
            bindings.guidePointRanges = builder.ShaderResource(buffers->guidePointRanges).View();
            bindings.colliders = builder.ShaderResource(buffers->colliders).View();
            bindings.colliderLists = builder.ShaderResource(buffers->colliderLists).View(); // step S11d
            bindings.simFrame = builder.ShaderResource(buffers->simFrame).View();
            bindings.guideBindings = builder.ShaderResource(buffers->guideBindings).View();
            bindings.simGroups = builder.ShaderResource(buffers->simGroups).View();
            bindings.simPrevious = builder.ShaderResource(buffers->simPrevious).View();
            bindings.simScratch = builder.UnorderedAccess(buffers->simScratch).View();
            bindings.guideRodRest = builder.ShaderResource(buffers->guideRodRest).View();
            bindings.guideFrames = builder.UnorderedAccess(buffers->guideFrames).View();
            bindings.guidePoints = builder.UnorderedAccess(buffers->guidePoints).View();
            bindings.simMetrics = builder.UnorderedAccess(buffers->simMetrics).View();
            bindings.simTrace = builder.UnorderedAccess(buffers->simTrace).View();
            bindings.guideDebug = builder.UnorderedAccess(buffers->guideDebug).View();
            bindings.guideRestPoints = builder.ShaderResource(buffers->guideRestPoints).View();
            bindings.simGrid = builder.ShaderResource(buffers->simGrid).View();
            bindings.gridState = builder.ShaderResource(buffers->gridState).View();
            bindings.gridAir = builder.ShaderResource(buffers->gridAir).View(); // stage 4 M1
            bindings.guideConstraints = builder.ShaderResource(buffers->guideConstraints).View(); // step S7
            bindings.ties = builder.ShaderResource(buffers->ties).View();
            bindings.meshColliders = builder.ShaderResource(buffers->meshColliders).View(); // step S8a
            bindings.meshFields = builder.ShaderResource(buffers->meshFields).View();
            bindings.meshSkinned = builder.ShaderResource(buffers->meshSkinned).View();
            bindings.meshTriangles = builder.ShaderResource(buffers->meshTriangles).View();
            bindings.contactLoad = builder.ShaderResource(buffers->contactLoad).View(); // step S10b
            bindings.coverPins = builder.UnorderedAccess(buffers->coverPins).View(); // step S11e
            bindings.splitThreads = builder.UnorderedAccess(buffers->splitThreads).View(); // step S15a
            bindings.splitGroups = builder.UnorderedAccess(buffers->splitGroups).View();
            bindings.splitThreads3 = builder.UnorderedAccess(buffers->splitThreads3).View();
            bindings.splitRounds = builder.UnorderedAccess(buffers->splitRounds).View();
            bindings.splitArgs0 = builder.UnorderedAccess(buffers->splitArgs0).View();
            bindings.splitArgs1 = builder.UnorderedAccess(buffers->splitArgs1).View();
            bindings.splitLists = builder.UnorderedAccess(buffers->splitLists).View();
            bindings.simOrder = builder.UnorderedAccess(buffers->simOrder).View(); // step S16c
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairSimulateBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || !frame.plan.simulate) return;
        org::modules::record::MiscConstants constants{};
        constants[22] = recording.Index(bindings.simGrid);
        constants[23] = recording.Index(bindings.gridState);
        constants[24] = recording.Index(bindings.guideConstraints);
        constants[25] = recording.Index(bindings.ties);
        constants[26] = recording.Index(bindings.meshColliders);
        constants[27] = recording.Index(bindings.meshFields);
        constants[28] = recording.Index(bindings.meshSkinned);
        constants[29] = recording.Index(bindings.meshTriangles);
        constants[19] = recording.Index(bindings.simTrace);
        // Step S4f: the guide view's live metrics, while it is on (HAIR_INVALID_INDEX: not written).
        constants[20] = frame.plan.debugView == HairDebugView::Guides ? recording.Index(bindings.guideDebug) : HAIR_INVALID_INDEX;
        constants[21] = recording.Index(bindings.guideRestPoints);
        constants[17] = recording.Index(bindings.guideFrames);
        constants[18] = recording.Index(bindings.guideRodRest);
        constants[0] = recording.Index(bindings.instances);
        constants[1] = recording.Index(bindings.clusters);
        constants[2] = recording.Index(bindings.strands);
        constants[3] = recording.Index(bindings.rootBindings);
        constants[16] = recording.Index(bindings.simScratch);
        constants[5] = recording.Index(bindings.points);
        constants[6] = recording.Index(bindings.guideStrandIndices);
        constants[7] = recording.Index(bindings.guidePointRanges);
        constants[8] = recording.Index(bindings.guidePoints);
        constants[9] = recording.Index(bindings.colliders);
        constants[33] = recording.Index(bindings.colliderLists); // step S11d
        constants[15] = recording.Index(bindings.simPrevious);
        constants[10] = recording.Index(bindings.simFrame);
        constants[11] = recording.Index(bindings.simMetrics);
        constants[12] = 0u; // the first row of the dispatch's groups
        constants[13] = recording.Index(bindings.guideBindings);
        constants[14] = recording.Index(bindings.simGroups);
        constants[30] = bindings.hasWind ? recording.Index(bindings.windFrame) : HAIR_INVALID_INDEX; // stage 4 M0
        constants[31] = recording.Index(bindings.gridAir); // stage 4 M1
        constants[32] = recording.Index(bindings.contactLoad); // step S10b
        constants[34] = frame.plan.restInline ? 1u : 0u; // step S11c: hair.sim dispatch "inline"
        constants[35] = recording.Index(bindings.coverPins); // step S11e
        constants[36] = frame.plan.teamCooperative; // step S12d
        constants[47] = recording.Index(bindings.simOrder); // step S16c
        if (frame.plan.simulateGroups != 0u && frame.plan.teamOrder) {
            // Step S16c: each instance's guides sorted into its groups by last frame's work (the group of each instance's first row sorts).
            org::modules::record::DispatchCompute(recording, bindings.pipelineSort, constants, frame.plan.simulateGroups);
            recording.UavBarrier();
        }
        // Step S18d: the frame start's grid gather for every guide point of both dispatches' rows (HairSimulateGatherCS), one thread a point,
        // before the solvers' kernels, which apply it (HAIR_SIM_PREGATHERED; the split kernels keep their own, HairTeamPreGather).
        const std::uint32_t gatherRows = frame.plan.simulateGroups + frame.plan.fastGroups;
        if (frame.plan.grid && gatherRows != 0u && frame.plan.gatherPoints > 2u && !(frame.plan.team && frame.plan.split)) {
            constants[12] = 0u;
            org::modules::record::DispatchCompute(recording, bindings.pipelineGather, constants, gatherRows, frame.plan.gatherPoints - 2u);
            recording.UavBarrier();
            constants[4] = 1u;
        }
        if (frame.plan.simulateGroups != 0u && frame.plan.team && frame.plan.split) {
            // Step S15a: the split kernels, each behind a barrier (the group's state in Hair.SplitThreads and Hair.SplitGroups between them).
            constants[37] = recording.Index(bindings.splitThreads);
            constants[38] = recording.Index(bindings.splitGroups);
            constants[39] = frame.plan.splitRows; // a thread-state field's rows (the last the trash row)
            constants[40] = recording.Index(bindings.splitThreads3);
            constants[41] = recording.Index(bindings.splitRounds);
            constants[42] = recording.Index(bindings.splitArgs0);
            constants[43] = recording.Index(bindings.splitArgs1);
            constants[44] = recording.Index(bindings.splitLists);
            constants[46] = frame.plan.splitRows / 64u; // a list's entries (HairCapacities::splitGuides / 64)
            const auto& kernels = bindings.split;
            const std::array<org::ResourceBindingToken, 2> args = { bindings.splitArgs0.Resource(), bindings.splitArgs1.Resource() };
            // (A round's arguments are written by the round before as unordered access, then read as indirect arguments.)
            const auto turn = [&](std::uint32_t parity, bool toArguments) {
                recording.BufferBarriers({ args[parity] },
                    toArguments ? rhi::ResourceAccessType::UnorderedAccess : rhi::ResourceAccessType::IndirectArgument,
                    toArguments ? rhi::ResourceAccessType::IndirectArgument : rhi::ResourceAccessType::UnorderedAccess,
                    toArguments ? rhi::ResourceSyncState::ComputeShading : rhi::ResourceSyncState::ExecuteIndirect,
                    toArguments ? rhi::ResourceSyncState::ExecuteIndirect : rhi::ResourceSyncState::ComputeShading);
            };
            // (Each round's kernels take the groups the round before listed: a kind's arguments are three uints of the round's block.)
            const auto listed = [&](const org::modules::ModulePipeline& pipeline, std::uint32_t round, std::uint32_t kind) {
                constants[45] = round;
                org::modules::record::DispatchComputeIndirect(recording, pipeline, constants, bindings.splitSignature, args[round & 1u],
                    (static_cast<std::uint64_t>(round) * HAIR_SPLIT_ARGS_BLOCK + kind * 3u) * sizeof(std::uint32_t));
                recording.UavBarrier();
            };
            constants[45] = 0u;
            org::modules::record::DispatchCompute(recording, kernels.clear, constants, 1u);
            recording.UavBarrier();
            org::modules::record::DispatchCompute(recording, kernels.beginStart, constants, frame.plan.simulateGroups);
            recording.UavBarrier();
            turn(0u, true);
            const std::uint32_t rounds = frame.plan.splitRounds;
            for (std::uint32_t round = 0u; round < rounds; ++round) {
                listed(kernels.solve, round, 1u);
                listed(kernels.solveSerial, round, 2u);
                listed(kernels.tail, round, 0u);
                turn((round + 1u) & 1u, true);
                turn(round & 1u, false);
            }
            listed(kernels.finish, rounds, 0u);
            turn(rounds & 1u, false);
            constants[45] = 0u;
            org::modules::record::DispatchCompute(recording, kernels.end, constants, frame.plan.simulateGroups);
        } else if (frame.plan.simulateGroups != 0u) {
            // Step S18b: the fast solver's kernel takes its lanes a guide here too (bits 8-11; 0 unless a guide needs them).
            const bool fastMain = !frame.plan.team && !frame.plan.rod && !frame.plan.cosserat;
            constants[34] |= fastMain ? frame.plan.mainLanesLog2 << 8u : 0u;
            org::modules::record::DispatchCompute(recording,
                frame.plan.team ? bindings.pipelineRodTeam : frame.plan.rod ? bindings.pipelineRod : (frame.plan.cosserat ? bindings.pipelineCosserat : bindings.pipeline), constants,
                fastMain ? frame.plan.simulateGroups << frame.plan.mainLanesLog2 : frame.plan.simulateGroups);
        }
        // Step S9: the far tier's instances, by the fast solver, after the frame solver's (disjoint rows: no barrier); step S17b:
        // and the instances that chose the fast solver (HairInstanceInfo::solver).
        if (frame.plan.fastGroups != 0u) {
            constants[12] = frame.plan.simulateGroups;
            // Step S17c: the fast solver's rest test; step S17h: its lanes a guide (log2, bits 8-11), that many groups a row.
            constants[34] = (frame.plan.restInline ? 1u : 0u) | (frame.plan.fastLanesLog2 << 8u);
            org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, frame.plan.fastGroups << frame.plan.fastLanesLog2);
        }
    }
};

// Simulation LOD (HairGuideLevelCS): the guides the solver does not own are evaluated from their parents, and the ones
// in a blend are pulled toward that. One dispatch per guide level over that level's guides of every simulated instance
// (the frame's HairSimGroup rows), coarsest first, each behind a barrier: a level reads the rows the level below wrote.
class HairGuideLevelsPass final : public HairPass<HairGuideLevelsPass, HairSimulateBindings> {
public:
    using HairPass::HairPass;

    HairSimulateBindings Declare(org::PassBuilder& builder)
    {
        HairSimulateBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairSceneInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairGuideLevels.hlsl", L"HairGuideLevelCS", "Hair.GuideLevels");
        if (!interfaces) return Unavailable(std::move(bindings));
        // For the guides' root frames: the entities' transforms and the bone palettes.
        m_declarer.Declare(builder, kHairSceneInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.clusters = builder.ShaderResource(buffers->clusters).View();
            bindings.strands = builder.ShaderResource(buffers->strands).View();
            bindings.rootBindings = builder.ShaderResource(buffers->rootBindings).View();
            bindings.points = builder.ShaderResource(buffers->points).View();
            bindings.guideStrandIndices = builder.ShaderResource(buffers->guideStrandIndices).View();
            bindings.guidePointRanges = builder.ShaderResource(buffers->guidePointRanges).View();
            bindings.simFrame = builder.ShaderResource(buffers->simFrame).View();
            bindings.guideBindings = builder.ShaderResource(buffers->guideBindings).View();
            bindings.simGroups = builder.ShaderResource(buffers->simGroups).View();
            bindings.simPrevious = builder.ShaderResource(buffers->simPrevious).View();
            bindings.guidePoints = builder.UnorderedAccess(buffers->guidePoints).View();
            bindings.guideFrames = builder.UnorderedAccess(buffers->guideFrames).View();
            bindings.simMetrics = builder.UnorderedAccess(buffers->simMetrics).View();
            bindings.guideRestPoints = builder.ShaderResource(buffers->guideRestPoints).View();
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairSimulateBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || !frame.plan.simulate) return;
        org::modules::record::MiscConstants constants{};
        constants[16] = recording.Index(bindings.guideFrames);
        constants[17] = recording.Index(bindings.guideRestPoints);
        constants[0] = recording.Index(bindings.instances);
        constants[1] = recording.Index(bindings.clusters);
        constants[2] = recording.Index(bindings.strands);
        constants[3] = recording.Index(bindings.rootBindings);
        constants[5] = recording.Index(bindings.points);
        constants[6] = recording.Index(bindings.guideStrandIndices);
        constants[7] = recording.Index(bindings.guidePointRanges);
        constants[8] = recording.Index(bindings.guidePoints);
        constants[9] = recording.Index(bindings.guideBindings);
        constants[15] = recording.Index(bindings.simPrevious);
        constants[10] = recording.Index(bindings.simFrame);
        constants[11] = recording.Index(bindings.simMetrics);
        constants[13] = recording.Index(bindings.simGroups);
        for (std::uint32_t level = 0u; level < HAIR_MAX_GUIDE_LEVELS; ++level) {
            const std::uint32_t groups = frame.plan.levelGroupFirst[level + 1u] - frame.plan.levelGroupFirst[level];
            if (groups == 0u) continue;
            constants[12] = frame.plan.levelGroupFirst[level];
            org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, groups);
            recording.UavBarrier();
        }
    }
};

struct HairCollidersBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken sceneColliders, colliders, meshColliders, simPrevious;
    bool hasBuffers = false;
};

// Step S11d (hairColliders.hlsl; docs/hair.md, "Colliders"): the scene's colliders this frame, before the mesh field, grid, simulate and
// evaluate passes: one thread per row of Hair.SceneColliders, into Hair.ColliderStates (world poses at both ends of the frame, the
// moved, turned and placed flags, the travel and the swept box).
class HairCollidersPass final : public HairPass<HairCollidersPass, HairCollidersBindings> {
public:
    using HairPass::HairPass;

    HairCollidersBindings Declare(org::PassBuilder& builder)
    {
        HairCollidersBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairSceneInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairColliders.hlsl", L"HairColliderStatesCS", "Hair.ColliderStates");
        if (!interfaces) return Unavailable(std::move(bindings));
        m_declarer.Declare(builder, kHairSceneInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.sceneColliders = builder.ShaderResource(buffers->sceneColliders).View();
            bindings.colliders = builder.UnorderedAccess(buffers->colliders).View();
            bindings.meshColliders = builder.ShaderResource(buffers->meshColliders).View();
            bindings.simPrevious = builder.ShaderResource(buffers->simPrevious).View();
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairCollidersBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || frame.plan.colliderRows == 0u) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.sceneColliders);
        constants[1] = recording.Index(bindings.colliders);
        constants[2] = recording.Index(bindings.meshColliders);
        constants[3] = recording.Index(bindings.simPrevious);
        constants[4] = frame.plan.colliderRows;
        org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, Groups(frame.plan.colliderRows));
    }
};

struct HairMeshFieldBindings {
    org::modules::ModulePipeline skin, clear, splat, seed, jump, winding, windingSum, finalize, closeSeed, closeJump, closeResolve, closeApply;
    org::DeclaredViewToken meshColliders, meshVertices, meshTriangles, meshSkinned, meshFields, scratchA, scratchB;
    bool hasBuffers = false;
};

// Step S8a: the mesh colliders' fields (hairMeshField.hlsl), before the grid and simulate passes: for each collider the frame
// builds (HairFramePlan::meshFields), its proxy skinned, the splat's seeds cleared, its triangles splatted into the band, the
// seeds made triangle ids, the jump flood (steps from the box's largest power of two down to 1, then 1 again), the winding
// numbers along z (crossings, then a sum up each column) and the signed distances written, each behind a barrier; step S10c:
// then, for a collider closed by a radius, the closing's seeds, flood, resolve and apply.
class HairMeshFieldPass final : public HairPass<HairMeshFieldPass, HairMeshFieldBindings> {
public:
    using HairPass::HairPass;

    HairMeshFieldBindings Declare(org::PassBuilder& builder)
    {
        HairMeshFieldBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairSceneInterface });
        const auto entry = [this](const wchar_t* name, const char* label) {
            return m_declarer.Compute(L"HairShaders/hairMeshField.hlsl", name, label);
        };
        bindings.skin = m_pipeline = entry(L"HairMeshSkinCS", "Hair.MeshSkin");
        bindings.clear = entry(L"HairMeshClearCS", "Hair.MeshClear");
        bindings.splat = entry(L"HairMeshSplatCS", "Hair.MeshSplat");
        bindings.seed = entry(L"HairMeshSeedCS", "Hair.MeshSeed");
        bindings.jump = entry(L"HairMeshJumpCS", "Hair.MeshJump");
        bindings.winding = entry(L"HairMeshWindingCS", "Hair.MeshWinding");
        bindings.windingSum = entry(L"HairMeshWindingSumCS", "Hair.MeshWindingSum");
        bindings.finalize = entry(L"HairMeshFinalizeCS", "Hair.MeshFinalize");
        bindings.closeSeed = entry(L"HairMeshCloseSeedCS", "Hair.MeshCloseSeed");
        bindings.closeJump = entry(L"HairMeshCloseJumpCS", "Hair.MeshCloseJump");
        bindings.closeResolve = entry(L"HairMeshCloseResolveCS", "Hair.MeshCloseResolve");
        bindings.closeApply = entry(L"HairMeshCloseApplyCS", "Hair.MeshCloseApply");
        if (!interfaces) return Unavailable(std::move(bindings));
        // The bone palettes, by name (hair.scene).
        m_declarer.Declare(builder, kHairSceneInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.meshColliders = builder.ShaderResource(buffers->meshColliders).View();
            bindings.meshVertices = builder.ShaderResource(buffers->meshVertices).View();
            bindings.meshTriangles = builder.ShaderResource(buffers->meshTriangles).View();
            bindings.meshSkinned = builder.UnorderedAccess(buffers->meshSkinned).View();
            bindings.meshFields = builder.UnorderedAccess(buffers->meshFields).View();
            bindings.scratchA = builder.UnorderedAccess(buffers->meshScratchA).View();
            bindings.scratchB = builder.UnorderedAccess(buffers->meshScratchB).View();
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairMeshFieldBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || frame.plan.meshFields.empty()) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.meshColliders);
        constants[1] = recording.Index(bindings.meshVertices);
        constants[2] = recording.Index(bindings.meshTriangles);
        constants[3] = recording.Index(bindings.meshSkinned);
        constants[4] = recording.Index(bindings.meshFields);
        constants[5] = recording.Index(bindings.scratchA);
        constants[6] = recording.Index(bindings.scratchB);
        for (const HairMeshFieldBuild& build : frame.plan.meshFields) {
            constants[7] = build.row;
            constants[8] = 0u;
            org::modules::record::DispatchCompute(recording, bindings.skin, constants, Groups(build.vertices));
            org::modules::record::DispatchCompute(recording, bindings.clear, constants, Groups(build.cells));
            recording.UavBarrier();
            org::modules::record::DispatchCompute(recording, bindings.splat, constants, Groups(build.triangles));
            recording.UavBarrier();
            org::modules::record::DispatchCompute(recording, bindings.seed, constants, Groups(build.cells));
            recording.UavBarrier();
            // The flood: the ids start in A; each pass reads one buffer and writes the other (bit 31: they are in B).
            bool inB = false;
            for (std::uint32_t step = build.firstJump, extra = 1u;; step = step > 1u ? step / 2u : 1u) {
                constants[8] = step | (inB ? 0x80000000u : 0u);
                org::modules::record::DispatchCompute(recording, bindings.jump, constants, Groups(build.cells));
                recording.UavBarrier();
                inB = !inB;
                if (step == 1u) {
                    if (extra == 0u) break;
                    --extra;
                }
            }
            // The winding numbers in the other buffer (HairMeshColumnCrossing), then the signed distances.
            constants[8] = (inB ? 0x80000000u : 0u) | 1u;
            org::modules::record::DispatchCompute(recording, bindings.clear, constants, Groups(build.cells));
            recording.UavBarrier();
            org::modules::record::DispatchCompute(recording, bindings.winding, constants, Groups(build.triangles));
            recording.UavBarrier();
            org::modules::record::DispatchCompute(recording, bindings.windingSum, constants, Groups(build.columns));
            recording.UavBarrier();
            org::modules::record::DispatchCompute(recording, bindings.finalize, constants, Groups(build.cells));
            recording.UavBarrier();
            // Step S10c: the gap closing (the collider's closeRadius): its seeds into A, the flood, each cell's closed
            // distance into the other buffer, then into the field.
            if (build.close) {
                constants[8] = 0u;
                org::modules::record::DispatchCompute(recording, bindings.closeSeed, constants, Groups(build.cells));
                recording.UavBarrier();
                inB = false;
                for (std::uint32_t step = build.firstJump, extra = 1u;; step = step > 1u ? step / 2u : 1u) {
                    constants[8] = step | (inB ? 0x80000000u : 0u);
                    org::modules::record::DispatchCompute(recording, bindings.closeJump, constants, Groups(build.cells));
                    recording.UavBarrier();
                    inB = !inB;
                    if (step == 1u) {
                        if (extra == 0u) break;
                        --extra;
                    }
                }
                constants[8] = inB ? 0x80000000u : 0u;
                org::modules::record::DispatchCompute(recording, bindings.closeResolve, constants, Groups(build.cells));
                recording.UavBarrier();
                org::modules::record::DispatchCompute(recording, bindings.closeApply, constants, Groups(build.cells));
                recording.UavBarrier();
            }
        }
    }
};

struct HairGridBindings {
    org::modules::ModulePipeline clear, splat, measure, air;
    // Stage 4 M2: the local air field's passes (hairAir.hlsl).
    org::modules::ModulePipeline airAdvect, airVorticity, airForces, airPressure, airProject, airExchange, airMeasure;
    org::DeclaredViewToken instances, guidePointRanges, guidePoints, guideRestPoints, simGrid, gridState, simFrame, simMetrics, simGroups,
        simPrevious, gridAir, colliders, colliderLists, meshColliders, meshFields, airWork, guideRodRest;
    // Stage 4 M1: the ProceduralWind plugin's frame state, when it is in the graph (the air pass's free air, as the simulate pass's).
    org::DeclaredViewToken windFrame;
    bool hasWind = false;
    bool hasBuffers = false;
};

// The collective grid (step S5, hairGrid.hlsl): before the simulate pass, every simulated instance with a grid this frame has
// its cells cleared, every guide splatted into them from the rows the frame before left, and the grid measured; the simulate
// pass then gathers from it.
struct HairContactBindings {
    org::modules::ModulePipeline clear, list, find, solve;
    org::DeclaredViewToken instances, guidePointRanges, guidePoints, guideRestPoints, guideRodRest, simFrame, simMetrics, simGroups,
        contacts, contactLoad, contactHeads, contactNodes, guideContactRadii;
    bool hasBuffers = false;
};

// Step S10b, guide contacts (hairContact.hlsl; docs/hair.md, "Guide contacts"): after the grid pass and before the simulate
// pass, in a frame that takes a step and has an instance with contacts: the hash's buckets cleared, then three dispatches over
// the guide levels' rows (every guide of every simulated instance; the guides of instances without contacts return at once)
// with a barrier after each: list the segments, find and keep the contacts, solve their forces into the load rows.
class HairContactPass final : public HairPass<HairContactPass, HairContactBindings> {
public:
    using HairPass::HairPass;

    HairContactBindings Declare(org::PassBuilder& builder)
    {
        HairContactBindings bindings{};
        m_declarer.Begin({});
        bindings.clear = m_declarer.Compute(L"HairShaders/hairContact.hlsl", L"HairContactClearCS", "Hair.ContactClear");
        bindings.list = m_pipeline = m_declarer.Compute(L"HairShaders/hairContact.hlsl", L"HairContactListCS", "Hair.ContactList");
        bindings.find = m_declarer.Compute(L"HairShaders/hairContact.hlsl", L"HairContactFindCS", "Hair.ContactFind");
        bindings.solve = m_declarer.Compute(L"HairShaders/hairContact.hlsl", L"HairContactSolveCS", "Hair.ContactSolve");
        if (const auto* buffers = DeclareBuffers()) {
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.guidePointRanges = builder.ShaderResource(buffers->guidePointRanges).View();
            bindings.guidePoints = builder.ShaderResource(buffers->guidePoints).View();
            bindings.guideRestPoints = builder.ShaderResource(buffers->guideRestPoints).View();
            bindings.guideRodRest = builder.ShaderResource(buffers->guideRodRest).View();
            bindings.simFrame = builder.ShaderResource(buffers->simFrame).View();
            bindings.simGroups = builder.ShaderResource(buffers->simGroups).View();
            bindings.simMetrics = builder.UnorderedAccess(buffers->simMetrics).View();
            bindings.contacts = builder.UnorderedAccess(buffers->contacts).View();
            bindings.contactLoad = builder.UnorderedAccess(buffers->contactLoad).View();
            bindings.contactHeads = builder.UnorderedAccess(buffers->contactHeads).View();
            bindings.contactNodes = builder.UnorderedAccess(buffers->contactNodes).View();
            bindings.guideContactRadii = builder.ShaderResource(buffers->guideContactRadii).View();
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairContactBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || !frame.plan.simulate || !frame.plan.contacts) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.instances);
        constants[1] = recording.Index(bindings.guidePointRanges);
        constants[2] = recording.Index(bindings.guidePoints);
        constants[3] = recording.Index(bindings.guideRestPoints);
        constants[4] = recording.Index(bindings.guideRodRest);
        constants[5] = recording.Index(bindings.simFrame);
        constants[6] = recording.Index(bindings.simMetrics);
        constants[7] = recording.Index(bindings.simGroups);
        constants[9] = recording.Index(bindings.contacts);
        constants[10] = recording.Index(bindings.contactLoad);
        constants[11] = recording.Index(bindings.contactHeads);
        constants[12] = recording.Index(bindings.contactNodes);
        constants[13] = recording.Index(bindings.guideContactRadii);
        constants[14] = frame.plan.contactBuckets;
        constants[15] = frame.plan.contactNodes;
        std::memcpy(&constants[16], &frame.plan.contactCell, sizeof(float));
        constants[8] = 0u;
        org::modules::record::DispatchCompute(recording, bindings.clear, constants, (frame.plan.contactBuckets + 1u + 63u) / 64u);
        recording.UavBarrier();
        const std::uint32_t guideGroups = frame.plan.levelGroupFirst[HAIR_MAX_GUIDE_LEVELS] - frame.plan.levelGroupFirst[0];
        constants[8] = frame.plan.levelGroupFirst[0];
        org::modules::record::DispatchCompute(recording, bindings.list, constants, guideGroups);
        recording.UavBarrier();
        org::modules::record::DispatchCompute(recording, bindings.find, constants, guideGroups);
        recording.UavBarrier();
        org::modules::record::DispatchCompute(recording, bindings.solve, constants, guideGroups);
    }
};

class HairGridPass final : public HairPass<HairGridPass, HairGridBindings> {
public:
    using HairPass::HairPass;

    HairGridBindings Declare(org::PassBuilder& builder)
    {
        HairGridBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairSceneInterface }, { kHairWindInterface });
        // Stage 4 M1: each cell's transmittance (shielding).
        bindings.air = m_declarer.Compute(L"HairShaders/hairGrid.hlsl", L"HairGridAirCS", "Hair.GridAir");
        bindings.clear = m_declarer.Compute(L"HairShaders/hairGrid.hlsl", L"HairGridClearCS", "Hair.GridClear");
        bindings.splat = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairGrid.hlsl", L"HairGridSplatCS", "Hair.GridSplat");
        bindings.measure = m_declarer.Compute(L"HairShaders/hairGrid.hlsl", L"HairGridMeasureCS", "Hair.GridMeasure");
        // Stage 4 M2: the local air field.
        bindings.airAdvect = m_declarer.Compute(L"HairShaders/hairAir.hlsl", L"HairAirAdvectCS", "Hair.AirAdvect");
        bindings.airVorticity = m_declarer.Compute(L"HairShaders/hairAir.hlsl", L"HairAirVorticityCS", "Hair.AirVorticity");
        bindings.airForces = m_declarer.Compute(L"HairShaders/hairAir.hlsl", L"HairAirForcesCS", "Hair.AirForces");
        bindings.airExchange = m_declarer.Compute(L"HairShaders/hairAir.hlsl", L"HairAirExchangeCS", "Hair.AirExchange");
        bindings.airPressure = m_declarer.Compute(L"HairShaders/hairAir.hlsl", L"HairAirPressureCS", "Hair.AirPressure");
        bindings.airProject = m_declarer.Compute(L"HairShaders/hairAir.hlsl", L"HairAirProjectCS", "Hair.AirProject");
        bindings.airMeasure = m_declarer.Compute(L"HairShaders/hairAir.hlsl", L"HairAirMeasureCS", "Hair.AirMeasure");
        if (!interfaces) return Unavailable(std::move(bindings));
        // Stage 4 M1: the dynamic wind field, for the air pass's free air (as the simulate pass's).
        bindings.hasWind = DeclareWind(builder, bindings.windFrame);
        // The entities' transforms: the grid's place; and the bone palettes (the air pass's colliders on an attach bone).
        m_declarer.Declare(builder, kHairSceneInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.guidePointRanges = builder.ShaderResource(buffers->guidePointRanges).View();
            bindings.guidePoints = builder.ShaderResource(buffers->guidePoints).View();
            bindings.guideRestPoints = builder.ShaderResource(buffers->guideRestPoints).View();
            bindings.simFrame = builder.ShaderResource(buffers->simFrame).View();
            bindings.simGroups = builder.ShaderResource(buffers->simGroups).View();
            bindings.simPrevious = builder.ShaderResource(buffers->simPrevious).View();
            bindings.simGrid = builder.UnorderedAccess(buffers->simGrid).View();
            bindings.gridState = builder.UnorderedAccess(buffers->gridState).View();
            bindings.simMetrics = builder.UnorderedAccess(buffers->simMetrics).View();
            bindings.gridAir = builder.UnorderedAccess(buffers->gridAir).View(); // stage 4 M1
            bindings.airWork = builder.UnorderedAccess(buffers->airWork).View(); // stage 4 M2
            bindings.colliders = builder.ShaderResource(buffers->colliders).View();
            bindings.colliderLists = builder.ShaderResource(buffers->colliderLists).View(); // step S11d
            bindings.meshColliders = builder.ShaderResource(buffers->meshColliders).View();
            bindings.meshFields = builder.ShaderResource(buffers->meshFields).View();
            bindings.guideRodRest = builder.ShaderResource(buffers->guideRodRest).View(); // stage 4 M3: the rows' fibre alignment
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairGridBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || !frame.plan.simulate || !frame.plan.grid) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.instances);
        constants[1] = recording.Index(bindings.guidePointRanges);
        constants[2] = recording.Index(bindings.guidePoints);
        constants[3] = recording.Index(bindings.guideRestPoints);
        constants[4] = recording.Index(bindings.simGrid);
        constants[5] = recording.Index(bindings.gridState);
        constants[6] = recording.Index(bindings.simFrame);
        constants[7] = recording.Index(bindings.simMetrics);
        constants[8] = recording.Index(bindings.simGroups);
        constants[10] = recording.Index(bindings.simPrevious);
        constants[18] = recording.Index(bindings.guideRodRest); // stage 4 M3 (the splat's orientation)
        constants[9] = frame.plan.gridGroupFirst;
        org::modules::record::DispatchCompute(recording, bindings.clear, constants, frame.plan.gridGroups);
        recording.UavBarrier();
        const std::uint32_t guideGroups = frame.plan.levelGroupFirst[HAIR_MAX_GUIDE_LEVELS] - frame.plan.levelGroupFirst[0];
        if (guideGroups != 0u) {
            constants[9] = frame.plan.levelGroupFirst[0];
            org::modules::record::DispatchCompute(recording, bindings.splat, constants, guideGroups);
            recording.UavBarrier();
        }
        constants[9] = frame.plan.gridGroupFirst;
        org::modules::record::DispatchCompute(recording, bindings.measure, constants, frame.plan.gridGroups);
        if (frame.plan.gridAir) {
            // Stage 4 M1: after the splat (the barrier above), reading the cells the measure pass only reads too.
            constants[11] = recording.Index(bindings.gridAir);
            constants[12] = recording.Index(bindings.colliders);
            constants[19] = recording.Index(bindings.colliderLists); // step S11d
            constants[13] = recording.Index(bindings.meshColliders);
            constants[14] = recording.Index(bindings.meshFields);
            constants[15] = bindings.hasWind ? recording.Index(bindings.windFrame) : HAIR_INVALID_INDEX;
            org::modules::record::DispatchCompute(recording, bindings.air, constants, frame.plan.gridGroups);
        }
        if (frame.plan.airField && frame.plan.airGroups != 0u) {
            // Stage 4 M2: the local air fields' step, after the splat and the measure (the hair's fastest cell), each pass over
            // the air cell groups with a barrier between them; the pressure solve is airPressureIterations red-black sweeps.
            recording.UavBarrier();
            constants[11] = recording.Index(bindings.gridAir);
            constants[12] = recording.Index(bindings.colliders);
            constants[19] = recording.Index(bindings.colliderLists); // step S11d
            constants[13] = recording.Index(bindings.meshColliders);
            constants[14] = recording.Index(bindings.meshFields);
            constants[15] = bindings.hasWind ? recording.Index(bindings.windFrame) : HAIR_INVALID_INDEX;
            constants[16] = recording.Index(bindings.airWork);
            constants[17] = 0u;
            constants[9] = frame.plan.airGroupFirst;
            const std::uint32_t groups = frame.plan.airGroups;
            org::modules::record::DispatchCompute(recording, bindings.airAdvect, constants, groups);
            recording.UavBarrier();
            org::modules::record::DispatchCompute(recording, bindings.airVorticity, constants, groups);
            recording.UavBarrier();
            org::modules::record::DispatchCompute(recording, bindings.airForces, constants, groups);
            recording.UavBarrier();
            for (std::uint32_t sweep = 0u; sweep < 2u * frame.plan.airPressureIterations; ++sweep) {
                constants[17] = sweep; // bit 0 the colour; the first two sweeps measure the divergence before
                org::modules::record::DispatchCompute(recording, bindings.airPressure, constants, groups);
                recording.UavBarrier();
            }
            org::modules::record::DispatchCompute(recording, bindings.airProject, constants, groups);
            recording.UavBarrier();
            org::modules::record::DispatchCompute(recording, bindings.airExchange, constants, groups);
            recording.UavBarrier();
            org::modules::record::DispatchCompute(recording, bindings.airMeasure, constants, groups);
        }
    }
};

struct HairSelectBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken instances, clusters, aggregates, rootBindings, frameState, counters, visibleClusters, clusterSeen, strands;
    bool hasBuffers = false;
};

// LOD selection for the main view: one dispatch per active instance, one thread per cluster (HairSelectCS). It does not
// run while the LOD is frozen: the visible-cluster list and its counters are then the last selection's.
class HairSelectPass final : public HairPass<HairSelectPass, HairSelectBindings> {
public:
    using HairPass::HairPass;

    HairSelectBindings Declare(org::PassBuilder& builder)
    {
        HairSelectBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairSceneInterface, kHairViewInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairSelectEvaluate.hlsl", L"HairSelectCS", "Hair.Select");
        if (!interfaces) return Unavailable(std::move(bindings));
        // A cluster's bounds follow its first strand's root, which the pass works out itself: the entities' transforms
        // and the bone palettes; and the main view.
        m_declarer.Declare(builder, kHairSceneInterface);
        m_declarer.Declare(builder, kHairViewInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.clusters = builder.ShaderResource(buffers->clusters).View();
            bindings.aggregates = builder.ShaderResource(buffers->aggregates).View();
            bindings.rootBindings = builder.ShaderResource(buffers->rootBindings).View();
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View();
            bindings.visibleClusters = builder.UnorderedAccess(buffers->visibleClusters).View();
            bindings.clusterSeen = builder.UnorderedAccess(buffers->clusterSeen).View();
            bindings.strands = builder.ShaderResource(buffers->strands).View(); // the guide view's (step S4f)
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairSelectBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || !frame.plan.select) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.instances);
        constants[1] = recording.Index(bindings.clusters);
        constants[2] = recording.Index(bindings.aggregates);
        constants[3] = recording.Index(bindings.rootBindings);
        constants[5] = recording.Index(bindings.frameState);
        constants[6] = recording.Index(bindings.counters);
        constants[7] = recording.Index(bindings.visibleClusters);
        constants[16] = recording.Index(bindings.clusterSeen);
        constants[9] = recording.Index(bindings.strands);
        // Step S17a: counting dispatches first (constants[4], HAIR_SELECT_COUNT: the pool rows every instance's clusters ask
        // for), then the selecting ones, which scale detail to fit the pool when that is more than it holds.
        for (std::uint32_t counting : { 1u, 0u }) {
            constants[4] = counting;
            for (const auto& instance : frame.plan.instances) {
                constants[8] = instance.instanceIndex;
                org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, Groups(instance.clusterCount));
            }
            if (counting) recording.UavBarrier();
        }
    }
};

struct HairEvaluateBindings {
    org::modules::ModulePipeline pipeline;
    org::modules::ModulePipeline pipelinePgi; // step S14b: HairEvaluatePgiCS, in a frame that guides strands (main view) or simulates nothing
    org::DeclaredViewToken instances, clusters, strands, rootBindings, points, frameState, counters, visibleClusters,
        poolVertices, poolSegmentIds, guidePoints, guidePointRanges, simMetrics, colliders, colliderLists, guideFrames, guideConstraints, meshColliders,
        meshFields;
    bool hasBuffers = false;
    bool shadowView = false;
};

// Strand evaluation: one thread group per visible cluster, one thread per drawn strand (HairEvaluateCS). The GPU knows
// how many clusters are visible; the dispatch covers the most there can be and the rest return at once. A thread works
// out its strand's root frame itself.
// The shadow view's evaluation is the same pass over the shadow cluster list into the shadow pool (hairShadow.hlsl),
// in a frame that draws hair into the shadow map.
class HairEvaluatePass final : public HairPass<HairEvaluatePass, HairEvaluateBindings> {
public:
    explicit HairEvaluatePass(HairPassContext context, bool shadowView = false)
        : HairPass(std::move(context)), m_shadowView(shadowView) {}

    HairEvaluateBindings Declare(org::PassBuilder& builder)
    {
        HairEvaluateBindings bindings{};
        // The shadow view's evaluation also takes the shadow caster interface.
        const bool interfaces = m_shadowView ? m_declarer.Begin({ kHairSceneInterface, kHairViewInterface, kHairShadowCasterInterface })
                                             : m_declarer.Begin({ kHairSceneInterface, kHairViewInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairSelectEvaluate.hlsl", L"HairEvaluateCS", "Hair.Evaluate");
        bindings.pipelinePgi = m_declarer.Compute(
            L"HairShaders/hairSelectEvaluate.hlsl", L"HairEvaluatePgiCS", "Hair.EvaluatePgi");
        if (!interfaces) return Unavailable(std::move(bindings));
        m_declarer.Declare(builder, kHairSceneInterface);
        m_declarer.Declare(builder, kHairViewInterface);
        if (m_shadowView) m_declarer.Declare(builder, kHairShadowCasterInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.clusters = builder.ShaderResource(buffers->clusters).View();
            bindings.strands = builder.ShaderResource(buffers->strands).View();
            bindings.rootBindings = builder.ShaderResource(buffers->rootBindings).View();
            bindings.points = builder.ShaderResource(buffers->points).View();
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View(); // read, and the two checks' counters
            bindings.visibleClusters = builder.ShaderResource(m_shadowView ? buffers->shadowClusters : buffers->visibleClusters).View();
            bindings.poolVertices = builder.UnorderedAccess(m_shadowView ? buffers->shadowPoolVertices : buffers->poolVertices).View();
            bindings.poolSegmentIds =
                builder.UnorderedAccess(m_shadowView ? buffers->shadowPoolSegmentIds : buffers->poolSegmentIds).View();
            bindings.shadowView = m_shadowView;
            // Under simulation: the guides' state, and where the roots it evaluates ended up.
            bindings.guidePoints = builder.ShaderResource(buffers->guidePoints).View();
            bindings.guidePointRanges = builder.ShaderResource(buffers->guidePointRanges).View();
            bindings.simMetrics = builder.UnorderedAccess(buffers->simMetrics).View();
            bindings.colliders = builder.ShaderResource(buffers->colliders).View(); // the strand clearance metric
            bindings.colliderLists = builder.ShaderResource(buffers->colliderLists).View(); // step S11d
            bindings.guideFrames = builder.ShaderResource(buffers->guideFrames).View(); // the rod solver's frames
            bindings.guideConstraints = builder.ShaderResource(buffers->guideConstraints).View(); // the guides' tie parameters (step S7)
            bindings.meshColliders = builder.ShaderResource(buffers->meshColliders).View(); // the clearance metric's mesh collider (step S8a)
            bindings.meshFields = builder.ShaderResource(buffers->meshFields).View();
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairEvaluateBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers) return;
        const std::uint32_t groups = bindings.shadowView ? frame.plan.shadowEvaluateGroups : frame.plan.evaluateGroups;
        if (bindings.shadowView && (!frame.plan.shadows || groups == 0u)) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.instances);
        constants[1] = recording.Index(bindings.clusters);
        constants[3] = recording.Index(bindings.rootBindings);
        constants[4] = bindings.shadowView ? 1u : 0u; // HAIR_EVALUATE_SHADOW
        constants[5] = recording.Index(bindings.frameState);
        constants[6] = recording.Index(bindings.counters);
        constants[7] = recording.Index(bindings.visibleClusters);
        constants[9] = recording.Index(bindings.strands);
        constants[10] = recording.Index(bindings.points);
        constants[11] = recording.Index(bindings.poolVertices);
        constants[12] = recording.Index(bindings.poolSegmentIds);
        constants[13] = recording.Index(bindings.guidePoints);
        constants[14] = recording.Index(bindings.guidePointRanges);
        constants[15] = recording.Index(bindings.simMetrics);
        constants[17] = recording.Index(bindings.colliders);
        constants[22] = recording.Index(bindings.colliderLists); // step S11d
        constants[18] = recording.Index(bindings.guideFrames);
        constants[19] = recording.Index(bindings.guideConstraints);
        constants[20] = recording.Index(bindings.meshColliders);
        constants[21] = recording.Index(bindings.meshFields);
        // Step S14b: the guided kernel when a strand can take it (the shadow view never guides) or when nothing is simulated
        // (hairSelectEvaluate.hlsl: the rigid path runs faster at its occupancy).
        const bool guidedKernel = (!bindings.shadowView && frame.plan.evaluatePgi) || !frame.plan.simulate;
        org::modules::record::DispatchCompute(recording, guidedKernel ? bindings.pipelinePgi : bindings.pipeline, constants, groups);
    }

private:
    bool m_shadowView = false;
};

struct HairShadowSelectBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken instances, clusters, aggregates, rootBindings, frameState, counters, shadowClusters, shadowMasks,
        clipmaps, shadowCameras, staticBlocks, dynamicBlocks;
    bool hasBuffers = false;
};

// The shadow view's selection (HairShadowSelectCS): one dispatch per active instance, one thread per cluster. A cluster
// is kept when it lies over a page the sun's shadow map draws this frame. It records only in a frame that draws hair
// into the shadow map (HairFramePlan::shadows).
class HairShadowSelectPass final : public HairPass<HairShadowSelectPass, HairShadowSelectBindings> {
public:
    HairShadowSelectPass(HairPassContext context, HairShadowTargets targets)
        : HairPass(std::move(context)), m_context(std::move(targets)) {}

    HairShadowSelectBindings Declare(org::PassBuilder& builder)
    {
        HairShadowSelectBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairSceneInterface, kHairShadowCasterInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairShadow.hlsl", L"HairShadowSelectCS", "Hair.ShadowSelect");
        if (!interfaces) return Unavailable(std::move(bindings));
        m_declarer.Declare(builder, kHairSceneInterface);
        m_declarer.Declare(builder, kHairShadowCasterInterface);
        bindings.clipmaps = builder.ShaderResource(m_context.clipmapInfo).View();
        bindings.shadowCameras = builder.ShaderResource(m_context.sliceCameras).View();
        bindings.staticBlocks = builder.ShaderResource(m_context.staticActiveBlockMetadata).View();
        bindings.dynamicBlocks = builder.ShaderResource(m_context.dynamicActiveBlockMetadata).View();
        if (const auto* buffers = DeclareBuffers()) {
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.clusters = builder.ShaderResource(buffers->clusters).View();
            bindings.aggregates = builder.ShaderResource(buffers->aggregates).View();
            bindings.rootBindings = builder.ShaderResource(buffers->rootBindings).View();
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View();
            bindings.shadowClusters = builder.UnorderedAccess(buffers->shadowClusters).View();
            bindings.shadowMasks = builder.UnorderedAccess(buffers->shadowClusterMasks).View();
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    // A graph has this pass only while it has a shadow map: the runtime casts no shadow otherwise.
    void Update(const org::UpdateExecutionContext& execution) override
    {
        if (const auto hairFrame = org::modules::ReadHostFrame<HairFrame>(execution.hostData)) {
            m_runtime->NoteShadowPasses(hairFrame->host.frameNumber);
        }
    }

    static void Record(const HairShadowSelectBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || !frame.plan.shadows) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.frameState);
        constants[1] = recording.Index(bindings.counters);
        constants[2] = recording.Index(bindings.shadowClusters);
        constants[3] = recording.Index(bindings.shadowMasks);
        constants[4] = recording.Index(bindings.clipmaps);
        constants[5] = recording.Index(bindings.shadowCameras);
        constants[6] = recording.Index(bindings.instances);
        constants[7] = recording.Index(bindings.clusters);
        constants[8] = recording.Index(bindings.aggregates);
        constants[9] = recording.Index(bindings.rootBindings);
        constants[11] = recording.Index(bindings.staticBlocks);
        constants[12] = recording.Index(bindings.dynamicBlocks);
        for (const auto& instance : frame.plan.instances) {
            constants[10] = instance.instanceIndex;
            org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, Groups(instance.clusterCount));
        }
    }

private:
    HairShadowTargets m_context;
};

struct HairShadowRasterBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken frameState, counters, shadowClusters, shadowMasks, clipmaps, shadowCameras, poolVertices, poolSegmentIds,
        pageTable, staticPages, dynamicPages, statistics;
    bool hasBuffers = false;
};

// The shadow view's rasterizer (HairShadowRasterCS): one thread per row of the shadow pool, over the most rows the frame
// can use, into the shadow map's pages.
class HairShadowRasterPass final : public HairPass<HairShadowRasterPass, HairShadowRasterBindings> {
public:
    HairShadowRasterPass(HairPassContext context, HairShadowTargets targets)
        : HairPass(std::move(context)), m_context(std::move(targets)) {}

    HairShadowRasterBindings Declare(org::PassBuilder& builder)
    {
        HairShadowRasterBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairShadowCasterInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairShadow.hlsl", L"HairShadowRasterCS", "Hair.ShadowRaster");
        if (!interfaces) return Unavailable(std::move(bindings));
        m_declarer.Declare(builder, kHairShadowCasterInterface);
        bindings.clipmaps = builder.ShaderResource(m_context.clipmapInfo).View();
        bindings.shadowCameras = builder.ShaderResource(m_context.sliceCameras).View();
        bindings.statistics = builder.ShaderResource(m_context.statistics).View();
        bindings.pageTable = builder.UnorderedAccess(m_context.pageTable,
            org::UavView{ static_cast<std::uint32_t>(org::UAVViewType::Texture2DArrayFull) }).View();
        bindings.staticPages = builder.UnorderedAccess(m_context.staticPhysicalPages).View();
        bindings.dynamicPages = builder.UnorderedAccess(m_context.dynamicPhysicalPages).View();
        if (const auto* buffers = DeclareBuffers()) {
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.shadowClusters = builder.ShaderResource(buffers->shadowClusters).View();
            bindings.shadowMasks = builder.ShaderResource(buffers->shadowClusterMasks).View();
            bindings.poolVertices = builder.ShaderResource(buffers->shadowPoolVertices).View();
            bindings.poolSegmentIds = builder.ShaderResource(buffers->shadowPoolSegmentIds).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View();
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairShadowRasterBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        const std::uint32_t groups = Groups(frame.plan.shadowRasterRows);
        if (!bindings.hasBuffers || !frame.plan.shadows || groups == 0u) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.frameState);
        constants[1] = recording.Index(bindings.counters);
        constants[2] = recording.Index(bindings.shadowClusters);
        constants[3] = recording.Index(bindings.shadowMasks);
        constants[4] = recording.Index(bindings.clipmaps);
        constants[5] = recording.Index(bindings.shadowCameras);
        constants[6] = recording.Index(bindings.poolVertices);
        constants[7] = recording.Index(bindings.poolSegmentIds);
        constants[8] = recording.Index(bindings.pageTable);
        constants[9] = recording.Index(bindings.staticPages);
        constants[10] = recording.Index(bindings.dynamicPages);
        constants[11] = kRasterGroupsPerRow;
        constants[12] = recording.Index(bindings.statistics);
        org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, (std::min)(groups, kRasterGroupsPerRow),
            (groups + kRasterGroupsPerRow - 1u) / kRasterGroupsPerRow);
    }

private:
    HairShadowTargets m_context;
};

struct HairVoxelizeBindings {
    org::modules::ModulePipeline clearPipeline;
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken frameState, counters, visibleClusters, poolVertices, poolSegmentIds, volumes, voxels;
    bool hasBuffers = false;
};

// The frame's density volumes (hairVolume.hlsl): zeroes the voxels the frame's volumes use (HairVolumeClearCS), then
// deposits every segment of the strand pool into its instance's volume (HairVoxelizeCS), one thread per pool row over
// the most rows the frame can use. It records only in a frame the runtime planned volumes for: on the layered path,
// with an instance in view.
class HairVoxelizePass final : public HairPass<HairVoxelizePass, HairVoxelizeBindings> {
public:
    using HairPass::HairPass;

    void Revision(std::vector<uint64_t>& out) const
    {
        org::modules::AppendPipelineRevision(out, m_clearPipeline);
        HairPass::Revision(out);
    }

    HairVoxelizeBindings Declare(org::PassBuilder& builder)
    {
        HairVoxelizeBindings bindings{};
        m_declarer.Begin({});
        bindings.clearPipeline = m_clearPipeline = m_declarer.Compute(
            L"HairShaders/hairVolume.hlsl", L"HairVolumeClearCS", "Hair.VolumeClear");
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairVolume.hlsl", L"HairVoxelizeCS", "Hair.Voxelize");
        if (const auto* buffers = DeclareBuffers()) {
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.visibleClusters = builder.ShaderResource(buffers->visibleClusters).View();
            bindings.poolVertices = builder.ShaderResource(buffers->poolVertices).View();
            bindings.poolSegmentIds = builder.ShaderResource(buffers->poolSegmentIds).View();
            bindings.volumes = builder.ShaderResource(buffers->volumes).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View();
            bindings.voxels = builder.UnorderedAccess(buffers->volumeVoxels).View();
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairVoxelizeBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        const std::uint32_t groups = Groups(frame.plan.rasterRows);
        if (!bindings.hasBuffers || frame.plan.volumeVoxels == 0u || groups == 0u) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.frameState);
        constants[1] = recording.Index(bindings.counters);
        constants[2] = recording.Index(bindings.visibleClusters);
        constants[3] = recording.Index(bindings.poolVertices);
        constants[4] = recording.Index(bindings.poolSegmentIds);
        constants[5] = recording.Index(bindings.volumes);
        constants[6] = recording.Index(bindings.voxels);
        constants[7] = kRasterGroupsPerRow;
        constants[8] = frame.plan.volumeVoxels;
        const std::uint32_t clearGroups = Groups(frame.plan.volumeVoxels);
        org::modules::record::DispatchCompute(recording, bindings.clearPipeline, constants, (std::min)(clearGroups, kRasterGroupsPerRow),
            (clearGroups + kRasterGroupsPerRow - 1u) / kRasterGroupsPerRow);
        recording.UavBarrier();
        org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, (std::min)(groups, kRasterGroupsPerRow),
            (groups + kRasterGroupsPerRow - 1u) / kRasterGroupsPerRow);
    }

private:
    org::modules::ModulePipeline m_clearPipeline;
};

struct HairRasterBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken frameState, counters, visibleClusters, poolVertices, poolSegmentIds, visibility, visibilityClear,
        coverage, coverageClear, layer1, layer1Clear, layer2, layer2Clear, poolColors;
    // The culled rasterizer's (hairRasterCulled.hlsl).
    org::modules::ModulePipeline itemsPipeline, updatePipeline, latePipeline, classifyPipeline, argsPipeline, initPipeline, hintPipeline;
    org::modules::ModuleCommandSignature signature;
    org::ResourceBindingToken argumentsBinding;
    org::DeclaredViewToken coverageFar, coverageFarClear, occlusion, occlusionCoarse, occlusionCoarseClear, tileFlags, splitGuess,
        rasterItems, poolLate, rasterArgs, clusterSeen, occlusionHint;
    std::uint32_t width = 0u; // the declared target's size
    std::uint32_t height = 0u;
    bool hasBuffers = false;
    bool hasLayers = false; // the layered path's targets exist
};

// The root constants hairRasterCulled.hlsl's entry points share: each reads the ones its pass declared.
org::modules::record::MiscConstants CulledRasterConstants(const HairRasterBindings& bindings, org::PassRecordContext& recording, bool classify)
{
    org::modules::record::MiscConstants constants{};
    constants[0] = recording.Index(bindings.frameState);
    constants[1] = recording.Index(bindings.counters);
    constants[2] = recording.Index(bindings.visibleClusters);
    constants[3] = recording.Index(bindings.poolVertices);
    constants[4] = recording.Index(bindings.poolSegmentIds);
    constants[6] = bindings.width;
    constants[7] = bindings.height;
    constants[8] = kRasterGroupsPerRow;
    constants[14] = recording.Index(bindings.occlusion);
    constants[15] = recording.Index(bindings.occlusionCoarse);
    constants[16] = recording.Index(bindings.tileFlags);
    constants[17] = recording.Index(bindings.splitGuess);
    constants[18] = recording.Index(bindings.rasterItems);
    constants[19] = recording.Index(bindings.poolLate);
    constants[22] = recording.Index(bindings.occlusionHint);
    if (classify) {
        constants[20] = recording.Index(bindings.rasterArgs);
    } else {
        constants[5] = recording.Index(bindings.visibility);
        constants[9] = recording.Index(bindings.coverage);
        constants[10] = recording.Index(bindings.layer1);
        constants[11] = recording.Index(bindings.layer2);
        constants[12] = recording.Index(bindings.poolColors);
        constants[13] = recording.Index(bindings.coverageFar);
        constants[21] = recording.Index(bindings.clusterSeen);
    }
    return constants;
}

// The culled rasterizer's first half (hairRasterCulled.hlsl): sorts the chunks of the pool's segments into the first
// pass's items and the rows' late masks (HairClassifyCS), sizes the first pass (HairRasterArgsCS), and sets the hidden
// and split depths of the tiles hair touches (HairOcclusionInitCS). It records only while the culled rasterizer draws
// the layered path.
class HairClassifyPass final : public HairPass<HairClassifyPass, HairRasterBindings> {
public:
    using HairPass::HairPass;

    void Revision(std::vector<uint64_t>& out) const
    {
        org::modules::AppendPipelineRevision(out, m_argsPipeline);
        org::modules::AppendPipelineRevision(out, m_initPipeline);
        HairPass::Revision(out);
    }

    HairRasterBindings Declare(org::PassBuilder& builder)
    {
        HairRasterBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairViewInterface });
        bindings.classifyPipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairRasterCulled.hlsl", L"HairClassifyCS", "Hair.Classify");
        bindings.argsPipeline = m_argsPipeline = m_declarer.Compute(
            L"HairShaders/hairRasterCulled.hlsl", L"HairRasterArgsCS", "Hair.RasterArgs");
        bindings.initPipeline = m_initPipeline = m_declarer.Compute(
            L"HairShaders/hairRasterCulled.hlsl", L"HairOcclusionInitCS", "Hair.OcclusionInit");
        if (!interfaces) return Unavailable(std::move(bindings));
        // The opaque geometry of this frame, when the host has it: its depth is the high bits of each visibility key.
        if (m_opaqueVisibility) builder.ShaderResource(org::ResourceIdentifier{ kHairOpaqueVisibility });
        m_declarer.Declare(builder, kHairViewInterface);
        const auto* buffers = DeclareBuffers();
        if (buffers && buffers->occlusion) {
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.visibleClusters = builder.ShaderResource(buffers->visibleClusters).View();
            bindings.poolVertices = builder.ShaderResource(buffers->poolVertices).View();
            bindings.poolSegmentIds = builder.ShaderResource(buffers->poolSegmentIds).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View();
            bindings.occlusion = builder.UnorderedAccess(buffers->occlusion).View();
            bindings.occlusionCoarse = builder.UnorderedAccess(buffers->occlusionCoarse).View();
            bindings.tileFlags = builder.UnorderedAccess(buffers->tileFlags).View();
            bindings.splitGuess = builder.UnorderedAccess(buffers->splitGuess).View();
            bindings.rasterItems = builder.UnorderedAccess(buffers->rasterItems).View();
            bindings.poolLate = builder.UnorderedAccess(buffers->poolLate).View();
            bindings.rasterArgs = builder.UnorderedAccess(buffers->rasterArgs).View();
            bindings.occlusionHint = builder.UnorderedAccess(buffers->occlusionHint).View();
            bindings.width = buffers->visibilityWidth;
            bindings.height = buffers->visibilityHeight;
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairRasterBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        const std::uint32_t groups = Groups(frame.plan.rasterRows);
        if (!bindings.hasBuffers || !frame.plan.rasterCulled || frame.plan.instances.empty() || groups == 0u) return;
        const auto constants = CulledRasterConstants(bindings, recording, true);
        org::modules::record::DispatchCompute(recording, bindings.classifyPipeline, constants, (std::min)(groups, kRasterGroupsPerRow),
            (groups + kRasterGroupsPerRow - 1u) / kRasterGroupsPerRow);
        recording.UavBarrier();
        org::modules::record::DispatchCompute(recording, bindings.argsPipeline, constants, 1u);
        org::modules::record::DispatchCompute(recording, bindings.initPipeline, constants,
            (bindings.width + HAIR_RASTER_TILE_SIZE - 1u) / HAIR_RASTER_TILE_SIZE, (bindings.height + HAIR_RASTER_TILE_SIZE - 1u) / HAIR_RASTER_TILE_SIZE);
    }

private:
    org::modules::ModulePipeline m_argsPipeline;
    org::modules::ModulePipeline m_initPipeline;
};

// Clears the hair visibility target and rasterizes the pool's segments into it against the frame's opaque visibility
// buffer (HairRasterCS): one thread per pool row, over the most rows the frame can use. On the layered path it also
// clears and fills the two further layers, always accumulates the coverage target, and marks in the shading buffer the
// vertices the shade pass has to light.
class HairRasterPass final : public HairPass<HairRasterPass, HairRasterBindings> {
public:
    using HairPass::HairPass;

    void Revision(std::vector<uint64_t>& out) const
    {
        org::modules::AppendPipelineRevision(out, m_itemsPipeline);
        org::modules::AppendPipelineRevision(out, m_updatePipeline);
        org::modules::AppendPipelineRevision(out, m_latePipeline);
        org::modules::AppendPipelineRevision(out, m_hintPipeline);
        HairPass::Revision(out);
    }

    HairRasterBindings Declare(org::PassBuilder& builder)
    {
        HairRasterBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairViewInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairRaster.hlsl", L"HairRasterCS", "Hair.Raster");
        // The culled rasterizer's second half: the first pass over the items, the tile depths, the late pass.
        bindings.itemsPipeline = m_itemsPipeline = m_declarer.Compute(
            L"HairShaders/hairRasterCulled.hlsl", L"HairRasterItemsCS", "Hair.RasterItems");
        bindings.updatePipeline = m_updatePipeline = m_declarer.Compute(
            L"HairShaders/hairRasterCulled.hlsl", L"HairOcclusionUpdateCS", "Hair.OcclusionUpdate");
        bindings.latePipeline = m_latePipeline = m_declarer.Compute(
            L"HairShaders/hairRasterCulled.hlsl", L"HairRasterLateCS", "Hair.RasterLate");
        bindings.hintPipeline = m_hintPipeline = m_declarer.Compute(
            L"HairShaders/hairRasterCulled.hlsl", L"HairOcclusionHintCS", "Hair.OcclusionHint");
        bindings.signature = m_declarer.Signature(org::modules::RawDispatchCommandSignature());
        if (!interfaces) return Unavailable(std::move(bindings));
        // The opaque geometry of this frame, when the host has it: its depth is the high bits of each visibility key.
        if (m_opaqueVisibility) builder.ShaderResource(org::ResourceIdentifier{ kHairOpaqueVisibility });
        m_declarer.Declare(builder, kHairViewInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.visibleClusters = builder.ShaderResource(buffers->visibleClusters).View();
            bindings.poolVertices = builder.ShaderResource(buffers->poolVertices).View();
            bindings.poolSegmentIds = builder.ShaderResource(buffers->poolSegmentIds).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View();
            // View 0 is the shader's, view 1 the clear's own (not shader-visible).
            const auto visibility = builder.UnorderedAccessClear(buffers->visibility);
            bindings.visibility = visibility.View(0);
            bindings.visibilityClear = visibility.View(1);
            const auto coverage = builder.UnorderedAccessClear(buffers->coverage);
            bindings.coverage = coverage.View(0);
            bindings.coverageClear = coverage.View(1);
            if (buffers->layer1 && buffers->layer2) {
                const auto layer1 = builder.UnorderedAccessClear(buffers->layer1);
                bindings.layer1 = layer1.View(0);
                bindings.layer1Clear = layer1.View(1);
                const auto layer2 = builder.UnorderedAccessClear(buffers->layer2);
                bindings.layer2 = layer2.View(0);
                bindings.layer2Clear = layer2.View(1);
                // The marks of the vertices the shade pass has to light.
                bindings.poolColors = builder.UnorderedAccess(buffers->poolColors).View();
                const auto coverageFar = builder.UnorderedAccessClear(buffers->coverageFar);
                bindings.coverageFar = coverageFar.View(0);
                bindings.coverageFarClear = coverageFar.View(1);
                bindings.occlusion = builder.UnorderedAccess(buffers->occlusion).View();
                const auto occlusionCoarse = builder.UnorderedAccessClear(buffers->occlusionCoarse);
                bindings.occlusionCoarse = occlusionCoarse.View(0);
                bindings.occlusionCoarseClear = occlusionCoarse.View(1);
                bindings.tileFlags = builder.UnorderedAccess(buffers->tileFlags).View();
                bindings.splitGuess = builder.UnorderedAccess(buffers->splitGuess).View();
                bindings.rasterItems = builder.UnorderedAccess(buffers->rasterItems).View();
                bindings.poolLate = builder.UnorderedAccess(buffers->poolLate).View();
                bindings.clusterSeen = builder.UnorderedAccess(buffers->clusterSeen).View();
                bindings.occlusionHint = builder.UnorderedAccess(buffers->occlusionHint).View();
                bindings.argumentsBinding = builder.IndirectArguments(buffers->rasterArgs);
                bindings.hasLayers = true;
            }
            bindings.width = buffers->visibilityWidth;
            bindings.height = buffers->visibilityHeight;
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairRasterBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers) return;
        // Every frame, drawn or not: all ones is "no hair".
        org::modules::record::ClearUavUint(recording, bindings.visibility, bindings.visibilityClear, 0xFFFFFFFFu);
        org::modules::record::ClearUavUint(recording, bindings.coverage, bindings.coverageClear, 0u);
        const bool layered = frame.plan.renderPath == HairRenderPath::Layered;
        if (layered && !bindings.hasLayers) return; // the targets are made in this frame's update: declared from the next
        if (layered) {
            org::modules::record::ClearUavUint(recording, bindings.layer1, bindings.layer1Clear, 0xFFFFFFFFu);
            org::modules::record::ClearUavUint(recording, bindings.layer2, bindings.layer2Clear, 0xFFFFFFFFu);
            org::modules::record::ClearUavUint(recording, bindings.coverageFar, bindings.coverageFarClear, 0u);
        }
        const std::uint32_t groups = Groups(frame.plan.rasterRows);
        if (frame.plan.instances.empty() || groups == 0u) return;
        if (layered && frame.plan.rasterCulled) {
            const auto culled = CulledRasterConstants(bindings, recording, false);
            const std::uint32_t tilesX = (bindings.width + HAIR_RASTER_TILE_SIZE - 1u) / HAIR_RASTER_TILE_SIZE;
            const std::uint32_t tilesY = (bindings.height + HAIR_RASTER_TILE_SIZE - 1u) / HAIR_RASTER_TILE_SIZE;
            org::modules::record::DispatchComputeIndirect(recording, bindings.itemsPipeline, culled, bindings.signature, bindings.argumentsBinding);
            recording.UavBarrier();
            // The tile depths are an atomic maximum over each tile's pixels.
            org::modules::record::ClearUavUint(recording, bindings.occlusionCoarse, bindings.occlusionCoarseClear, 0u);
            org::modules::record::DispatchCompute(recording, bindings.updatePipeline, culled, tilesX, tilesY);
            recording.UavBarrier();
            org::modules::record::DispatchCompute(recording, bindings.hintPipeline, culled, (tilesX + 7u) / 8u, (tilesY + 7u) / 8u);
            org::modules::record::DispatchCompute(recording, bindings.latePipeline, culled, (std::min)(groups, kRasterGroupsPerRow),
                (groups + kRasterGroupsPerRow - 1u) / kRasterGroupsPerRow);
            return;
        }
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.frameState);
        constants[1] = recording.Index(bindings.counters);
        constants[2] = recording.Index(bindings.visibleClusters);
        constants[3] = recording.Index(bindings.poolVertices);
        constants[4] = recording.Index(bindings.poolSegmentIds);
        constants[5] = recording.Index(bindings.visibility);
        constants[6] = bindings.width;
        constants[7] = bindings.height;
        constants[8] = kRasterGroupsPerRow;
        constants[9] = recording.Index(bindings.coverage);
        if (layered) {
            constants[10] = recording.Index(bindings.layer1);
            constants[11] = recording.Index(bindings.layer2);
            constants[12] = recording.Index(bindings.poolColors);
        }
        org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, (std::min)(groups, kRasterGroupsPerRow),
            (groups + kRasterGroupsPerRow - 1u) / kRasterGroupsPerRow);
    }

private:
    org::modules::ModulePipeline m_itemsPipeline;
    org::modules::ModulePipeline m_updatePipeline;
    org::modules::ModulePipeline m_latePipeline;
    org::modules::ModulePipeline m_hintPipeline;
};

struct HairResolveBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken visibility, visibleClusters, instances, poolVertices, counters, probe, compositeInfo;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    bool hasBuffers = false;
    HairRenderPath path = HairRenderPath::Surface; // the probe's: the path it records on
};

// The root constants hairResolve.hlsl's two entry points share. The resolve adds its buffers in slots 1 to 3 and the
// counters in slot 9; the probe adds its buffer in slot 9. Slots 4 to 6 (the depth targets before the surface interfaces)
// are unused: the interfaces name the host's depth targets themselves (hair.surface.write, hair.surface.read).
org::modules::record::MiscConstants ResolveConstants(const HairResolveBindings& bindings, org::PassRecordContext& recording)
{
    org::modules::record::MiscConstants constants{};
    constants[0] = recording.Index(bindings.visibility);
    constants[7] = bindings.width;
    constants[8] = bindings.height;
    return constants;
}

// Writes every hair pixel into the frame's surface data (HairResolveCS): the canonical surface targets and record,
// the three depth targets and a motion vector. One thread a pixel.
class HairResolvePass final : public HairPass<HairResolvePass, HairResolveBindings> {
public:
    using HairPass::HairPass;

    HairResolveBindings Declare(org::PassBuilder& builder)
    {
        HairResolveBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairViewInterface, kHairSurfaceWriteInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(kResolveShader, kResolveEntry, kResolvePipelineName);
        if (!interfaces) return Unavailable(std::move(bindings));
        m_declarer.Declare(builder, kHairViewInterface);
        // What material evaluation writes for a pixel of the opaque visibility buffer, less the two payloads (the
        // resolve writes payload profile 0), and what the depth copy derives from that buffer (hair.surface.write).
        m_declarer.Declare(builder, kHairSurfaceWriteInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.visibility = builder.ShaderResource(buffers->visibility).View();
            bindings.visibleClusters = builder.ShaderResource(buffers->visibleClusters).View();
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.poolVertices = builder.ShaderResource(buffers->poolVertices).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View();
            bindings.width = buffers->visibilityWidth;
            bindings.height = buffers->visibilityHeight;
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairResolveBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || frame.plan.instances.empty() || frame.plan.renderPath != HairRenderPath::Surface) return;
        auto constants = ResolveConstants(bindings, recording);
        constants[1] = recording.Index(bindings.visibleClusters);
        constants[2] = recording.Index(bindings.instances);
        constants[3] = recording.Index(bindings.poolVertices);
        constants[9] = recording.Index(bindings.counters);
        org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, (bindings.width + 7u) / 8u, (bindings.height + 7u) / 8u);
    }
};

// hair.probe: copies what the frame's targets hold at hair pixels into the probe buffer (HairProbeCS), in the frame the
// runtime asked for one. One thread for every HAIR_PROBE_STRIDE-th pixel each way. There is one after the resolve, which
// records on the surface path, and one after the composite, which records on the layered path and also copies what the
// composite decided for the pixel.
class HairProbePass final : public HairPass<HairProbePass, HairResolveBindings> {
public:
    HairProbePass(HairPassContext context, HairRenderPath path) : HairPass(std::move(context)), m_path(path) {}

    HairResolveBindings Declare(org::PassBuilder& builder)
    {
        HairResolveBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairViewInterface, kHairSurfaceReadInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairResolve.hlsl", L"HairProbeCS", "Hair.Probe");
        if (!interfaces) return Unavailable(std::move(bindings));
        m_declarer.Declare(builder, kHairViewInterface);
        m_declarer.Declare(builder, kHairSurfaceReadInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.visibility = builder.ShaderResource(buffers->visibility).View();
            bindings.probe = builder.UnorderedAccess(buffers->probe).View();
            bindings.width = buffers->visibilityWidth;
            bindings.height = buffers->visibilityHeight;
            bindings.hasBuffers = true;
            bindings.path = m_path;
            if (m_path == HairRenderPath::Layered) {
                if (buffers->compositeInfo) bindings.compositeInfo = builder.ShaderResource(buffers->compositeInfo).View();
                else bindings.hasBuffers = false;
            }
        }
        return bindings;
    }

    static void Record(const HairResolveBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || !frame.plan.probe || frame.plan.renderPath != bindings.path) return;
        auto constants = ResolveConstants(bindings, recording);
        constants[9] = recording.Index(bindings.probe);
        constants[10] = bindings.path == HairRenderPath::Layered ? recording.Index(bindings.compositeInfo) : HAIR_INVALID_INDEX;
        constexpr std::uint32_t pixelsPerGroup = 8u * HAIR_PROBE_STRIDE;
        org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, (bindings.width + pixelsPerGroup - 1u) / pixelsPerGroup,
            (bindings.height + pixelsPerGroup - 1u) / pixelsPerGroup);
    }

private:
    HairRenderPath m_path;
};

struct HairShadeListBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken frameState, counters, poolColors, shadeList;
    bool hasBuffers = false;
};

// The layered path's shade list (HairShadeListCS): one thread per pool row gathers the rows the rasterizer marked into
// the list the shade pass lights, over the most rows the frame can use.
class HairShadeListPass final : public HairPass<HairShadeListPass, HairShadeListBindings> {
public:
    using HairPass::HairPass;

    HairShadeListBindings Declare(org::PassBuilder& builder)
    {
        HairShadeListBindings bindings{};
        m_declarer.Begin({});
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairShadeList.hlsl", L"HairShadeListCS", "Hair.ShadeList");
        if (const auto* buffers = DeclareBuffers()) {
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.poolColors = builder.ShaderResource(buffers->poolColors).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View();
            bindings.shadeList = builder.UnorderedAccess(buffers->shadeList).View();
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairShadeListBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        const std::uint32_t groups = Groups(frame.plan.rasterRows);
        if (!bindings.hasBuffers || frame.plan.renderPath != HairRenderPath::Layered || frame.plan.instances.empty() || groups == 0u) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.frameState);
        constants[1] = recording.Index(bindings.counters);
        constants[2] = recording.Index(bindings.poolColors);
        constants[3] = recording.Index(bindings.shadeList);
        constants[4] = kRasterGroupsPerRow;
        org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, (std::min)(groups, kRasterGroupsPerRow),
            (groups + kRasterGroupsPerRow - 1u) / kRasterGroupsPerRow);
    }
};

struct HairShadeBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken frameState, counters, visibleClusters, poolVertices, poolSegmentIds, instances, poolColors, shadeList,
        volumes, voxels, scatterTables, shadowStaticPages;
    bool hasShadowStaticPages = false;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    bool shadowMaps = false;     // the virtual shadow map is built and declared
    bool hasBuffers = false;
};

struct HairShadeFrame {
    HairPassFrame pass;
    bool environment = false; // the frame has image-based lighting
    bool punctualLights = false;
    bool operator==(const HairShadeFrame&) const = default;
};

// The layered path's shading (HairShadeCS): one thread per row of the shade list, the pool rows the rasterizer marked
// this frame (the vertices of the segments that reached some pixel's layers). Each is lit with hair's own light loop,
// and its colour written into the shading buffer. The GPU knows how long the list is; the dispatch covers the most rows
// the frame's pool can use, and the groups past the list's end return at once. The declarations are those of a forward
// lighting pass (DeepVisibilityResolvePass): the lights, the light grid, the environment and, while it is built, the
// virtual shadow map.
class HairShadePass final : public org::TypedRenderGraphPass<HairShadePass, HairShadeFrame, HairShadeBindings>,
                            public org::IDynamicDeclaredResources {
public:
    HairShadePass(HairPassContext context, std::shared_ptr<const HairExtension::ShadowMap> shadowMap)
        : m_runtime(std::move(context.runtime)), m_shadowMap(std::move(shadowMap)), m_declarer(std::move(context.host), context.graph, std::move(context.unboundImports)) {}
    void Initialize() {}

    bool DeclaredResourcesChanged() const override { return m_declared != m_runtime->GpuBuffers(); }

    void Revision(std::vector<uint64_t>& out) const
    {
        org::modules::AppendPipelineRevision(out, m_pipeline);
        AppendPlanRevision(out, m_runtime->FramePlan());
    }

    HairShadeBindings Declare(org::PassBuilder& builder)
    {
        HairShadeBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairViewInterface, kHairLightingInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairShade.hlsl", L"HairShadeCS", "Hair.Shade");
        if (!interfaces) {
            m_declared = m_runtime->GpuBuffers();
            return bindings;
        }
        // The virtual shadow map is built in this graph when the graph has every resource hair.lighting lists as optional
        // (its shadow map's). Not just shadows on: stochastic lighting replaces the map, and its build provides none of them.
        bindings.shadowMaps = m_declarer.HasOptionalResources(kHairLightingInterface);
        // The lights, the light grid, the environment, the blue noise and, while it is built, the virtual shadow map: what
        // hair.lighting lists.
        m_declarer.Declare(builder, kHairViewInterface);
        m_declarer.Declare(builder, kHairLightingInterface, false, bindings.shadowMaps);
        if (bindings.shadowMaps) {
            // The cached pages, for what shadows a vertex from inside its own groom's box (hairShade.hlsl).
            if (m_shadowMap && m_shadowMap->staticPages) {
                bindings.shadowStaticPages = builder.ShaderResource(m_shadowMap->staticPages).View();
                bindings.hasShadowStaticPages = true;
            }
        }
        m_declared = m_runtime->GpuBuffers();
        if (const auto* buffers = m_declared && m_declared->visibility ? m_declared.get() : nullptr) {
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.visibleClusters = builder.ShaderResource(buffers->visibleClusters).View();
            bindings.poolVertices = builder.ShaderResource(buffers->poolVertices).View();
            bindings.poolSegmentIds = builder.ShaderResource(buffers->poolSegmentIds).View();
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View();
            bindings.poolColors = builder.UnorderedAccess(buffers->poolColors).View();
            bindings.shadeList = builder.ShaderResource(buffers->shadeList).View();
            // The density volumes the vertices march, and the instances' scatter tables.
            bindings.volumes = builder.ShaderResource(buffers->volumes).View();
            bindings.voxels = builder.ShaderResource(buffers->volumeVoxels).View();
            bindings.scatterTables = builder.ShaderResource(buffers->scatterTables).View();
            bindings.width = buffers->visibilityWidth;
            bindings.height = buffers->visibilityHeight;
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    HairShadeFrame Prepare(const HairShadeBindings& bindings, const org::PassPrepareContext& preparation) const
    {
        HairShadeFrame frame;
        if (!bindings.hasBuffers) return frame;
        frame.pass.plan = m_runtime->FramePlan();
        if (const auto hairFrame = org::modules::ReadHostFrame<HairFrame>(preparation.preparationData)) {
            const HairHostFrame& host = hairFrame->host;
            frame.environment = host.imageBasedLighting;
            frame.punctualLights = host.punctualLights;
        }
        return frame;
    }

    static void Record(const HairShadeBindings& bindings, const HairShadeFrame& frame, org::PassRecordContext& recording)
    {
        const HairFramePlan& plan = frame.pass.plan;
        const std::uint32_t groups = Groups(plan.rasterRows);
        if (!bindings.hasBuffers || plan.renderPath != HairRenderPath::Layered || plan.instances.empty() || groups == 0u) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.frameState);
        constants[1] = recording.Index(bindings.counters);
        constants[2] = recording.Index(bindings.visibleClusters);
        constants[3] = recording.Index(bindings.poolVertices);
        constants[4] = recording.Index(bindings.poolSegmentIds);
        constants[5] = recording.Index(bindings.instances);
        constants[6] = recording.Index(bindings.poolColors);
        constants[7] = bindings.width;
        constants[8] = bindings.height;
        constants[9] = kRasterGroupsPerRow;
        // HAIR_SHADE_FLAG_ENVIRONMENT, _SHADOW_MAPS, _PUNCTUAL_LIGHTS: hairShade.hlsl gives the last two to HairLightingLoadOptions.
        constants[10] = (frame.environment ? 1u : 0u) | (bindings.shadowMaps ? 2u : 0u) | (frame.punctualLights ? 4u : 0u);
        constants[11] = recording.Index(bindings.shadeList);
        constants[12] = recording.Index(bindings.volumes);
        constants[13] = recording.Index(bindings.voxels);
        constants[14] = recording.Index(bindings.scatterTables);
        constants[15] = bindings.hasShadowStaticPages ? recording.Index(bindings.shadowStaticPages) : HAIR_INVALID_INDEX;
        org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, (std::min)(groups, kRasterGroupsPerRow),
            (groups + kRasterGroupsPerRow - 1u) / kRasterGroupsPerRow);
    }

private:
    std::shared_ptr<HairRuntime> m_runtime;
    std::shared_ptr<const HairExtension::ShadowMap> m_shadowMap;
    HairPassDeclarer m_declarer;
    std::shared_ptr<const HairGpuBuffers> m_declared;
    org::modules::ModulePipeline m_pipeline;
};

struct HairCompositeBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken visibility, layer1, layer2, coverage, coverageFar, occlusion, visibleClusters, frameState, poolVertices, poolColors, counters,
        compositeInfo, reactiveMask, reactiveMaskClear, projectedDepth;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    bool hasBuffers = false;
};

// The layered path's composite (HairCompositeCS): blends each pixel's hair layers over the scene colour, gives the
// pixels hair mostly covers hair's depth and motion vector, and writes the upscaler's reactive mask. One thread a pixel.
class HairCompositePass final : public HairPass<HairCompositePass, HairCompositeBindings> {
public:
    using HairPass::HairPass;

    HairCompositeBindings Declare(org::PassBuilder& builder)
    {
        HairCompositeBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairViewInterface });
        bindings.pipeline = m_pipeline = m_declarer.Compute(
            L"HairShaders/hairComposite.hlsl", L"HairCompositeCS", "Hair.Composite");
        if (!interfaces) return Unavailable(std::move(bindings));
        m_declarer.Declare(builder, kHairViewInterface);
        // The lit scene colour hair blends over, and the motion vectors and projected depth it gives the pixels it covers.
        builder.UnorderedAccess(org::ResourceIdentifier{ kHairSceneColor });
        builder.UnorderedAccess(org::ResourceIdentifier{ kHairSceneMotion });
        bindings.projectedDepth = builder.UnorderedAccess(org::ResourceIdentifier{ kHairProjectedDepth }).View();
        const auto* buffers = DeclareBuffers();
        if (buffers && buffers->layer1 && buffers->layer2) {
            bindings.visibility = builder.ShaderResource(buffers->visibility).View();
            bindings.layer1 = builder.ShaderResource(buffers->layer1).View();
            bindings.layer2 = builder.ShaderResource(buffers->layer2).View();
            bindings.coverage = builder.ShaderResource(buffers->coverage).View();
            bindings.coverageFar = builder.ShaderResource(buffers->coverageFar).View();
            bindings.occlusion = builder.ShaderResource(buffers->occlusion).View();
            bindings.visibleClusters = builder.ShaderResource(buffers->visibleClusters).View();
            bindings.frameState = builder.ShaderResource(buffers->frameState).View();
            bindings.poolVertices = builder.ShaderResource(buffers->poolVertices).View();
            bindings.poolColors = builder.ShaderResource(buffers->poolColors).View();
            bindings.counters = builder.UnorderedAccess(buffers->counters).View();
            bindings.compositeInfo = builder.UnorderedAccess(buffers->compositeInfo).View();
            const auto reactiveMask = builder.UnorderedAccessClear(buffers->reactiveMask);
            bindings.reactiveMask = reactiveMask.View(0);
            bindings.reactiveMaskClear = reactiveMask.View(1);
            bindings.width = buffers->visibilityWidth;
            bindings.height = buffers->visibilityHeight;
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    static void Record(const HairCompositeBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        if (!bindings.hasBuffers || frame.plan.renderPath != HairRenderPath::Layered) return;
        if (frame.plan.instances.empty()) {
            // No hair this frame: the upscaler still reads the mask.
            if (frame.plan.reactiveMask) org::modules::record::ClearUavFloat(recording, bindings.reactiveMask, bindings.reactiveMaskClear, 0.0f);
            return;
        }
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.visibility);
        constants[1] = recording.Index(bindings.visibleClusters);
        constants[2] = recording.Index(bindings.frameState);
        constants[3] = recording.Index(bindings.poolVertices);
        constants[4] = recording.Index(bindings.layer1);
        constants[5] = recording.Index(bindings.layer2);
        constants[6] = recording.Index(bindings.coverage);
        constants[7] = bindings.width;
        constants[8] = bindings.height;
        constants[9] = recording.Index(bindings.counters);
        constants[10] = recording.Index(bindings.poolColors);
        constants[11] = recording.Index(bindings.compositeInfo);
        constants[12] = recording.Index(bindings.reactiveMask);
        constants[13] = recording.Index(bindings.projectedDepth);
        constants[14] = recording.Index(bindings.coverageFar);
        constants[15] = recording.Index(bindings.occlusion);
        org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, (bindings.width + 7u) / 8u, (bindings.height + 7u) / 8u);
    }
};

struct HairDebugOverlayBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken visibility, coverage, coverageFar, visibleClusters, instances, clusters, strands, target, compositeInfo, reactiveMask,
        volumes, voxels, guideDebug, guideMetric;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    bool hasBuffers = false;
    bool hasCompositeInfo = false;
};

// The debug view (hair.debug): colours the pixels of the hair visibility target over the presentation colour, after
// tonemapping. It records nothing while the view is off.
class HairDebugOverlayPass final : public HairPass<HairDebugOverlayPass, HairDebugOverlayBindings> {
public:
    using HairPass::HairPass;

    HairDebugOverlayBindings Declare(org::PassBuilder& builder)
    {
        HairDebugOverlayBindings bindings{};
        const bool interfaces = m_declarer.Begin({ kHairViewInterface });
        bindings.pipeline = m_pipeline = m_declarer.Graphics(PipelineDesc());
        if (!interfaces) return Unavailable(std::move(bindings));
        m_declarer.Declare(builder, kHairViewInterface);
        if (const auto* buffers = DeclareBuffers()) {
            bindings.visibility = builder.ShaderResource(buffers->visibility).View();
            bindings.coverage = builder.ShaderResource(buffers->coverage).View();
            bindings.visibleClusters = builder.ShaderResource(buffers->visibleClusters).View();
            bindings.instances = builder.ShaderResource(buffers->instances).View();
            bindings.clusters = builder.ShaderResource(buffers->clusters).View();
            bindings.strands = builder.ShaderResource(buffers->strands).View();
            bindings.target = builder.RenderTarget(org::ResourceIdentifier{ kHairPresentation }).View();
            bindings.volumes = builder.ShaderResource(buffers->volumes).View();
            bindings.voxels = builder.ShaderResource(buffers->volumeVoxels).View();
            bindings.guideDebug = builder.ShaderResource(buffers->guideDebug).View();
            bindings.guideMetric = builder.ShaderResource(buffers->guideMetric).View();
            if (buffers->compositeInfo) {
                bindings.compositeInfo = builder.ShaderResource(buffers->compositeInfo).View();
                bindings.reactiveMask = builder.ShaderResource(buffers->reactiveMask).View();
                bindings.coverageFar = builder.ShaderResource(buffers->coverageFar).View();
                bindings.hasCompositeInfo = true;
            }
            bindings.width = buffers->visibilityWidth;
            bindings.height = buffers->visibilityHeight;
            bindings.hasBuffers = true;
        }
        return bindings;
    }

    // A capture (hair.capture) reads the texture the frame presents. The graph names it through a wrapper that points
    // at a different texture each frame, and a readback needs the texture itself: this frame's.
    void Update(const org::UpdateExecutionContext&) override
    {
        std::string path;
        if (!m_runtime->TakeDebugCaptureRequest(path)) return;
        const auto wrapper = m_resourceRegistryView
            ? m_resourceRegistryView->RequestSharedAs<org::DynamicResource>(org::ResourceIdentifier{ kHairPresentation })
            : nullptr;
        const auto texture = wrapper ? wrapper->GetResource() : nullptr;
        m_runtime->ReadDebugCapture(path, texture.get());
    }

    static void Record(const HairDebugOverlayBindings& bindings, const HairPassFrame& frame, org::PassRecordContext& recording)
    {
        // The views from HairDebugView::LobeR on are the shade pass's, but for the density volumes' projection: nothing
        // to draw over the frame.
        const bool shadeView = frame.plan.debugView >= HairDebugView::LobeR && frame.plan.debugView != HairDebugView::Density &&
            frame.plan.debugView != HairDebugView::Guides;
        if (!bindings.hasBuffers || frame.plan.debugView == HairDebugView::Off || shadeView || frame.outputWidth == 0u ||
            frame.outputHeight == 0u) {
            return;
        }
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.visibility);
        constants[1] = recording.Index(bindings.visibleClusters);
        constants[2] = recording.Index(bindings.instances);
        constants[3] = recording.Index(bindings.clusters);
        constants[4] = recording.Index(bindings.strands);
        constants[5] = static_cast<std::uint32_t>(frame.plan.debugView);
        constants[6] = bindings.width;
        constants[7] = bindings.height;
        constants[8] = frame.outputWidth;
        constants[9] = frame.outputHeight;
        constants[10] = recording.Index(bindings.coverage);
        constants[11] = bindings.hasCompositeInfo && frame.plan.renderPath == HairRenderPath::Layered
            ? recording.Index(bindings.compositeInfo) : HAIR_INVALID_INDEX;
        if (bindings.hasCompositeInfo) constants[12] = recording.Index(bindings.reactiveMask);
        constants[13] = recording.Index(bindings.volumes);
        constants[14] = recording.Index(bindings.voxels);
        constants[15] = frame.plan.volumeVoxels != 0u ? frame.plan.volumeRows : 0u;
        constants[16] = bindings.hasCompositeInfo ? recording.Index(bindings.coverageFar) : HAIR_INVALID_INDEX;
        // Step S4f: the guide view's metrics and scale.
        constants[17] = recording.Index(bindings.guideDebug);
        constants[18] = recording.Index(bindings.guideMetric);
        constants[19] = frame.plan.guideMetric;
        std::memcpy(&constants[20], &frame.plan.guideMetricScale, sizeof(float));
        org::modules::record::DrawFullscreen(recording, bindings.pipeline, constants, org::modules::record::ColorTarget(recording, bindings.target),
            frame.outputWidth, frame.outputHeight, "Hair Debug Overlay");
    }

private:
    static org::modules::GraphicsPipelineDesc PipelineDesc()
    {
        org::modules::GraphicsPipelineDesc desc;
        desc.name = "Hair.DebugOverlay";
        // Hair's own full-screen triangle (hairFullscreen.hlsl), the host's no-view-ray full-screen vertex shader's twin.
        desc.vertex = org::modules::PipelineShaderSource{ L"HairShaders/hairFullscreen.hlsl", L"HairFullscreenVS", L"vs_6_6" };
        desc.pixel = org::modules::PipelineShaderSource{ L"HairShaders/hairDebugOverlay.hlsl", L"HairDebugOverlayPS", L"ps_6_6" };
        rhi::RasterState raster{};
        raster.fill = rhi::FillMode::Solid;
        raster.cull = rhi::CullMode::None;
        desc.raster = raster;
        // Hair pixels have alpha 1, the rest alpha 0: the frame shows through where there is no hair.
        rhi::BlendState blend{};
        blend.numAttachments = 1;
        auto& attachment = blend.attachments[0];
        attachment.enable = true;
        attachment.srcColor = rhi::BlendFactor::SrcAlpha;
        attachment.dstColor = rhi::BlendFactor::InvSrcAlpha;
        attachment.colorOp = rhi::BlendOp::Add;
        attachment.srcAlpha = rhi::BlendFactor::One;
        attachment.dstAlpha = rhi::BlendFactor::InvSrcAlpha;
        attachment.alphaOp = rhi::BlendOp::Add;
        attachment.writeMask = rhi::ColorWriteEnable::All;
        desc.blend = blend;
        rhi::DepthStencilState depth{};
        depth.depthEnable = false;
        depth.depthWrite = false;
        depth.depthFunc = rhi::CompareOp::Always;
        desc.depth = depth;
        rhi::RenderTargets targets{};
        targets.count = 1;
        targets.formats[0] = rhi::Format::R8G8B8A8_UNorm;
        desc.renderTargets = targets;
        desc.sample = rhi::SampleDesc{ 1, 0 };
        desc.topology = rhi::PrimitiveTopology::TriangleStrip;
        return desc;
    }
};

} // namespace

HairExtension::HairExtension(std::shared_ptr<HairRuntime> runtime, org::modules::IModuleHost* host, HairExtensionDesc desc)
    : m_runtime(std::move(runtime)), m_shadowMap(std::make_shared<ShadowMap>())
{
    auto passHost = std::make_shared<PassHost>();
    if (host) {
        passHost->pipelines = host->GetService<org::modules::IModulePipelineService>();
        passHost->interfaces = host->GetService<org::modules::IShaderInterfaceService>();
    }
    if (!passHost->pipelines) WarnOnce("pipelines", "the host has no module pipeline service: hair adds no passes");
    if (!passHost->interfaces) WarnOnce("interfaces", "the host has no shader interface service: the hair passes that need one record nothing");
    // The staged shaders, under "HairShaders/". The named slots its shaders read are its own logical names.
    if (passHost->pipelines && !desc.shaderDirectory.empty()) {
        org::modules::ShaderRootDesc root;
        root.virtualPrefix = std::string(kHairShaderPrefix);
        root.directory = desc.shaderDirectory;
        root.slotPrefixes = { "HairIn::", "Hair::" };
        if (!passHost->pipelines->RegisterShaderRoot(root)) {
            WarnOnce("shader root", "the host refused the HairShaders/ shader root at '" + desc.shaderDirectory.string() + "'");
        }
    }
    m_host = std::move(passHost);

    m_manifest.module = "Hair";
    m_manifest.imports = {
        { kHairOpaqueVisibility, false, std::nullopt, std::nullopt },
        { kHairSceneColor, true, std::nullopt, std::nullopt },
        { kHairSceneMotion, true, std::nullopt, std::nullopt },
        { kHairProjectedDepth, true, std::nullopt, std::nullopt },
        { kHairPresentation, true, std::nullopt, std::nullopt },
        { kHairCameras, true, std::nullopt, std::nullopt },
        { kHairFrame, false, std::nullopt, std::nullopt },
        { kHairInstanceTransforms, true, std::nullopt, std::nullopt },
        { kHairSkinningInstances, true, std::nullopt, std::nullopt },
        { kHairBoneMatrices, true, std::nullopt, std::nullopt },
        { kHairLinearDepth, false, std::nullopt, std::nullopt },
        { kHairDeviceDepth, false, std::nullopt, std::nullopt },
        { kHairNormalRoughness, false, std::nullopt, std::nullopt },
        { kHairWindFrameState, false, std::nullopt, std::nullopt },
        { kHairWindFieldSlice0, false, std::nullopt, std::nullopt },
        { kHairWindFieldSlice1, false, std::nullopt, std::nullopt },
    };
    m_manifest.anchorsUsed = { kAnchorBeforeCulling, kAnchorStreamingBegin, kAnchorAfterMaterialHistogram, kAnchorBeforeMaterialEvaluation,
        kAnchorAfterMaterialEvaluation, kAnchorAfterDepthCopy, kAnchorBeforeDepthDownsample, kAnchorAfterLighting, kAnchorAfterSsr,
        kAnchorAfterSsrComposite, kAnchorAfterRtr, kAnchorAfterRtrComposite, kAnchorAfterTonemap };
    m_manifest.epochsUsed = { kEpochShading, kEpochOverlay };
}

void HairExtension::Initialize(org::RenderGraph& rg)
{
    m_graph = &rg;
    // Step S14a: made once with the graph (named queues survive rebuilds); used only while hair.sim {async} is on. ManualOnly: no
    // other pass is scheduled there.
    rg.CreateQueue(org::QueueKind::Compute, kHairAsyncQueueName, org::QueueAutoAssignmentPolicy::ManualOnly);
}

void HairExtension::PrepareForBuild(org::RenderGraph& rg)
{
    m_graph = &rg;
    // Inside a call the graph makes into hair (or into the host's wrapper of it): hair's scope is the one applied.
    m_bindingScope = rg.ModuleBindingScopeOf(*this);
    m_unboundImports = UnboundHairImports(&rg, *this);
}

void HairExtension::GatherStructuralPasses(org::RenderGraph& rg, std::vector<org::ExternalPassDesc>& out)
{
    m_graph = &rg;
    if (!m_host->pipelines) return;
    const HairPassContext context{ m_runtime, m_host, &rg, rg.IsModuleImportBound(*this, kHairOpaqueVisibility), UnboundHairImports(&rg, *this) };
    // Before culling, where procedural wind writes its palettes. Selection and evaluation need the main view's camera and
    // the entities' transforms, and nothing of the frame's opaque geometry. Evaluation is last: it draws the strands
    // selection chose from the guide state the two simulation passes leave.
    const auto beforeCulling = org::ExternalInsertPoint::Before(kAnchorBeforeCulling);
    // Step S14a: with hair.sim {async} these passes (to Voxelize) run on the extension's own compute queue, so the host's culling
    // and rasterization do not wait behind them; the first pass that reads what they write (Hair::Classify / Hair::Raster, the
    // shadow passes) waits for that queue.
    const std::size_t firstEarly = out.size();
    out.push_back(org::ExternalPassDesc::Compute("Hair::Select", std::make_shared<HairSelectPass>(context)).At(beforeCulling));
    out.push_back(org::ExternalPassDesc::Compute("Hair::RootCheck", std::make_shared<HairRootCheckPass>(context)).At(beforeCulling));
    out.push_back(org::ExternalPassDesc::Compute("Hair::Colliders", std::make_shared<HairCollidersPass>(context)).At(beforeCulling)); // step S11d
    out.push_back(org::ExternalPassDesc::Compute("Hair::MeshField", std::make_shared<HairMeshFieldPass>(context)).At(beforeCulling));
    out.push_back(org::ExternalPassDesc::Compute("Hair::Grid", std::make_shared<HairGridPass>(context)).At(beforeCulling));
    out.push_back(org::ExternalPassDesc::Compute("Hair::Contacts", std::make_shared<HairContactPass>(context)).At(beforeCulling)); // step S10b
    out.push_back(org::ExternalPassDesc::Compute("Hair::Simulate", std::make_shared<HairSimulatePass>(context)).At(beforeCulling));
    out.push_back(org::ExternalPassDesc::Compute("Hair::GuideLevels", std::make_shared<HairGuideLevelsPass>(context)).At(beforeCulling));
    out.push_back(org::ExternalPassDesc::Compute("Hair::Evaluate", std::make_shared<HairEvaluatePass>(context)).At(beforeCulling));
    // The density volumes are filled from the pool evaluation leaves, and need nothing else of the frame.
    auto afterEvaluate = beforeCulling;
    afterEvaluate.AlsoAfter("Hair::Evaluate");
    out.push_back(org::ExternalPassDesc::Compute("Hair::Voxelize", std::make_shared<HairVoxelizePass>(context)).At(afterEvaluate));
    // Step S14a: an insert point is a hard ordering, so Before(culling) would make the culling wait for this queue. Async, the
    // group follows the frame's streaming start (the last pass before culling) instead and only the rasterizer's first pass waits
    // for it; the inputs (transforms, wind palettes, skinning) are written before that anchor.
    if (m_runtime->SimSettings().asyncQueue) {
        auto asyncPoint = org::ExternalInsertPoint::After(kAnchorStreamingBegin);
        asyncPoint.AlsoBefore("Hair::Classify");
        for (std::size_t i = firstEarly; i < out.size(); ++i) {
            out[i].OnQueue(kHairAsyncQueueName);
            auto where = asyncPoint;
            if (out[i].name == "Hair::Voxelize") where.AlsoAfter("Hair::Evaluate");
            out[i].At(std::move(where));
        }
    }

    // The rasterizer tests against the opaque visibility buffer, so it runs once that is complete. Every pass that
    // writes it is placed before the material histogram (vis.after-material-histogram), the first pass to read the finished
    // buffer, so after that pass is after all of them without naming them. It is before material evaluation: a resolve of
    // hair into the canonical surface follows it and reads the target.
    auto afterOpaqueVisibility = org::ExternalInsertPoint::After(kAnchorAfterMaterialHistogram);
    afterOpaqueVisibility.AlsoBefore(kAnchorBeforeMaterialEvaluation);
    // The culled rasterizer's first half: it reads the opaque depth too, and the rasterizer draws what it lists.
    auto beforeRaster = afterOpaqueVisibility;
    beforeRaster.AlsoBefore("Hair::Raster");
    out.push_back(org::ExternalPassDesc::Compute("Hair::Classify", std::make_shared<HairClassifyPass>(context)).At(beforeRaster));
    out.push_back(org::ExternalPassDesc::Compute("Hair::Raster", std::make_shared<HairRasterPass>(context)).At(afterOpaqueVisibility));
    // The layered path's shade list, from the marks the rasterizer left.
    auto afterRaster = afterOpaqueVisibility;
    afterRaster.AlsoAfter("Hair::Raster");
    out.push_back(org::ExternalPassDesc::Compute("Hair::ShadeList", std::make_shared<HairShadeListPass>(context)).At(afterRaster));

    // The resolve replaces what material evaluation and the frame's last depth copy wrote at hair pixels, so it follows
    // both. It runs before the linear depth's mips are made from mip 0, and so before everything that reads the frame's
    // depth: virtual shadow page marking, ambient occlusion, light culling, shading and the upscaler.
    auto afterSurface = org::ExternalInsertPoint::After(kAnchorAfterMaterialEvaluation);
    afterSurface.AlsoAfter(kAnchorAfterDepthCopy).AlsoBefore(kAnchorBeforeDepthDownsample);
    out.push_back(org::ExternalPassDesc::Compute("Hair::Resolve", std::make_shared<HairResolvePass>(context)).At(afterSurface));
    out.push_back(org::ExternalPassDesc::Compute("Hair::Probe", std::make_shared<HairProbePass>(context, HairRenderPath::Surface))
        .At(org::ExternalInsertPoint::After("Hair::Resolve")));

    // The layered path, in the shading epoch: hair is lit per strand vertex and blended over the lit frame, where the
    // host's own transparents go: after the opaque frame is lit (the deferred pass also draws the sky) and after the
    // reflections are added to it, when the host has them. The epoch order puts it before the upscaler and everything
    // after that. The order against the host's other transparents (CLod alpha) is not pinned.
    // The reflection passes are in the graph only when the host's reflections are on.
    auto transparentComposite = org::ExternalInsertPoint::After(kAnchorAfterLighting);
    transparentComposite.AlsoAfterIfPresent(kAnchorAfterSsr).AlsoAfterIfPresent(kAnchorAfterSsrComposite);
    transparentComposite.AlsoAfterIfPresent(kAnchorAfterRtr).AlsoAfterIfPresent(kAnchorAfterRtrComposite);
    auto shade = transparentComposite;
    shade.AlsoBefore("Hair::Composite");
    out.push_back(org::ExternalPassDesc::Compute("Hair::Shade", std::make_shared<HairShadePass>(context, m_shadowMap))
        .At(shade)
        .SymbolicEpoch(kEpochShading));
    out.push_back(org::ExternalPassDesc::Compute("Hair::Composite", std::make_shared<HairCompositePass>(context))
        .At(transparentComposite)
        .SymbolicEpoch(kEpochShading));
    auto afterComposite = transparentComposite;
    afterComposite.AlsoAfter("Hair::Composite");
    out.push_back(org::ExternalPassDesc::Compute("Hair::CompositeProbe", std::make_shared<HairProbePass>(context, HairRenderPath::Layered))
        .At(afterComposite)
        .SymbolicEpoch(kEpochShading));

    // A debug view: the overlay epoch's, not the extension's (visibility). Before the present pass, which makes the
    // backbuffer's last access.
    auto afterTonemapping = org::ExternalInsertPoint::After(kAnchorAfterTonemap);
    if (!rg.GetPresentPass().empty()) afterTonemapping.AlsoBefore(rg.GetPresentPass());
    out.push_back(org::ExternalPassDesc::Render("Hair::DebugOverlay", std::make_shared<HairDebugOverlayPass>(context))
        .At(afterTonemapping)
        .SymbolicEpoch(kEpochOverlay));
}

float HairExtension::RequestedDynamicShadowRadius() const
{
    return m_runtime->RequestedDynamicShadowRadius();
}

void HairExtension::SetShadowInvalidationSink(HairShadowInvalidationSink sink)
{
    m_runtime->SetShadowInvalidationSink(std::move(sink));
}

void HairExtension::GatherShadowRasterPasses(const HairShadowTargets& targets, const std::function<void(org::ExternalPassDesc)>& add)
{
    m_shadowMap->staticPages = targets.staticPhysicalPages;
    if (!m_host->pipelines) return;
    const HairPassContext context{ m_runtime, m_host, m_graph, false, m_unboundImports };
    // The shadow map gathers these passes, so they would translate names through its bindings: they keep hair's, for the
    // HairIn:: imports they declare.
    const auto inHairScope = [&](org::ExternalPassDesc desc) {
        desc.bindingScope = m_bindingScope;
        add(std::move(desc));
    };
    // Once the shadow map knows the pages it draws this frame: select against them, evaluate what was kept, draw it.
    inHairScope(org::ExternalPassDesc::Compute("Hair::ShadowSelect", std::make_shared<HairShadowSelectPass>(context, targets)));
    inHairScope(org::ExternalPassDesc::Compute("Hair::ShadowEvaluate", std::make_shared<HairEvaluatePass>(context, true)));
    inHairScope(org::ExternalPassDesc::Compute("Hair::ShadowRaster", std::make_shared<HairShadowRasterPass>(context, targets)));
}

org::modules::ComputePipelineDesc HairResolvePipelineDesc(const org::modules::IShaderInterfaceService& interfaces)
{
    // As HairResolvePass declares it: hair.view's defines, then the surface interface's (HairPassDeclarer::Begin).
    auto desc = org::modules::ComputePipeline(kResolveShader, kResolveEntry, kResolvePipelineName);
    for (const std::string_view id : { std::string_view(kHairViewInterface), std::string_view(kHairSurfaceWriteInterface) }) {
        if (const auto* shaderInterface = interfaces.FindInterface(id)) AddInterfaceDefines(desc.defines, *shaderInterface);
    }
    return desc;
}

} // namespace org::hair
