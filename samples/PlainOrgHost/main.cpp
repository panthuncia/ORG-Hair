// HairPlainOrgHost: the hair module outside BasicRenderer, on plain OpenRenderGraph, ORGModuleServices and BasicRHI (D3D12),
// headless. It owns the targets a renderer would give hair (scene colour, motion, projected depth, presentation) and has
// no visibility buffer, so HairIn::OpaqueVisibility stays unbound. Hair gets its services from DefaultModuleHost and
// DefaultModulePipelineService, its shader interfaces from the module's fallbacks (HairFallbackInterfaces.h), and its
// scene from a trivial IHairSceneSource: one rigid entity, and one whose single bone swings with a sine.
//
// It runs a fixed number of frames at a fixed time step, reads back the scene colour and the projected depth, and compares
// what hair covered (pixel count, mean depth, mean luminance, bounding box) with golden.json beside this file.
//
//   HairPlainOrgHost --golden <file> [--write-golden] [--frames N] [--shaders <dir>] [--host-shaders <dir>] [--debug]
//
// Exit codes: 0 pass, 1 fail, 77 skipped (no hardware adapter, no mesh shaders or wave operations, no shader compiler).

#include "OpenRenderGraph/GraphHost.h"
#include "OpenRenderGraph/Runtime.h"
#include "Render/PassBuilders.h"
#include "Render/PassExecutionContext.h"
#include "Render/RenderGraph/ModuleBindings.h"
#include "Render/RenderGraph/PersistentGraph.h"
#include "Render/RenderGraph/RenderGraph.h"
#include "Render/RenderGraph/RenderGraphExtension.h"
#include "Render/Runtime/UploadServiceAccess.h"
#include "Render/Runtime/UploadTypes.h"
#include "RenderPasses/Base/TypedRenderGraphPass.h"
#include "Resources/Buffers/Buffer.h"
#include "Resources/PixelBuffer.h"
#include "Resources/TextureDescription.h"

#include <ORGModuleServices/Async/Executor.h>
#include <ORGModuleServices/Async/ExecutorTaskService.h>
#include <ORGModuleServices/Modules/DefaultModuleHost.h>
#include <ORGModuleServices/Modules/DefaultModulePipelineService.h>
#include <ORGModuleServices/Modules/DeviceInfoService.h>
#include <ORGModuleServices/Modules/RecordHelpers.h>
#include <ORGModuleServices/Modules/SceneContracts.h>
#include <ORGModuleServices/ShaderCompiler.h>

#include "Hair/HairExtension.h"
#include "Hair/HairFallbackInterfaces.h"
#include "Hair/HairRuntime.h"
#include "Hair/HairSceneSource.h"
#include "Hair/ProceduralGroom.h"

#include <rhi.h>

#include <DirectXMath.h>
#include <Windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <typeindex>
#include <utility>
#include <vector>

#if defined(HAIR_PLAIN_ORG_HOST_AGILITY_SDK)
// The Agility SDK staged beside the executable (CMakeLists.txt), as BasicRenderer ships it.
extern "C" {
__declspec(dllexport) extern const UINT D3D12SDKVersion = 722;
__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D\\";
}
#endif

namespace {

using namespace br::hair;
namespace scene = org::modules::scene;
using DirectX::XMMATRIX;

constexpr int kPass = 0;
constexpr int kFail = 1;
constexpr int kSkip = 77;

constexpr std::uint32_t kWidth = 480u;
constexpr std::uint32_t kHeight = 320u;
constexpr float kDeltaSeconds = 1.0f / 60.0f;
constexpr float kFovRadians = 1.0471975512f; // 60 degrees, vertical
constexpr float kNear = 0.05f;
constexpr float kFar = 100.0f;

// The host's resources. Hair names them by its logical names, bound in HairBindings; the fallback lighting names
// HairHost::Lighting directly (HairFallbackInterfaces.h).
constexpr const char* kHostSceneColor = "Host::SceneColor";
constexpr const char* kHostMotion = "Host::Motion";
constexpr const char* kHostProjectedDepth = "Host::ProjectedDepth";
constexpr const char* kHostPresentation = "Host::Presentation";

// The host's passes, which hair's symbolic anchors are bound to.
constexpr const char* kPassOpaque = "Host::Opaque";
constexpr const char* kPassLighting = "Host::Lighting";
constexpr const char* kPassTonemap = "Host::Tonemap";
constexpr const char* kPassReadback = "Host::Readback";

// The scene: two entities, each with the same procedural groom.
constexpr const char* kRigidEntity = "Scalp";
constexpr const char* kSkinnedEntity = "SkinnedScalp";
constexpr const char* kBoneName = "Bone0";
constexpr HairSceneHandle kRigidHandle = 1u;
constexpr HairSceneHandle kSkinnedHandle = 2u;
constexpr std::uint32_t kRigidRow = 0u;
constexpr std::uint32_t kSkinnedRow = 1u;
constexpr std::uint32_t kTransformRows = 2u;
constexpr std::uint32_t kSkinningSlot = 0u;

void Store(XMMATRIX matrix, float (&out)[4][4])
{
    DirectX::XMStoreFloat4x4(reinterpret_cast<DirectX::XMFLOAT4X4*>(&out[0][0]), matrix);
}

HairMatrix4 ToHair(XMMATRIX matrix)
{
    HairMatrix4 out{};
    Store(matrix, out.m);
    return out;
}

scene::Float4x4 ToScene(XMMATRIX matrix)
{
    scene::Float4x4 out{};
    Store(matrix, out.m);
    return out;
}

// BasicRenderer's projection: right-handed, reverse Z with the far plane at infinity, for row vectors. The projected depth
// of a point at linear depth d is near / d: 1 at the near plane, 0 at infinity.
XMMATRIX InfiniteReverseZPerspective(float fov, float aspect, float zNear)
{
    const float yScale = 1.0f / std::tan(fov * 0.5f);
    const float xScale = yScale / aspect;
    return XMMATRIX(
        xScale, 0.0f, 0.0f, 0.0f,
        0.0f, yScale, 0.0f, 0.0f,
        0.0f, 0.0f, 0.0f, -1.0f,
        0.0f, 0.0f, zNear, 0.0f);
}

// The view-space frustum, normalized, inside where dot(xyz, p) + w >= 0, in BasicRenderer's order (near, far, left, right,
// bottom, top) with the far plane disabled, as its scene leaves it for an infinite projection.
std::array<scene::Float4, 6> FrustumPlanes(float fov, float aspect, float zNear)
{
    const float tanY = std::tan(fov * 0.5f);
    const float tanX = tanY * aspect;
    std::array<scene::Float4, 6> planes{ {
        { 0.0f, 0.0f, -1.0f, -zNear },
        { 0.0f, 0.0f, 0.0f, 0.0f },
        { 1.0f, 0.0f, -tanX, 0.0f },
        { -1.0f, 0.0f, -tanX, 0.0f },
        { 0.0f, 1.0f, -tanY, 0.0f },
        { 0.0f, -1.0f, -tanY, 0.0f },
    } };
    for (auto& plane : planes) {
        const float length = std::sqrt(plane.x * plane.x + plane.y * plane.y + plane.z * plane.z);
        if (length > 0.0f) {
            plane.x /= length;
            plane.y /= length;
            plane.z /= length;
            plane.w /= length;
        }
    }
    return planes;
}

// The fixed camera and what each consumer takes of it.
struct SampleCamera {
    DirectX::XMFLOAT3 position{ 0.0f, 0.05f, 1.7f };
    XMMATRIX view{};
    XMMATRIX projection{};
    std::array<scene::Float4, 6> planes{};

    SampleCamera()
    {
        view = DirectX::XMMatrixLookAtRH(DirectX::XMLoadFloat3(&position), DirectX::XMVectorSet(0.0f, -0.05f, 0.0f, 1.0f),
            DirectX::XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f));
        const float aspect = static_cast<float>(kWidth) / static_cast<float>(kHeight);
        projection = InfiniteReverseZPerspective(kFovRadians, aspect, kNear);
        planes = FrustumPlanes(kFovRadians, aspect, kNear);
    }

    scene::Camera Contract() const
    {
        scene::Camera camera{};
        camera.positionWorldSpace = { position.x, position.y, position.z, 1.0f };
        camera.view = ToScene(view);
        camera.viewInverse = ToScene(DirectX::XMMatrixInverse(nullptr, view));
        camera.jitteredProjection = ToScene(projection);
        camera.projectionInverse = ToScene(DirectX::XMMatrixInverse(nullptr, projection));
        camera.viewProjection = ToScene(DirectX::XMMatrixMultiply(view, projection));
        camera.prevView = camera.view;
        camera.prevJitteredProjection = camera.jitteredProjection;
        camera.prevUnjitteredProjection = camera.jitteredProjection;
        camera.unjitteredProjection = camera.jitteredProjection;
        for (std::size_t i = 0; i < planes.size(); ++i) camera.clippingPlanes[i].plane = planes[i];
        camera.fov = kFovRadians;
        camera.aspectRatio = static_cast<float>(kWidth) / static_cast<float>(kHeight);
        camera.zNear = kNear;
        camera.zFar = kFar;
        camera.depthBufferArrayIndex = 0;
        camera.depthResX = kWidth;
        camera.depthResY = kHeight; // the fallback hair.view.v1 reads the render height here
        camera.numDepthMips = 1u;
        camera.isOrtho = 0u;
        camera.uvScaleToNextPowerOfTwo = { 1.0f, 1.0f };
        camera.lodResY = kHeight;
        return camera;
    }

    HairView HairMainView() const
    {
        HairView out;
        DirectX::XMStoreFloat4x4(reinterpret_cast<DirectX::XMFLOAT4X4*>(out.view.data()), view);
        for (std::size_t i = 0; i < planes.size(); ++i) out.planes[i] = { planes[i].x, planes[i].y, planes[i].z, planes[i].w };
        DirectX::XMFLOAT4X4 p;
        DirectX::XMStoreFloat4x4(&p, projection);
        out.projectionScaleX = p.m[0][0];
        out.projectionScaleY = p.m[1][1];
        return out;
    }
};

// ---- The scene ----

// The skinned entity's pose: one bone, at the entity's origin, its bind pose the identity.
class SampleSkeleton final : public IHairSkeleton {
public:
    SampleSkeleton()
    {
        m_pose[0] = ToHair(DirectX::XMMatrixIdentity());
        m_inverseBind[0] = ToHair(DirectX::XMMatrixIdentity());
    }
    std::span<const HairMatrix4> BoneMatrices() const override { return m_pose; }
    std::span<const HairMatrix4> InverseBindMatrices() const override { return m_inverseBind; }
    std::span<const std::string> BoneNames() const override { return m_names; }

    // Scene thread, between frames: the spans hair holds see the new pose.
    void SetPose(XMMATRIX pose) { m_pose[0] = ToHair(pose); }

private:
    std::array<HairMatrix4, 1> m_pose{};
    std::array<HairMatrix4, 1> m_inverseBind{};
    std::array<std::string, 1> m_names{ kBoneName };
};

// The transform rows a frame binds, on the CPU.
class SampleFrameTransforms final : public IHairFrameTransforms {
public:
    explicit SampleFrameTransforms(std::array<HairObjectMatrices, kTransformRows> rows) : m_rows(rows) {}
    bool Read(std::uint32_t row, HairObjectMatrices& out) const override
    {
        if (row >= m_rows.size()) return false;
        out = m_rows[row];
        return true;
    }

private:
    std::array<HairObjectMatrices, kTransformRows> m_rows;
};

// Two entities, always present. The sample is single-threaded: its "scene thread" is the main thread between frames
// (RunSceneUpdate), and its render thread is the same thread inside GraphHost::ExecuteFrame.
class SampleScene final : public IHairSceneSource, private IHairSceneQuery {
public:
    SampleScene() : m_skeleton(std::make_shared<SampleSkeleton>()) {}

    HairSceneSubscription SubscribeSceneUpdates(std::function<void(IHairSceneQuery&)> callback) override
    {
        const std::uint64_t id = m_nextSubscription++;
        m_subscriptions.emplace(id, std::move(callback));
        return HairSceneSubscription([this, id] { m_subscriptions.erase(id); });
    }

    std::optional<HairTargetRenderState> FindRenderState(HairSceneHandle target) const override
    {
        if (target == kRigidHandle) return HairTargetRenderState{ kRigidRow, 0xFFFFFFFFu };
        if (target == kSkinnedHandle) return HairTargetRenderState{ kSkinnedRow, kSkinningSlot };
        return std::nullopt;
    }

    void RequestMeshProxies(std::string, std::uint32_t) override {}
    std::vector<HairMeshProxy> FindSourceMeshProxies(std::string_view) const override { return {}; }

    // One scene update: every subscriber's callback, on a copy, so a callback may drop its subscription.
    void RunSceneUpdate()
    {
        auto callbacks = m_subscriptions;
        for (auto& [id, callback] : callbacks) {
            if (callback) callback(*this);
        }
    }

    SampleSkeleton& Skeleton() { return *m_skeleton; }

private:
    HairSceneTarget FindTarget(std::string_view entityName, bool) override
    {
        HairSceneTarget target;
        if (entityName == kRigidEntity) {
            target.status = HairTargetStatus::Found;
            target.handle = kRigidHandle;
        } else if (entityName == kSkinnedEntity) {
            target.status = HairTargetStatus::Found;
            target.handle = kSkinnedHandle;
            target.skeleton = m_skeleton;
        }
        return target;
    }

    std::shared_ptr<SampleSkeleton> m_skeleton;
    std::map<std::uint64_t, std::function<void(IHairSceneQuery&)>> m_subscriptions;
    std::uint64_t m_nextSubscription = 1u;
};

// ---- Per-frame host data ----

struct SampleFrameData final : org::IHostExecutionData {
    HairHostFrame frame;
    HairFrameInputs inputs;

    const void* TryGet(std::type_index type) const noexcept override
    {
        return type == std::type_index(typeid(SampleFrameData)) ? this : nullptr;
    }
};

class SampleFrameSource final : public IHairFrameSource {
public:
    bool ReadFrame(const org::IHostExecutionData* hostData, HairHostFrame& out) const override
    {
        const auto* data = hostData ? hostData->Get<SampleFrameData>() : nullptr;
        if (!data) return false;
        out = data->frame;
        return true;
    }
    bool ReadFrameInputs(const org::IHostExecutionData* hostData, HairFrameInputs& out) const override
    {
        const auto* data = hostData ? hostData->Get<SampleFrameData>() : nullptr;
        if (!data) return false;
        out = data->inputs;
        return true;
    }
};

// ---- The host's graph ----

// What the host's passes and its extension share.
struct HostResources {
    org::modules::IModulePipelineService* pipelines = nullptr;
    std::shared_ptr<org::PixelBuffer> sceneColor, motion, projectedDepth, presentation;
    std::shared_ptr<org::Buffer> camera, instanceTransforms, skinningInstances, boneMatrices, lighting;
    std::shared_ptr<org::Buffer> colorReadback, depthReadback;
    std::uint32_t colorPitch = 0u;
    std::uint32_t depthPitch = 0u;
};

std::uint32_t AlignedPitch(std::uint32_t bytes) { return (bytes + 255u) & ~255u; }

// Entry points are ASCII identifiers.
std::string Narrow(std::wstring_view text)
{
    std::string out;
    out.reserve(text.size());
    for (const wchar_t c : text) out.push_back(static_cast<char>(c));
    return out;
}

std::shared_ptr<org::PixelBuffer> MakeTarget(const char* name, rhi::Format format, unsigned short channels, bool renderTarget)
{
    org::TextureDescription description;
    description.imageDimensions.push_back({ kWidth, kHeight, 0, 0 });
    description.format = format;
    description.channels = channels;
    description.hasSRV = true;
    description.hasUAV = true;
    description.hasRTV = renderTarget;
    auto texture = org::PixelBuffer::CreateShared(description);
    texture->SetName(name);
    return texture;
}

std::shared_ptr<org::Buffer> MakeStructured(const char* name, std::uint32_t count, std::uint32_t stride)
{
    auto buffer = org::Buffer::CreateUnmaterializedStructuredBuffer(count, stride, false);
    buffer->SetName(name);
    buffer->Materialize();
    return buffer;
}

// A compute pass of the host: two targets, by name, and the pass's size in the root constants (plainOrgHost.hlsl).
struct HostComputeBindings {
    org::modules::ModulePipeline pipeline;
    org::DeclaredViewToken first, second;
};

class HostComputePass final : public org::TypedRenderGraphPass<HostComputePass, org::EmptyPassFrameData, HostComputeBindings> {
public:
    enum class Access : std::uint8_t { Read, Write };
    struct Target {
        const char* name;
        Access access;
    };

    HostComputePass(org::modules::IModulePipelineService* pipelines, std::wstring entry, Target first, Target second)
        : m_pipelines(pipelines), m_entry(std::move(entry)), m_first(first), m_second(second) {}

    HostComputeBindings Declare(org::PassBuilder& builder)
    {
        HostComputeBindings bindings;
        bindings.pipeline = m_pipelines->DeclarePipeline(
            org::modules::ComputePipeline(L"PlainOrgHost/plainOrgHost.hlsl", m_entry, "Host." + Narrow(m_entry)));
        bindings.first = DeclareTarget(builder, m_first);
        bindings.second = DeclareTarget(builder, m_second);
        return bindings;
    }

    static void Record(const HostComputeBindings& bindings, org::PassRecordContext& recording)
    {
        if (!bindings.pipeline) return;
        org::modules::record::MiscConstants constants{};
        constants[0] = recording.Index(bindings.first);
        constants[1] = recording.Index(bindings.second);
        constants[2] = kWidth;
        constants[3] = kHeight;
        org::modules::record::DispatchCompute(recording, bindings.pipeline, constants, (kWidth + 7u) / 8u, (kHeight + 7u) / 8u);
    }

private:
    static org::DeclaredViewToken DeclareTarget(org::PassBuilder& builder, const Target& target)
    {
        const org::ResourceIdentifier identifier{ target.name };
        return target.access == Access::Write ? builder.UnorderedAccess(identifier).View() : builder.ShaderResource(identifier).View();
    }

    org::modules::IModulePipelineService* m_pipelines;
    std::wstring m_entry;
    Target m_first;
    Target m_second;
};

// Copies the scene colour and the projected depth into readback buffers, every frame; the last frame's is read.
struct HostReadbackBindings {
    org::ResourceBindingToken color, depth, colorReadback, depthReadback;
    std::uint32_t colorPitch = 0u;
    std::uint32_t depthPitch = 0u;
};

class HostReadbackPass final : public org::TypedRenderGraphPass<HostReadbackPass, org::EmptyPassFrameData, HostReadbackBindings> {
public:
    explicit HostReadbackPass(std::shared_ptr<const HostResources> resources) : m_resources(std::move(resources)) {}

    HostReadbackBindings Declare(org::PassBuilder& builder)
    {
        HostReadbackBindings bindings;
        bindings.color = builder.CopySource(org::ResourceIdentifier{ kHostSceneColor });
        bindings.depth = builder.CopySource(org::ResourceIdentifier{ kHostProjectedDepth });
        bindings.colorReadback = builder.CopyDestination(std::shared_ptr<org::Resource>(m_resources->colorReadback));
        bindings.depthReadback = builder.CopyDestination(std::shared_ptr<org::Resource>(m_resources->depthReadback));
        bindings.colorPitch = m_resources->colorPitch;
        bindings.depthPitch = m_resources->depthPitch;
        return bindings;
    }

    static void Record(const HostReadbackBindings& bindings, org::PassRecordContext& recording)
    {
        const auto copy = [&](org::ResourceBindingToken texture, org::ResourceBindingToken buffer, std::uint32_t pitch) {
            rhi::BufferTextureCopyFootprint footprint{};
            footprint.texture = recording.Resolve(texture).GetHandle();
            footprint.buffer = recording.Resolve(buffer).GetHandle();
            footprint.mip = 0u;
            footprint.arraySlice = 0u;
            footprint.footprint = { 0u, pitch, kWidth, kHeight, 1u };
            recording.Commands().CopyTextureToBuffer(footprint);
        };
        copy(bindings.color, bindings.colorReadback, bindings.colorPitch);
        copy(bindings.depth, bindings.depthReadback, bindings.depthPitch);
    }

private:
    std::shared_ptr<const HostResources> m_resources;
};

// Registers the host's resources by name and contributes its passes: Opaque (motion and depth cleared), Lighting (the
// background), Tonemap (into the presentation target) and Readback, in that order. Tonemap also follows hair's last
// shading pass, which no anchor of hair's says.
class HostExtension final : public org::IRenderGraphExtension {
public:
    explicit HostExtension(std::shared_ptr<const HostResources> resources) : m_resources(std::move(resources)) {}

    void PrepareForBuild(org::RenderGraph& graph) override
    {
        const auto& r = *m_resources;
        graph.RegisterResource(kHostSceneColor, r.sceneColor);
        graph.RegisterResource(kHostMotion, r.motion);
        graph.RegisterResource(kHostProjectedDepth, r.projectedDepth);
        graph.RegisterResource(kHostPresentation, r.presentation);
        graph.RegisterResource(kHairFallbackCamera, r.camera);
        graph.RegisterResource(kHairFallbackInstanceTransforms, r.instanceTransforms);
        graph.RegisterResource(kHairFallbackSkinningInstances, r.skinningInstances);
        graph.RegisterResource(kHairFallbackBoneMatrices, r.boneMatrices);
        graph.RegisterResource(kHairFallbackLighting, r.lighting);
    }

    void GatherStructuralPasses(org::RenderGraph&, std::vector<org::ExternalPassDesc>& out) override
    {
        using Access = HostComputePass::Access;
        auto* pipelines = m_resources->pipelines;
        out.push_back(org::ExternalPassDesc::Compute(kPassOpaque, std::make_shared<HostComputePass>(pipelines, L"HostOpaqueCS",
            HostComputePass::Target{ kHostMotion, Access::Write }, HostComputePass::Target{ kHostProjectedDepth, Access::Write })));
        out.push_back(org::ExternalPassDesc::Compute(kPassLighting, std::make_shared<HostComputePass>(pipelines, L"HostLightingCS",
            HostComputePass::Target{ kHostSceneColor, Access::Write }, HostComputePass::Target{ kHostMotion, Access::Read }))
            .At(org::ExternalInsertPoint::After(kPassOpaque)));
        auto tonemap = org::ExternalInsertPoint::After(kPassLighting);
        tonemap.AlsoAfter("Hair::CompositeProbe");
        out.push_back(org::ExternalPassDesc::Compute(kPassTonemap, std::make_shared<HostComputePass>(pipelines, L"HostTonemapCS",
            HostComputePass::Target{ kHostSceneColor, Access::Read }, HostComputePass::Target{ kHostPresentation, Access::Write }))
            .At(std::move(tonemap)));
        out.push_back(org::ExternalPassDesc::Copy(kPassReadback, std::make_shared<HostReadbackPass>(m_resources))
            .At(org::ExternalInsertPoint::After(kPassTonemap)));
    }

private:
    std::shared_ptr<const HostResources> m_resources;
};

// Hair's names bound to the host's: its resources, its anchors (to the host pass at that point of the frame, or to nothing)
// and its epochs (the host has one graph, so every pass runs in it).
org::ModuleBindings HairBindings()
{
    org::ModuleBindings bindings;
    bindings.resources = {
        { kHairSceneColor, kHostSceneColor },
        { kHairSceneMotion, kHostMotion },
        { kHairProjectedDepth, kHostProjectedDepth },
        { kHairPresentation, kHostPresentation },
        // What the fallback view and scene read, registered under the fallback names (HairFallbackInterfaces.h).
        { kHairCameras, kHairFallbackCamera },
        { kHairInstanceTransforms, kHairFallbackInstanceTransforms },
        { kHairSkinningInstances, kHairFallbackSkinningInstances },
        { kHairBoneMatrices, kHairFallbackBoneMatrices },
        { kHairFrame, "" },
        { kHairLinearDepth, "" },
        { kHairDeviceDepth, "" },
        { kHairNormalRoughness, "" },
        { kHairOpaqueVisibility, "" },
        { kHairWindFrameState, "" },
        { kHairWindFieldSlice0, "" },
        { kHairWindFieldSlice1, "" },
    };
    bindings.anchors = {
        { "vis.before-culling", kPassOpaque },
        { "vis.streaming-begin", "" },
        { "vis.after-material-histogram", kPassOpaque },
        { "vis.before-material-evaluation", kPassLighting },
        { "vis.after-material-evaluation", kPassOpaque },
        { "vis.after-depth-copy", "" },
        { "vis.before-depth-downsample", kPassLighting },
        { "shading.after-lighting", kPassLighting },
        { "shading.after-ssr", "" },
        { "shading.after-ssr-composite", "" },
        { "shading.after-rtr", "" },
        { "shading.after-rtr-composite", "" },
        { "post.after-tonemap", kPassTonemap },
    };
    bindings.epochs = {
        { "shading", org::persistent::AllEpochs },
        { "overlay", org::persistent::AllEpochs },
    };
    return bindings;
}

// ---- Readback statistics and the golden file ----

float HalfToFloat(std::uint16_t half)
{
    const std::uint32_t sign = (half & 0x8000u) << 16;
    std::uint32_t exponent = (half >> 10) & 0x1Fu;
    std::uint32_t mantissa = half & 0x3FFu;
    std::uint32_t bits = 0u;
    if (exponent == 0u) {
        if (mantissa != 0u) {
            // Subnormal: normalize it.
            exponent = 127u - 15u + 1u;
            while ((mantissa & 0x400u) == 0u) {
                mantissa <<= 1;
                --exponent;
            }
            mantissa &= 0x3FFu;
            bits = sign | (exponent << 23) | (mantissa << 13);
        } else {
            bits = sign;
        }
    } else if (exponent == 0x1Fu) {
        bits = sign | 0x7F800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + 127u - 15u) << 23) | (mantissa << 13);
    }
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

struct FrameStatistics {
    std::uint64_t coveredPixels = 0u; // off the background
    std::uint64_t depthPixels = 0u;   // given hair's depth
    double meanDepth = 0.0;           // over depthPixels
    double meanLuminance = 0.0;
    std::array<std::int64_t, 4> bbox{ -1, -1, -1, -1 }; // minX, minY, maxX, maxY; -1 when nothing is covered
};

// A pixel is hair's where its colour is off the host's background gradient (plainOrgHost.hlsl, Host::Lighting): hair is the
// only thing drawn over it. Hair's depth is counted apart: the layered composite gives a pixel hair's depth only where hair's
// alpha reaches HairFrameGPU::depthAlpha, which a sparse groom at this resolution rarely does; the host clears depth to 0.
std::optional<FrameStatistics> ReadStatistics(const HostResources& resources)
{
    void* colorData = nullptr;
    void* depthData = nullptr;
    const std::uint64_t colorBytes = std::uint64_t(resources.colorPitch) * kHeight;
    const std::uint64_t depthBytes = std::uint64_t(resources.depthPitch) * kHeight;
    resources.colorReadback->GetAPIResource().Map(&colorData, 0, colorBytes);
    resources.depthReadback->GetAPIResource().Map(&depthData, 0, depthBytes);
    std::optional<FrameStatistics> result;
    if (colorData && depthData) {
        FrameStatistics statistics;
        double depthSum = 0.0;
        double luminanceSum = 0.0;
        const float top[3] = { 0.30f, 0.34f, 0.40f };
        const float bottom[3] = { 0.08f, 0.09f, 0.11f };
        for (std::uint32_t y = 0; y < kHeight; ++y) {
            const auto* depthRow = reinterpret_cast<const float*>(static_cast<const std::byte*>(depthData) + std::uint64_t(y) * resources.depthPitch);
            const auto* colorRow = reinterpret_cast<const std::uint16_t*>(static_cast<const std::byte*>(colorData) + std::uint64_t(y) * resources.colorPitch);
            const float v = (float(y) + 0.5f) / float(kHeight);
            for (std::uint32_t x = 0; x < kWidth; ++x) {
                const float rgb[3] = { HalfToFloat(colorRow[4u * x + 0u]), HalfToFloat(colorRow[4u * x + 1u]), HalfToFloat(colorRow[4u * x + 2u]) };
                bool covered = false;
                for (int c = 0; c < 3; ++c) covered = covered || std::fabs(rgb[c] - (top[c] + (bottom[c] - top[c]) * v)) > 0.01f;
                const float depth = depthRow[x];
                if (depth > 0.0f) {
                    ++statistics.depthPixels;
                    depthSum += depth;
                }
                if (!covered) continue;
                ++statistics.coveredPixels;
                luminanceSum += 0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2];
                auto& box = statistics.bbox;
                if (box[0] < 0 || x < box[0]) box[0] = x;
                if (box[1] < 0 || y < box[1]) box[1] = y;
                if (box[2] < 0 || x > box[2]) box[2] = x;
                if (box[3] < 0 || y > box[3]) box[3] = y;
            }
        }
        if (statistics.depthPixels) statistics.meanDepth = depthSum / double(statistics.depthPixels);
        if (statistics.coveredPixels) statistics.meanLuminance = luminanceSum / double(statistics.coveredPixels);
        result = statistics;
    }
    if (colorData) resources.colorReadback->GetAPIResource().Unmap(0, 0);
    if (depthData) resources.depthReadback->GetAPIResource().Unmap(0, 0);
    return result;
}

nlohmann::json ToJson(const FrameStatistics& statistics, std::uint32_t frames)
{
    nlohmann::json json;
    json["frames"] = frames;
    json["width"] = kWidth;
    json["height"] = kHeight;
    json["coveredPixels"] = statistics.coveredPixels;
    json["depthPixels"] = statistics.depthPixels;
    json["meanDepth"] = statistics.meanDepth;
    json["meanLuminance"] = statistics.meanLuminance;
    json["bbox"] = statistics.bbox;
    // The GPU simulation is not bit-exact from run to run or across GPUs and drivers: these say how far a run may land.
    json["tolerance"] = {
        { "coveredPixelsRelative", 0.15 },
        { "depthPixelsRelative", 0.3 },
        { "meanDepthRelative", 0.05 },
        { "meanLuminanceRelative", 0.15 },
        { "bboxPixels", 12 },
    };
    return json;
}

bool Within(double value, double expected, double relative)
{
    return std::fabs(value - expected) <= relative * std::max(std::fabs(expected), 1.0e-6);
}

// 0 when the run matches the golden file, 1 otherwise; every mismatch is printed.
int CompareWithGolden(const FrameStatistics& statistics, std::uint32_t frames, const nlohmann::json& golden)
{
    if (golden.value("pending", false)) {
        std::puts("FAIL: the golden file has no values yet; run with --write-golden once on a known-good build and check the result in");
        return kFail;
    }
    int failures = 0;
    const auto fail = [&](const std::string& what) {
        std::printf("FAIL: %s\n", what.c_str());
        ++failures;
    };
    if (golden.value("frames", 0u) != frames || golden.value("width", 0u) != kWidth || golden.value("height", 0u) != kHeight)
        fail("the golden file was written for another frame count or size");
    const auto tolerance = golden.value("tolerance", nlohmann::json::object());
    const double coveredTolerance = tolerance.value("coveredPixelsRelative", 0.15);
    const double depthTolerance = tolerance.value("meanDepthRelative", 0.05);
    const double luminanceTolerance = tolerance.value("meanLuminanceRelative", 0.15);
    const std::int64_t bboxTolerance = tolerance.value("bboxPixels", std::int64_t(12));
    const double coveredExpected = golden.value("coveredPixels", 0.0);
    if (!Within(double(statistics.coveredPixels), coveredExpected, coveredTolerance))
        fail("covered pixels " + std::to_string(statistics.coveredPixels) + ", expected " + std::to_string(coveredExpected));
    const double depthPixelsExpected = golden.value("depthPixels", 0.0);
    if (!Within(double(statistics.depthPixels), depthPixelsExpected, tolerance.value("depthPixelsRelative", 0.3)))
        fail("depth pixels " + std::to_string(statistics.depthPixels) + ", expected " + std::to_string(depthPixelsExpected));
    const double depthExpected = golden.value("meanDepth", 0.0);
    if (depthPixelsExpected > 0.0 && statistics.depthPixels > 0u && !Within(statistics.meanDepth, depthExpected, depthTolerance))
        fail("mean depth " + std::to_string(statistics.meanDepth) + ", expected " + std::to_string(depthExpected));
    const double luminanceExpected = golden.value("meanLuminance", 0.0);
    if (!Within(statistics.meanLuminance, luminanceExpected, luminanceTolerance))
        fail("mean luminance " + std::to_string(statistics.meanLuminance) + ", expected " + std::to_string(luminanceExpected));
    const auto bbox = golden.value("bbox", std::array<std::int64_t, 4>{ -1, -1, -1, -1 });
    for (std::size_t i = 0; i < bbox.size(); ++i) {
        if (std::llabs(statistics.bbox[i] - bbox[i]) > bboxTolerance)
            fail("bounding box [" + std::to_string(i) + "] " + std::to_string(statistics.bbox[i]) + ", expected " + std::to_string(bbox[i]));
    }
    return failures ? kFail : kPass;
}

std::filesystem::path ExecutableDirectory()
{
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0u) return std::filesystem::current_path();
        if (length < path.size()) {
            path.resize(length);
            break;
        }
        path.resize(path.size() * 2u);
    }
    return std::filesystem::path(path).parent_path();
}

struct Options {
    std::filesystem::path golden;
    bool writeGolden = false;
    std::uint32_t frames = 90u;
    std::filesystem::path shaderDirectory;
    std::filesystem::path hostShaderDirectory;
    bool debugLayer = false;
};

std::optional<Options> ParseOptions(int argc, char** argv)
{
    Options options;
    const auto exeDir = ExecutableDirectory();
    options.shaderDirectory = exeDir / "HairShaders";
    options.hostShaderDirectory = exeDir / "PlainOrgHostShaders";
    for (int i = 1; i < argc; ++i) {
        const std::string_view argument = argv[i];
        const bool hasValue = i + 1 < argc;
        if (argument == "--golden" && hasValue) options.golden = argv[++i];
        else if (argument == "--write-golden") options.writeGolden = true;
        else if (argument == "--frames" && hasValue) options.frames = static_cast<std::uint32_t>(std::max(1, std::atoi(argv[++i])));
        else if (argument == "--shaders" && hasValue) options.shaderDirectory = argv[++i];
        else if (argument == "--host-shaders" && hasValue) options.hostShaderDirectory = argv[++i];
        else if (argument == "--debug") options.debugLayer = true;
        else {
            std::fprintf(stderr, "unknown argument: %s\n", argv[i]);
            return std::nullopt;
        }
    }
    if (options.golden.empty()) {
        std::fputs("usage: HairPlainOrgHost --golden <file> [--write-golden] [--frames N] [--shaders <dir>] [--host-shaders <dir>] [--debug]\n", stderr);
        return std::nullopt;
    }
    return options;
}

// The groom both entities wear: a sphere cap of straight hair that droops, small enough to simulate in a few milliseconds.
HairGroomRequest GroomRequest()
{
    HairGroomRequest request;
    request.procedural.strandCount = 768u;
    request.procedural.pointsPerStrand = 16u;
    request.procedural.strandLength = 0.22f;
    request.procedural.droop = 1.5f;
    request.procedural.capRadius = 0.1f;
    request.proceduralShape = ProceduralGroomShape::SphereCap;
    return request;
}

// Room for two small grooms; the defaults reserve several hundred megabytes.
HairCapacities SampleCapacities()
{
    HairCapacities capacities;
    capacities.clusters = 2048u;
    capacities.strands = 16384u;
    capacities.guides = 4096u;
    capacities.points = 524288u;
    capacities.instances = 16u;
    capacities.poolVertices = 524288u;
    capacities.guidePoints = 131072u;
    capacities.guideRest = 131072u;
    capacities.simGroups = 4096u;
    capacities.splitGuides = 4096u;
    capacities.ties = 256u;
    capacities.volumeVoxels = 262144u;
    capacities.shadowPoolVertices = 65536u;
    capacities.rasterItems = 524288u;
    capacities.clusterStamps = 16384u;
    capacities.contactRows = 32768u;
    capacities.contactBuckets = 32768u;
    capacities.contactNodes = 131072u;
    capacities.simScratchRows = 65536u;
    capacities.meshVertices = 1024u;
    capacities.meshTriangles = 2048u;
    capacities.meshFieldCells = 65536u;
    capacities.meshScratchCells = 65536u;
    capacities.meshFields = 4u;
    capacities.sceneColliders = 64u;
    capacities.colliderEntities = 16u;
    capacities.coverGuides = 4096u;
    return capacities;
}

int Run(const Options& options)
{
    // The device: the first hardware adapter, as ORG's hardware tests pick it.
    Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
        std::puts("FAIL: no DXGI factory");
        return kFail;
    }
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> candidate;
        for (UINT index = 0; SUCCEEDED(factory->EnumAdapterByGpuPreference(index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate)));
             ++index) {
            DXGI_ADAPTER_DESC1 description{};
            if (SUCCEEDED(candidate->GetDesc1(&description)) && !(description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                adapter = candidate;
                break;
            }
            candidate.Reset();
        }
    }
    if (!adapter) {
        std::puts("SKIP: no hardware adapter");
        return kSkip;
    }
    rhi::DeviceCreateInfo create{};
    create.backend = rhi::Backend::D3D12;
    create.nativeAdapter = adapter.Get();
    create.framesInFlight = 2;
    create.enableDebug = options.debugLayer;
    rhi::DevicePtr device;
    if (rhi::Failed(rhi::CreateD3D12Device(create, device)) || !device) {
        std::puts("FAIL: the D3D12 device could not be created");
        return kFail;
    }
    const org::modules::DeviceInfo deviceInfo = org::modules::QueryDeviceInfo(device.Get());
    if (!deviceInfo.meshShaders || !deviceInfo.waveOps) {
        std::printf("SKIP: %s has no %s\n", deviceInfo.adapterName.c_str(), !deviceInfo.meshShaders ? "mesh shaders" : "wave operations");
        return kSkip;
    }

    const auto exeDir = ExecutableDirectory();
    org::services::ShaderCompiler compiler(exeDir / "PlainOrgHostShaderCache", exeDir);
    if (!compiler.Available()) {
        std::puts("SKIP: dxcompiler.dll is not available beside the executable");
        return kSkip;
    }

    int result = kFail;
    std::optional<FrameStatistics> statistics;
    {
        org::async::Executor executor(2);
        auto runtime = org::Runtime::Create({ .device = device.Get(), .backend = rhi::Backend::D3D12,
            .tasks = org::async::CreateExecutorTaskService(executor) });

        // Services: the default host, with the pipeline service and the module's fallback shader interfaces.
        org::modules::DefaultModulePipelineServiceDesc pipelineDesc;
        pipelineDesc.device = device.Get();
        pipelineDesc.compiler = &compiler;
        pipelineDesc.shaderRoot = exeDir;
        pipelineDesc.warningsAsErrors = false;
        pipelineDesc.log = [](std::string_view message) { std::fprintf(stderr, "%.*s\n", static_cast<int>(message.size()), message.data()); };
        org::modules::DefaultModulePipelineService pipelines(std::move(pipelineDesc));
        pipelines.RegisterShaderRoot({ "PlainOrgHost/", options.hostShaderDirectory, { "Host::" } });
        org::modules::DefaultModuleHost moduleHost(device.Get());
        moduleHost.Provide<org::modules::IModulePipelineService>(&pipelines);
        RegisterFallbackHairShaderInterfaces(moduleHost.ShaderInterfaces(), options.shaderDirectory);

        // The host's targets and contract buffers.
        auto resources = std::make_shared<HostResources>();
        resources->pipelines = &pipelines;
        resources->sceneColor = MakeTarget("Host.SceneColor", rhi::Format::R16G16B16A16_Float, 4, false);
        resources->motion = MakeTarget("Host.Motion", rhi::Format::R16G16_Float, 2, false);
        resources->projectedDepth = MakeTarget("Host.ProjectedDepth", rhi::Format::R32_Float, 1, false);
        resources->presentation = MakeTarget("Host.Presentation", rhi::Format::R8G8B8A8_UNorm, 4, true);
        resources->camera = MakeStructured("HairHost.Camera", 1u, sizeof(scene::Camera));
        resources->instanceTransforms = MakeStructured("HairHost.InstanceTransforms", kTransformRows, sizeof(scene::InstanceTransformPrefix));
        resources->skinningInstances = MakeStructured("HairHost.SkinningInstances", 1u, sizeof(scene::SkinningInstanceInfo));
        resources->boneMatrices = MakeStructured("HairHost.BoneMatrices", 2u, sizeof(scene::BoneMatrix)); // this frame's, then the last
        resources->lighting = MakeStructured("HairHost.Lighting", 1u, sizeof(HairFallbackLightingGPU));
        resources->colorPitch = AlignedPitch(kWidth * 8u);
        resources->depthPitch = AlignedPitch(kWidth * 4u);
        resources->colorReadback = org::Buffer::CreateShared(rhi::HeapType::Readback, std::uint64_t(resources->colorPitch) * kHeight);
        resources->colorReadback->SetName("Host.ColorReadback");
        resources->depthReadback = org::Buffer::CreateShared(rhi::HeapType::Readback, std::uint64_t(resources->depthPitch) * kHeight);
        resources->depthReadback->SetName("Host.DepthReadback");

        // Hair: the runtime over the sample's scene, two instances of one procedural groom, the layered path.
        auto sampleScene = std::make_shared<SampleScene>();
        auto hairRuntime = std::make_shared<HairRuntime>(SampleCapacities());
        hairRuntime->Initialize(sampleScene, &moduleHost);
        HairRenderSettings render = hairRuntime->RenderSettings();
        render.path = HairRenderPath::Layered; // the fallback surface interfaces write nothing
        render.reactiveMask = false;           // no upscaler
        render.lights = HairLightLookup::List;
        hairRuntime->SetRenderSettings(render);
        HairSimSettings sim = hairRuntime->SimSettings();
        sim.enabled = true;
        hairRuntime->SetSimSettings(sim);
        std::string error;
        const auto asset = hairRuntime->LoadGroom(GroomRequest(), error);
        if (!asset) {
            std::printf("FAIL: the procedural groom did not load: %s\n", error.c_str());
            hairRuntime->Shutdown();
            return kFail;
        }
        const HairMaterial material{};
        if (!hairRuntime->AttachGroom(*asset, kRigidEntity, "", material, error) ||
            !hairRuntime->AttachGroom(*asset, kSkinnedEntity, kBoneName, material, error)) {
            std::printf("FAIL: a groom did not attach: %s\n", error.c_str());
            hairRuntime->Shutdown();
            return kFail;
        }

        const SampleCamera camera;
        const scene::Camera cameraContract = camera.Contract();
        const XMMATRIX rigidModel = DirectX::XMMatrixTranslation(-0.32f, 0.0f, 0.0f);
        const XMMATRIX skinnedModel = DirectX::XMMatrixTranslation(0.32f, 0.0f, 0.0f);
        std::array<scene::InstanceTransformPrefix, kTransformRows> transformRows{};
        transformRows[kRigidRow] = { ToScene(rigidModel), ToScene(rigidModel) };
        transformRows[kSkinnedRow] = { ToScene(skinnedModel), ToScene(skinnedModel) };
        std::array<HairObjectMatrices, kTransformRows> cpuRows{};
        cpuRows[kRigidRow] = { ToHair(rigidModel), ToHair(rigidModel) };
        cpuRows[kSkinnedRow] = { ToHair(skinnedModel), ToHair(skinnedModel) };
        scene::SkinningInstanceInfo skinning{};
        skinning.transformOffsetMatrices = 0u;
        skinning.previousTransformOffsetMatrices = 1u;
        skinning.boneCount = 1u;
        skinning.stableSceneId = 1u;
        HairFallbackLightingGPU lighting{};
        {
            const DirectX::XMVECTOR sun = DirectX::XMVector3Normalize(DirectX::XMVectorSet(0.4f, 0.8f, 0.45f, 0.0f));
            lighting.sunDirection[0] = DirectX::XMVectorGetX(sun);
            lighting.sunDirection[1] = DirectX::XMVectorGetY(sun);
            lighting.sunDirection[2] = DirectX::XMVectorGetZ(sun);
            lighting.sunRadiance[0] = 3.0f;
            lighting.sunRadiance[1] = 2.9f;
            lighting.sunRadiance[2] = 2.7f;
            lighting.ambient[0] = 0.5f;
            lighting.ambient[1] = 0.55f;
            lighting.ambient[2] = 0.6f;
        }

        {
            org::GraphHost graphHost({ .runtime = runtime });
            graphHost.AddExtension("sample.host", [resources] { return std::make_unique<HostExtension>(resources); });
            const auto frameSource = std::make_shared<SampleFrameSource>();
            const auto shaderDirectory = options.shaderDirectory;
            graphHost.AddExtension("sample.hair", [hairRuntime, &moduleHost, frameSource, shaderDirectory] {
                return std::make_unique<HairExtension>(hairRuntime, &moduleHost, HairExtensionDesc{ shaderDirectory, frameSource });
            }, {}, HairBindings());

            std::array<scene::BoneMatrix, 2> bones{ ToScene(DirectX::XMMatrixIdentity()), ToScene(DirectX::XMMatrixIdentity()) };
            try {
                for (std::uint32_t frame = 0; frame < options.frames; ++frame) {
                    // The skinned entity's bone swings about the view axis, half a cycle a second.
                    const float seconds = float(frame) * kDeltaSeconds;
                    const XMMATRIX pose = DirectX::XMMatrixRotationZ(0.45f * std::sin(seconds * 3.14159265f));
                    bones[1] = bones[0];
                    bones[0] = ToScene(pose);
                    sampleScene->Skeleton().SetPose(pose);
                    sampleScene->RunSceneUpdate();

                    SampleFrameData data;
                    data.frame.frameNumber = frame + 1u;
                    data.frame.outputWidth = kWidth;
                    data.frame.outputHeight = kHeight;
                    data.frame.imageBasedLighting = true;
                    data.inputs.frameNumber = frame + 1u;
                    data.inputs.objects = { kTransformRows, std::make_shared<SampleFrameTransforms>(cpuRows) };
                    data.inputs.renderWidth = kWidth;
                    data.inputs.renderHeight = kHeight;
                    data.inputs.cameraPosition = { camera.position.x, camera.position.y, camera.position.z };
                    data.inputs.deltaSeconds = kDeltaSeconds;
                    data.inputs.mainView = camera.HairMainView();

                    graphHost.ExecuteFrame(&data, [&](org::RenderGraph&) {
                        BUFFER_UPLOAD(&cameraContract, sizeof(cameraContract), org::runtime::UploadTarget::FromShared(resources->camera), 0);
                        BUFFER_UPLOAD(transformRows.data(), sizeof(transformRows), org::runtime::UploadTarget::FromShared(resources->instanceTransforms), 0);
                        BUFFER_UPLOAD(&skinning, sizeof(skinning), org::runtime::UploadTarget::FromShared(resources->skinningInstances), 0);
                        BUFFER_UPLOAD(bones.data(), sizeof(bones), org::runtime::UploadTarget::FromShared(resources->boneMatrices), 0);
                        BUFFER_UPLOAD(&lighting, sizeof(lighting), org::runtime::UploadTarget::FromShared(resources->lighting), 0);
                    });
                    if (rhi::Failed(device.Get().WaitIdle())) {
                        std::puts("FAIL: the device was lost");
                        break;
                    }
                }
                statistics = ReadStatistics(*resources);
            } catch (const std::exception& failure) {
                std::printf("FAIL: %s\n", failure.what());
            }
            (void)device.Get().WaitIdle();
        }

        const HairStats stats = hairRuntime->Stats();
        std::printf("hair: %u assets, %u instances, %u active, %u failed; %zu pipelines failed\n", stats.assets, stats.instances,
            stats.activeInstances, stats.failedInstances, pipelines.FailedPipelineCount());
        std::printf("hair: %llu frames updated, %llu evaluate dispatches, %u instance strands\n",
            static_cast<unsigned long long>(stats.frames), static_cast<unsigned long long>(stats.evaluateDispatches), stats.instanceStrands);
        if (statistics && (pipelines.FailedPipelineCount() != 0u || stats.activeInstances != 2u)) {
            std::puts("FAIL: hair did not run in full (see the messages above)");
            statistics.reset();
        }
        hairRuntime->Shutdown();
        hairRuntime.reset();
        resources.reset();
        (void)device.Get().WaitIdle();
        runtime.reset();
        executor.Shutdown();
    }
    if (!statistics) return kFail;

    std::printf("covered %llu pixels (%llu with hair's depth), mean depth %.6f, mean luminance %.6f, bbox [%lld %lld %lld %lld]\n",
        static_cast<unsigned long long>(statistics->coveredPixels), static_cast<unsigned long long>(statistics->depthPixels),
        statistics->meanDepth, statistics->meanLuminance,
        static_cast<long long>(statistics->bbox[0]), static_cast<long long>(statistics->bbox[1]), static_cast<long long>(statistics->bbox[2]),
        static_cast<long long>(statistics->bbox[3]));
    if (statistics->coveredPixels == 0u) {
        std::puts("FAIL: hair covered no pixel");
        return kFail;
    }
    if (options.writeGolden) {
        std::ofstream out(options.golden, std::ios::binary | std::ios::trunc);
        out << ToJson(*statistics, options.frames).dump(4) << "\n";
        if (!out) {
            std::printf("FAIL: could not write %s\n", options.golden.string().c_str());
            return kFail;
        }
        std::printf("wrote %s\n", options.golden.string().c_str());
        return kPass;
    }
    std::ifstream in(options.golden, std::ios::binary);
    if (!in) {
        std::printf("FAIL: no golden file at %s (run with --write-golden)\n", options.golden.string().c_str());
        return kFail;
    }
    nlohmann::json golden;
    try {
        in >> golden;
    } catch (const std::exception& failure) {
        std::printf("FAIL: %s is not JSON: %s\n", options.golden.string().c_str(), failure.what());
        return kFail;
    }
    const int compared = CompareWithGolden(*statistics, options.frames, golden);
    if (compared == kPass) std::puts("PASS: HairPlainOrgHost");
    return compared;
}

} // namespace

int main(int argc, char** argv)
{
    const auto options = ParseOptions(argc, argv);
    if (!options) return kFail;
    try {
        return Run(*options);
    } catch (const std::exception& failure) {
        std::printf("FAIL: %s\n", failure.what());
        return kFail;
    }
}
