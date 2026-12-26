// The layered path's shading: one thread per row of the shade list (hairShadeList.hlsl), the pool rows the rasterizer
// marked: the vertices of every segment that offered a key to some pixel's layers this frame. Each is lit, and its
// colour written into the shading buffer, parallel to the pool. The composite (hairComposite.hlsl) interpolates the two
// colours of a segment at each pixel that shows it. Vertices of segments hidden everywhere are not lit.
//
// The shading point is the vertex itself, on the strand's centreline. A strand has one colour across its width: a strand
// many pixels wide is not shaded as round, and a shadow's edge is resolved along the strand only, at the spacing of its
// vertices (HairFrameGPU::segmentPixels on screen).
//
// The light loop is hair's own, built from the host's pieces through the hair.lighting interface
// (interfaces/hairLighting.hlsli): the light model (HairLightingEvaluate, HairLightingRadiance), the occlusion lookup
// (HairLightingOcclusion: in BasicRenderer the virtual shadow map for the sun and for spot and point lights with faces)
// and, for HAIR_LIGHTS_GRID, the light grid's forward runs. A host's own loop is its surface model's and drops light from
// behind the surface. The response is
// HairEvaluateBsdf (hairBsdf.hlsli), and the environment's is HairBsdfEnvironmentSample's four directions, with the
// environment's radiance along each taken from its spherical harmonics.
//
// Hair shadows itself through the density volumes (hairVolume.hlsl builds them, HairVolumeGPU says what they hold). For
// every light, and for each of the environment's directions, the vertex marches its instance's volume that way and
// counts the fibres in between (HairMarchVolume); HairEvaluateBsdf turns the count into the light that still arrives,
// directly and forward scattered, and adds what the hair around the vertex scatters back (dual scattering,
// ORGHair/HairScatterShared.h). The shadow map below is still what opaque geometry casts on hair, and multiplies in. An
// instance without a volume (the feature off, out of budget) is lit as before: by every light in full.
//
// Shadows are looked up at the vertex, moved toward the light by the lookup's own receiver offset (the "normal" it is
// given is the direction to the light). The virtual shadow map only has the pages that pixels of the frame's depth
// buffer asked for, and on this path hair is not in the depth buffer: a vertex whose page nothing asked for is looked up
// in up to two coarser clipmaps and is lit when none has it. The counters say how often.
//
// When hair casts shadows (HAIR_SHADOW_FLAG_ENABLED, hairShadow.hlsl) the sun's shadow map holds hair too, and a vertex
// that looked itself up there would be shadowed by its own groom twice: once by the volume, once by the map. So a vertex
// with a volume asks the map two narrower questions instead of one. What is in the way outside its groom's box: the
// same lookup, started where the ray to the sun leaves the box (in a clipmap that moves the receiver along the light
// and nothing else, so everything outside the box shadows as before, another groom's hair included). And what opaque
// thing is in the way inside the box, the head above all: the depth of the shadow map's cached pages, which hold the
// rigid casters and, in the clipmaps hair is redrawn into every frame, no hair (hairShadow.hlsl); an occluder there
// between the vertex and the box's edge shadows the vertex. That second answer is one texel's, without the lookup's
// soft edge, and it does not know casters that are themselves redrawn every frame (skinned meshes): a skinned head
// shadows its own hair only through the volume's scalp shell. In the far clipmaps, where hair is in the cached pages
// too, it is not asked. A vertex without a volume is looked up as before and so is shadowed by hair in the map, its
// own groom's included.

#include "HairShaders/hairCommon.hlsli"
#include "HairShaders/interfaces/hairLighting.hlsli"
#include "HairShaders/hairShading.hlsli"
#include "HairShaders/hairBsdf.hlsli"
#include "HairShaders/hairVolume.hlsli"

// HairShadePass::Record. The camera, the lights, the environment and the shadow map are the host's (hair.view,
// hair.lighting); the lighting switches are HAIR_SHADE_FLAGS bits, which the shade gives HairLightingLoadOptions.
#define HAIR_FRAME_STATE UintRootConstant0       // StructuredBuffer<HairFrameGPU>
#define HAIR_COUNTERS UintRootConstant1          // RWStructuredBuffer<uint>
#define HAIR_VISIBLE_CLUSTERS UintRootConstant2  // StructuredBuffer<HairVisibleCluster>
#define HAIR_POOL_VERTICES UintRootConstant3     // StructuredBuffer<HairPoolVertex>
#define HAIR_POOL_SEGMENT_IDS UintRootConstant4  // StructuredBuffer<uint>
#define HAIR_INSTANCES UintRootConstant5         // StructuredBuffer<HairInstanceGPU>
#define HAIR_POOL_COLORS UintRootConstant6       // RWStructuredBuffer<uint2>
#define HAIR_VISIBILITY_WIDTH UintRootConstant7
#define HAIR_VISIBILITY_HEIGHT UintRootConstant8
#define HAIR_GROUPS_PER_ROW UintRootConstant9    // the dispatch is this many groups wide
#define HAIR_SHADE_FLAGS UintRootConstant10
#define HAIR_SHADE_FLAG_ENVIRONMENT 1u           // the frame has image-based lighting: add the environment term
#define HAIR_SHADE_FLAG_SHADOW_MAPS 2u           // the host's shadow map answers occlusion
#define HAIR_SHADE_FLAG_PUNCTUAL_LIGHTS 4u       // analytic lights are lit
#define HAIR_SHADE_FLAG_LIGHT_GRID 8u            // the graph has the host's light grid (hair.lighting.grid)
#define HAIR_SHADE_LIST UintRootConstant11       // StructuredBuffer<uint>: the pool rows to light
#define HAIR_VOLUMES UintRootConstant12          // StructuredBuffer<HairVolumeGPU>: the density volumes, one row per instance
#define HAIR_VOXELS UintRootConstant13           // StructuredBuffer<uint>: their voxels
#define HAIR_SCATTER_TABLES UintRootConstant14   // StructuredBuffer<HairScatterRow>: HAIR_SCATTER_TABLE_ROWS rows per instance
#define HAIR_SHADOW_STATIC_PAGES UintRootConstant15 // the shadow map's cached pages (HairLightingOpaqueInsideBox), or HAIR_INVALID_INDEX

struct HairShadePoint
{
    HairLightReceiver receiver; // what the occlusion lookup reads: the position, its pixel and, as the normal, the light's direction
    float3 tangent;
    float3 view;
    HairFibreMaterial material;
    // The density volume of the vertex's instance, and how this frame marches it.
    bool hasVolume;
    HairVolumeGPU volume;
    uint instanceIndex;
    float marchOffset;   // the vertex's jitter, in [0, 1)
    uint marchCount;     // marches made from this vertex so far
    uint marchSteps;     // and the voxels they read
    float3 debugValue;   // HAIR_SHADE_DEBUG_TRANSMITTANCE and _FIBRE_COUNT: of the first light
};

// The vertex's march toward a light or an environment direction, and what HairEvaluateBsdf makes of it.
HairVolumeMarch HairShadeMarch(inout HairShadePoint shadePoint, HairFrameGPU frame, float3 direction, float maxDistance, uint steps)
{
    StructuredBuffer<uint> voxels = ResourceDescriptorHeap[HAIR_VOXELS];
    // Each march of a vertex takes its own offset: the golden ratio's multiples of the vertex's.
    const float offset = frac(shadePoint.marchOffset + 0.618034f * (float)shadePoint.marchCount);
    const HairVolumeMarch march = HairMarchVolume(shadePoint.volume, voxels, shadePoint.receiver.position, direction, maxDistance,
        steps, frame.volumeBias, offset);
    ++shadePoint.marchCount;
    shadePoint.marchSteps += march.steps;
    return march;
}

HairLightPath HairShadeLightPath(HairShadePoint shadePoint, HairFrameGPU frame, float fibreCount, float sinTheta, uint parts)
{
    HairLightPath path;
    path.hasVolume = shadePoint.hasVolume;
    path.dualScattering = (frame.volumeFlags & HAIR_VOLUME_FLAG_DUAL_SCATTERING) != 0u;
    path.fibreCount = fibreCount;
    path.densityFactor = frame.volumeDensityFactor;
    path.parts = parts;
    path.scatter = (HairScatterRow)0;
    if (path.hasVolume && path.dualScattering)
    {
        StructuredBuffer<HairScatterRow> tables = ResourceDescriptorHeap[HAIR_SCATTER_TABLES];
        path.scatter = HairLoadScatterRow(tables, shadePoint.instanceIndex, sinTheta);
    }
    return path;
}

// Black at no fibres, through red and yellow to white at 16.
float3 HairFibreCountColor(float fibreCount)
{
    const float level = saturate(fibreCount / 16.0f) * 3.0f;
    return saturate(float3(level, level - 1.0f, level - 2.0f));
}

// The environment's radiance along a direction, as its second-order spherical harmonics have it: the host keeps them
// convolved with the cosine lobe (HairLightingLoadEnvironment), so this is the irradiance of a surface facing
// `direction` over pi, the environment blurred by a cosine lobe.
float3 HairEnvironmentRadiance(HairEnvironmentSH environment, float3 n)
{
    // The basis of BasicRenderer's irradianceSH (IBL.hlsli).
    const float3 irradiance = environment.coefficients[0] + environment.coefficients[1] * n.y + environment.coefficients[2] * n.z +
        environment.coefficients[3] * n.x + environment.coefficients[4] * (n.y * n.x) + environment.coefficients[5] * (n.y * n.z) +
        environment.coefficients[6] * (3.0f * n.z * n.z - 1.0f) + environment.coefficients[7] * (n.z * n.x) +
        environment.coefficients[8] * (n.x * n.x - n.y * n.y);
    return max(irradiance, 0.0f.xxx) * (1.0f / HAIR_BSDF_PI);
}

void HairAccumulateLight(uint lightIndex, inout HairShadePoint shadePoint, OrgCamera camera, HairLightingOptions options,
    HairFrameGPU frame, uint lobeMask, uint parts, inout HairLightingLookups lookups, inout float3 color)
{
    const HairLight light = HairLightingLoadLight(lightIndex);
    const HairLightSample lightData = HairLightingEvaluate(light, shadePoint.receiver.position);
    if (!HairLightingInRange(light, lightData))
    {
        return;
    }
    const float3 radiance = HairLightingRadiance(lightData);
    if (!any(radiance > 0.0f))
    {
        return;
    }
    const float3 toLight = HairLightSampleDirection(lightData);
    shadePoint.receiver.direction = toLight;
    // With hair in the sun's shadow map, a vertex with a volume leaves its own groom's hair to the volume. Whether a rigid
    // opaque caster shadows it from inside its groom's box is the host's to say (HairLightingOpaqueInsideBox): an
    // occluder between the vertex and the box's edge toward the light.
    HairLightReceiver receiver = shadePoint.receiver;
    bool opaqueInsideBox = false;
    if ((frame.shadowFlags & HAIR_SHADOW_FLAG_ENABLED) != 0u && shadePoint.hasVolume && HairLightingShadowMapsEnabled(options) &&
        HairLightingIsSun(lightIndex))
    {
        float enter;
        float exit;
        HairVolumeRayRange(shadePoint.volume, HairVolumeGridPosition(shadePoint.volume, receiver.position),
            HairVolumeGridDirection(shadePoint.volume, toLight), enter, exit);
        const float exitDistance = max(exit, 0.0f);
        opaqueInsideBox = HairLightingOpaqueInsideBox(receiver.position, toLight, exitDistance, frame.shadowReceiverBias,
            HAIR_SHADOW_STATIC_PAGES);
        receiver.position += toLight * exitDistance;
        receiver.viewPosition = mul(float4(receiver.position, 1.0f), camera.view).xyz;
    }
    float occlusion = opaqueInsideBox ? 1.0f : HairLightingOcclusion(light, lightIndex, receiver, camera, options, lookups);
    if (occlusion >= 1.0f)
    {
        return;
    }
    // The hair between the vertex and the light.
    float fibreCount = 0.0f;
    const bool firstMarch = shadePoint.marchCount == 0u;
    if (shadePoint.hasVolume)
    {
        const HairVolumeMarch march = HairShadeMarch(shadePoint, frame, toLight,
            HairLightIsDirectional(light) ? 1.0e30f : HairLightSampleDistance(lightData), frame.volumeSteps);
        if (march.open <= 0.0f)
        {
            return;
        }
        // The scalp shell is opaque like the shadow map's occluders.
        occlusion = 1.0f - (1.0f - occlusion) * march.open;
        fibreCount = march.fibreCount;
    }
    const HairLightPath path = HairShadeLightPath(shadePoint, frame, fibreCount, dot(shadePoint.tangent, toLight), parts);
    if (shadePoint.hasVolume && firstMarch)
    {
        const uint debugView = (frame.shadeMask >> HAIR_SHADE_DEBUG_SHIFT) & HAIR_SHADE_DEBUG_MASK;
        if (debugView == HAIR_SHADE_DEBUG_FIBRE_COUNT)
        {
            shadePoint.debugValue = HairFibreCountColor(fibreCount);
        }
        else if (debugView == HAIR_SHADE_DEBUG_TRANSMITTANCE)
        {
            shadePoint.debugValue = exp(-fibreCount).xxx;
            if (path.dualScattering)
            {
                shadePoint.debugValue = float3(
                    exp(-fibreCount * (1.0f - min(path.scatter.forward.x, 0.99f))),
                    exp(-fibreCount * (1.0f - min(path.scatter.forward.y, 0.99f))),
                    exp(-fibreCount * (1.0f - min(path.scatter.forward.z, 0.99f))));
            }
        }
    }
    color += (1.0f - occlusion) * radiance *
        HairEvaluateBsdf(shadePoint.tangent, shadePoint.view, toLight, shadePoint.material, path, lobeMask);
}

[shader("compute")]
[numthreads(64, 1, 1)]
void HairShadeCS(uint3 groupId : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
    StructuredBuffer<HairFrameGPU> frameState = ResourceDescriptorHeap[HAIR_FRAME_STATE];
    RWStructuredBuffer<uint> counters = ResourceDescriptorHeap[HAIR_COUNTERS];
    const HairFrameGPU frame = frameState[0];
    const uint listIndex = (groupId.y * HAIR_GROUPS_PER_ROW + groupId.x) * 64u + groupIndex;
    if (listIndex >= min(counters[HAIR_COUNTER_SHADE_LIST], frame.poolVertexCapacity))
    {
        return;
    }
    StructuredBuffer<uint> shadeList = ResourceDescriptorHeap[HAIR_SHADE_LIST];
    const uint row = shadeList[listIndex];
    RWStructuredBuffer<uint2> poolColors = ResourceDescriptorHeap[HAIR_POOL_COLORS];
    // The vertex's cluster, from the id of the segment it starts or, for a strand's last vertex, ends. As in the
    // rasterizer, a row is this frame's when the visible cluster its id names owns it.
    StructuredBuffer<uint> poolSegmentIds = ResourceDescriptorHeap[HAIR_POOL_SEGMENT_IDS];
    uint segmentId = poolSegmentIds[row];
    if (segmentId == HAIR_INVALID_INDEX && row != 0u)
    {
        segmentId = poolSegmentIds[row - 1u];
    }
    if (segmentId == HAIR_INVALID_INDEX)
    {
        return;
    }
    StructuredBuffer<HairVisibleCluster> visibleClusters = ResourceDescriptorHeap[HAIR_VISIBLE_CLUSTERS];
    const uint visibleIndex = segmentId >> HAIR_VIS_CLUSTER_SHIFT;
    if (visibleIndex >= min(counters[HAIR_COUNTER_CLUSTERS_VISIBLE], frame.visibleClusterCapacity))
    {
        return;
    }
    const HairVisibleCluster visible = visibleClusters[visibleIndex];
    const uint strandVertexCount = (1u << visible.vertexLevel) + 1u;
    if (row < visible.poolVertexBase || row >= visible.poolVertexBase + visible.strandCount * strandVertexCount)
    {
        return;
    }

    StructuredBuffer<HairPoolVertex> poolVertices = ResourceDescriptorHeap[HAIR_POOL_VERTICES];
    StructuredBuffer<HairInstanceGPU> instances = ResourceDescriptorHeap[HAIR_INSTANCES];
    const float3 position = poolVertices[row].position;
    // The tangent: between the vertex's neighbours along its strand, toward the tip.
    const uint clusterStrand = (row - visible.poolVertexBase) / strandVertexCount;
    const uint strandVertex = (row - visible.poolVertexBase) - clusterStrand * strandVertexCount;
    const float3 before = strandVertex != 0u ? poolVertices[row - 1u].position : position;
    const float3 after = strandVertex + 1u != strandVertexCount ? poolVertices[row + 1u].position : position;

    const OrgCamera camera = HairLoadMainCamera();
    HairShadePoint shadePoint;
    shadePoint.tangent = HairSafeNormalize(after - before, float3(0.0f, 1.0f, 0.0f));
    shadePoint.view = HairSafeNormalize(camera.positionWorldSpace.xyz - position, float3(0.0f, 0.0f, 1.0f));
    shadePoint.material = HairMakeFibreMaterial(instances[visible.instanceIndex],
        visible.instanceIndex * 0x9E3779B9u + visible.clusterIndex * HAIR_MAX_STRANDS_PER_CLUSTER + clusterStrand,
        shadePoint.tangent, shadePoint.view);
    shadePoint.receiver = (HairLightReceiver)0;
    shadePoint.receiver.position = position;
    shadePoint.receiver.viewPosition = mul(float4(position, 1.0f), camera.view).xyz;
    // The vertex's pixel, for the light grid and the shadow lookup's noise: the nearest one on screen for a vertex that
    // is off it or behind the camera.
    const float2 size = float2((float)HAIR_VISIBILITY_WIDTH, (float)HAIR_VISIBILITY_HEIGHT);
    const float4 clip = mul(float4(position, 1.0f), camera.viewProjection);
    const float2 ndc = clip.xy / max(clip.w, camera.zNear);
    shadePoint.receiver.pixel = clamp(float2(ndc.x * 0.5f + 0.5f, 0.5f - ndc.y * 0.5f) * size, 0.0f.xx, size - 1.0f);

    // The instance's density volume, when the frame built one for it.
    shadePoint.hasVolume = false;
    shadePoint.volume = (HairVolumeGPU)0;
    shadePoint.instanceIndex = visible.instanceIndex;
    shadePoint.marchCount = 0u;
    shadePoint.marchSteps = 0u;
    shadePoint.debugValue = 0.0f.xxx;
    // The march's jitter: the vertex's own, the same in every frame and at every level of detail that draws it, unless
    // the frame asks for a new one each frame.
    const uint vertexKey = (visible.instanceIndex * 0x9E3779B9u + visible.clusterIndex * HAIR_MAX_STRANDS_PER_CLUSTER + clusterStrand) * 1031u +
        (strandVertex << (HAIR_MAX_VERTEX_LEVEL - visible.vertexLevel));
    shadePoint.marchOffset = HairVolumeUnit(HairVolumeHash(
        vertexKey + ((frame.volumeFlags & HAIR_VOLUME_FLAG_JITTER_FRAME) != 0u ? frame.frameNumber * 0x85EBCA6Bu : 0u)));
    if ((frame.volumeFlags & HAIR_VOLUME_FLAG_ENABLED) != 0u && visible.instanceIndex < frame.volumeInstanceCount)
    {
        StructuredBuffer<HairVolumeGPU> volumes = ResourceDescriptorHeap[HAIR_VOLUMES];
        shadePoint.volume = volumes[visible.instanceIndex];
        shadePoint.hasVolume = HairVolumeExists(shadePoint.volume);
    }
    // What of the scattering a vertex's colour holds: all of it, but in the debug views that show one part alone.
    const uint debugView = (frame.shadeMask >> HAIR_SHADE_DEBUG_SHIFT) & HAIR_SHADE_DEBUG_MASK;
    const uint parts = debugView == HAIR_SHADE_DEBUG_SCATTER_GLOBAL ? HAIR_SCATTER_PART_GLOBAL
        : debugView == HAIR_SHADE_DEBUG_SCATTER_LOCAL ? HAIR_SCATTER_PART_LOCAL : HAIR_SCATTER_PART_ALL;

    // The lighting switches, as the host gives them. A host without a shadow map, or with lighting hair has no entry in,
    // turns punctual lights or shadow maps off here.
    HairLightingOptions options = HairLightingLoadOptions(
        (HAIR_SHADE_FLAGS & HAIR_SHADE_FLAG_SHADOW_MAPS) != 0u, (HAIR_SHADE_FLAGS & HAIR_SHADE_FLAG_PUNCTUAL_LIGHTS) != 0u);
    HairLightingLookups lookups = HairLightingInitLookups();
    float3 color = 0.0f.xxx;
    const uint lobeMask = frame.shadeMask & HAIR_LOBE_ALL;
    if (HairLightingPunctualLightsEnabled(options) && lobeMask != 0u)
    {
        if (frame.lightLookup == HAIR_LIGHTS_GRID && (HAIR_SHADE_FLAGS & HAIR_SHADE_FLAG_LIGHT_GRID) != 0u)
        {
            const HairLightGridRange range =
                HairLightingLoadGridRange(shadePoint.receiver.pixel, shadePoint.receiver.viewPosition.z, camera);
            for (uint i = 0u; i < HairLightGridCount(range); ++i)
            {
                HairAccumulateLight(HairLightGridLight(range, i), shadePoint, camera, options, frame, lobeMask, parts, lookups, color);
            }
        }
        else
        {
            for (uint i = 0u; i < HairLightingActiveLightCount(); ++i)
            {
                HairAccumulateLight(HairLightingActiveLight(i), shadePoint, camera, options, frame, lobeMask, parts, lookups, color);
            }
        }
    }
    if ((HAIR_SHADE_FLAGS & HAIR_SHADE_FLAG_ENVIRONMENT) != 0u && (frame.shadeMask & HAIR_SHADE_ENVIRONMENT) != 0u)
    {
        const HairEnvironmentSH environment = HairLightingLoadEnvironment();
        float3 ambient = 0.0f.xxx;
        if (shadePoint.hasVolume)
        {
            // Each direction is occluded by the hair that way, and takes the weight of a fibre in hair
            // (HairBsdfEnvironmentWeightDual): the stand-ins of the unoccluded form are not needed.
            const float sinThetaO = clamp(dot(shadePoint.tangent, shadePoint.view), -1.0f, 1.0f);
            const float cosThetaO = sqrt(1.0f - sinThetaO * sinThetaO);
            const HairLightPath path = HairShadeLightPath(shadePoint, frame, 0.0f, sinThetaO, parts);
            for (uint direction = 0u; direction < HAIR_BSDF_ENVIRONMENT_SAMPLES; ++direction)
            {
                const float3 toEnvironment = HairBsdfEnvironmentDirection(shadePoint.tangent, shadePoint.view, direction);
                const HairVolumeMarch march = HairShadeMarch(shadePoint, frame, toEnvironment, 1.0e30f, frame.volumeEnvironmentSteps);
                if (march.open <= 0.0f)
                {
                    continue;
                }
                ambient += HairBsdfEnvironmentWeightDual(shadePoint.material.lobes, path.scatter, shadePoint.view, cosThetaO, direction,
                    toEnvironment, march.fibreCount, path.densityFactor, path.dualScattering, parts) *
                    (march.open * HairEnvironmentRadiance(environment, toEnvironment));
            }
        }
        else
        {
            // Nothing occludes the environment (HairBsdfEnvironmentSample says what that leaves out).
            for (uint direction = 0u; direction < HAIR_BSDF_ENVIRONMENT_SAMPLES; ++direction)
            {
                float3 toEnvironment;
                const float3 weight =
                    HairBsdfEnvironmentSample(shadePoint.material.lobes, shadePoint.tangent, shadePoint.view, direction, toEnvironment);
                ambient += weight * HairEnvironmentRadiance(environment, toEnvironment);
            }
        }
        color += frame.ambientScale * ambient;
    }

    if (debugView == HAIR_SHADE_DEBUG_TRANSMITTANCE || debugView == HAIR_SHADE_DEBUG_FIBRE_COUNT)
    {
        color = shadePoint.debugValue;
    }
    else if (debugView == HAIR_SHADE_DEBUG_DENSITY)
    {
        // The fibres a ray crosses in one voxel's length at the vertex; blue in a voxel of the scalp shell.
        color = 0.0f.xxx;
        if (shadePoint.hasVolume)
        {
            StructuredBuffer<uint> voxels = ResourceDescriptorHeap[HAIR_VOXELS];
            const int3 voxel = (int3)floor(HairVolumeGridPosition(shadePoint.volume, position));
            if (HairVolumeContains(shadePoint.volume, voxel))
            {
                const uint value = voxels[HairVolumeVoxelIndex(shadePoint.volume, (uint3)voxel)];
                color = (value & HAIR_VOLUME_SCALP_BIT) != 0u ? float3(0.0f, 0.0f, 1.0f)
                    : (0.5f * HairVolumeFibres(value, shadePoint.volume.voxelSize)).xxx;
            }
        }
    }
    poolColors[row] = HairPackColor(color);

    // The frame's counts, one atomic per wave each. The shadow lookup is the one the host reports for its debug views.
    bool lookedUp;
    bool missing;
    bool coarser;
    bool cleared;
    HairLightingLookupOutcome(lookups, lookedUp, missing, coarser, cleared);
    const uint shadedCount = WaveActiveCountBits(true);
    const uint volumeCount = WaveActiveCountBits(shadePoint.hasVolume);
    const uint marchCount = WaveActiveSum(shadePoint.marchCount);
    const uint stepCount = WaveActiveSum(shadePoint.marchSteps);
    const uint lookupCount = WaveActiveCountBits(lookedUp);
    const uint coarserCount = WaveActiveCountBits(coarser);
    const uint missingCount = WaveActiveCountBits(missing);
    const uint clearedCount = WaveActiveCountBits(cleared);
    if (WaveIsFirstLane())
    {
        InterlockedAdd(counters[HAIR_COUNTER_SHADED_VERTICES], shadedCount);
        if (volumeCount != 0u) InterlockedAdd(counters[HAIR_COUNTER_VOLUME_VERTICES], volumeCount);
        if (marchCount != 0u) InterlockedAdd(counters[HAIR_COUNTER_VOLUME_MARCHES], marchCount);
        if (stepCount != 0u) InterlockedAdd(counters[HAIR_COUNTER_VOLUME_STEPS], stepCount);
        if (lookupCount != 0u) InterlockedAdd(counters[HAIR_COUNTER_SHADOW_LOOKUPS], lookupCount);
        if (coarserCount != 0u) InterlockedAdd(counters[HAIR_COUNTER_SHADOW_COARSER], coarserCount);
        if (missingCount != 0u) InterlockedAdd(counters[HAIR_COUNTER_SHADOW_MISSING], missingCount);
        if (clearedCount != 0u) InterlockedAdd(counters[HAIR_COUNTER_SHADOW_CLEARED], clearedCount);
    }
}
