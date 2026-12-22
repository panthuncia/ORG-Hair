#pragma once

// What the hair runtime needs from the scene it is placed in (docs/hair.md, "Architecture and pipeline"): the entities an
// instance or collider attaches to, found by name; where the renderer keeps each one's transform and bone palette in a
// frame; its pose on the CPU; and the CPU copies of meshes kept for scalp binding and mesh colliders. A host implements
// IHairSceneSource; BasicRenderer's implementation is in BasicRenderer, Integrations/Hair/BrHairSceneSource.h. Nothing here names a
// renderer type.

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace org::hair {

// A 4x4 matrix, row-major for row vectors (DirectXMath's XMFLOAT4X4 and XMMATRIX layout).
struct alignas(16) HairMatrix4 {
    float m[4][4];
};
static_assert(sizeof(HairMatrix4) == 64u);

// A renderable scene entity hair follows, stable for the entity's life. 0 is none.
using HairSceneHandle = std::uint64_t;
inline constexpr HairSceneHandle kNoHairSceneHandle = 0u;

// Where a frame finds an entity's data on the GPU: its row of the transform buffer (model and previous model matrix; for an
// instanced entity, its first instance's row) and the row of the skinning instance table its first skinned mesh is drawn
// with (0xFFFFFFFF without a skin).
struct HairTargetRenderState {
    std::uint32_t transformRow = 0u;
    std::uint32_t skinningInstanceSlot = 0xFFFFFFFFu;
};

// An entity's pose on the CPU. The spans stay valid while the skeleton is held and its pose is not resized.
class IHairSkeleton {
public:
    virtual ~IHairSkeleton() = default;
    // The posed bone matrices in skeleton space (global pose).
    virtual std::span<const HairMatrix4> BoneMatrices() const = 0;
    virtual std::span<const HairMatrix4> InverseBindMatrices() const = 0;
    virtual std::span<const std::string> BoneNames() const = 0;
};

// A read-only CPU copy of one mesh's geometry with its skin influences, as imported (bind pose, mesh space). Joint indices
// are into the mesh's skeleton (the bone palette's order); joints and weights are empty for a static mesh. `owner` keeps the
// spans alive.
struct HairMeshProxy {
    std::span<const std::array<float, 3>> positions;
    std::span<const std::uint32_t> indices; // triangles, three per
    std::span<const std::array<std::uint32_t, 4>> joints; // parallel to positions, or empty
    std::span<const std::array<float, 4>> weights;        // parallel to joints
    std::uint32_t sourceTriangleCount = 0u;
    std::shared_ptr<const void> owner;
};

// A mesh of an entity that has a proxy, with that mesh's pose when it is skinned (null otherwise).
struct HairTargetMeshProxy {
    HairMeshProxy proxy;
    std::shared_ptr<const IHairSkeleton> skeleton;
};

enum class HairTargetStatus : std::uint8_t {
    Found,
    NoEntity,          // no entity has the name
    NoRenderablePart,  // neither the entity nor any child is renderable
};

// What an entity name resolves to: the entity itself when it is renderable, otherwise its first renderable child.
struct HairSceneTarget {
    HairTargetStatus status = HairTargetStatus::NoEntity;
    HairSceneHandle handle = kNoHairSceneHandle; // set when Found
    // The pose of the target's first skinned mesh (null when it has none).
    std::shared_ptr<const IHairSkeleton> skeleton;
    // Every mesh of the target that has a proxy, in mesh order (filled only when asked for).
    std::vector<HairTargetMeshProxy> meshProxies;
};

// The scene as hair may read it on the scene thread, valid only during an IHairSceneSource::SubscribeSceneUpdates callback.
class IHairSceneQuery {
public:
    virtual ~IHairSceneQuery() = default;
    // The first entity named `entityName`, resolved to its renderable part. meshProxies is filled when withMeshProxies is set.
    virtual HairSceneTarget FindTarget(std::string_view entityName, bool withMeshProxies) = 0;
};

// Keeps a SubscribeSceneUpdates registration alive; destroying or resetting it removes the callback.
class HairSceneSubscription {
public:
    HairSceneSubscription() = default;
    explicit HairSceneSubscription(std::function<void()> remove) : m_remove(std::move(remove)) {}
    HairSceneSubscription(HairSceneSubscription&& other) noexcept : m_remove(std::exchange(other.m_remove, nullptr)) {}
    HairSceneSubscription& operator=(HairSceneSubscription&& other) noexcept
    {
        if (this != &other) {
            Reset();
            m_remove = std::exchange(other.m_remove, nullptr);
        }
        return *this;
    }
    HairSceneSubscription(const HairSceneSubscription&) = delete;
    HairSceneSubscription& operator=(const HairSceneSubscription&) = delete;
    ~HairSceneSubscription() { Reset(); }
    void Reset()
    {
        if (m_remove) std::exchange(m_remove, nullptr)();
    }

private:
    std::function<void()> m_remove;
};

class IHairSceneSource {
public:
    virtual ~IHairSceneSource() = default;
    // Calls `callback` on the scene thread once per scene update, at a point where nothing else is changing the scene, until
    // the subscription is dropped. Hair finds the entities of pending instances and colliders there.
    virtual HairSceneSubscription SubscribeSceneUpdates(std::function<void(IHairSceneQuery&)> callback) = 0;
    // Where the frame being prepared finds a target's transform row and skinning slot, or nothing while the renderer does not
    // draw it (not ingested yet, or destroyed). Render thread, after the frame's scene synchronization.
    virtual std::optional<HairTargetRenderState> FindRenderState(HairSceneHandle target) const = 0;
    // Asks that every mesh imported from now on from a source whose path contains `sourcePathPart` keeps a proxy of at most
    // `maxTriangles` triangles (0 removes the request). Any thread.
    virtual void RequestMeshProxies(std::string sourcePathPart, std::uint32_t maxTriangles) = 0;
    // Every proxy kept for a live mesh imported from a source whose path contains `sourcePathPart`, each once: a model's
    // geometry before any entity of it is placed (the scalp at load). Any thread.
    virtual std::vector<HairMeshProxy> FindSourceMeshProxies(std::string_view sourcePathPart) const = 0;
};

// A frame's transform rows on the CPU (the rows HairTargetRenderState::transformRow names), as the frame binds them.
struct HairObjectMatrices {
    HairMatrix4 model;
    HairMatrix4 previousModel;
};

class IHairFrameTransforms {
public:
    virtual ~IHairFrameTransforms() = default;
    // A row's model and previous model matrix. False when the row's bytes are not on the CPU.
    virtual bool Read(std::uint32_t row, HairObjectMatrices& out) const = 0;
};

} // namespace org::hair
