// Resolves the hair visibility target into the host's surface data (hair.surface.write.v1), so the host's passes after
// material evaluation treat a hair pixel as an ordinary opaque surface: in BasicRenderer the canonical surface targets
// and record that deferred shading reads, the depth targets, and a motion vector from the strand pool's current and
// previous positions. The rasterizer already rejected hair behind the opaque surface, so every pixel that holds a key is
// resolved.
//
// HairProbeCS (hair.probe) copies what the frame's targets hold at hair pixels into a buffer for the CPU to check
// (hair.surface.read.v1).

#include "HairShaders/hairCommon.hlsli"
#include "HairShaders/interfaces/hairSurfaceWrite.v1.hlsli"
#include "HairShaders/interfaces/hairSurfaceRead.v1.hlsli"

// HairResolvePass::Record and HairProbePass::Record. The camera and the host's surface data are the interfaces'.
// Root constants 4 to 6 are not read: the depth targets are the surface interfaces' too.
#define HAIR_VISIBILITY UintRootConstant0        // Texture2D<uint64_t>
#define HAIR_VISIBLE_CLUSTERS UintRootConstant1  // StructuredBuffer<HairVisibleCluster>
#define HAIR_INSTANCES UintRootConstant2         // StructuredBuffer<HairInstanceGPU>
#define HAIR_POOL_VERTICES UintRootConstant3     // StructuredBuffer<HairPoolVertex>
#define HAIR_VISIBILITY_WIDTH UintRootConstant7
#define HAIR_VISIBILITY_HEIGHT UintRootConstant8
#define HAIR_COUNTERS UintRootConstant9          // RWStructuredBuffer<uint> (resolve only)
#define HAIR_PROBE UintRootConstant9             // RWStructuredBuffer<uint> (probe only)
// Probe only: the composite information target (Texture2D<float2>) on the layered path, where the probe runs after the
// composite; HAIR_INVALID_INDEX on the surface path.
#define HAIR_COMPOSITE_INFO UintRootConstant10

#include "HairShaders/hairHit.hlsli"

// The placeholder material: a rough dielectric with the groom's base colour. The hair BSDF replaces it.
static const float kHairSpecularF0 = 0.04f;

// The normal the host's surface model shades a fibre with: the direction to the camera with its part along the strand
// removed, so the strand is lit as the side of a cylinder facing the viewer, turned across a strand wide enough to show
// its roundness.
float3 HairShadingNormal(HairHit hit, OrgCamera camera)
{
    const float3 toCamera = normalize(camera.positionWorldSpace.xyz - hit.position);
    float3 facing = toCamera - hit.tangent * dot(toCamera, hit.tangent);
    facing = dot(facing, facing) > 1.0e-8f ? normalize(facing) : toCamera; // seen end on
    return normalize(facing * sqrt(saturate(1.0f - hit.across * hit.across)) + hit.side * hit.across);
}

[shader("compute")]
[numthreads(8, 8, 1)]
void HairResolveCS(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    const uint2 pixel = dispatchThreadId.xy;
    if (pixel.x >= HAIR_VISIBILITY_WIDTH || pixel.y >= HAIR_VISIBILITY_HEIGHT)
    {
        return;
    }
    Texture2D<uint64_t> hairVisibility = ResourceDescriptorHeap[HAIR_VISIBILITY];
    const uint64_t key = hairVisibility[pixel];
    if (key == 0xFFFFFFFFFFFFFFFFull)
    {
        return;
    }

    const OrgCamera camera = HairLoadMainCamera();
    const HairHit hit = HairReconstructHit(pixel, key, camera);
    StructuredBuffer<HairInstanceGPU> instances = ResourceDescriptorHeap[HAIR_INSTANCES];
    const HairInstanceGPU instance = instances[hit.cluster.instanceIndex];
    const float3 normal = HairShadingNormal(hit, camera);
    // The tangent is here for a hair BSDF. The canonical surface has nowhere to put it: its targets hold one normal, a
    // roughness and a specular colour, and its two payloads are the coat and fuzz lobes'.
    const float3 tangent = hit.tangent;

    // An opaque surface without emission or a payload: a rough dielectric with the groom's colour.
    HairSurfaceSample surface;
    surface.baseColor = saturate(instance.baseColor);
    surface.opacity = 1.0f;
    surface.normal = normal;
    surface.roughness = saturate(instance.roughness);
    surface.specularColor = kHairSpecularF0.xxx;
    surface.ambientOcclusion = 1.0f;
    surface.emissive = 0.0f.xxx;

    // Current minus previous position in NDC, both without jitter (OrgMotionVector's convention).
    const float4 clip = mul(mul(float4(hit.position, 1.0f), camera.view), camera.unjitteredProjection);
    const float4 previousClip = mul(mul(float4(hit.previousPosition, 1.0f), camera.prevView), camera.prevUnjitteredProjection);
    surface.motion = clip.xy / clip.w - previousClip.xy / previousClip.w;

    // Who drew the pixel: "HAIR", the instance, the cluster and the strand.
    surface.recordIndex = pixel.y * HAIR_VISIBILITY_WIDTH + pixel.x;
    surface.objectId = uint2(0x52494148u, hit.cluster.instanceIndex); // "HAIR"
    surface.materialId = uint2(hit.cluster.clusterIndex, hit.strandIndex);
    HairSurfaceWrite(pixel, surface);

    // Depth: linear view depth, and device depth for the unjittered projection. The key's depth is the rasterizer's, at
    // this pixel.
    const float depth = asfloat(HairVisKeyDepthBits(key) << 1u);
    const float deviceDepth = -camera.unjitteredProjection[2][2] + camera.unjitteredProjection[3][2] / depth;
    HairSurfaceWriteDepth(pixel, depth, deviceDepth);

    RWStructuredBuffer<uint> counters = ResourceDescriptorHeap[HAIR_COUNTERS];
    InterlockedAdd(counters[HAIR_COUNTER_PIXELS_RESOLVED], 1u);
}

// hair.probe: one row for every HAIR_PROBE_STRIDE-th hair pixel each way, holding what the frame's targets have there
// after the resolve, behind a header with the frame's camera. HairRuntimeGPUTypes.h documents the layout.
[shader("compute")]
[numthreads(8, 8, 1)]
void HairProbeCS(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    RWStructuredBuffer<uint> probe = ResourceDescriptorHeap[HAIR_PROBE];
    const OrgCamera camera = HairLoadMainCamera();
    if (all(dispatchThreadId.xy == 0u))
    {
        probe[1] = HAIR_VISIBILITY_WIDTH;
        probe[2] = HAIR_VISIBILITY_HEIGHT;
        probe[3] = HAIR_PROBE_STRIDE;
        const float4x4 matrices[4] = { camera.view, camera.unjitteredProjection, camera.prevView, camera.prevUnjitteredProjection };
        for (uint m = 0u; m < 4u; ++m)
        {
            for (uint element = 0u; element < 16u; ++element)
            {
                probe[HAIR_PROBE_MATRIX_FIRST + m * 16u + element] = asuint(matrices[m][element / 4u][element % 4u]);
            }
        }
    }

    const uint2 pixel = dispatchThreadId.xy * HAIR_PROBE_STRIDE;
    if (pixel.x >= HAIR_VISIBILITY_WIDTH || pixel.y >= HAIR_VISIBILITY_HEIGHT)
    {
        return;
    }
    Texture2D<uint64_t> hairVisibility = ResourceDescriptorHeap[HAIR_VISIBILITY];
    const uint64_t key = hairVisibility[pixel];
    if (key == 0xFFFFFFFFFFFFFFFFull)
    {
        return;
    }
    uint row;
    InterlockedAdd(probe[0], 1u, row);
    if (row >= HAIR_PROBE_ROW_CAPACITY)
    {
        return;
    }
    const float2 motionVector = HairSurfaceReadMotion(pixel);
    const uint base = HAIR_PROBE_HEADER_WORDS + row * HAIR_PROBE_ROW_WORDS;
    probe[base + 0u] = pixel.x | (pixel.y << 16u);
    probe[base + 1u] = (uint)key; // the segment id
    probe[base + 2u] = HairVisKeyDepthBits(key) << 1u; // the key's depth, as a float's bits
    probe[base + 3u] = asuint(HairSurfaceReadLinearDepth(pixel));
    probe[base + 4u] = asuint(HairSurfaceReadProjectedDepth(pixel));
    probe[base + 5u] = asuint(HairSurfaceReadDeviceDepth(pixel));
    probe[base + 6u] = asuint(motionVector.x);
    probe[base + 7u] = asuint(motionVector.y);
    if (HAIR_COMPOSITE_INFO != HAIR_INVALID_INDEX)
    {
        // The layered path: the composited hair alpha, and whether the pixel took hair's depth and motion vector.
        Texture2D<float2> compositeInfo = ResourceDescriptorHeap[HAIR_COMPOSITE_INFO];
        const float2 info = compositeInfo[pixel];
        probe[base + 8u] = asuint(info.x);
        probe[base + 9u] = asuint(((uint)(info.y * 255.0f + 0.5f) & HAIR_COMPOSITE_INFO_DEPTH) != 0u ? 1.0f : 0.0f);
        return;
    }
    // The stored normal's length (1 where the resolve wrote it) and the roughness.
    probe[base + 8u] = asuint(length(HairSurfaceReadNormal(pixel)));
    probe[base + 9u] = asuint(HairSurfaceReadRoughness(pixel));
}
