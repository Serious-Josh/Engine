// M5.1 (ReSTIR PT Enhanced, configuration B): unified direct/indirect initial path sampling.
//
// Compiled only through the ShaderVariantTable row ReSTIRPT/RestirPtInitial.hlsl, which includes PathTraceReference.hlsl
// in compute form (PATH_TRACE_DIRECT_COMPUTE) and then this file. It reuses the path tracer's surfaces, lights, BSDF
// primitives, inline radiance tracing and extraction conventions; no production library changes.
//
// Specification: Documentation/Rendering/ReSTIR_PT_Enhanced_M5_Implementation_Specification.md (sections 3 and 4).
// Per pixel and sample: one path tree from the raster primary x1. Every vertex x_j (j = 1 .. maxPathDepth) does next-event
// estimation with all lobes (RIS over light-tile candidates for finite table lights; the directional table lights, the sun
// and the environment each as their own sample), then samples one lobe and continues. Each NEE endpoint and each
// BSDF-sampled escape is one candidate path; the candidates stream into one reservoir (weighted reservoir sampling).
//
// Domains (the Q-2 normalization, specification section 4.6): a candidate is identified by its length k, its technique
// (NEE or BSDF) and, for NEE, its light class (finite table, one directional table light, sun, environment). Each such
// domain receives exactly one candidate per tree; the MIS weights between NEE and BSDF techniques of the same length are
// inside F. GRIS with one canonical candidate per disjoint domain gives W = sum(w) / p_hat(Y) with no 1/M factor, so
// F(Y) W is an unbiased estimate of sum_i F_i / Q_i (Q_i: the candidate's Russian-roulette survival probability).
// RESTIR_PT_FLAG_NORMALIZATION_ONE_OVER_M divides by the streamed candidate count instead, for the Q-2 gate only.

#include "../LightSampling.hlsli"
#include "../MaterialAlphaTest.hlsli"
#include "RestirPtBounceSortLayout.hlsli"

// The local lighting discontinuity regions one frame carries (ReSTIRPTMaxDiscontinuityRegions, ReSTIRPTPass.h).
#define RESTIR_PT_MAX_DISCONTINUITY_REGIONS 16

cbuffer RestirPtConstants : register(b2)
{
    // Raw UAV of the reservoirs (RESTIR_PT_RESERVOIR_BYTES per pixel), 0xFFFFFFFF when none is stored.
    uint restirPtReservoirIndex;
    // Raw SRV of the light tiles: tileCount * tileSize entries of {light index, realized probability bits}.
    uint restirPtLightTileIndex;
    // The light-sampling buffer published this frame (its directional table lights are enumerated from it).
    uint restirPtLightSamplingIndex;
    uint restirPtFlags;

    uint restirPtTileCount;
    uint restirPtTileSize;
    // RIS candidates at the primary hit; bounce j draws max(1, floor(primary / j^2)) (specification Q-4).
    uint restirPtPrimaryCandidates;
    // Paper vertex index from which Russian roulette follows a continuation (0: never).
    uint restirPtRouletteFromVertex;

    uint restirPtFrameIndex;
    // Raw UAV of RESTIR_PT_COUNTER_* 32-bit counters, 0xFFFFFFFF when none.
    uint restirPtCounterIndex;
    // Wavefront (ENGINE_PTS_WAVEFRONT): raw UAV of the records, arguments and queues of the paths K2 defers to x2 trace and
    // x3 shade (0xFFFFFFFF: K2 traces its own rays).
    uint restirPtBounceTailIndex;
    uint restirPtTableLightCount;

    // M5.1-4: the original reconnection criteria [P 14]: minimum distance (2% of the smallest scene dimension) and
    // alpha_min; the per-instance transforms' count (t1).
    float restirPtReconnectionMinDistance;
    float restirPtReconnectionRoughness;
    uint restirPtTransformCount;
    // M5.5 temporal correctness (Stage 1): the history scene's TLAS descriptor (RESTIR_PT_FLAG_HISTORY_SCENE).
    uint restirPtHistorySceneIndex;

    // M5.2 temporal reuse: the previous frame's reservoirs (raw UAV; 0xFFFFFFFF without history), whether history may be
    // read, the G-buffer motion texture (current UV - previous UV, previous - current view depth), the confidence cap.
    uint restirPtPreviousReservoirIndex;
    uint restirPtHistoryValid;
    uint restirPtMotionIndex;
    uint restirPtTemporalConfidenceCap;

    // The previous frame's G-buffer (valid only with history).
    uint restirPtPreviousDepthIndex;
    uint restirPtPreviousSurfaceIndex;
    uint restirPtPreviousGeometricNormalIndex;
    uint restirPtPreviousMaterialIndex;

    // The previous camera (position, forward) and the current camera's forward: linear depth = dot(forward, p - camera).
    float3 restirPtPreviousCameraPosition;
    // M5.4 C5: the replay list (word 0 the count, then packed pixels) and which temporal-pass dispatch this is (0 all
    // pixels, deferring replays; 1 the listed pixels).
    uint restirPtReplayListIndex;
    float3 restirPtPreviousCameraForward;
    uint restirPtReplayPass;
    float3 restirPtCameraForward;
    // Optimization experiment B1a: the stagnancy maps (this frame's smoothed map, written; last frame's, read).
    uint restirPtStagnancyOutputIndex;

    row_major float4x4 restirPtPreviousInverseCameraRelativeViewProjection;

    // M5.3 spatial reuse: the initial/temporal kernel's reservoirs (both spatial passes read them), the final reservoirs
    // (the resample pass writes them), the pair records, the pairing textures, and this frame's pairing transforms
    // (RestirPtPairingPartner).
    uint restirPtSpatialScratchIndex;
    uint restirPtSpatialOutputIndex;
    uint restirPtPairsIndex;
    uint restirPtPairingIndex;
    uint4 restirPtPairingTransform[3];

    // M5.4 C6 dual motion vectors [P 11; Zeng et al. 2021, Eq. 6]: the current camera-relative view-projection (to project
    // the occluder's moved point), the G-buffer raster identity (InstanceID + 1 per pixel), and ReSTIR PT's own instance
    // history: last frame's (read by the temporal lookup) and this frame's (written by the initial kernel), ping-ponged with
    // the reservoir sets so an abandoned frame never advances it.
    row_major float4x4 restirPtCameraRelativeViewProjection;
    uint restirPtIdentityIndex;
    uint restirPtPreviousInstanceIndex;
    uint restirPtInstanceOutputIndex;
    // M5.5-B experiment (off at 0): final-shading decorrelation probability (RTXDI "Uniform" mode).
    float restirPtDecorrelation;

    // M5.4 C7 duplication map [P 9-10, section 5; spec section 6.6]: this frame's map (written after the final reservoirs)
    // and last frame's (read by temporal reuse), ping-ponged with the reservoir sets.
    uint restirPtDuplicationOutputIndex;
    uint restirPtPreviousDuplicationIndex;
    // Optimization experiment A5: the spatial partner count (1-3; RESTIR_PT_SPATIAL_NEIGHBOURS pairing textures exist).
    uint restirPtSpatialPairCount;
    uint restirPtStagnancyPreviousIndex;

    // M5.6 O0: this frame's shared ReGIR slots (raw UAV; 0xFFFFFFFF: the light tiles) and the ReGIR light map
    // (RestirPtReGIRLights.hlsl, raw SRV).
    uint restirPtRegirSlotsIndex;
    uint restirPtRegirLightsIndex;
    // x: the adaptive light sampler's mode bits. y: the bounce split's dispatch arguments (raw UAV).
    uint2 restirPtRegirPadding;

    // M5.6 B4 cost attribution (diagnostic only, biased): bit 0 skips the sun's NEE stream, bit 1 the environment's.
    uint restirPtDiagnosticFlags;
    // Window noise (2026-12-08). The path regularization roughness floor (0: off), the largest luminance of one indirect
    // contribution in render units (0: no limit). Then the bounce split's material sort (T4-D1): bit 0 sorts the plain K2's
    // list by hit material, bit 1 the full K2's (RestirPtBounceSort.hlsl); 0 sorts neither.
    float restirPtRoughnessFloor;
    float restirPtIndirectLimit;
    uint restirPtBounceSort;

    // History through lighting changes: local lighting discontinuities since the committed frame (centre xyz, radius w);
    // temporal reuse is refused at surfaces inside them (RestirPtInDiscontinuityRegion).
    uint restirPtDiscontinuityCount;
    // ECS phase 9 (9b-2): words of restirPtGeometryChanges (0: no geometry changed since the history frame).
    uint restirPtGeometryChangedWords;
    // The initial-sampling split (RT perf rounds 7 and 11) (ReSTIRPTSettings::rtperfSplit): the layered pixels' list (raw UAV) and 1 while
    // this frame splits initial sampling (RESTIR_PT_SPLIT below). The bounce split's kernels (RestirPtBounceFirstCS, _SecondCS):
    // x1's hits' list, and which of the frame's samples this dispatch traces.
    uint restirPtBounceListIndex;
    uint restirPtBounceSample;
    float4 restirPtDiscontinuityRegions[RESTIR_PT_MAX_DISCONTINUITY_REGIONS];
// Decal phase P1: the hit tier at a vertex the kernel builds (its position and ray cone there). The primary x1 is never built
// here: the G-buffer already holds its decals.
PathTraceDecalPoint RestirPtDecalsAt(float3 position, RayCone cone)
{
    return PathTraceDecalsAt(position, RayConeValid(cone) ? cone.width : -1.0f, SURFACE_ACCUMULATION_TIER_HIT);
}

#if defined(RESTIR_PT_SHARC)

    // The SHARC radiance cache at x3: this frame's NVIDIA SHARC buffers (raw UAVs; capacity 0: no cache this frame, and
    // every path runs as without SHARC), and the hash grid's camera and scale.
    uint restirPtSharcHashEntriesIndex;
    uint restirPtSharcAccumulationIndex;
    uint restirPtSharcResolvedIndex;
    uint restirPtSharcCapacity;
    float3 restirPtSharcCameraPosition;
    float restirPtSharcSceneScale;
    float restirPtSharcRadianceScale;
    uint restirPtSharcFlags;
    uint2 restirPtSharcPadding;
#endif
};

// M5.5-B experiment: final-shading decorrelation (NVIDIA RTXDI RTXDI_PTApplyDecorrelation, "Uniform" mode only). True with
// the constant probability restirPtDecorrelation, from a hash stream of its own (pixel, frame), so the decision is
// independent of every reservoir and of both estimates. The caller then shows the initial kernel's estimate (the extraction
// textures, which the last pass reads before writing). Always false at 0: the outputs are unchanged.
bool RestirPtDecorrelate(uint2 pixel, float probability)
{
    if(!(probability > 0.0f))
    {
        return false;
    }

    const uint hash = PathTraceHash(pixel.x ^ PathTraceHash(pixel.y ^ PathTraceHash(restirPtFrameIndex ^ 0x44434F52u)));
    return float(hash >> 8u) * (1.0f / 16777216.0f) < probability;
}

// M5.1-4 (M5.2 prerequisite): per-instance transforms by TLAS InstanceID (ReSTIRPTInstanceTransform): the first three rows
// of the model matrix (world = M p) and of its inverse.
struct RestirPtInstanceTransform
{
    row_major float3x4 objectToWorld;
    row_major float3x4 worldToObject;
    // M5.4 C6: the previous frame's world space to this frame's for points on this instance (exactly the identity for an
    // unmoved instance).
    row_major float3x4 previousToCurrent;
    // M5.5 Stage 1: the previous frame's model matrix and its inverse (the history scene's instance transforms).
    row_major float3x4 previousObjectToWorld;
    row_major float3x4 previousWorldToObject;
};

StructuredBuffer<RestirPtInstanceTransform> restirPtTransforms : register(t1);

// ECS phase 9 (9b-2): one bit per render slot (TLAS InstanceID) whose ray-traced geometry (BLAS, mask, membership) changed
// since the history frame. A history reservoir stores its reconnection vertex as (instance, primitive, barycentrics) and a
// shift rebuilds it from the instance's current geometry, so a pair that reconnects at a changed slot is not reused.
ByteAddressBuffer restirPtGeometryChanges : register(t3);

// M5.5 temporal correctness, Stage 1: shifts into the temporal domain (toPrevious) are evaluated in the scene that domain's
// samples were drawn from. GRIS needs p_t(T^-1 x) = 0 wherever domain t could not have produced the path; the current
// scene gives it weight for paths a moved occluder blocked last frame, which under-counts newly unoccluded light. With
// RESTIR_PT_FLAG_HISTORY_SCENE, every ray of such a shift is traced against the history TLAS (the committed frame's
// instances at their transforms over the same BLASes) and x_k is rebuilt with the previous transforms.
static bool g_restirPtHistoryScene = false;

#define RESTIR_PT_TRACE_INLINE(query, flags, ray) \
    if(g_restirPtHistoryScene) \
    { \
        RaytracingAccelerationStructure historyScene = ResourceDescriptorHeap[restirPtHistorySceneIndex]; \
        query.TraceRayInline(historyScene, flags, PathTraceRayMask(ray.Origin), ray); \
    } \
    else \
    { \
        query.TraceRayInline(scene, flags, PathTraceRayMask(ray.Origin), ray); \
    }

#include "../PsrIdentity.hlsli"

// OpenPBR anisotropy at the raster primary (PathTracePrimaryTangent): the triangle the identity target names for this
// frame's pixel, its vertex tangents interpolated at the pixel's barycentrics in world space (the current transforms).
// No ray, so the spatial pairs' neighbour decodes cost no traversal. The tangent is left unorthogonalized
// (PathTraceFinalizeSurface does it); OPENPBR_PACKED_VECTOR_NONE for another material (a PSR-replaced pixel), a mesh
// without tangents or a degenerate triangle. False only when the identity target is unavailable.
bool RestirPtPrimaryTangentFromIdentity(uint2 pixel, float3 position, uint materialIndex, out uint packedTangent)
{
    packedTangent = OPENPBR_PACKED_VECTOR_NONE;

    if(restirPtIdentityIndex == 0xFFFFFFFFu || any(pixel >= resolution))
    {
        return false;
    }

    Texture2D<uint2> identityTexture = ResourceDescriptorHeap[restirPtIdentityIndex];
    const uint2 identity = identityTexture.Load(int3(pixel, 0));
    const uint identityInstance = PsrIdentityInstance(identity.x);

    if(identityInstance == 0u || identityInstance == PSR_IDENTITY_UNMAPPED)
    {
        return false;
    }

    const uint instanceID = identityInstance - 1u;
    StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];
    RayTracingInstanceData instance = instances[instanceID];

    if(instance.tangentOffset == 0xFFFFFFFFu || ResolveHitMaterial(instance, identity.y) != materialIndex)
    {
        return true;
    }

    const RestirPtInstanceTransform transform = restirPtTransforms[instanceID];
    ByteAddressBuffer vertexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vertexBufferIndex)];
    const uint3 indices = PathTraceTriangleIndices(instance, identity.y);
    const float3 position0 = mul(transform.objectToWorld,
        float4(PathTraceLoadPosition(vertexBuffer, indices.x, instance.vertexStride), 1.0f));
    const float3 position1 = mul(transform.objectToWorld,
        float4(PathTraceLoadPosition(vertexBuffer, indices.y, instance.vertexStride), 1.0f));
    const float3 position2 = mul(transform.objectToWorld,
        float4(PathTraceLoadPosition(vertexBuffer, indices.z, instance.vertexStride), 1.0f));

    // Barycentrics of the pixel's point projected onto the triangle's plane.
    const float3 edge1 = position1 - position0;
    const float3 edge2 = position2 - position0;
    const float3 offset = position - position0;
    const float d11 = dot(edge1, edge1);
    const float d12 = dot(edge1, edge2);
    const float d22 = dot(edge2, edge2);
    const float denominator = d11 * d22 - d12 * d12;

    if(!(abs(denominator) > 1.0e-30f) || !isfinite(denominator))
    {
        return true;
    }

    const float offset1 = dot(offset, edge1);
    const float offset2 = dot(offset, edge2);
    float3 barycentrics;
    barycentrics.y = saturate((d22 * offset1 - d12 * offset2) / denominator);
    barycentrics.z = saturate((d11 * offset2 - d12 * offset1) / denominator);
    barycentrics.x = saturate(1.0f - barycentrics.y - barycentrics.z);

    const float4 objectTangent = PathTraceLoadTangent(vertexBuffer, indices.x, instance) * barycentrics.x +
        PathTraceLoadTangent(vertexBuffer, indices.y, instance) * barycentrics.y +
        PathTraceLoadTangent(vertexBuffer, indices.z, instance) * barycentrics.z;
    const float3 tangent = mul((float3x3)transform.objectToWorld, objectTangent.xyz);
    const float lengthSquared = dot(tangent, tangent);

    if(lengthSquared > 1.0e-16f && isfinite(lengthSquared))
    {
        StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
        float3 direction = tangent * rsqrt(lengthSquared);
        float2 mapUV;
        float mapFootprint;

        // An Anisotropy map turns the tangent, as it does at a traced hit (PathTraceClosestHitBody.hlsli).
        [branch]
        if(MaterialHasLayerMaps(materials[materialIndex].lobeFlags) &&
            MaterialLoadLayerMapUV(gBufferLayerMapUVIndex, pixel, mapUV, mapFootprint))
        {
            // The inverse transpose of object-to-world, up to its determinant: the rows' cross products.
            const float3x3 linearPart = (float3x3)transform.objectToWorld;
            const float orientation = determinant(linearPart) < 0.0f ? -1.0f : 1.0f;
            const float3x3 normalTransform = float3x3(cross(linearPart[1], linearPart[2]),
                cross(linearPart[2], linearPart[0]), cross(linearPart[0], linearPart[1]));
            const float3 objectNormal = PathTraceLoadNormal(vertexBuffer, indices.x, instance) * barycentrics.x +
                PathTraceLoadNormal(vertexBuffer, indices.y, instance) * barycentrics.y +
                PathTraceLoadNormal(vertexBuffer, indices.z, instance) * barycentrics.z;
            const float3 normal = normalize(mul(normalTransform, objectNormal)) * orientation;
            direction = normalize(direction - normal * dot(normal, direction));
            direction = MaterialAnisotropyMapTangent(materials, materialIndex, materialSampler, mapUV, mapFootprint, normal,
                direction, objectTangent.w * orientation);
        }

        packedTangent = OpenPBRPackUnitVector(direction);
    }

    return true;
}

#if defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
// Secondary parallax march (RT perf round 5, 2026-11-30): a hit runs the parallax march (PathTraceClosestHitBody.hlsli)
// only at the end of a sharp continuation, one whose sampled lobe is not rough by the reconnection criterion
// (!RestirPtLobeRough: a delta lobe, or GGX below the reconnection roughness). Rough continuations, the light-traced bounce's
// emission ray and every vertex rebuild see the mesh with its normal map. The rule is the same in capture and in every
// shift's replay (RestirPtTraceContinuation), and a reconnection vertex is only ever the hit of a rough continuation, so
// capture and shifts rebuild the same surfaces. Measured on NeonCity: the march at every hit cost 3.1 ms (bedroom view 4.6 ms)
// of initial sampling; sharp-only about 0.15 ms.
// RTPERF diagnostics (timing attribution only; ENGINE_RTPERF_DIAG, restirPtDiagnosticFlags bits 16-19, all 0 while unset):
// bit 0 the march at every secondary hit (the behaviour before round 5); bit 1 no secondary march at all; bit 2 no relief
// self-shadow on x1's NEE samples; bit 3 no relief test on x1's continuation and on the shifts' primary connections; bits 2
// and 3 together also skip loading the primary relief.
static const uint RESTIR_PT_RTPERF_FULL_SECONDARY_MARCH = 1u << 16;
static const uint RESTIR_PT_RTPERF_NO_SECONDARY_MARCH = 1u << 17;
static const uint RESTIR_PT_RTPERF_NO_NEE_RELIEF = 1u << 18;
static const uint RESTIR_PT_RTPERF_NO_OTHER_RELIEF = 1u << 19;
// Set around a sharp continuation's trace (RestirPtTraceContinuation).
static bool g_restirPtSharpContinuation = false;

bool RestirPtRtperfSecondaryMarch()
{
    if((restirPtDiagnosticFlags & RESTIR_PT_RTPERF_NO_SECONDARY_MARCH) != 0u)
    {
        return false;
    }

    return g_restirPtSharpContinuation || (restirPtDiagnosticFlags & RESTIR_PT_RTPERF_FULL_SECONDARY_MARCH) != 0u;
}

// POM B2 (the relief tiers, ShaderVariantTable.inl): a parallax occlusion mapping pixel's depth is the point where the
// view ray meets the relief, below the mesh, and its decoded vertex is lifted back onto the mesh
// (PrimarySurfaceLift.hlsli), so no ray from it sees the relief around it. The mesh point straight above the relief point
// along the normal has the relief point's UV, and the distance between them is its height (SurfaceDetail.hlsli). Both
// come from the triangle the identity target names, so no ray is traced. Zero (no relief) for a pixel of another
// material, at the top of its relief, on a degenerate triangle, or while a previous frame is decoded (the identity target
// describes this frame).
PathTracePrimaryRelief RestirPtLoadPrimaryRelief(uint2 pixel, int state, float3 geometricNormal)
{
    PathTracePrimaryRelief relief = (PathTracePrimaryRelief)0;

    if(state <= 0 || g_pathTracePrimaryPreviousFrame || restirPtIdentityIndex == 0xFFFFFFFFu ||
       any(pixel >= resolution))
    {
        return relief;
    }

    const uint rtperfNoRelief = RESTIR_PT_RTPERF_NO_NEE_RELIEF | RESTIR_PT_RTPERF_NO_OTHER_RELIEF;

    if((restirPtDiagnosticFlags & rtperfNoRelief) == rtperfNoRelief)
    {
        return relief;
    }

    // The pixel's material, as the G-buffer stores it.
    Texture2D<float4> surfaceTexture = ResourceDescriptorHeap[gBufferSurfaceIndex];
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);
    const uint materialIndex = MaterialRowDecode(surfaceTexture.Load(int3(pixel, 0)).a);

    if(materialIndex >= materialCount)
    {
        return relief;
    }

    const GPUMaterial material = materials[materialIndex];

    if(!SurfaceDetailUsesParallax(material))
    {
        return relief;
    }

    // The mesh triangle under the pixel.
    Texture2D<uint2> identityTexture = ResourceDescriptorHeap[restirPtIdentityIndex];
    const uint2 identity = identityTexture.Load(int3(pixel, 0));
    const uint identityInstance = PsrIdentityInstance(identity.x);

    if(identityInstance == 0u || identityInstance == PSR_IDENTITY_UNMAPPED)
    {
        return relief;
    }

    const uint instanceID = identityInstance - 1u;
    StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];
    const RayTracingInstanceData instance = instances[instanceID];

    if(ResolveHitMaterial(instance, identity.y) != materialIndex)
    {
        return relief;
    }

    const RestirPtInstanceTransform transform = restirPtTransforms[instanceID];
    ByteAddressBuffer vertexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vertexBufferIndex)];
    const uint3 indices = PathTraceTriangleIndices(instance, identity.y);
    const float3 position0 = mul(transform.objectToWorld,
        float4(PathTraceLoadPosition(vertexBuffer, indices.x, instance.vertexStride), 1.0f));
    const float3 edge1 = mul(transform.objectToWorld,
        float4(PathTraceLoadPosition(vertexBuffer, indices.y, instance.vertexStride), 1.0f)) - position0;
    const float3 edge2 = mul(transform.objectToWorld,
        float4(PathTraceLoadPosition(vertexBuffer, indices.z, instance.vertexStride), 1.0f)) - position0;
    // In the material's transformed UV space (MaterialUV), as the G-buffer marched it.
    const float2 meshUV0 = PathTraceLoadUV(vertexBuffer, indices.x, instance);
    const float2 uv0 = MaterialUV(material, meshUV0);
    const float2 uvEdge1 = MaterialUVVector(material, PathTraceLoadUV(vertexBuffer, indices.y, instance) - meshUV0);
    const float2 uvEdge2 = MaterialUVVector(material, PathTraceLoadUV(vertexBuffer, indices.z, instance) - meshUV0);

    // The relief point (the pixel's depth) and how far it lies below the triangle's plane along the normal.
    PathTracePrimaryCamera camera;
    camera.inverseCameraRelativeViewProjection = inverseCameraRelativeViewProjection;
    camera.cameraPosition = cameraPosition;
    camera.resolution = resolution;
    Texture2D<float> depthTexture = ResourceDescriptorHeap[gBufferDepthIndex];
    const float depth = depthTexture.Load(int3(pixel, 0));
    const float3 cameraRelativePoint = PathTraceUnprojectCameraRelative(pixel, depth, camera);
    const float3 reliefPoint = cameraPosition + cameraRelativePoint;
    const float3 planeNormal = cross(edge1, edge2);
    const float planeClimb = dot(planeNormal, geometricNormal);

    // A plane nearly at right angles to the normal gives no usable height.
    if(!(abs(planeClimb) > 0.25f * length(planeNormal)))
    {
        return relief;
    }

    const float distanceToPlane = dot(planeNormal, position0 - reliefPoint) / planeClimb;
    // Close-range displacement's shell exit (§5.10): a displaced material's rays start at the relief's top, so a point
    // above the base mesh (a displaced pixel) is marched as well; heights stay relative to the base mesh.
    const bool shellExit = material.surfaceDetailMode == SurfaceDetailModeGeometryWithParallaxFallback;

    // Also rejects a non-finite point. The top of the relief has nothing above it.
    if(!(shellExit || distanceToPlane > 1.0e-5f) || !isfinite(distanceToPlane))
    {
        return relief;
    }

    // Barycentrics of the mesh point above it.
    const float3 offset = reliefPoint + geometricNormal * distanceToPlane - position0;
    const float d11 = dot(edge1, edge1);
    const float d12 = dot(edge1, edge2);
    const float d22 = dot(edge2, edge2);
    const float denominator = d11 * d22 - d12 * d12;

    if(!(abs(denominator) > 1.0e-30f) || !isfinite(denominator))
    {
        return relief;
    }

    const float offset1 = dot(offset, edge1);
    const float offset2 = dot(offset, edge2);
    float2 barycentrics;
    barycentrics.x = saturate((d22 * offset1 - d12 * offset2) / denominator);
    barycentrics.y = saturate((d11 * offset2 - d12 * offset1) / denominator);

    // Without vertex tangents SurfaceDetailUVPerTravel solves the mapping from the edges alone.
    float4 tangent = float4(0.0f, 0.0f, 0.0f, 1.0f);

    if(instance.tangentOffset != 0xFFFFFFFFu)
    {
        const float4 tangent0 = PathTraceLoadTangent(vertexBuffer, indices.x, instance);
        const float4 objectTangent = tangent0 +
            (PathTraceLoadTangent(vertexBuffer, indices.y, instance) - tangent0) * barycentrics.x +
            (PathTraceLoadTangent(vertexBuffer, indices.z, instance) - tangent0) * barycentrics.y;
        tangent = float4(mul((float3x3)transform.objectToWorld, objectTangent.xyz), objectTangent.w);
    }

    float3 axisU;
    float3 axisV;

    if(!SurfaceDetailUVAxes(geometricNormal, tangent, edge1, edge2, uvEdge1, uvEdge2, axisU, axisV))
    {
        return relief;
    }

    // The pixel's size in UV: its width in the world over the triangle's world length per UV.
    const float3 neighbourPoint = PathTraceUnprojectCameraRelative(uint2(pixel.x + 1u, pixel.y), depth, camera);
    const float pixelSize = length(neighbourPoint - cameraRelativePoint);
    const float worldAreaPerUVArea = length(planeNormal) /
        max(abs(uvEdge1.x * uvEdge2.y - uvEdge1.y * uvEdge2.x), 1.0e-20f);

    relief.field = SurfaceDetailHeightFieldOf(material);
    relief.uv = uv0 + uvEdge1 * barycentrics.x + uvEdge2 * barycentrics.y;
    relief.height = -distanceToPlane;
    relief.uvFootprint = pixelSize * rsqrt(max(worldAreaPerUVArea, 1.0e-20f));
    relief.axisU = axisU;
    relief.axisV = axisV;
    return relief;
}

// Whether the relief hides `direction` (a unit direction leaving the raster primary) from the vertex's relief point: a
// hard test on the relief's horizon, the same for capture and every shift, so the light's own sampling (the sun's disc,
// an area light) gives the penumbra. Directions below the mesh surface are left to the BSDF.
bool RestirPtPrimaryReliefBlocks(PathTraceRasterFirstVertex vertex, float3 direction)
{
    if(!(abs(vertex.relief.field.scale) > 0.0f))
    {
        return false;
    }

    const float3 normal = vertex.surface.geometricNormal;
    const float lightCosine = dot(direction, normal);

    if(!(lightCosine > 0.0f))
    {
        return false;
    }

    // Close to the mesh surface's horizon the light reaches only the top of the relief, and the point is below it.
    if(!(lightCosine > SurfaceDetailGrazingFadeStart))
    {
        return true;
    }

    const float3 travel = direction / lightCosine - normal;
    const float2 uvPerHeight = float2(dot(vertex.relief.axisU, travel), dot(vertex.relief.axisV, travel));
    return SurfaceDetailShellClearance(vertex.relief.field, materialSampler, vertex.relief.uv, vertex.relief.height,
        vertex.relief.uvFootprint, uvPerHeight, lightCosine) < 0.0f;
}
#else
bool RestirPtPrimaryReliefBlocks(PathTraceRasterFirstVertex vertex, float3 direction)
{
    return false;
}
#endif

// RestirPtPrimaryReliefBlocks for x1's continuation and the shifts' primary connections (RTPERF bit 3 skips it).
bool RestirPtPrimaryReliefBlocksOther(PathTraceRasterFirstVertex vertex, float3 direction)
{
#if defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
    if((restirPtDiagnosticFlags & RESTIR_PT_RTPERF_NO_OTHER_RELIEF) != 0u)
    {
        return false;
    }
#endif

    return RestirPtPrimaryReliefBlocks(vertex, direction);
}

RestirPtInstanceTransform RestirPtLoadInstanceTransform(uint instanceID)
{
    RestirPtInstanceTransform transform = restirPtTransforms[instanceID];

    if(g_restirPtHistoryScene)
    {
        transform.objectToWorld = transform.previousObjectToWorld;
        transform.worldToObject = transform.previousWorldToObject;
    }

    return transform;
}

static const uint RESTIR_PT_FLAG_EXTRACT = 1u << 0;
static const uint RESTIR_PT_FLAG_RAW_DIFFUSE_HIT_DISTANCE = 1u << 1;
// M5.1-2: RIS over primaryCandidates / j^2 light-tile candidates; off: one candidate (plain light-tile sampling).
static const uint RESTIR_PT_FLAG_RIS = 1u << 2;
// Q-2 gate only: W = sum(w) / (p_hat(Y) M) with M the streamed candidate count (the original code's finalizeRIS).
static const uint RESTIR_PT_FLAG_NORMALIZATION_ONE_OVER_M = 1u << 4;
// Gate isolation: restrict the image to direct (k <= 2) or indirect (k >= 3) candidates.
static const uint RESTIR_PT_FLAG_DIRECT_ONLY = 1u << 5;
static const uint RESTIR_PT_FLAG_INDIRECT_ONLY = 1u << 6;
// M5.1 T-1.8 test only: NaN injected at RestirPtInjectedPixel, into the x1 table-light NEE candidate or each sample's result.
static const uint RESTIR_PT_FLAG_INJECT_CANDIDATE_NAN = 1u << 7;
static const uint RESTIR_PT_FLAG_INJECT_RESULT_NAN = 1u << 8;
// Residual boiling, research report §5d option 2 (experimental; extraction frames only): the reservoir resamples the path
// tree's direct candidates (k <= 2) only; its bounce candidates (k >= 3) are summed into a fresh estimate that the last pass
// adds at shading (passed on in the extraction textures). No decorrelation swap in this mode; firefly replacement shows
// the fresh direct estimate (passed on in the output texture) in place of a reused direct firefly.
static const uint RESTIR_PT_FLAG_DIRECT_RESERVOIR = 1u << 12;
// P-03 glass reflection smear: x1's reflection on path-traced glass is chosen at least RESTIR_PT_GLASS_REFLECTION_FLOOR of the
// time (the transmission's weight carries P_T over its lowered probability).
static const uint RESTIR_PT_FLAG_GLASS_REFLECTION_FLOOR = 1u << 13;
static const float RESTIR_PT_GLASS_REFLECTION_FLOOR = 0.25f;
// M5.4 C4: the published reconnection criteria (Eq. 5 dual ray footprint + single-vertex roughness [P 7-8; S 2-5]) in
// place of the original ones (d_min and the roughness of both vertices [P 6]); and, test only, the A' comparison rule for
// NEE leaving x_k (the inverse footprint with the BSDF density toward the light, a proxy; the default skips it).
static const uint RESTIR_PT_FLAG_FOOTPRINT_CRITERIA = 1u << 23;
static const uint RESTIR_PT_FLAG_NEE_INVERSE_PROXY = 1u << 24;
// M5.4 C6 counters (8 words from 14192): dual lookups attempted (the primary failed at stage 2 or 3 with dual motion
// on), with an occluder instance, inside the view, with a previous surface, accepted.
static const uint RESTIR_PT_COUNTER_DUAL = 14192u;
// M5.5 Stage 1: shifts into the temporal domain use the history scene (restirPtHistorySceneIndex).
static const uint RESTIR_PT_FLAG_HISTORY_SCENE = 1u << 29;
// Eq. 5's constant c [P 7].
static const float RESTIR_PT_FOOTPRINT_C = 0.02f;
// M5.4 C4 counters (16 words from 14176, counters on): capture's decisions [0 forward evaluated, 1 forward passed,
// 2 inverse evaluated (BSDF continuations and escapes leaving x_k), 3 inverse passed, 4 NEE-at-x_k candidates,
// 5 A' proxy evaluated, 6 A' proxy passed], 7 purely diffuse skips, and the forward test's proximity to the threshold
// |log10(footprint / threshold)| in bins < 0.01, < 0.03, < 0.1, < 0.3, < 1, >= 1 (8-13).
static const uint RESTIR_PT_COUNTER_FOOTPRINT = 14176u;
static const uint RESTIR_PT_SPATIAL_NEIGHBOURS = 3u;
static const uint RESTIR_PT_PAIR_BYTES = 32u;

// Reservoir pathFlags (specification section 7.1).
static const uint RESTIR_PT_PATH_RC_INDEX_SHIFT = 4u;
#if defined(RESTIR_PT_SHARC)
#endif
// SHARC and reuse diagnostics (counter builds only; the words of the reverted M5.6 B5 shift counters), 32 words:
//   initial sampling: 0 paths whose x2 continuation hit x3 (outside mirror chains), 1 of those ended by the cache,
//   4 reservoirs stored, 5 of those holding a cache ending; shifts: 11 light-endpoint NEE re-evaluations, 12 NEE-at-x_k
//   evaluations; 16 + 4 pass + n per reuse pass (0 temporal, 1 spatial pairs, 2 spatial resample): n = 0 shifts,
//   1 shifts of cache endings (refused), 2 rays traced (replay, escape), 3 visibility tests.
static const uint RESTIR_PT_COUNTER_SHARC = 14352u;
static const uint RESTIR_PT_PATH_LIGHT_TYPE_SHIFT = 18u;
// lambda_k, the lobe x_k's continuation sampled (bits 25-26; T-2.1 P1).
static const uint RESTIR_PT_PATH_VERTEX_LOBE_SHIFT = 25u;

// lightType (bits 18-19): the end vertex's emitter class.
static const uint RESTIR_PT_LIGHT_ENVIRONMENT = 0u;
static const uint RESTIR_PT_LIGHT_SUN = 1u;
static const uint RESTIR_PT_LIGHT_ANALYTIC = 2u;
// A table light endpoint rebuilt from its index (T-2.1 P3; point, spot and directional table lights, D5): the instance
// word is its light index, rcRadiance holds 1 / p_1 (finite lights) or 1 (directional) with the light's incident radiance
// factored out, and a shift re-evaluates direction, attenuation and visibility at its own y_(k-1).
static const uint RESTIR_PT_LIGHT_TABLE = 3u;

static const uint RESTIR_PT_SHIFT_REASON_IDENTITY = 1u;

// T-2.1 round 3 diagnostics (test only, self-shift runs; ReSTIRPTPass::CounterCount words in all).
// Hit-reconnection geometry histograms: [hit case 2][outcome 5][histogram 4][bin 6]. Histograms: d / d_min, |cos theta_k|
// (x_k's geometric normal), cos theta_(k-1) of the sampled direction (x_(k-1)'s shading normal), and the angle between the
// sampled direction omega and the vertex-to-vertex direction omega'.
static const uint RESTIR_PT_COUNTER_GEOMETRY = 64u;
// T-2.1a: visibility failures that are edge ties: the base path's own ray (offset origin along omega, closest hit) reaches
// x_k, while the shift's ray toward the rebuilt x_k (the same line up to float rounding) meets a blocker whose world-space
// distance from its triangle's nearest edge is within the two rays' separation there: [hit case 2].
static const uint RESTIR_PT_COUNTER_EDGE_TIE = 737u;
static const uint RESTIR_PT_COUNTER_DUMPS = 832u;

bool RestirPtInjectedPixel(uint2 pixel)
{
    return pixel.x % 61u == 7u && pixel.y % 53u == 5u;
}

static const uint RESTIR_PT_LOBE_COSINE = 0u;
static const uint RESTIR_PT_LOBE_GGX = 1u;
static const uint RESTIR_PT_LOBE_DELTA = 2u;

// Light class of a candidate's end vertex (reservoir flags bits 18-20).
static const uint RESTIR_PT_END_TABLE = 0u;
static const uint RESTIR_PT_END_DIRECTIONAL = 1u;
static const uint RESTIR_PT_END_SUN = 2u;
static const uint RESTIR_PT_END_ENVIRONMENT = 3u;
static const uint RESTIR_PT_END_ESCAPE = 4u;
static const uint RESTIR_PT_END_CAMERA = 5u;
#if defined(RESTIR_PT_SHARC)
// A path ended at x3 by the SHARC cache (length 3, technique cache; its own domain).
static const uint RESTIR_PT_END_CACHE = 6u;
#endif
// Forward transparency F0: a path that hit an emissive surface (its emission, technique BSDF without MIS; only summed:
// the hybrid selects no candidate, so no shift ever re-evaluates one).
static const uint RESTIR_PT_END_EMISSION = 7u;

static const uint RESTIR_PT_RESERVOIR_BYTES = 64u;

// Counters (32-bit, wrap-around, read as deltas over short windows).
static const uint RESTIR_PT_COUNTER_CONTINUATION_RAYS = 0u;
static const uint RESTIR_PT_COUNTER_SHADOW_RAYS = 1u;
static const uint RESTIR_PT_COUNTER_CANDIDATES = 2u;
static const uint RESTIR_PT_COUNTER_SAMPLES = 3u;
// Gate validity: per-vertex contributions (NEE sum or escape at x_j, j >= 2) whose luminance exceeds the production path
// tracer's PATH_TRACE_INDIRECT_LUMINANCE_CLAMP. Configuration B has no clamp (the paper's estimator is unbiased); a
// comparison against a clamped reference (PathTraceReferenceSettings::referenceIndirectLuminanceClamp, off by default) is
// valid only where this stays negligible.
static const uint RESTIR_PT_COUNTER_CLAMP_WOULD_ENGAGE = 9u;

// Random-number dimensions of a vertex (counter-based: any vertex's numbers are addressable for replay).
static const uint RESTIR_PT_DIMENSION_LOBE = 0u;
static const uint RESTIR_PT_DIMENSION_DIRECTION = 1u;
static const uint RESTIR_PT_DIMENSION_ROULETTE = 3u;
static const uint RESTIR_PT_DIMENSION_SUN = 4u;
static const uint RESTIR_PT_DIMENSION_ENVIRONMENT = 6u;
static const uint RESTIR_PT_DIMENSION_RIS = 16u;
// M5.6 O0: the ReGIR cell lookup's jitter (3 dimensions; RIS uses 16 .. 79).
static const uint RESTIR_PT_DIMENSION_REGIR = 190u;
// M5.6 O0: the shared ReGIR slot buffer's header (ReGIRPresample.hlsl REGIR_SLOT_HEADER_BYTES and REGIR_SLOT_MAGIC).
static const uint RESTIR_PT_REGIR_HEADER_BYTES = 64u;
static const uint RESTIR_PT_REGIR_MAGIC = 0x52654749u;
// M5.6 O0.2: the light map's table-indexed p_1 (RestirPtReGIRLights.hlsl; ReSTIRPTPass::ReGIRLightCapacity x 8 bytes in).
static const uint RESTIR_PT_REGIR_TABLE_P1 = 131072u * 8u;
static const uint RESTIR_PT_DIMENSION_STREAM = 200u;

// -----------------------------------------------------------------------------
// Counter-based random numbers (specification section 4.3)
// -----------------------------------------------------------------------------

uint RestirPtInitialSeed(uint2 pixel, uint sampleIndex)
{
    return PathTraceHash(pixel.x ^ PathTraceHash(pixel.y ^ PathTraceHash(sampleIndex ^ PathTraceHash(randomSeed ^
        0x52505431u))));
}

uint RestirPtRandomUint(uint seed, uint vertex, uint dimension)
{
    return PathTraceHash(seed ^ PathTraceHash((vertex << 12) ^ dimension ^ 0x9E3779B9u));
}

float RestirPtRandom(uint seed, uint vertex, uint dimension)
{
    return float(RestirPtRandomUint(seed, vertex, dimension) >> 8) * (1.0f / 16777216.0f);
}

// -----------------------------------------------------------------------------
// Lobe-indexed BSDF (specification section 4.2). The three sampled lobes partition PathTraceEvaluateBSDFLobes exactly
// (PathTraceBSDF.hlsli, the OpenPBR lobe mixture): the GGX lobe is the glossy strategy (the base single scatter through
// its layers and a rough coat, bounded VNDF sampling of either); the cosine lobe is the broad strategy (the base
// multiple scatter and diffuse through their layers, and the fuzz; cosine or fuzz LTC sampling); the delta lobe is the
// mirror event (a mirror base or a smooth coat). Their selection probabilities are the production ones.
// -----------------------------------------------------------------------------

float RestirPtLobeProbability(PathTraceSurface surface, uint lobe)
{
    if(lobe == RESTIR_PT_LOBE_COSINE)
    {
        return 1.0f - surface.specularProbability;
    }

    if(lobe == RESTIR_PT_LOBE_DELTA)
    {
        return surface.deltaProbability;
    }

    return PathTraceGlossyProbability(surface);
}

// True when the surface has a glossy (non-delta specular) lobe: a non-mirror base or a rough coat.
bool RestirPtHasGlossyLobe(PathTraceSurface surface)
{
    return !PathTraceBaseIsMirror(surface) || (PathTraceCoatWeight(surface) > 0.0f && !PathTraceCoatIsMirror(surface));
}

// f_lobe without the cosine; diffuseValue is its EON diffuse part (the extraction's diffuse signal).
float3 RestirPtEvaluateLobe(PathTraceSurface surface, uint lobe, float3 direction, out float3 diffuseValue)
{
    diffuseValue = float3(0.0f, 0.0f, 0.0f);

    if(lobe == RESTIR_PT_LOBE_DELTA)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    if(lobe == RESTIR_PT_LOBE_GGX)
    {
        return PathTraceEvaluateGlossyLobe(surface, direction);
    }

    return PathTraceEvaluateBroadLobe(surface, direction, diffuseValue);
}

// The lobe's own solid-angle density (without its selection probability).
float RestirPtLobePdf(PathTraceSurface surface, uint lobe, float3 direction)
{
    if(lobe == RESTIR_PT_LOBE_COSINE)
    {
        return PathTraceBroadPdf(surface, direction);
    }

    if(lobe == RESTIR_PT_LOBE_GGX && RestirPtHasGlossyLobe(surface))
    {
        return PathTraceVisibleNormalPdf(surface, direction);
    }

    return 0.0f;
}

struct RestirPtLobeSample
{
    bool valid;
    uint lobe;
    float3 direction;
    // f_lobe cos / (P(lobe) p_lobe), or F / P(lobe) for the delta mirror.
    float3 weight;
    // The EON diffuse part of weight.
    float3 diffuseWeight;
    // The all-lobe (mixture) density PathTracePdf, for MIS against light sampling; 0 for the delta mirror.
    float pdfAll;
};

RestirPtLobeSample RestirPtSampleLobe(PathTraceSurface surface, float3 random)
{
    RestirPtLobeSample result;
    result.valid = false;
    result.lobe = RESTIR_PT_LOBE_COSINE;
    result.direction = surface.normal;
    result.weight = float3(0.0f, 0.0f, 0.0f);
    result.diffuseWeight = float3(0.0f, 0.0f, 0.0f);
    result.pdfAll = 0.0f;

    const bool chooseSpecular = random.x < surface.specularProbability;

    if(surface.deltaSpecular && random.x < surface.deltaProbability)
    {
        result.lobe = RESTIR_PT_LOBE_DELTA;
        result.direction = PathTraceDeltaDirection(surface);

        if(dot(surface.geometricNormal, result.direction) <= 0.0f || surface.deltaProbability <= 0.0f)
        {
            return result;
        }

        result.weight = surface.deltaFresnel / surface.deltaProbability;
        result.valid = all(isfinite(result.weight));
        return result;
    }

    if(chooseSpecular)
    {
        // The glossy strategy; random.x, rescaled to the strategy's interval, selects the coat or the base VNDF.
        result.lobe = RESTIR_PT_LOBE_GGX;
        const float glossyProbability = PathTraceGlossyProbability(surface);
        const float selection = glossyProbability > 0.0f ?
            saturate((random.x - surface.deltaProbability) / glossyProbability) : 0.0f;
        result.direction = PathTraceSampleGlossyDirection(surface, selection, random.yz);
    }
    else
    {
        // The broad strategy; random.x, rescaled likewise, selects the fuzz LTC or cosine.
        result.lobe = RESTIR_PT_LOBE_COSINE;
        const float broadProbability = 1.0f - surface.specularProbability;
        const float selection = broadProbability > 0.0f ?
            saturate((random.x - surface.specularProbability) / broadProbability) : 0.0f;
        result.direction = PathTraceSampleBroadDirection(surface, selection, random.yz);
    }

    if(!PathTraceDirectionOnSurface(surface, result.direction))
    {
        return result;
    }

    const float lobePdf = RestirPtLobeProbability(surface, result.lobe) *
        RestirPtLobePdf(surface, result.lobe, result.direction);

    if(!(lobePdf > 0.0f) || !isfinite(lobePdf))
    {
        return result;
    }

    float3 diffuseValue;
    const float3 value = RestirPtEvaluateLobe(surface, result.lobe, result.direction, diffuseValue);
    const float cosine = PathTraceSurfaceCosine(surface, result.direction);
    result.weight = value * cosine / lobePdf;
    result.diffuseWeight = diffuseValue * cosine / lobePdf;
    result.pdfAll = PathTracePdf(surface, result.direction);
    result.valid = all(isfinite(result.weight)) && any(result.weight > 0.0f);
    return result;
}

// Balance heuristic of strategy a against b (specification section 4.2, supplemental section 5).
float RestirPtBalanceHeuristic(float pdfA, float pdfB)
{
    return pdfA + pdfB > 0.0f ? pdfA / (pdfA + pdfB) : 0.0f;
}

// -----------------------------------------------------------------------------
// Candidates and the reservoir
// -----------------------------------------------------------------------------

// M5.1-4: a candidate's reconnection data (specification section 4.7, stored as section 7.1).
struct RestirPtReconnection
{
    // Paper vertex k of the reconnection vertex (2 .. length); 0: replay-only.
    uint index;
    // A hit vertex: its TLAS InstanceID, primitive and barycentrics; a table-light endpoint: the light index in instance.
    uint instance;
    uint primitive;
    float2 barycentrics;
    // The direction leaving x_k (toward x_(k+1)); for a light or environment endpoint, the direction to it.
    float3 wi;
    // The radiance arriving back at x_k from its suffix (suffix throughput and emission), with x_k's own BSDF factor and
    // its x_(k-1)-dependent MIS weight divided out; for an endpoint, the emitter term arriving at x_(k-1). For a hit
    // vertex: F / (prefix throughput * x_(k-1)'s lobe weight * x_k's factor), the two factors as a shift evaluates them
    // (along omega' = (x_k - x_(k-1)) / d), so that the shift into its own pixel reproduces F.
    float3 radiance;
    // The base path's terms at the reconnection [S 8]: P(lambda) p_lambda(omega_(k-1)) cos(theta_k) / d^2, times
    // P(lambda_k) p_lambda_k(omega_k) when x_k continues by BSDF sampling; omega_(k-1) is omega' and x_k is seen along
    // it, as a shift evaluates them. Environment endpoint: the direction's P(lambda) p_lambda. Analytic-light endpoint: 1
    // (delta position; the forced rule). 0: x_k's terms could not be evaluated (the sample cannot shift).
    float jacobian;
    // The light-sampling density of an NEE end (sun or environment), for the MIS weight's recomputation; 0 otherwise.
    float lightPdf;
    uint lightType;
    // lambda_k: the lobe x_k's continuation sampled (pathFlags bits 25-26). A shift evaluates x_k's BSDF with this stored
    // lobe (specification section 5, step 3), never a re-selection.
    uint vertexLobe;
    // T-2.1 round 4 diagnostic (in register only, never stored): capture's rcRadiance divisor factors, the luminance of
    // the prefix throughput times x_(k-1)'s weight, and of x_k's factor.
    float captureArrive;
    float captureLocal;
    // Capture's omega' and cos theta_(k-1) = dot(n_s(x_(k-1)), omega') (in register only; T-2.1 round 5 attribution).
    float3 captureDirection;
    float captureCosine;
};

RestirPtReconnection RestirPtNoReconnection()
{
    RestirPtReconnection rc = (RestirPtReconnection)0;
    return rc;
}

float2 RestirPtOctEncode(float3 direction)
{
    direction /= abs(direction.x) + abs(direction.y) + abs(direction.z);
    float2 encoded = direction.z >= 0.0f ? direction.xy :
        (1.0f - abs(direction.yx)) * select(direction.xy >= 0.0f, 1.0f, -1.0f);
    return encoded * 0.5f + 0.5f;
}

float3 RestirPtOctDecode(float2 encoded)
{
    encoded = encoded * 2.0f - 1.0f;
    float3 direction = float3(encoded, 1.0f - abs(encoded.x) - abs(encoded.y));
    const float fold = saturate(-direction.z);
    direction.xy += select(direction.xy >= 0.0f, -fold, fold);
    return normalize(direction);
}

uint RestirPtPackUnorm2x16(float2 value)
{
    const uint2 packed = uint2(round(saturate(value) * 65535.0f));
    return packed.x | (packed.y << 16);
}

float2 RestirPtUnpackUnorm2x16(uint value)
{
    return float2(value & 0xFFFFu, value >> 16) * (1.0f / 65535.0f);
}

// rcWi's stored octahedral bits (T-2.1b): the encoding's fixed point. Quantizing a decoded direction does not always give
// back the same bits, and under reuse a shifted sample's rcWi is stored again from decoded data; storing the fixed point
// q = encode(decode(q)) makes repeated storage exact, so quantization error cannot accumulate across reuse.
uint RestirPtEncodeDirection(float3 direction)
{
    uint bits = RestirPtPackUnorm2x16(RestirPtOctEncode(any(direction != 0.0f) ? direction : float3(0.0f, 0.0f, 1.0f)));

    for(uint iteration = 0u; iteration < 4u; ++iteration)
    {
        const uint again = RestirPtPackUnorm2x16(RestirPtOctEncode(RestirPtOctDecode(RestirPtUnpackUnorm2x16(bits))));

        if(again == bits)
        {
            break;
        }

        bits = again;
    }

    return bits;
}

// A direction as the reservoir stores and a shift decodes it (RestirPtLoadReconnection).
float3 RestirPtStoredDirection(float3 direction)
{
    return RestirPtOctDecode(RestirPtUnpackUnorm2x16(RestirPtEncodeDirection(direction)));
}

struct RestirPtCandidate
{
    // The PSS integrand: MIS-weighted contribution without the roulette compensation.
    float3 contribution;
    // Its EON diffuse part (signal extraction).
    float3 diffuse;
    // Russian-roulette survival probability of the candidate's prefix (its initial PSS density).
    float survival;
    uint length;
    uint endClass;
    uint lightIndex;
    // D1: the candidate's unbiased contribution weight factor beside 1 / survival: W_RIS p_1 for a finite table-light NEE
    // candidate (supplemental section 5), 1 otherwise.
    float sourceWeight;
    // M5.1-4: its reconnection data and the sampled lobes at x1 and x2 (2 bits each).
    RestirPtReconnection rc;
    uint lobes;
};

struct RestirPtStream
{
    float weightSum;
    uint count;
    RestirPtCandidate selected;
    // Plain path tracing (reservoir off): every candidate's contribution / survival.
    float3 sum;
    float3 diffuseSum;
    // RESTIR_PT_FLAG_DIRECT_RESERVOIR: the bounce candidates' (k >= 3) contribution / survival, kept out of the reservoir.
    float3 bounceSum;
    float3 bounceDiffuseSum;
};

RestirPtCandidate RestirPtMakeCandidate(float3 contribution, float3 diffuse, float survival, uint length, uint endClass,
    uint lightIndex)
{
    RestirPtCandidate candidate;
    candidate.contribution = contribution;
    candidate.diffuse = diffuse;
    candidate.survival = survival;
    candidate.length = length;
    candidate.endClass = endClass;
    candidate.lightIndex = lightIndex;
    candidate.sourceWeight = 1.0f;
    candidate.rc = RestirPtNoReconnection();
    candidate.lobes = 0u;
    return candidate;
}

RestirPtCandidate RestirPtWithReconnection(RestirPtCandidate candidate, RestirPtReconnection rc, uint lobes)
{
    candidate.rc = rc;
    candidate.lobes = lobes;
    return candidate;
}


#if defined(RESTIR_PT_HYBRID_GI)
// ReSTIR GI for the hybrid, step 1 (ENGINE_RESTIR_PT_HYBRID_GI=1; Documentation/Handoff/ReSTIR_GI_Hybrid_Design.md): the
// current tree's GI sample. While x1's continuation took the broad (diffuse) lobe and hit x2, every candidate streamed is
// that path's bounce light through x1's sampled lobe (x1's own NEE, its escape and the light-traced bounce come before).
static bool g_restirPtGiCollect = false;
static bool g_restirPtGiValid = false;
static float3 g_restirPtGiSum = float3(0.0f, 0.0f, 0.0f);
static float3 g_restirPtGiDiffuseSum = float3(0.0f, 0.0f, 0.0f);
static float3 g_restirPtGiLobeWeight = float3(0.0f, 0.0f, 0.0f);
static float g_restirPtGiPdf = 0.0f;
static float3 g_restirPtGiPosition = float3(0.0f, 0.0f, 0.0f);
static float3 g_restirPtGiNormal = float3(0.0f, 0.0f, 1.0f);
#endif

RestirPtStream RestirPtEmptyStream()
{
    RestirPtStream stream;
    stream.weightSum = 0.0f;
    stream.count = 0u;
    stream.selected = RestirPtMakeCandidate(float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 0.0f), 1.0f, 0u, 0u, 0u);
    stream.sum = float3(0.0f, 0.0f, 0.0f);
    stream.diffuseSum = float3(0.0f, 0.0f, 0.0f);
    stream.bounceSum = float3(0.0f, 0.0f, 0.0f);
    stream.bounceDiffuseSum = float3(0.0f, 0.0f, 0.0f);
    return stream;
}

bool RestirPtCandidateInImage(RestirPtCandidate candidate)
{
    if((restirPtFlags & RESTIR_PT_FLAG_DIRECT_ONLY) != 0u && candidate.length > 2u)
    {
        return false;
    }

    if((restirPtFlags & RESTIR_PT_FLAG_INDIRECT_ONLY) != 0u && candidate.length < 3u)
    {
        return false;
    }

    return true;
}

// The factor that keeps one indirect contribution's luminance within restirPtIndirectLimit (1 while it is off).
float RestirPtIndirectLimitScale(float3 contribution)
{
    const float luminance = PathTraceLuminance(contribution);
    return restirPtIndirectLimit > 0.0f && luminance > restirPtIndirectLimit ? restirPtIndirectLimit / luminance : 1.0f;
}

// Weighted reservoir sampling (GRIS) with w = p_hat W_candidate, p_hat = luminance(contribution) (the PSS integrand) and
// W_candidate = sourceWeight / survival (D1).
void RestirPtStreamCandidate(inout RestirPtStream stream, RestirPtCandidate candidate, float selectionRandom)
{
    if(!RestirPtCandidateInImage(candidate))
    {
        return;
    }

    ++stream.count;
    const float target = PathTraceLuminance(candidate.contribution);

    if(!(target > 0.0f) || !all(isfinite(candidate.contribution)) || !(candidate.survival > 0.0f) ||
        !(candidate.sourceWeight > 0.0f) || !isfinite(candidate.sourceWeight))
    {
        return;
    }

    float candidateWeight = candidate.sourceWeight / candidate.survival;

    // x2's own emission (length 2) is exempt: behind glass it is a light the camera sees.
    if(candidate.length >= 3u)
    {
        candidateWeight *= RestirPtIndirectLimitScale(candidate.contribution * candidateWeight);
    }

    stream.sum += candidate.contribution * candidateWeight;
    stream.diffuseSum += candidate.diffuse * candidateWeight;

#if defined(RESTIR_PT_HYBRID_GI)
    if(g_restirPtGiCollect)
    {
        g_restirPtGiSum += candidate.contribution * candidateWeight;
        g_restirPtGiDiffuseSum += candidate.diffuse * candidateWeight;
    }
#endif

    // Direct-reservoir mode: bounce light is this frame's fresh sum (each candidate already MIS-weighted, so the sum is the
    // path tracer's unbiased estimate of it); only direct candidates compete for the reservoir.
    if((restirPtFlags & RESTIR_PT_FLAG_DIRECT_RESERVOIR) != 0u && candidate.length >= 3u)
    {
        stream.bounceSum += candidate.contribution * candidateWeight;
        stream.bounceDiffuseSum += candidate.diffuse * candidateWeight;
        return;
    }

    // Hybrid: nothing reuses a path, so no candidate is selected (every candidate is summed above; the kernel forms the
    // image from the sum). Compiling the selection out lets the compiler drop the reconnection data only it reads.
    return;

    const float weight = target * candidateWeight;
    stream.weightSum += weight;

    if(selectionRandom * stream.weightSum <= weight)
    {
        stream.selected = candidate;
    }
}

// -----------------------------------------------------------------------------
// Next-event estimation at a vertex (all lobes)
// -----------------------------------------------------------------------------

// M5.1-4: an NEE contribution's factors, contribution = bsdfCos * lightTerm * mis (reconnection data).
struct RestirPtNeeParts
{
    float3 direction;
    // f_all cos at the shading vertex.
    float3 bsdfCos;
    // The emitter term: Li V / p_1 (finite table lights, D1), Li / pdf (sun, environment), Li (directional table lights).
    float3 lightTerm;
    float mis;
    // The light sample's solid-angle density (0: delta light, no MIS).
    float lightPdf;
    // T-2.1 P3: the selected table light's incident radiance Li at the shading vertex, 1 / p_1 (lightTerm = Li / p_1; 1 for
    // a directional table light), and whether the light can be rebuilt from its index (point, spot, directional).
    float3 incident;
    float inverseSourcePdf;
    bool tableLight;
    // The shadow ray's length, for a caller that traces it itself (RESTIR_PT_VISIBILITY_LAST).
    float distance;
};

RestirPtNeeParts RestirPtNoNeeParts()
{
    RestirPtNeeParts parts = (RestirPtNeeParts)0;
    parts.mis = 1.0f;
    return parts;
}

// POM B2: an NEE candidate at x1 whose light the relief hides contributes nothing, as if its shadow ray were occluded
// (RestirPtPrimaryReliefBlocks; a shift tests the same direction).
void RestirPtApplyPrimaryRelief(bool primary, PathTraceRasterFirstVertex firstVertex, RestirPtNeeParts parts,
    inout float3 contribution, inout float3 diffuse)
{
#if defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
    if((restirPtDiagnosticFlags & RESTIR_PT_RTPERF_NO_NEE_RELIEF) != 0u)
    {
        return;
    }
#endif

    if(primary && any(contribution != 0.0f) && RestirPtPrimaryReliefBlocks(firstVertex, parts.direction))
    {
        contribution = float3(0.0f, 0.0f, 0.0f);
        diffuse = float3(0.0f, 0.0f, 0.0f);
    }
}

// RT perf round 5: cheap ranking of the table-light NEE candidates in the layered tiers (experimental, off by default: the
// ShaderCompiler define RTPERF_CHEAP_NEE_RANKING, ENGINE_RTPERF_CHEAP_NEE_RANKING=1; NeonCity -1.0 ms, Demo Scene +0.3 ms
// of initial sampling). RIS selects with
// p_hat_cheap = luminance(f_base cos Li) + 0.003 cos luminance(Li), the base layer alone (PathTraceEvaluateBaseLobesPrepared,
// whose layered branches fold away in the candidate loop), and the full layered BSDF is evaluated for the selected candidate
// only. W_RIS = (sum of the candidates' p_hat_cheap / (M q)) / p_hat_cheap(y), so the estimate f_full(y) Li V / p_1 * W_RIS p_1
// stays unbiased: p_hat_cheap > 0 wherever f_full is (both need the direction above the surface; the floor covers a base
// with no value under a coat or fuzz). Nothing else reads the RIS target: the candidate's integrand and its reuse target
// are the full f / p_1, and its sourceWeight (W_RIS p_1) is a black-box weight (decision D1). The base tier keeps the
// full target, which is the base BSDF there.
#if OPENPBR_LAYERED_LOBES && defined(RTPERF_CHEAP_NEE_RANKING)
#define RESTIR_PT_CHEAP_NEE_RANKING 1
#endif

float RestirPtNeeRankingTarget(PathTraceSurface surface, PathTraceBSDFPrepared prepared, PathTraceLightSample lightSample)
{
    if(!lightSample.valid || !PathTraceDirectionOnSurface(surface, lightSample.direction))
    {
        return 0.0f;
    }

    const float cosine = PathTraceSurfaceCosine(surface, lightSample.direction);
    const float incident = PathTraceLuminance(lightSample.radiance);
    const float target = PathTraceLuminance(PathTraceEvaluateBaseLobesPrepared(surface, prepared, lightSample.direction) *
        lightSample.radiance) * cosine + 0.003f * cosine * incident;
    return isfinite(target) ? target : 0.0f;
}

// f_all cos for a direction, and its diffuse part.
float3 RestirPtBsdfCos(PathTraceSurface surface, float3 direction, out float3 diffuse)
{
    diffuse = float3(0.0f, 0.0f, 0.0f);

    if(!PathTraceDirectionOnSurface(surface, direction))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float3 diffuseValue;
    const float cosine = PathTraceSurfaceCosine(surface, direction);
    const float3 value = PathTraceEvaluateBSDFLobes(surface, direction, diffuseValue) * cosine;
    diffuse = diffuseValue * cosine;
    return value;
}

// M5.6 B3a: RestirPtUnshadowed that also returns f_all cos, the intermediate it multiplies by Li (the value RestirPtBsdfCos
// would recompute for the same direction), so a caller keeps it instead of evaluating the BSDF again. The light candidate
// loops pass the vertex's prepared BSDF terms (PathTracePrepareBSDF, once per NEE event).
float3 RestirPtUnshadowedWithBsdfPrepared(PathTraceSurface surface, PathTraceBSDFPrepared prepared,
    PathTraceLightSample lightSample, out float3 diffuse, out float3 bsdfCos)
{
    diffuse = float3(0.0f, 0.0f, 0.0f);
    bsdfCos = float3(0.0f, 0.0f, 0.0f);

    if(!lightSample.valid || !PathTraceDirectionOnSurface(surface, lightSample.direction))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float3 diffuseValue;
    const float cosine = PathTraceSurfaceCosine(surface, lightSample.direction);
    bsdfCos = PathTraceEvaluateBSDFLobesPrepared(surface, prepared, lightSample.direction, diffuseValue) * cosine;
    const float3 value = bsdfCos * lightSample.radiance;
    diffuse = diffuseValue * cosine * lightSample.radiance;
    return value;
}

float3 RestirPtUnshadowedWithBsdf(PathTraceSurface surface, PathTraceLightSample lightSample, out float3 diffuse,
    out float3 bsdfCos)
{
    diffuse = float3(0.0f, 0.0f, 0.0f);
    bsdfCos = float3(0.0f, 0.0f, 0.0f);

    if(!lightSample.valid || !PathTraceDirectionOnSurface(surface, lightSample.direction))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    return RestirPtUnshadowedWithBsdfPrepared(surface, PathTracePrepareBSDF(surface), lightSample, diffuse, bsdfCos);
}

// Unshadowed f_all cos Li for a light sample, and its diffuse part (prepared terms as above).
float3 RestirPtUnshadowedPrepared(PathTraceSurface surface, PathTraceBSDFPrepared prepared, PathTraceLightSample lightSample,
    out float3 diffuse)
{
    diffuse = float3(0.0f, 0.0f, 0.0f);

    if(!lightSample.valid || !PathTraceDirectionOnSurface(surface, lightSample.direction))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float3 diffuseValue;
    const float cosine = PathTraceSurfaceCosine(surface, lightSample.direction);
    const float3 value = PathTraceEvaluateBSDFLobesPrepared(surface, prepared, lightSample.direction, diffuseValue) *
        cosine * lightSample.radiance;
    diffuse = diffuseValue * cosine * lightSample.radiance;
    return value;
}

float3 RestirPtUnshadowed(PathTraceSurface surface, PathTraceLightSample lightSample, out float3 diffuse)
{
    diffuse = float3(0.0f, 0.0f, 0.0f);

    if(!lightSample.valid || !PathTraceDirectionOnSurface(surface, lightSample.direction))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    return RestirPtUnshadowedPrepared(surface, PathTracePrepareBSDF(surface), lightSample, diffuse);
}

// Audit T1-c (2026-11-23): diagnostic counters compile only when requested: RESTIR_PT_COUNTERS (ShaderCompiler adds it for
// ENGINE_RESTIR_PT_COUNTERS=1 or ENGINE_RESTIR_PT_DIAGNOSTIC_COUNTERS=1) or the diagnostics variant. Otherwise every
// counter write, and the code that only feeds counters, folds away (runtime-gated counter code in hot kernels cost time
// even when off: M5.6 B5).
#if defined(RESTIR_PT_COUNTERS)
static const bool RESTIR_PT_COUNTERS_COMPILED = true;
#else
static const bool RESTIR_PT_COUNTERS_COMPILED = false;
#endif

void RestirPtCount(uint counter, uint value)
{
    if(!RESTIR_PT_COUNTERS_COMPILED || restirPtCounterIndex == 0xFFFFFFFFu)
    {
        return;
    }

    const uint total = WaveActiveSum(value);

    if(WaveIsFirstLane() && total != 0u)
    {
        RWByteAddressBuffer counters = ResourceDescriptorHeap[restirPtCounterIndex];
        counters.InterlockedAdd(counter * 4u, total);
    }
}

// SHARC investigation: shift work by reuse pass (RESTIR_PT_COUNTER_SHARC + 16 ..), compiled only into counter builds (the
// shift kernels' codegen is sensitive even to runtime-gated counters: M5.6 B5).
#if defined(RESTIR_PT_COUNTERS)
static uint g_restirPtShiftPass = 3u;

#define RESTIR_PT_SHIFT_COUNT(statement) statement
#else
#define RESTIR_PT_SHIFT_COUNT(statement)
#endif

// M5.6 Stage 0 (counters on only; nothing else changes): why fresh path trees contribute zero. 80 words from
// RESTIR_PT_COUNTER_ZERO:
//   (v - 1) * 12 + n, NEE vertex v = 1 .. 4 (deeper vertices count as 4), the table-light RIS:
//     candidates by class [0 invalid tile entry, 1 out of range (point or spot at distance >= |range|), 2 in range with
//     no emission toward the point (spot cone, range window underflow, non-finite), 3 light below the shading horizon,
//     4 f cos zero or non-finite target, 5 nonzero unshadowed target];
//     the event by outcome [6 no light tiles or lights, 7 every candidate out of range or invalid, 8 no nonzero target
//     with a candidate in range, 9 selected light occluded, 10 selected light visible];
//     11 nonzero-target candidates summed over the occluded events (the alternatives a visibility-aware choice had);
//   48 + class * 3 + outcome: single-sample NEE, class [0 directional table light, 1 sun, 2 environment], outcome
//     [0 zero unshadowed, 1 occluded, 2 visible];
//   60 + n, fresh path trees (one per sample): 0 with a primary surface, 1 of those nonzero; the zero ones by precedence
//     [2 some NEE selection occluded, 3 else some table-light event entirely out of range, 4 else some NEE event in range
//     with a zero target (horizon, BSDF, emission profile), 5 else no NEE event at all (delta-only vertices, no lights,
//     path ended)]; 6 background (camera sees the sky), 7 of those zero; 8 no primary surface.
//   M5.6 O0 (ReGIR slots bound): 69 table-light events from a ReGIR cell, 70 events that fell back to the light tiles
//     (jittered position outside the window), 71 ReGIR picks whose light has no global probability (expected 0).
static const uint RESTIR_PT_COUNTER_ZERO = 14208u;
// M5.6 O0 investigation (counters on only; 64 words from RESTIR_PT_COUNTER_ZERO2):
//   b * 4 + n, primary-hit camera distance bucket b [< 2, 2-4, 4-8, 8-16, 16-32, >= 32 m]: n = 0 fresh surface paths,
//     1 of those nonzero, 2 x1 table-light events from a ReGIR cell, 3 x1 events that fell back to the light tiles;
//   x1 estimate check (restirPtRegirPadding.x != 0 only; loops over every table light): rho = the RIS estimate of the
//   unshadowed table-light sum (weightSum) / its exact value E, binned [0 rho = 0, 1 < 1/64, 2 < 1/8, 3 < 1/2, 4 < 1,
//   5 < 2, 6 < 8, 7 < 64, 8 < 512, 9 >= 512]: 24 + bin ReGIR events, 34 + bin tile events; 44 ReGIR and 45 tile events
//   with E = 0; 46 events with E = 0 but a nonzero estimate (must stay 0); 48-49 ReGIR and 50-51 tile sums of rho
//   (64-bit, x 1024).
static const uint RESTIR_PT_COUNTER_ZERO2 = 14288u;
static const uint RESTIR_PT_ZERO_BIT_X1_REGIR = 16u;
static const uint RESTIR_PT_ZERO_BIT_X1_FALLBACK = 32u;
static const uint RESTIR_PT_ZERO_BIT_OCCLUDED = 1u;
static const uint RESTIR_PT_ZERO_BIT_RANGE = 2u;
static const uint RESTIR_PT_ZERO_BIT_IN_RANGE = 4u;
static const uint RESTIR_PT_ZERO_BIT_EVENT = 8u;
// This path tree's RESTIR_PT_ZERO_BIT_* (reset per tree) and the last single-sample NEE's outcome.
static uint g_restirPtZeroBits = 0u;
static uint g_restirPtNeeOutcome = 0u;

bool RestirPtZeroDiagnostics()
{
    return RESTIR_PT_COUNTERS_COMPILED && restirPtCounterIndex != 0xFFFFFFFFu;
}

// Adds 1 to base + outcome (outcome < count); base must be the same for the active lanes.
void RestirPtCountOutcome(uint base, uint count, uint outcome)
{
    for(uint index = 0u; index < count; ++index)
    {
        RestirPtCount(base + index, outcome == index ? 1u : 0u);
    }
}

void RestirPtZeroSingleNee(uint lightClass)
{
    if(!RestirPtZeroDiagnostics())
    {
        return;
    }

    g_restirPtZeroBits |= RESTIR_PT_ZERO_BIT_EVENT | (g_restirPtNeeOutcome == 0u ? RESTIR_PT_ZERO_BIT_IN_RANGE : 0u) |
        (g_restirPtNeeOutcome == 1u ? RESTIR_PT_ZERO_BIT_OCCLUDED : 0u);
    RestirPtCountOutcome(RESTIR_PT_COUNTER_ZERO + 48u + lightClass * 3u, 3u, g_restirPtNeeOutcome);
}

// The light tile of this 8x8 screen tile, sample and bounce (specification section 4.4; per-bounce choice approved).
uint RestirPtTileBase(uint2 pixel, uint sampleIndex, uint vertex)
{
    const uint tile = PathTraceHash((pixel.x >> 3u) ^ PathTraceHash((pixel.y >> 3u) ^ PathTraceHash(vertex ^
        PathTraceHash(sampleIndex ^ PathTraceHash(restirPtFrameIndex ^ 0x544C4954u)))));
    return (tile % max(restirPtTileCount, 1u)) * restirPtTileSize;
}

// The adaptive light sampler's modes (restirPtRegirPadding.x; RestirPtTableLightNee in the ReGIR kernel with
// RESTIR_PT_LIST_PROTOTYPE). RESTIR_PT_LIST_ON: the sampler is on (the Editor's "Adaptive x1 light sampling"; off: ReGIR
// slots at every vertex). RESTIR_PT_LIST_X1_ONLY: production; without it the adaptive walk runs at every vertex (the
// research report's upper bound, ENGINE_RESTIR_PT_LIST_MODE without "x1").
static const uint RESTIR_PT_LIST_ON = 4u;
static const uint RESTIR_PT_LIST_X1_ONLY = 16u;

// RT perf round 10 (code-size trim, R-05): in the kernels with the adaptive light sampler compiled in (ReGIR +
// RESTIR_PT_LIST_PROTOTYPE, the production ReGIR kernels), the ReGIR slot draws are dead: the list sampler replaces them at
// every vertex whenever the lists exist, and its fallback (no lists, or the Editor's "Adaptive x1 light sampling" off)
// becomes the light tiles. The slot header read at every NEE event, the slot branch of the candidate loop and the slot
// direct fetch are compiled out, which shrinks the hot kernel (instruction cache, Nsight 2026-11-30). Selections with the
// lists are unchanged. ENGINE_RTPERF_KEEP_REGIR_SLOTS=1 (ShaderCompiler define RTPERF_KEEP_REGIR_SLOTS) keeps them (A/B).
#if defined(RESTIR_PT_REGIR) && defined(RESTIR_PT_LIST_PROTOTYPE) && !defined(RTPERF_KEEP_REGIR_SLOTS)
#define RESTIR_PT_LIST_PRODUCTION 1
#endif

// True at the first vertex behind a camera chain of delta lobes (mirrors, clear glass): a surface the camera sees directly.
// lobes holds the sampled lobes of x1 and x2, two bits each.
bool RestirPtBehindDeltaChain(uint vertex, uint lobes)
{
    const uint deltaX1 = RESTIR_PT_LOBE_DELTA;
    const uint deltaX1X2 = RESTIR_PT_LOBE_DELTA | (RESTIR_PT_LOBE_DELTA << 2u);
    return (vertex == 2u && (lobes & 3u) == deltaX1) || (vertex == 3u && (lobes & 15u) == deltaX1X2);
}

// Window noise (2026-12-08): light sampling takes emissive mesh lights at a vertex behind a delta chain as it does at x1.
// BSDF hits alone find a neon sign so rarely that Ray Reconstruction loses a quarter of its light behind NeonCity's windows.
static const uint RESTIR_PT_CHAIN_MESH_LIGHTS = 2048u;

// (R-40: residual boiling P1, x1's light walk at a mirror chain's first rough vertex, was removed 2026-12-20; it had been off
// in the hybrid since 2026-12-02. Restore from git history if wanted.)
bool RestirPtSamplesMeshLights(uint vertex, uint lobes)
{
    return (restirPtRegirPadding.x & RESTIR_PT_CHAIN_MESH_LIGHTS) != 0u && RestirPtBehindDeltaChain(vertex, lobes);
}

uint RestirPtCandidatesAtVertex(uint vertex)
{
    if((restirPtFlags & RESTIR_PT_FLAG_RIS) == 0u)
    {
        return 1u;
    }

    return max(restirPtPrimaryCandidates / (vertex * vertex), 1u);
}

// -----------------------------------------------------------------------------
// Wall boiling (experimental, ReSTIRPTSettings::lightTracedBounce): light-traced bounce connections
// -----------------------------------------------------------------------------
// The paths x1 -> x2 -> L (L a point or spot table light) get a second technique beside the BSDF bounce's NEE at x2
// (technique A: x1's lobe lambda samples omega_12, x2 is its hit, x2's NEE selects L). Technique B selects L near x1 with
// probability w(L) / T, samples an emission direction from L, takes its first hit as x2 and connects x2 to x1 (one
// visibility ray). Both are densities of (x2, L) in x2's area measure:
//   p_A,lambda = P(lambda) p_lambda(omega_12) |cos theta_x2,1| / d_12^2 * s(x2),
//   p_B        = w(L) / T * p_omega(L -> x2) |cos theta_x2,L| / d_L^2,
// with s(x2) = min(1, M_2 / N_2), the chance that x2's uniform candidates include a given light (a fixed proxy for x2's
// light selection: any fixed positive weighting keeps the balance heuristic's weights a partition of unity, so both
// techniques stay unbiased). Each of x1's lobes is its own integrand (the lobes partition f), so B's sample adds, per lobe,
// f_lambda G V f_x2 cos E / (p_A,lambda + p_B), and A's NEE at x2 is scaled by p_A,lambda / (p_A,lambda + p_B) for the lobe
// it sampled. B samples x2 where a light actually puts its energy, so a small brightly lit patch (a light just above a
// surface, a spot pool) reaches a distant wall every frame instead of as a rare spike. It runs only where the direct-light
// reservoir is on (bounce light is the fresh sum, never reused), at primary surfaces, and needs the adaptive x1 walk (the
// ReGIR kernel with the list sampler), which visits x1's whole light list and selects B's light on the way.
// Documentation/Rendering/ReSTIR_PT_Wall_Boiling_Investigation.md.

// RT perf round 8: the environment NEE in the table-light RIS (default since 2026-11-30; ENGINE_RTPERF_SEPARATE_ENVIRONMENT=1,
// ShaderCompiler define RTPERF_SEPARATE_ENVIRONMENT, restores the separate stream for A/B). Measured (RestirPtInitial,
// alternating launches): NeonCity -3.6 ms, its bedroom view -1.7, NeonCity at midday -2.0, Demo Scene unchanged; 512-frame
// converged means unchanged (0.000%) on all of them. Each NEE event adds one environment candidate (the
// sample the separate environment stream draws, from the importance CDF) to the table-light candidates, and the one
// selected sample gets the one shadow ray: the environment's own NEE stream, its shadow ray and its candidate are gone.
// The environment directions and the table lights are disjoint parts of the RIS domain, each drawn by its own proposal
// (pdf_env(omega) for the one environment candidate, the local sampler's for the lights), so the RIS weight sum stays an
// unbiased estimate and W_RIS = sum / p_hat(y) an unbiased contribution weight. The environment part's integrand keeps the
// stream's balance-heuristic weight against BSDF-sampled escapes, pdf_env / (pdf_env + pdf_bsdf) (RestirPtEscapeRadiance
// gives the escapes the complement), so the weights still sum to one per direction; the target is the unshadowed f cos L
// (positive wherever that integrand is). A selected environment sample becomes the stream's environment candidate (its
// parts exactly as RestirPtSingleLightNee forms them; sourceWeight W_RIS pdf_env), so shifts and reuse see it unchanged.
// With no table lights the separate stream's sample is taken alone.
#if !defined(RTPERF_SEPARATE_ENVIRONMENT)
#define RESTIR_PT_MERGED_ENVIRONMENT 1
#endif

// Bounce kernel split (R-41) phase 0, visibility last: a vertex's NEE samples are all evaluated unshadowed, then its
// continuation is sampled, and only then are the shadow rays traced (RestirPtPendingNee), so the surface and its BSDF terms are
// not held across them. The samples, random numbers, weights and order of the sum are unchanged. Counter builds keep each ray
// beside its sample (their outcome counters), as do the separate-environment and distant-roulette experiments.
#if defined(RESTIR_PT_MERGED_ENVIRONMENT) && defined(RESTIR_PT_HYBRID_GI) && !defined(RESTIR_PT_COUNTERS) &&     !defined(RTPERF_DISTANT_ROULETTE)
#define RESTIR_PT_VISIBILITY_LAST 1
#endif
static const uint RESTIR_PT_DIMENSION_ENVIRONMENT_SELECTION = 12u;
// Set by RestirPtTableLightNee when its sample is the environment's.
static bool g_restirPtNeeEnvironment = false;

PathTraceLightSample RestirPtSampleEnvironment(PathTraceEnvironment environment, float4 random);
float3 RestirPtSingleLightNee(PathTraceSurface surface, float3 position, PathTraceLightSample lightSample,
    inout uint shadowRays, out float3 diffuse, out RestirPtNeeParts parts, float cloudShadow = 1.0f);

// The environment NEE sample's random numbers at a vertex (the separate stream's).
float4 RestirPtEnvironmentRandom(uint seed, uint vertex)
{
    return float4(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_ENVIRONMENT),
        RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_ENVIRONMENT + 1u),
        RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_ENVIRONMENT + 2u),
        RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_ENVIRONMENT + 3u));
}

// RT perf round 5: RestirPtTableLightNee's RIS weight sum (sum p_hat / (M q)), 0 without candidates.
static float g_restirPtTableLocalEstimate = 0.0f;

// RIS over the light-tile candidates of the finite table lights: one shadow ray for the selected light (lightIndex).
// The published NEE representation (supplemental section 5, decision D1): the RIS process is a black box, and the
// candidate's PSS integrand is the single-sample NEE integrand omega_1 f / p_1, here f_all cos E V / p_1 (delta lights:
// omega_1 = M p_1 / (M p_1 + p_2) = 1, since p_2 = 0), with p_1 the light tile's source probability of the selected light.
// The RIS effect goes into the candidate's unbiased contribution weight instead: sourceWeight = W_RIS p_1, which the
// stream multiplies into the candidate's resampling weight (W_U = W_RIS p_1 / Q). Returns the integrand and its diffuse
// part.
// Audit T1-b (2026-11-23): the small-light path. With few table lights, lights repeat among the candidates (Demo x1: 91%
// of 32 candidates repeat one of 3 lights; Tri-Test x1: 73% repeat one of 10). A light's unshadowed value, diffuse part
// and target are a pure function of (light, position, surface), so the path evaluates every light once in a uniform loop,
// then runs the unchanged candidate loop (same entries, random numbers, weights and selection) on the stored targets, and
// takes the selected light's value and diffuse from the stores. The precompute evaluates exactly the original expression
// (value, diffuse and target all live): with the diffuse part dead, relaxed floating point reassociated the value and
// changed the image (strict was identical). A lazy per-candidate cache saves no warp time (ManyLight: 0% of candidate
// iterations repeat a light in every lane of a wave), so lights above the limit keep the original loop.
// Used only with at least RESTIR_PT_SMALL_LIGHT_RATIO candidates per light (Tri-Test, 10 lights: 32 candidates -0.8 ms,
// 25 candidates +1.0 ms, 16 candidates +0.2 ms, 12 candidates +0.9 ms; Demo's x2, 8 candidates for 3 lights, would gain
// about 1 ms at a 2.5 ratio, which the Tri-Test 25-candidate regression rules out). Not in the ReGIR kernel (above 64
// lights only) or counters builds (the per-candidate classification counters). ENGINE_RESTIR_PT_SMALL_LIGHTS=0 compiles
// it out (RESTIR_PT_NO_SMALL_LIGHTS).
#if !defined(RESTIR_PT_REGIR) && !defined(RESTIR_PT_COUNTERS) && !defined(RESTIR_PT_NO_SMALL_LIGHTS)
#define RESTIR_PT_SMALL_LIGHTS 1
static const uint RESTIR_PT_SMALL_LIGHT_LIMIT = 16u;
static const uint RESTIR_PT_SMALL_LIGHT_RATIO = 3u;
#endif

// A member of the adaptive x1 walk queued for its full evaluation (E1q): its list position (the selection's random-number
// dimension), its sample count, spacing and cheap target (the RIS weight's terms), its light and type, and the light
// sample the scan computed for it.
struct RestirPtWalkEntry
{
    uint member;
    uint count;
    float spacing;
    float cheap;
    uint light;
    uint lightType;
    PathTraceLightSample lightSample;
};

float3 RestirPtTableLightNee(PathTraceSurface surface, float3 position, uint seed, uint vertex,
    bool meshLights, uint tileBase, inout uint shadowRays, out float3 diffuse, out uint lightIndex, out RestirPtNeeParts parts,
    out float sourceWeight)
{
    diffuse = float3(0.0f, 0.0f, 0.0f);
    lightIndex = 0xFFFFFFFFu;
    parts = RestirPtNoNeeParts();
    sourceWeight = 1.0f;
    g_restirPtTableLocalEstimate = 0.0f;
    g_restirPtNeeEnvironment = false;

    // The hybrid: all of x1's direct light (table lights and environment) is the RTXDI direct pass's estimate, which the kernel adds
    // to its sums, so no kernel variant samples it here (below ReGIR's light threshold it was counted twice).
    if(vertex == 1u)
    {
        g_meshLightSampling = true;
        return float3(0.0f, 0.0f, 0.0f);
    }

    const bool zeroDiagnostics = RestirPtZeroDiagnostics();
    const uint zeroBase = RESTIR_PT_COUNTER_ZERO + (min(vertex, 4u) - 1u) * 12u;

    if(restirPtLightTileIndex == 0xFFFFFFFFu || restirPtTileSize == 0u || sceneLightCount == 0u)
    {
        if(zeroDiagnostics)
        {
            RestirPtCountOutcome(zeroBase + 6u, 5u, 0u);
        }

#if defined(RESTIR_PT_MERGED_ENVIRONMENT)
        // No table lights: the environment's sample alone, exactly as its separate stream (sourceWeight 1).
        const PathTraceEnvironment aloneEnvironment = PathTraceFrameEnvironment();

        if(PathTraceEnvironmentSamplingEnabled(aloneEnvironment) && (restirPtDiagnosticFlags & 2u) == 0u)
        {
            g_restirPtNeeEnvironment = true;
            return RestirPtSingleLightNee(surface, position, RestirPtSampleEnvironment(aloneEnvironment,
                RestirPtEnvironmentRandom(seed, vertex)), shadowRays, diffuse, parts);
        }
#endif

        return float3(0.0f, 0.0f, 0.0f);
    }

    // M5.6 Stage 0: the candidates by class (RESTIR_PT_COUNTER_ZERO).
    // Classes 0-2 and 3-5 (registers, not an indexed array).
    uint3 zeroLow = uint3(0u, 0u, 0u);
    uint3 zeroHigh = uint3(0u, 0u, 0u);
    // Audit T1-b duplication measurement (counters builds only): the valid candidates' lights so far in this event.
    uint seenLights[32];
    uint seenCount = 0u;
    uint duplicateCandidates = 0u;
    uint validCandidates = 0u;
    // Lane-iterations whose whole wave (active lanes) repeats a light: the only case a lazy cache saves warp time.
    uint waveRepeats = 0u;

    ByteAddressBuffer tiles = ResourceDescriptorHeap[restirPtLightTileIndex];
    const uint candidates = RestirPtCandidatesAtVertex(vertex);
    // The vertex's light-independent BSDF terms, shared by every candidate evaluation below (prepare/evaluate split).
    const PathTraceBSDFPrepared bsdfPrepared = PathTracePrepareBSDF(surface);

    // M5.6 O0: this point's shared ReGIR cell (RTXDI's Grid lookup of the position jittered once per event by
    // (U - 0.5) samplingJitter cellSize per axis, as the ReSTIR DI bridge does), or -1: the light tiles. A ReGIR candidate
    // is a uniform slot pick carrying the slot's unbiased contribution weight W (E[W 1{X = l}] = 1 for every light reaching
    // the point); its RIS weight is target W / M. The integrand keeps p_1 = the light's global realized probability (the
    // value a light-tile entry stores), so only the proposal changes (M5.6 report section 0.6).
    // Compiled only into the ReGIR variant (RESTIR_PT_REGIR, RestirPtInitialReGIR.hlsl): the production kernel keeps the
    // light-tile code alone (the ReGIR branch cost it 1.4 ms on Demo even when not taken).
    int regirCell = -1;
    uint regirLightsPerCell = 0u;
    // M5.6 O0.2: the slots hold scene-table indices (header flag REGIR_FLAG_TABLE_INDEX); p_1 is read for the selection only.
    bool regirDirect = false;

#if defined(RESTIR_PT_REGIR) && !defined(RESTIR_PT_LIST_PRODUCTION)
    if(restirPtRegirSlotsIndex != 0xFFFFFFFFu && restirPtRegirLightsIndex != 0xFFFFFFFFu)
    {
        RWByteAddressBuffer header = ResourceDescriptorHeap[restirPtRegirSlotsIndex];
        const uint4 row0 = header.Load4(0u);
        const uint4 row1 = header.Load4(16u);
        const uint4 row2 = header.Load4(32u);

        if(row0.x == RESTIR_PT_REGIR_MAGIC && row1.w != 0u)
        {
            const float cellSize = asfloat(row2.x);
            const float3 jitter = float3(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_REGIR),
                RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_REGIR + 1u),
                RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_REGIR + 2u)) - 0.5f;
            const float3 samplingPosition = position + jitter * (asfloat(row2.y) * cellSize);
            const float3 origin = asfloat(row0.yzw) - float3(row1.xyz) * (cellSize * 0.5f);
            const int3 cell = int3(floor((samplingPosition - origin) / cellSize));

            if(all(cell >= 0) && all(cell < int3(row1.xyz)))
            {
                regirCell = cell.x + (cell.y + cell.z * int(row1.y)) * int(row1.x);
                regirLightsPerCell = row1.w;
                regirDirect = (row2.w & 2u) != 0u;
            }
        }

        if(zeroDiagnostics)
        {
            RestirPtCount(RESTIR_PT_COUNTER_ZERO + 69u, regirCell >= 0 ? 1u : 0u);
            RestirPtCount(RESTIR_PT_COUNTER_ZERO + 70u, regirCell >= 0 ? 0u : 1u);

            if(vertex == 1u)
            {
                g_restirPtZeroBits |= regirCell >= 0 ? RESTIR_PT_ZERO_BIT_X1_REGIR : RESTIR_PT_ZERO_BIT_X1_FALLBACK;
            }
        }
    }
#endif
    // Emissive mesh lights: this NEE (x2 and deeper) leaves them to BSDF hits, whose emission then takes MIS weight 1 (the
    // continuation's emission below). Sampling them here cost 1.3 ms of this kernel on NeonCity for no measurable noise
    // gain; only x1's direct lighting (the RTXDI direct pass) samples mesh lights, and a vertex behind a camera delta chain
    // (meshLights, RestirPtSamplesMeshLights). Restored before every exit that follows.
    g_meshLightSampling = meshLights;
    float weightSum = 0.0f;
    float selectedTarget = 0.0f;
    float3 selectedValue = float3(0.0f, 0.0f, 0.0f);
    float3 selectedDiffuse = float3(0.0f, 0.0f, 0.0f);
    PathTraceLightSample selectedSample = (PathTraceLightSample)0;
    bool selectedTable = false;
    float selectedSourcePdf = 0.0f;
    // M5.6 B3a: the selected candidate's f_all cos from the RIS loop (not re-evaluated after selection).
    float3 selectedBsdfCos = float3(0.0f, 0.0f, 0.0f);
    // Point-light noise investigation (event log only).
    uint selectedSlot = 0xFFFFFFFFu;
    float selectedSlotWeight = 0.0f;

#if defined(RESTIR_PT_SMALL_LIGHTS)
    // Audit T1-b: a light's stored target is 0 where the loop would skip it (zero or non-finite).
    const bool smallLights = sceneLightCount <= RESTIR_PT_SMALL_LIGHT_LIMIT &&
        RESTIR_PT_SMALL_LIGHT_RATIO * sceneLightCount <= candidates;
    float smallTargets[RESTIR_PT_SMALL_LIGHT_LIMIT];
    float3 smallValues[RESTIR_PT_SMALL_LIGHT_LIMIT];
    float3 smallDiffuse[RESTIR_PT_SMALL_LIGHT_LIMIT];
#if !defined(RESTIR_PT_UNFUSED_BSDF)
    float3 smallBsdfCos[RESTIR_PT_SMALL_LIGHT_LIMIT];
#endif

    if(smallLights)
    {
        for(uint light = 0u; light < sceneLightCount; ++light)
        {
            const GPULight tableLight = SceneLightLoad(sceneLightBufferIndex, light);
            const PathTraceLightSample lightSample = PathTraceSampleTableLightFor(surface, tableLight, position);
            float3 candidateDiffuse;
#if defined(RESTIR_PT_UNFUSED_BSDF)
            const float3 value = RestirPtUnshadowedPrepared(surface, bsdfPrepared, lightSample, candidateDiffuse);
#else
            float3 candidateBsdfCos;
            const float3 value = RestirPtUnshadowedWithBsdfPrepared(surface, bsdfPrepared, lightSample, candidateDiffuse,
                candidateBsdfCos);
            smallBsdfCos[light] = candidateBsdfCos;
#endif
            const float target = PathTraceLuminance(value);
            smallTargets[light] = target > 0.0f && all(isfinite(value)) ? target : 0.0f;
            smallValues[light] = value;
            smallDiffuse[light] = candidateDiffuse;
        }
    }
#endif

    // The adaptive light sampler (default since the user decision of 2026-11-23; RESTIR_PT_LIST_PROTOTYPE, ReGIR kernel only,
    // ENGINE_RESTIR_PT_LIST_PROTOTYPE=0 compiles it out): candidates from a per-receiver proposal over the M4.1 light grid's
    // list for this point (the nominal list of its cell, which holds every binned light reaching the point, plus the wide
    // pool). x1 walks the whole list with the cheap target t = luminance(incident radiance) max(n . omega, 0.05) for lights
    // that reach the point above its surface (0 otherwise; positive wherever the full target is); deeper vertices draw M
    // uniform members. p_1 for the integrand stays the table's global probability (as direct fetch).
    uint standardCandidates = candidates;
#if defined(RESTIR_PT_REGIR) && defined(RESTIR_PT_LIST_PROTOTYPE)
    const LightSamplingConstants listSampling = LightSamplingLoadConstants(restirPtLightSamplingIndex);

    const uint listMode = restirPtRegirPadding.x;
    const bool listSampler = (listMode & RESTIR_PT_LIST_ON) != 0u;
    const bool listVertex = (listMode & RESTIR_PT_LIST_X1_ONLY) == 0u || vertex == 1u;
    const bool listsAvailable = restirPtLightSamplingIndex != 0xFFFFFFFFu && restirPtRegirLightsIndex != 0xFFFFFFFFu &&
        listSampling.valid != 0u && listSampling.tableLightCount == sceneLightCount;

    // Deeper vertices never draw ReGIR slots: the light tiles unless the uniform list draw below takes over.
    if(listSampler && !listVertex)
    {
        regirCell = -1;
    }

    if(listSampler && !listVertex && listsAvailable)
    {
        // Deeper vertices: the M candidates drawn uniformly from the receiver's cell list and the wide pool (members N,
        // each drawn with the realized probability LightSamplingUniformProbability), RIS weight p_hat / (M q).
        standardCandidates = 0u;
        const LightSamplingPools pools = LightSamplingPoolsAt(listSampling, position);
        ByteAddressBuffer structures = LightSamplingBuffer(listSampling);
        const uint nominal = pools.cell.nominalCount;
        const uint members = nominal + pools.wideCount;
        regirCell = pools.cellIndex >= 0 ? pools.cellIndex : 0;

        for(uint candidate = 0u; candidate < candidates && members != 0u; ++candidate)
        {
            const uint draw = LightSamplingMulHi(RestirPtRandomUint(seed, vertex, RESTIR_PT_DIMENSION_RIS + 2u * candidate),
                members);
            const float probability = LightSamplingUniformProbability(draw, members);
            const uint light = draw < nominal ?
                structures.Load(LIGHT_SAMPLING_HEADER_BYTES + listSampling.listsOffset + (pools.cell.offset + draw) * 4u) :
                structures.Load(LIGHT_SAMPLING_HEADER_BYTES + listSampling.wideOffset + (draw - nominal) * 16u + 12u);
            const GPULight candidateLight = SceneLightLoad(sceneLightBufferIndex, light);
            const PathTraceLightSample lightSample = PathTraceSampleTableLightFor(surface, candidateLight, position);
#if defined(RESTIR_PT_CHEAP_NEE_RANKING)
            float3 candidateDiffuse = float3(0.0f, 0.0f, 0.0f);
            const float target = RestirPtNeeRankingTarget(surface, bsdfPrepared, lightSample);
            const float3 value = float3(0.0f, 0.0f, 0.0f);
#else
            float3 candidateDiffuse;
            const float3 value = RestirPtUnshadowedPrepared(surface, bsdfPrepared, lightSample, candidateDiffuse);
            const float target = PathTraceLuminance(value);
#endif

            if(!(target > 0.0f) || !all(isfinite(value)))
            {
                continue;
            }

            const float weight = target / (float(candidates) * probability);
            weightSum += weight;

            if(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_RIS + 2u * candidate + 1u) * weightSum <= weight)
            {
                selectedTarget = target;
                selectedValue = value;
                selectedDiffuse = candidateDiffuse;
                selectedSample = lightSample;
                selectedTable = candidateLight.type == SCENE_LIGHT_POINT || candidateLight.type == SCENE_LIGHT_SPOT;
                lightIndex = light;
            }
        }

        if(selectedTarget > 0.0f)
        {
            ByteAddressBuffer regirLights = ResourceDescriptorHeap[restirPtRegirLightsIndex];
            selectedSourcePdf = asfloat(regirLights.Load(RESTIR_PT_REGIR_TABLE_P1 + lightIndex * 4u));
            selectedTarget = selectedSourcePdf > 0.0f ? selectedTarget : 0.0f;
        }
    }

    if(listSampler && listVertex && listsAvailable)
    {
        // Adaptive systematic sampling in one pass: member l (cheap target t_l > 0, in list order) is crossed with
        // the spacing s_l = (T_{l-1} + t_l) (N / l) / M, the running extrapolation of the total, which depends only on the
        // members before it. The phase phi in [0, 1) (units of the current spacing) starts uniform and stays uniform from
        // member to member (a rotation mod 1), so member l receives c_l = number of k >= 0 with (phi + k) s_l < t_l samples
        // with E[c_l] = t_l / s_l exactly. Each sample weighs p_hat s_l / t_l (Horvitz-Thompson), so the weight sum is an
        // unbiased estimate of sum p_hat and RIS over the samples is unbiased (by linearity over the candidates, whatever
        // their number); a member's count is at most about M l / N.
        standardCandidates = 0u;
        const LightSamplingPools pools = LightSamplingPoolsAt(listSampling, position);
        ByteAddressBuffer structures = LightSamplingBuffer(listSampling);
        const uint nominal = pools.cell.nominalCount;
        const uint members = nominal + pools.wideCount;
        regirCell = pools.cellIndex >= 0 ? pools.cellIndex : 0;
        float cumulative = 0.0f;
        float phase = RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_RIS);

        // Deferred full evaluation (initial-sampling E1q): the cheap scan stays in lockstep across the wave; each lane queues
        // the members that receive samples (up to two), and one full-evaluation round runs whenever a lane's queue is full
        // or a lane has finished its list, popping the oldest entry of every lane that holds one. A wave then evaluates
        // about as often as its busiest lane samples members, instead of once for every member that any lane samples. Each
        // lane still evaluates its own members in list order with the same arithmetic and random numbers, so the selection
        // is unchanged.
        RestirPtWalkEntry queueFront = (RestirPtWalkEntry)0;
        RestirPtWalkEntry queueBack = (RestirPtWalkEntry)0;
        uint queued = 0u;
        uint member = 0u;

        [loop]
        while(member < members || queued != 0u)
        {
            if(member < members)
            {
                const uint light = member < nominal ?
                    structures.Load(LIGHT_SAMPLING_HEADER_BYTES + listSampling.listsOffset + (pools.cell.offset + member) * 4u) :
                    structures.Load(LIGHT_SAMPLING_HEADER_BYTES + listSampling.wideOffset + (member - nominal) * 16u + 12u);
                const GPULight candidateLight = SceneLightLoad(sceneLightBufferIndex, light);
                // Emissive mesh lights yield no sample here (g_meshLightSampling), so no cheap target either.
                const PathTraceLightSample lightSample = PathTraceSampleTableLightFor(surface, candidateLight, position);
                const float cheap = lightSample.valid && PathTraceDirectionOnSurface(surface, lightSample.direction) ?
                    PathTraceLuminance(lightSample.radiance) * max(PathTraceSurfaceCosine(surface, lightSample.direction),
                    0.05f) : 0.0f;

                // Members without a cheap target take no part in the sampler.
                uint count = 0u;
                float spacing = 0.0f;

                if(cheap > 0.0f && isfinite(cheap))
                {
                    cumulative += cheap;
                    spacing = cumulative * (float(members) / float(member + 1u)) / float(candidates);
                    const float span = cheap / spacing;
                    // Samples at (phase + k) spacing for k >= 0 below cheap; the next member's phase is
                    // (phase + count) - span.
                    count = span > phase ? uint(ceil(span - phase)) : 0u;
                    phase = frac(phase + float(count) - span);
                }

                if(count != 0u)
                {
                    RestirPtWalkEntry entry;
                    entry.member = member;
                    entry.count = count;
                    entry.spacing = spacing;
                    entry.cheap = cheap;
                    entry.light = light;
                    entry.lightType = candidateLight.type;
                    entry.lightSample = lightSample;

                    if(queued == 0u)
                    {
                        queueFront = entry;
                    }
                    else
                    {
                        queueBack = entry;
                    }

                    ++queued;
                }

                ++member;
            }

            const bool listDone = member >= members;

            if(WaveActiveAnyTrue(queued == 2u || (listDone && queued != 0u)) && queued != 0u)
            {
                RestirPtWalkEntry entry = queueFront;
                queueFront = queueBack;
                --queued;

#if defined(RESTIR_PT_CHEAP_NEE_RANKING)
                float3 candidateDiffuse = float3(0.0f, 0.0f, 0.0f);
                const float target = RestirPtNeeRankingTarget(surface, bsdfPrepared, entry.lightSample);
                const float3 value = float3(0.0f, 0.0f, 0.0f);
#else
                float3 candidateDiffuse;
                const float3 value = RestirPtUnshadowedPrepared(surface, bsdfPrepared, entry.lightSample, candidateDiffuse);
                const float target = PathTraceLuminance(value);
#endif

                if(target > 0.0f && all(isfinite(value)))
                {
                    const float weight = float(entry.count) * target * entry.spacing / entry.cheap;
                    weightSum += weight;

                    if(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_RIS + 2u * entry.member + 1u) * weightSum <=
                        weight)
                    {
                        selectedTarget = target;
                        selectedValue = value;
                        selectedDiffuse = candidateDiffuse;
                        selectedSample = entry.lightSample;
                        selectedTable = entry.lightType == SCENE_LIGHT_POINT || entry.lightType == SCENE_LIGHT_SPOT;
                        lightIndex = entry.light;
                    }
                }
            }
        }

        if(selectedTarget > 0.0f)
        {
            ByteAddressBuffer regirLights = ResourceDescriptorHeap[restirPtRegirLightsIndex];
            selectedSourcePdf = asfloat(regirLights.Load(RESTIR_PT_REGIR_TABLE_P1 + lightIndex * 4u));
            selectedTarget = selectedSourcePdf > 0.0f ? selectedTarget : 0.0f;
        }
    }
#endif

    for(uint candidate = 0u; candidate < standardCandidates; ++candidate)
    {
        const uint candidateRandom = RestirPtRandomUint(seed, vertex, RESTIR_PT_DIMENSION_RIS + 2u * candidate);
        uint2 entry;
        // ReGIR: the slot's W (the candidate's inverse source density); tiles: unused (1 / sourcePdf, as before).
        float regirWeight = 0.0f;
        uint candidateSlot = 0xFFFFFFFFu;

#if defined(RESTIR_PT_REGIR) && !defined(RESTIR_PT_LIST_PRODUCTION)
        if(regirCell >= 0)
        {
            RWByteAddressBuffer slots = ResourceDescriptorHeap[restirPtRegirSlotsIndex];
            ByteAddressBuffer regirLights = ResourceDescriptorHeap[restirPtRegirLightsIndex];
            const uint slot = LightSamplingMulHi(candidateRandom, regirLightsPerCell);
            candidateSlot = slot;
            const uint2 word = slots.Load2(RESTIR_PT_REGIR_HEADER_BYTES + (uint(regirCell) * regirLightsPerCell + slot) * 8u);
            regirWeight = asfloat(word.y);
            // An empty slot (no light) is a zero-weight candidate; the map gives (table index, p_1).
            // Direct: the slot's table index, p_1 deferred to the selected light (a placeholder 1 here; the RIS weights never
            // use p_1).
            entry = !(word.x < sceneLightCount && regirWeight > 0.0f) ? uint2(0xFFFFFFFFu, 0u) :
                regirDirect ? uint2(word.x, asuint(1.0f)) : regirLights.Load2(word.x * 8u);

            if(zeroDiagnostics && entry.x < sceneLightCount && !(asfloat(entry.y) > 0.0f))
            {
                // A ReGIR light without a global entry (expected never).
                RestirPtCount(RESTIR_PT_COUNTER_ZERO + 71u, 1u);
            }
        }
        else
#endif
        {
            entry = tiles.Load2((tileBase + LightSamplingMulHi(candidateRandom, restirPtTileSize)) * 8u);
        }

        const float sourcePdf = asfloat(entry.y);

        if(entry.x >= sceneLightCount || !(sourcePdf > 0.0f))
        {
            zeroLow.x += zeroDiagnostics ? 1u : 0u;
            continue;
        }

#if defined(RESTIR_PT_SMALL_LIGHTS)
        if(smallLights)
        {
            const float storedTarget = smallTargets[entry.x];

            if(!(storedTarget > 0.0f))
            {
                continue;
            }

            const float storedWeight = storedTarget / (float(candidates) * sourcePdf);
            weightSum += storedWeight;

            if(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_RIS + 2u * candidate + 1u) * weightSum <= storedWeight)
            {
                selectedTarget = storedTarget;
                selectedSourcePdf = sourcePdf;
                lightIndex = entry.x;
            }

            continue;
        }
#endif

        if(zeroDiagnostics)
        {
            bool seen = false;

            for(uint index = 0u; index < seenCount; ++index)
            {
                seen = seen || seenLights[index] == entry.x;
            }

            duplicateCandidates += seen ? 1u : 0u;
            validCandidates += 1u;
            waveRepeats += WaveActiveAllTrue(seen) ? 1u : 0u;

            if(!seen && seenCount < 32u)
            {
                seenLights[seenCount++] = entry.x;
            }
        }

        const GPULight candidateLight = SceneLightLoad(sceneLightBufferIndex, entry.x);
        const PathTraceLightSample lightSample = PathTraceSampleTableLightFor(surface, candidateLight, position);
#if defined(RESTIR_PT_CHEAP_NEE_RANKING)
        // Cheap ranking: the target only; the selected candidate's value is evaluated after the loop.
        float3 candidateDiffuse = float3(0.0f, 0.0f, 0.0f);
        const float target = RestirPtNeeRankingTarget(surface, bsdfPrepared, lightSample);
        const float3 value = target.xxx;
#if !defined(RESTIR_PT_UNFUSED_BSDF)
        float3 candidateBsdfCos = float3(0.0f, 0.0f, 0.0f);
#endif
#else
        float3 candidateDiffuse;
#if defined(RESTIR_PT_UNFUSED_BSDF)
        const float3 value = RestirPtUnshadowedPrepared(surface, bsdfPrepared, lightSample, candidateDiffuse);
#else
        float3 candidateBsdfCos;
        const float3 value = RestirPtUnshadowedWithBsdfPrepared(surface, bsdfPrepared, lightSample, candidateDiffuse,
            candidateBsdfCos);
#endif
        const float target = PathTraceLuminance(value);
#endif

        if(zeroDiagnostics)
        {
            // The classes in the order the estimator rejects them (PathTraceSampleTableLight, then RestirPtUnshadowed).
            const bool outOfRange = candidateLight.type != SCENE_LIGHT_DIRECTIONAL &&
                !(length(candidateLight.position - position) < abs(candidateLight.range));
            const bool zeroEmission = !outOfRange && !lightSample.valid;
            const bool belowHorizon = lightSample.valid && !PathTraceDirectionOnSurface(surface, lightSample.direction);
            const bool nonzero = target > 0.0f && all(isfinite(value));
            const bool zeroTarget = lightSample.valid && !belowHorizon && !nonzero;
            zeroLow += uint3(0u, outOfRange ? 1u : 0u, zeroEmission ? 1u : 0u);
            zeroHigh += uint3(belowHorizon ? 1u : 0u, zeroTarget ? 1u : 0u, nonzero ? 1u : 0u);
        }

        if(!(target > 0.0f) || !all(isfinite(value)))
        {
            continue;
        }

        // Tiles: the source density is p_1 itself (the original expression, unchanged); ReGIR: the slot's W.
#if defined(RESTIR_PT_REGIR) && !defined(RESTIR_PT_LIST_PRODUCTION)
        const float weight = regirCell >= 0 ? target * regirWeight / float(candidates) :
            target / (float(candidates) * sourcePdf);
#else
        const float weight = target / (float(candidates) * sourcePdf);
#endif
        weightSum += weight;

        if(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_RIS + 2u * candidate + 1u) * weightSum <= weight)
        {
            selectedTarget = target;
            selectedValue = value;
            selectedDiffuse = candidateDiffuse;
            selectedSample = lightSample;
            selectedTable = candidateLight.type == SCENE_LIGHT_POINT || candidateLight.type == SCENE_LIGHT_SPOT;
            selectedSourcePdf = sourcePdf;
            lightIndex = entry.x;
            selectedSlot = candidateSlot;
            selectedSlotWeight = regirWeight;
#if !defined(RESTIR_PT_UNFUSED_BSDF)
            selectedBsdfCos = candidateBsdfCos;
#endif
        }
    }

#if defined(RESTIR_PT_MERGED_ENVIRONMENT)
    // The environment's one candidate (RIS weight p_hat / pdf_env with M = 1 for its part of the domain).
    const PathTraceEnvironment mergedEnvironment = PathTraceFrameEnvironment();

    if(PathTraceEnvironmentSamplingEnabled(mergedEnvironment) && (restirPtDiagnosticFlags & 2u) == 0u)
    {
        const PathTraceLightSample environmentSample = RestirPtSampleEnvironment(mergedEnvironment,
            RestirPtEnvironmentRandom(seed, vertex));
        float3 environmentDiffuse;
#if defined(RESTIR_PT_UNFUSED_BSDF)
        const float3 environmentValue = RestirPtUnshadowedPrepared(surface, bsdfPrepared, environmentSample,
            environmentDiffuse);
#else
        float3 environmentBsdfCos;
        const float3 environmentValue = RestirPtUnshadowedWithBsdfPrepared(surface, bsdfPrepared, environmentSample,
            environmentDiffuse, environmentBsdfCos);
#endif
        const float environmentTarget = PathTraceLuminance(environmentValue);

        if(environmentSample.valid && environmentSample.pdf > 0.0f && environmentTarget > 0.0f &&
            all(isfinite(environmentValue)))
        {
            const float weight = environmentTarget / environmentSample.pdf;
            weightSum += weight;

            if(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_ENVIRONMENT_SELECTION) * weightSum <= weight)
            {
                selectedTarget = environmentTarget;
                selectedValue = environmentValue;
                selectedDiffuse = environmentDiffuse;
                selectedSample = environmentSample;
                selectedTable = false;
                selectedSourcePdf = environmentSample.pdf;
                lightIndex = 0xFFFFFFFFu;
                g_restirPtNeeEnvironment = true;
#if !defined(RESTIR_PT_UNFUSED_BSDF)
                selectedBsdfCos = environmentBsdfCos;
#endif
            }
        }
    }
#endif

#if defined(RESTIR_PT_SMALL_LIGHTS)
    if(smallLights && selectedTarget > 0.0f && !g_restirPtNeeEnvironment)
    {
        // The sample (direction, distance, radiance) is cheap and needed for the shadow ray and the parts; recomputed.
        const GPULight selectedLight = SceneLightLoad(sceneLightBufferIndex, lightIndex);
        selectedSample = PathTraceSampleTableLightFor(surface, selectedLight, position);
        selectedValue = smallValues[lightIndex];
        selectedDiffuse = smallDiffuse[lightIndex];
#if !defined(RESTIR_PT_UNFUSED_BSDF)
        selectedBsdfCos = smallBsdfCos[lightIndex];
#endif
        selectedTable = selectedLight.type == SCENE_LIGHT_POINT || selectedLight.type == SCENE_LIGHT_SPOT;
    }
#endif

#if defined(RESTIR_PT_REGIR) && !defined(RESTIR_PT_LIST_PRODUCTION)
    // M5.6 O0.2 direct fetch: the selected light's p_1 (table-indexed, after the local-indexed map). A light without a global
    // entry (never observed: counter 71) contributes nothing, as the map path's skip does.
    if(regirCell >= 0 && regirDirect && selectedTarget > 0.0f && !g_restirPtNeeEnvironment)
    {
        ByteAddressBuffer regirLights = ResourceDescriptorHeap[restirPtRegirLightsIndex];
        selectedSourcePdf = asfloat(regirLights.Load(RESTIR_PT_REGIR_TABLE_P1 + lightIndex * 4u));

        if(!(selectedSourcePdf > 0.0f))
        {
            RestirPtCount(RESTIR_PT_COUNTER_ZERO + 71u, zeroDiagnostics ? 1u : 0u);
            selectedTarget = 0.0f;
        }
    }
#endif

    g_meshLightSampling = true;

    // RT perf round 5: the table lights' unshadowed estimate here, the local term of the distant-light roulette.
    g_restirPtTableLocalEstimate = isfinite(weightSum) ? weightSum : 0.0f;
    const bool selected = selectedTarget > 0.0f && weightSum > 0.0f;

    if(zeroDiagnostics)
    {
        // Audit T1-b: per NEE vertex (1-3), valid candidates, candidates repeating a light, distinct lights.
        const uint duplicationBase = RESTIR_PT_COUNTER_ZERO2 + 52u + (min(vertex, 3u) - 1u) * 3u;
        RestirPtCount(duplicationBase, validCandidates);
        RestirPtCount(duplicationBase + 1u, duplicateCandidates);
        RestirPtCount(duplicationBase + 2u, seenCount);
        RestirPtCount(RESTIR_PT_COUNTER_ZERO2 + 61u + min(vertex, 3u) - 1u, waveRepeats);
        RestirPtCount(zeroBase + 0u, zeroLow.x);
        RestirPtCount(zeroBase + 1u, zeroLow.y);
        RestirPtCount(zeroBase + 2u, zeroLow.z);
        RestirPtCount(zeroBase + 3u, zeroHigh.x);
        RestirPtCount(zeroBase + 4u, zeroHigh.y);
        RestirPtCount(zeroBase + 5u, zeroHigh.z);
        g_restirPtZeroBits |= RESTIR_PT_ZERO_BIT_EVENT;

        if(!selected)
        {
            // Every candidate out of range (or an invalid entry): nothing in reach. Otherwise some in range, all zero.
            const bool inRange = zeroLow.z + zeroHigh.x + zeroHigh.y + zeroHigh.z != 0u;
            g_restirPtZeroBits |= inRange ? RESTIR_PT_ZERO_BIT_IN_RANGE : RESTIR_PT_ZERO_BIT_RANGE;
            RestirPtCountOutcome(zeroBase + 6u, 5u, inRange ? 2u : 1u);
        }
    }

    if(!selected)
    {
        lightIndex = 0xFFFFFFFFu;
        return float3(0.0f, 0.0f, 0.0f);
    }

#if defined(RESTIR_PT_VISIBILITY_LAST)
    // Unshadowed: the caller traces the ray and applies its glass tint.
    const bool visible = true;
    parts.distance = selectedSample.distance;
#if defined(PATH_TRACE_TRANSMISSION)
    const float3 restirPtShadowTint = float3(1.0f, 1.0f, 1.0f);
#endif
#else
    uint rays = 0u;
    const bool visible = PathTraceSurfaceVisible(position, surface, selectedSample.direction, selectedSample.distance,
        rays);
    shadowRays += rays;
#if defined(PATH_TRACE_TRANSMISSION)
    const float3 restirPtShadowTint = g_pathTraceShadowTint;
#endif
#endif

    if(zeroDiagnostics)
    {
        g_restirPtZeroBits |= visible ? 0u : RESTIR_PT_ZERO_BIT_OCCLUDED;
        RestirPtCountOutcome(zeroBase + 6u, 5u, visible ? 4u : 3u);
        RestirPtCount(zeroBase + 11u, visible ? 0u : zeroHigh.z);
    }

    if(!visible)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

#if defined(RESTIR_PT_CHEAP_NEE_RANKING)
    // Cheap ranking: the selected candidate's full value (the small-light path already holds it, from full targets).
#if defined(RESTIR_PT_SMALL_LIGHTS)
    if(!smallLights)
#endif
    {
#if defined(RESTIR_PT_UNFUSED_BSDF)
        selectedValue = RestirPtUnshadowedPrepared(surface, bsdfPrepared, selectedSample, selectedDiffuse);
#else
        selectedValue = RestirPtUnshadowedWithBsdfPrepared(surface, bsdfPrepared, selectedSample, selectedDiffuse,
            selectedBsdfCos);
#endif

        if(!all(isfinite(selectedValue)) || !all(isfinite(selectedDiffuse)))
        {
            lightIndex = 0xFFFFFFFFu;
            return float3(0.0f, 0.0f, 0.0f);
        }
    }
#endif

#if defined(RESTIR_PT_MERGED_ENVIRONMENT)
    // The environment's sample: the separate stream's parts (RestirPtSingleLightNee) and integrand f cos L V m / pdf_env,
    // with the RIS in its weight (W_RIS pdf_env).
    if(g_restirPtNeeEnvironment)
    {
        const float environmentPdf = selectedSourcePdf;
        const float mis = RestirPtBalanceHeuristic(environmentPdf, PathTracePdf(surface, selectedSample.direction));
        const float scale = mis / environmentPdf;
        sourceWeight = weightSum / selectedTarget * environmentPdf;
        diffuse = selectedDiffuse * scale;
        parts.direction = selectedSample.direction;
#if defined(RESTIR_PT_UNFUSED_BSDF)
        float3 environmentBsdfDiffuse;
        parts.bsdfCos = RestirPtBsdfCos(surface, selectedSample.direction, environmentBsdfDiffuse);
#else
        parts.bsdfCos = selectedBsdfCos;
#endif
        parts.lightPdf = environmentPdf;
        parts.mis = mis;
        parts.lightTerm = selectedSample.radiance / environmentPdf;
#if defined(PATH_TRACE_TRANSMISSION)
        diffuse *= restirPtShadowTint;
        parts.lightTerm *= restirPtShadowTint;
        return selectedValue * scale * restirPtShadowTint;
#else
        return selectedValue * scale;
#endif
    }
#endif

    // W_RIS = (1 / p_hat(y)) (1 / M) sum_c p_hat(c) / p_tile(c) (specification section 4.2).
    const float risWeight = weightSum / selectedTarget;
    const float inverseSourcePdf = 1.0f / selectedSourcePdf;
    sourceWeight = risWeight * selectedSourcePdf;
    diffuse = selectedDiffuse * inverseSourcePdf;
    parts.direction = selectedSample.direction;
#if defined(RESTIR_PT_UNFUSED_BSDF)
    float3 bsdfDiffuse;
    parts.bsdfCos = RestirPtBsdfCos(surface, selectedSample.direction, bsdfDiffuse);
#else
    parts.bsdfCos = selectedBsdfCos;
#endif
    parts.lightTerm = selectedSample.radiance * inverseSourcePdf;
    parts.incident = selectedSample.radiance;
    parts.inverseSourcePdf = inverseSourcePdf;
    parts.tableLight = selectedTable;
#if defined(PATH_TRACE_TRANSMISSION)
    // P-03: the light crossed opted-in glass (PathTraceVisible's tint).
    diffuse *= restirPtShadowTint;
    parts.lightTerm *= restirPtShadowTint;
    parts.incident *= restirPtShadowTint;
    return selectedValue * inverseSourcePdf * restirPtShadowTint;
#else
    return selectedValue * inverseSourcePdf;
#endif
}

// M5.6 B4a: environment sampling in ReSTIR PT (the shared PathTraceSampleEnvironment's algorithm), with
//   restirPtDiagnosticFlags bit 6 (ENGINE_RESTIR_PT_ENV_SEARCH=8ary): an 8-ary search that returns exactly the binary
//     search's index (the first entry above the random number, else the last), in about log8 instead of log2 dependent
//     steps: same samples, bit for bit;
//   bits 2-5 (ENGINE_RESTIR_PT_DIAG_ENV, diagnostic only, biased: timing attribution): 2 no CDF search (direct index),
//     3 no density lookup (constant), 4 no texture fetch (constant radiance), 5 no shadow ray for environment samples.
static const uint RESTIR_PT_DIAG_ENV_NO_SEARCH = 4u;
static const uint RESTIR_PT_DIAG_ENV_NO_PDF = 8u;
static const uint RESTIR_PT_DIAG_ENV_NO_TEXTURE = 16u;
static const uint RESTIR_PT_DIAG_ENV_NO_SHADOW = 32u;
static const uint RESTIR_PT_ENV_SEARCH_8ARY = 64u;
// Set around an environment NEE sample (bit 5 only).
static bool g_restirPtSkipVisibility = false;

// PathTraceSampleCDF's result (binary search: first index i < count - 1 with randomValue < cdf[offset + i], else
// count - 1) with up to 7 independent probes per step. The CDF is non-decreasing, so each probe narrows the same
// interval the binary search would: identical index.
uint RestirPtSampleCDF8(StructuredBuffer<float> cdf, uint offset, uint count, float randomValue)
{
    uint low = 0u;
    uint high = count - 1u;

    [loop]
    while(low < high)
    {
        const uint span = high - low;
        uint probes[7];
        bool above[7];

        [unroll]
        for(uint index = 0u; index < 7u; ++index)
        {
            probes[index] = low + (span * (index + 1u)) / 8u;
            above[index] = probes[index] < high && randomValue < cdf[offset + probes[index]];
        }

        uint newLow = low;
        uint newHigh = high;
        bool found = false;

        [unroll]
        for(uint index = 0u; index < 7u; ++index)
        {
            if(!found && probes[index] < high)
            {
                if(above[index])
                {
                    newHigh = probes[index];
                    found = true;
                }
                else
                {
                    newLow = probes[index] + 1u;
                }
            }
        }

        // span < 8 can repeat probes at low: always make progress (one binary step).
        if(newLow == low && newHigh == high)
        {
            const uint middle = low + span / 2u;

            if(randomValue < cdf[offset + middle])
            {
                newHigh = middle;
            }
            else
            {
                newLow = middle + 1u;
            }
        }

        low = newLow;
        high = newHigh;
    }

    return low;
}

PathTraceLightSample RestirPtSampleEnvironment(PathTraceEnvironment environment, float4 random)
{
#if !defined(RESTIR_PT_ENV_DIAGNOSTICS)
    // RT perf round 10 (code-size trim): the shared sampler alone; the 8-ary search and the timing-attribution variants
    // below compile only with ENGINE_RESTIR_PT_ENV_SEARCH or ENGINE_RESTIR_PT_DIAG_ENV set (ShaderCompiler define
    // RESTIR_PT_ENV_DIAGNOSTICS).
    return PathTraceSampleEnvironment(environment, environmentSampler, random);
#else
    const uint flags = restirPtDiagnosticFlags;

    if((flags & (RESTIR_PT_DIAG_ENV_NO_SEARCH | RESTIR_PT_DIAG_ENV_NO_PDF | RESTIR_PT_DIAG_ENV_NO_TEXTURE |
        RESTIR_PT_ENV_SEARCH_8ARY)) == 0u)
    {
        return PathTraceSampleEnvironment(environment, environmentSampler, random);
    }

    PathTraceLightSample result;
    result.valid = false;
    result.direction = float3(0.0f, 1.0f, 0.0f);
    result.distance = PATH_TRACE_DISTANT_LIGHT_DISTANCE;
    result.radiance = float3(0.0f, 0.0f, 0.0f);
    result.pdf = 0.0f;
    result.misDensity = 0.0f;

    if(!PathTraceEnvironmentSamplingEnabled(environment))
    {
        return result;
    }

    StructuredBuffer<float> rows = ResourceDescriptorHeap[environment.marginalCDFIndex];
    StructuredBuffer<float> columns = ResourceDescriptorHeap[environment.conditionalCDFIndex];
    uint row;
    uint column;

    if((flags & RESTIR_PT_DIAG_ENV_NO_SEARCH) != 0u)
    {
        row = min(uint(random.x * float(environment.height)), environment.height - 1u);
        column = min(uint(random.y * float(environment.width)), environment.width - 1u);
    }
    else if((flags & RESTIR_PT_ENV_SEARCH_8ARY) != 0u)
    {
        row = RestirPtSampleCDF8(rows, 0u, environment.height, random.x);
        column = RestirPtSampleCDF8(columns, row * environment.width, environment.width, random.y);
    }
    else
    {
        row = PathTraceSampleCDF(rows, 0u, environment.height, random.x);
        column = PathTraceSampleCDF(columns, row * environment.width, environment.width, random.y);
    }

    // As PathTraceSampleEnvironment: uniform in longitude and in cos(theta) inside the cell.
    const float u = (float(column) + random.z) / float(environment.width);
    const float cosTheta = lerp(cos(PI * float(row) / float(environment.height)),
        cos(PI * float(row + 1u) / float(environment.height)), random.w);
    const float v = acos(clamp(cosTheta, -1.0f, 1.0f)) / PI;
    result.direction = normalize(EquirectangularUVToDirection(float2(u, v)));
    result.pdf = (flags & RESTIR_PT_DIAG_ENV_NO_PDF) != 0u ? 1.0f / (4.0f * PI) :
        PathTraceEnvironmentPdf(environment, result.direction);
    result.radiance = (flags & RESTIR_PT_DIAG_ENV_NO_TEXTURE) != 0u ? float3(1.0f, 1.0f, 1.0f) :
        PathTraceEnvironmentRadiance(environment, environmentSampler, result.direction);
    result.valid = result.pdf > 0.0f && isfinite(result.pdf);
    return result;
#endif
}

// One delta (table directional) or MIS-weighted (sun, environment) light sample: f_all cos Li V m / pdf.
// Physical sky S5B: cloudShadow (the sun's SkyFrameCloudShadow at this vertex, 1 for other lights) multiplies the value as the
// shadow ray's visibility does. Like visibility it is not part of the light term (parts.lightTerm): a shift evaluates it at its
// own vertex.
float3 RestirPtSingleLightNee(PathTraceSurface surface, float3 position, PathTraceLightSample lightSample,
    inout uint shadowRays, out float3 diffuse, out RestirPtNeeParts parts, float cloudShadow)
{
    float3 unshadowedDiffuse;
#if defined(RESTIR_PT_UNFUSED_BSDF)
    const float3 value = RestirPtUnshadowed(surface, lightSample, unshadowedDiffuse);
#else
    float3 unshadowedBsdfCos;
    const float3 value = RestirPtUnshadowedWithBsdf(surface, lightSample, unshadowedDiffuse, unshadowedBsdfCos);
#endif
    diffuse = float3(0.0f, 0.0f, 0.0f);
    parts = RestirPtNoNeeParts();
    g_restirPtNeeOutcome = 0u;

    if(!any(value > 0.0f))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float weight = 1.0f;
    // M5.6 B3a: the BSDF density toward the light, evaluated once (also the MIS weight's below).
    const float bsdfPdf = lightSample.pdf > 0.0f ? PathTracePdf(surface, lightSample.direction) : 0.0f;

    if(lightSample.pdf > 0.0f)
    {
        weight = RestirPtBalanceHeuristic(lightSample.pdf, bsdfPdf) / lightSample.pdf;
    }

    uint rays = 0u;
#if defined(PATH_TRACE_TRANSMISSION)
    g_pathTraceShadowTint = float3(1.0f, 1.0f, 1.0f);
#endif
#if defined(RESTIR_PT_VISIBILITY_LAST)
    // Unshadowed: the caller traces the ray and applies its glass tint (1 here).
    const bool visible = true;
#else
    const bool visible = g_restirPtSkipVisibility || PathTraceSurfaceVisible(position, surface, lightSample.direction,
        lightSample.distance, rays);
#endif
    shadowRays += rays;
    g_restirPtNeeOutcome = visible ? 2u : 1u;

    if(!visible)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    diffuse = unshadowedDiffuse * (weight * cloudShadow);
    parts.direction = lightSample.direction;
    parts.distance = lightSample.distance;
#if defined(RESTIR_PT_UNFUSED_BSDF)
    float3 bsdfDiffuse;
    parts.bsdfCos = RestirPtBsdfCos(surface, lightSample.direction, bsdfDiffuse);
#else
    parts.bsdfCos = unshadowedBsdfCos;
#endif
    parts.lightPdf = lightSample.pdf;
    // weight = m / pdf for MIS-weighted samples, 1 for delta lights: lightTerm = Li / pdf (or Li), mis = m.
    parts.mis = lightSample.pdf > 0.0f ? RestirPtBalanceHeuristic(lightSample.pdf, bsdfPdf) : 1.0f;
    parts.lightTerm = lightSample.pdf > 0.0f ? lightSample.radiance / lightSample.pdf : lightSample.radiance;
#if defined(PATH_TRACE_TRANSMISSION)
    // P-03: the light crossed opted-in glass (PathTraceVisible's tint; 1 when visibility was skipped).
    diffuse *= g_pathTraceShadowTint;
    parts.lightTerm *= g_pathTraceShadowTint;
    return value * (weight * cloudShadow) * g_pathTraceShadowTint;
#else
    return value * (weight * cloudShadow);
#endif
}

// RT perf round 5: Russian roulette of the sun and environment NEE streams (experimental, off by default: the ShaderCompiler
// define RTPERF_DISTANT_ROULETTE, ENGINE_RTPERF_DISTANT_ROULETTE=1; it measured slower on every scene, 1.4 ms on NeonCity
// lane by lane and 3.9 ms with a wave-coherent decision, though unbiased within the 512-frame noise). At each vertex a
// stream runs with probability p = clamp(E / (E + E_local), p_min, 1), and its candidate carries p in its survival (its
// initial density, as the path's own roulette does), so its weight is divided by p: unbiased for any p > 0. E is the stream's
// unshadowed estimate for a white Lambertian surface (the sun: its irradiance times n . l / pi; the environment: its average
// radiance); E_local is the table lights' RIS weight sum at the vertex (g_restirPtTableLocalEstimate). A dim moon or night
// sky beside local lights runs rarely; the daytime sun always does. Shifts never re-run these streams' sampling (they
// rebuild the selected light sample from the stored direction), and the balance-heuristic weights against BSDF-sampled
// escapes keep their densities: each technique stays unbiased for its own weighted part, so the weights still sum to one.
// p_min: restirPtDiagnosticFlags bits 24-30 in percent (ENGINE_RTPERF_DISTANT_PMIN, 0 means 10%).
static const uint RESTIR_PT_DIMENSION_SUN_ROULETTE = 10u;
static const uint RESTIR_PT_DIMENSION_ENVIRONMENT_ROULETTE = 11u;

float RestirPtDistantProbability(float streamEstimate, float localEstimate)
{
    const uint percent = (restirPtDiagnosticFlags >> 24) & 127u;
    const float minimum = percent != 0u ? min(float(percent) * 0.01f, 1.0f) : 0.1f;

    if(!(localEstimate > 0.0f) || !isfinite(localEstimate))
    {
        return 1.0f;
    }

    const float estimate = isfinite(streamEstimate) ? max(streamEstimate, 0.0f) : 0.0f;
    return clamp(estimate / (estimate + localEstimate), minimum, 1.0f);
}

// The environment's average radiance (its last mip): one fetch per wave, once per path tree (the same value for every lane).
float RestirPtEnvironmentAverageLuminance(PathTraceEnvironment environment)
{
    float luminance = 0.0f;

    if(WaveIsFirstLane())
    {
        Texture2D<float4> texture = ResourceDescriptorHeap[environment.textureIndex];
        luminance = PathTraceLuminance(texture.SampleLevel(environmentSampler, float2(0.5f, 0.5f), 16.0f).rgb);
    }

    luminance = WaveReadLaneFirst(luminance);
    return isfinite(luminance) ? max(luminance, 0.0f) : 0.0f;
}

// Counters builds (ENGINE_RESTIR_PT_COUNTERS=1): per stream (0 sun, 1 environment) at RESTIR_PT_COUNTER_ROULETTE + 12 stream:
// vertices where the stream has energy, those it ran at, the sum of p in 1/64 units (a short window keeps it in 32 bits),
// and E / E_local in decades
// (log10 below -4, -4..-3, .., 0..1, 1..2, at least 2, and E_local = 0): 9 bins, 12 words per stream.
// The counter buffer's last 24 words (ReSTIRPTPass::CounterCount = 14384 + 32).
static const uint RESTIR_PT_COUNTER_ROULETTE = 14384u + 32u - 24u;

void RestirPtCountDistantRoulette(uint stream, bool eligible, bool runs, float probability, float estimate,
    float localEstimate)
{
    const uint base = RESTIR_PT_COUNTER_ROULETTE + 12u * stream;
    RestirPtCount(base, eligible ? 1u : 0u);
    RestirPtCount(base + 1u, eligible && runs ? 1u : 0u);
    RestirPtCount(base + 2u, eligible ? uint(round(saturate(probability) * 64.0f)) : 0u);
    const float ratio = localEstimate > 0.0f ? estimate / localEstimate : 0.0f;
    const float decade = ratio > 0.0f ? log10(ratio) : -10.0f;
    const uint bin = !(localEstimate > 0.0f) ? 8u : decade < -4.0f ? 0u : decade >= 2.0f ? 7u : uint(clamp(floor(decade) + 5.0f,
        1.0f, 6.0f));

    for(uint index = 0u; index < 9u; ++index)
    {
        RestirPtCount(base + 3u + index, eligible && bin == index ? 1u : 0u);
    }
}

// BSDF-sampled escape radiance with balance-heuristic weights against the sun and environment light samples.
// Physical sky S5B: the sun through the clouds' shadow at origin, the vertex the escape leaves (as the reference path tracer's
// miss and the sun's NEE); a shift passes its own vertex. A delta continuation (a mirror) sees the reference's delta miss:
// the sky-view map or HDRI background, the display-limited sun disk, the stars and moon, and the clouds over them.
float3 RestirPtEscapeRadiance(float3 origin, float3 direction, bool previousDelta, float previousPdfAll)
{
    if(previousDelta)
    {
        return PathTraceMissRadiance(origin, direction, true, 0.0f, false);
    }

    const PathTraceEnvironment environment = PathTraceFrameEnvironment();
    const PathTraceSun sun = PathTraceFrameSun();
    const float3 environmentRadiance = PathTraceEnvironmentRadiance(environment, environmentSampler, direction);
    const float3 sunRadiance = PathTraceSunRadiance(sun, direction) * SkyFrameCloudShadow(skyFrameInfoIndex, origin);

    const float environmentWeight = PathTraceEnvironmentSamplingEnabled(environment) ?
        RestirPtBalanceHeuristic(previousPdfAll, PathTraceEnvironmentPdf(environment, direction)) : 1.0f;
    const float sunWeight = RestirPtBalanceHeuristic(previousPdfAll, PathTraceSunPdf(sun, direction));
    return environmentRadiance * environmentWeight + sunRadiance * sunWeight;
}

// -----------------------------------------------------------------------------
// The path tree
// -----------------------------------------------------------------------------

struct RestirPtTreeResult
{
    RestirPtStream stream;
    uint continuationRays;
    uint shadowRays;
    // x1's continuation, for the denoisers' hit distances (as the production extraction): its length (HALF_MAXIMUM on a
    // miss, negative without one) and whether it took the GGX or delta lobe.
    float primaryHitDistance;
    bool primarySpecular;
    // Gate validity indicator (RESTIR_PT_COUNTER_CLAMP_WOULD_ENGAGE): vertices j >= 2 whose NEE sum, or whose escape, would
    // exceed the production path tracer's absolute indirect clamp (its throughput divided by roulette survival, as there).
    uint wouldClamp;
    // Wavefront: K2 stopped before its rays and queued them, with the path's state, for x2 trace and x3 shade.
    bool deferred;
};

#if defined(RESTIR_PT_VISIBILITY_LAST)
// One NEE sample waiting for its shadow ray: the value it adds to the stream if the light is visible (already weighted).
struct RestirPtPendingNee
{
    // 0: no sample.
    float distance;
    float3 direction;
    float3 value;
};

// The directional table lights' pending values (at most 8, usually none; the sun and the table lights' sample stay in registers)
// wait in the pixel's GI sample planes 0-2, which hold nothing until the path ends. Group memory for them cut the kernel's warps
// in flight by a third. Shared-exponent RGB, 9 bits a channel, rounded to nearest.
uint RestirPtPackPending(float3 value)
{
    const float largest = min(max(value.r, max(value.g, value.b)), 65408.0f);

    if(!(largest > 0.0f))
    {
        return 0u;
    }

    int exponent = max(-16, int(floor(log2(largest)))) + 16;
    float scale = exp2(float(exponent - 24));
    // Rounding up to 512 needs the next exponent.
    if(floor(largest / scale + 0.5f) >= 512.0f)
    {
        ++exponent;
        scale *= 2.0f;
    }

    const uint3 mantissa = uint3(clamp(floor(value / scale + 0.5f), 0.0f, 511.0f));
    return mantissa.r | (mantissa.g << 9u) | (mantissa.b << 18u) | (uint(exponent) << 27u);
}

float3 RestirPtUnpackPending(uint packed)
{
    return float3(packed & 511u, (packed >> 9u) & 511u, (packed >> 18u) & 511u) * exp2(float(int(packed >> 27u) - 24));
}

uint RestirPtPendingAddress(uint2 pixel, uint index)
{
    return PathTraceSplitDirectRadianceAddress(pixel, index / 3u) + 4u * (index % 3u);
}

RestirPtPendingNee RestirPtNoPendingNee()
{
    return (RestirPtPendingNee)0;
}

// The weighted value RestirPtStreamCandidate would add for this candidate, zero where it would add nothing.
float3 RestirPtWeightedValue(RestirPtCandidate candidate, out float weight)
{
    weight = 0.0f;

    if(!RestirPtCandidateInImage(candidate) || !(PathTraceLuminance(candidate.contribution) > 0.0f) ||
        !all(isfinite(candidate.contribution)) || !(candidate.survival > 0.0f) || !(candidate.sourceWeight > 0.0f) ||
        !isfinite(candidate.sourceWeight))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    weight = candidate.sourceWeight / candidate.survival;
    return candidate.contribution * weight;
}

RestirPtPendingNee RestirPtMakePendingNee(RestirPtCandidate candidate, float3 direction, float distance)
{
    RestirPtPendingNee pending = RestirPtNoPendingNee();
    float weight;
    pending.value = RestirPtWeightedValue(candidate, weight);
    pending.distance = weight > 0.0f ? distance : 0.0f;
    pending.direction = direction;
    return pending;
}

// Adds an already weighted value to the stream's sums (RestirPtStreamCandidate's sums).
void RestirPtAddToStream(inout RestirPtStream stream, float3 value, float3 diffuse)
{
    const float scale = RestirPtIndirectLimitScale(value);
    value *= scale;
    diffuse *= scale;
    stream.sum += value;
    stream.diffuseSum += diffuse;
#if defined(RESTIR_PT_HYBRID_GI)
    if(g_restirPtGiCollect)
    {
        g_restirPtGiSum += value;
        g_restirPtGiDiffuseSum += diffuse;
    }
#endif
}
#endif

// The diffuse part, per channel, of x1's sampled lobe weight: carried by every deeper candidate (production convention).
float3 RestirPtDiffuseShare(RestirPtLobeSample lobeSample)
{
    return select(lobeSample.weight > 0.0f, saturate(lobeSample.diffuseWeight / max(lobeSample.weight, 1.0e-30f)), 0.0f);
}

// -----------------------------------------------------------------------------
// M5.1-4 reconnection data (specification sections 4.7 and 7.1)
// -----------------------------------------------------------------------------

struct RestirPtHitIdentity
{
    uint instance;
    uint primitive;
    float2 barycentrics;
};

// PathTraceTraceRadianceInline (PathTraceReference.hlsl) with the committed hit's TLAS InstanceID, primitive and
// barycentrics (B's own copy: the production function is unchanged).

#if defined(PATH_TRACE_TRANSMISSION)
// P-03 phase 3: the transmittance of the opted-in glass the last RestirPtTraceInline passed without admitting it (1 when it
// admitted glass or passed none): every crossing in front of the committed hit, each a face as shadow rays count it
// (PathTraceGlassShadowTint).
static float3 g_restirPtPassedGlassTint = float3(1.0f, 1.0f, 1.0f);
#endif

// evaluate (a literal): false in the bounce split's K1, which needs only the hit's identity and distance (payload.hitDistance); K2
// evaluates the hit (RestirPtRebuildHit).
void RestirPtTraceInline(RayDesc ray, inout PathTracePayload payload, out RestirPtHitIdentity identity, bool evaluate)
{
    identity = (RestirPtHitIdentity)0;
    RayQuery<RAY_FLAG_NONE | PTS_RQ_SKIP_PROCEDURAL> query;
    RESTIR_PT_TRACE_INLINE(query, RAY_FLAG_NONE | PATH_TRACE_OMM_RAY_FLAGS, ray);

#if defined(PATH_TRACE_TRANSMISSION)
    // One accumulator: the tints of glass candidates in front of the hit committed when they are met. A later, closer
    // committed hit could leave some of them behind it; then the segment is left untinted (never tinted by glass behind).
    float3 passedTint = float3(1.0f, 1.0f, 1.0f);
    float farthestGlass = 0.0f;

    while(query.Proceed())
    {
        if(query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
        {
            continue;
        }

        if(MaterialAlphaTestCandidate(instanceDataIndex, materialBufferIndex, query.CandidateInstanceID(),
            CANDIDATE_TRIANGLE_INDEX(query), query.CandidateTriangleBarycentrics(), false, query.CandidateTriangleRayT(),
            (float3x3)query.CandidateObjectToWorld3x4()))
        {
            query.CommitNonOpaqueTriangleHit();
            continue;
        }

        float3 glassTint;

        if(!g_pathTraceAdmitGlass && PathTraceGlassShadowTint(query.CandidateInstanceID(), CANDIDATE_TRIANGLE_INDEX(query),
            glassTint))
        {
            const float t = query.CandidateTriangleRayT();
            const float committed = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() : ray.TMax;

            if(t < committed)
            {
                passedTint *= glassTint;
                farthestGlass = max(farthestGlass, t);
            }
        }
    }

    const float committedT = query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() : ray.TMax;
    g_restirPtPassedGlassTint = farthestGlass < committedT ? passedTint : float3(1.0f, 1.0f, 1.0f);
#else
    MATERIAL_ALPHA_TEST_PROCEED(query, instanceDataIndex, materialBufferIndex)
#endif

    if(query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        identity.instance = query.CommittedInstanceID();
        identity.primitive = COMMITTED_TRIANGLE_INDEX(query);
        identity.barycentrics = query.CommittedTriangleBarycentrics();
        payload.hitDistance = query.CommittedRayT();

        if(evaluate)
        {
#define PATH_TRACE_HIT_INSTANCE_ID query.CommittedInstanceID()
#define PATH_TRACE_HIT_PRIMITIVE_INDEX COMMITTED_TRIANGLE_INDEX(query)
#define PATH_TRACE_HIT_BARYCENTRICS query.CommittedTriangleBarycentrics()
#define PATH_TRACE_HIT_WORLD_TO_OBJECT query.CommittedWorldToObject3x4()
#define PATH_TRACE_HIT_OBJECT_TO_WORLD query.CommittedObjectToWorld3x4()
#define PATH_TRACE_HIT_WORLD_RAY_DIRECTION query.WorldRayDirection()
#define PATH_TRACE_HIT_T query.CommittedRayT()
#include "../PathTraceClosestHitBody.hlsli"
#undef PATH_TRACE_HIT_INSTANCE_ID
#undef PATH_TRACE_HIT_PRIMITIVE_INDEX
#undef PATH_TRACE_HIT_BARYCENTRICS
#undef PATH_TRACE_HIT_WORLD_TO_OBJECT
#undef PATH_TRACE_HIT_OBJECT_TO_WORLD
#undef PATH_TRACE_HIT_WORLD_RAY_DIRECTION
#undef PATH_TRACE_HIT_T
        }
    }
    else
    {
        payload.hitDistance = -1.0f;
        identity = (RestirPtHitIdentity)0;
    }
}

// The reconnection's vertex-to-vertex direction omega' and distance d from y_(k-1) to x_k. Capture and every shift call this
// one function, so omega' is the same to the last bit given the same positions (T-2.1 round 5: two algebraically equal
// spellings differed in the last bit for about 40% of reconnections, which grazing evaluations amplified to 1-8%).
float3 RestirPtReconnectionDirection(float3 previousPosition, float3 vertexPosition, out float distance)
{
    const float3 offset = vertexPosition - previousPosition;
    distance = length(offset);
    return distance > 0.0f ? offset / distance : float3(0.0f, 0.0f, 0.0f);
}

// A stored vertex's world position (instance, primitive, barycentrics), from the per-instance transforms.
bool RestirPtVertexPosition(uint instanceID, uint primitive, float2 storedBarycentrics, out float3 position)
{
    position = float3(0.0f, 0.0f, 0.0f);

    if(instanceID >= restirPtTransformCount)
    {
        return false;
    }

    StructuredBuffer<RayTracingInstanceData> rebuildInstances = ResourceDescriptorHeap[instanceDataIndex];
    const RayTracingInstanceData rebuildInstance = rebuildInstances[instanceID];
    ByteAddressBuffer rebuildVertices = ResourceDescriptorHeap[NonUniformResourceIndex(rebuildInstance.vertexBufferIndex)];
    const uint3 rebuildIndices = PathTraceTriangleIndices(rebuildInstance, primitive);
    const float3 weights = float3(1.0f - storedBarycentrics.x - storedBarycentrics.y, storedBarycentrics.x,
        storedBarycentrics.y);
    const float3 objectPosition =
        PathTraceLoadPosition(rebuildVertices, rebuildIndices.x, rebuildInstance.vertexStride) * weights.x +
        PathTraceLoadPosition(rebuildVertices, rebuildIndices.y, rebuildInstance.vertexStride) * weights.y +
        PathTraceLoadPosition(rebuildVertices, rebuildIndices.z, rebuildInstance.vertexStride) * weights.z;
    position = mul(RestirPtLoadInstanceTransform(instanceID).objectToWorld, float4(objectPosition, 1.0f));
    return true;
}

// Rebuilds a stored vertex (instance, primitive, barycentrics) without tracing, from the per-instance transforms: its world
// position and the payload the closest-hit body computes for a ray from origin (M5.2 prerequisite).
bool RestirPtRebuildVertex(uint instanceID, uint primitive, float2 storedBarycentrics, float3 origin, out float3 position,
    out PathTracePayload payload)
{
    payload = (PathTracePayload)0;
    payload.hitDistance = -1.0f;

    if(!RestirPtVertexPosition(instanceID, primitive, storedBarycentrics, position))
    {
        return false;
    }

    const RestirPtInstanceTransform transform = RestirPtLoadInstanceTransform(instanceID);
    const float3 offset = position - origin;
    const float distance = length(offset);

    if(!(distance > 0.0f))
    {
        return false;
    }

    const float3 rebuildDirection = offset / distance;

    {
#define PATH_TRACE_HIT_INSTANCE_ID instanceID
#define PATH_TRACE_HIT_PRIMITIVE_INDEX primitive
#define PATH_TRACE_HIT_BARYCENTRICS storedBarycentrics
#define PATH_TRACE_HIT_WORLD_TO_OBJECT transform.worldToObject
#define PATH_TRACE_HIT_OBJECT_TO_WORLD transform.objectToWorld
#define PATH_TRACE_HIT_WORLD_RAY_DIRECTION rebuildDirection
#define PATH_TRACE_HIT_T distance
#include "../PathTraceClosestHitBody.hlsli"
#undef PATH_TRACE_HIT_INSTANCE_ID
#undef PATH_TRACE_HIT_PRIMITIVE_INDEX
#undef PATH_TRACE_HIT_BARYCENTRICS
#undef PATH_TRACE_HIT_WORLD_TO_OBJECT
#undef PATH_TRACE_HIT_OBJECT_TO_WORLD
#undef PATH_TRACE_HIT_WORLD_RAY_DIRECTION
#undef PATH_TRACE_HIT_T
    }

    return true;
}

#if defined(RESTIR_PT_HYBRID_GI)
// The bounce split (R-41): what K1 (x1: one lobe sample and one ray) hands K2 (x2 onward) for a pixel whose ray hit. It waits in
// the pixel's GI sample planes (48 B), which K2 reads before it writes the pixel's GI sample.
struct RestirPtHandoff
{
    bool valid;
    RestirPtHitIdentity identity;
    // x1's ray, and where along it x2 lies.
    float3 direction;
    float hitDistance;
    // x1's lobe weight and the glass its ray passed, x1's diffuse share, and x1's roulette survival.
    float3 throughput;
    float3 diffuseShare;
    float survival;
    // x1's mixture density toward x2 (0 for a delta lobe), and the GI sample's density (0: no GI sample).
    float pdfAll;
    float giPdf;
    // The normalized diffuse hit distance extraction writes (PathTraceExtractionNormalizedHitDistance).
    float normalizedHitDistance;
    uint lobe;
    bool nonDelta;
    bool reliefBlocked;
    // The secondary parallax march's condition (RestirPtTraceContinuation).
    bool sharp;
    // Memory phase D: the GGX alpha x1's lobe adds to the continuation's ray cone (PathTraceConeAlpha, a multiple of 1/31).
    float coneAlpha;
};

// A half rounded to nearest (f32tof16 rounds toward zero, which darkens).
uint RestirPtPackHalf(float value)
{
    return f32tof16(min(value * (1.0f + 1.0f / 4096.0f), PATH_TRACE_HALF_MAXIMUM));
}

void RestirPtStoreHandoff(uint2 pixel, RestirPtHandoff handoff)
{
    RWByteAddressBuffer records = ResourceDescriptorHeap[hybridGiSampleIndex];
    // The cone alpha's 5 bits: its low 3 in the flags' top bits, its high 2 above the diffuse share.
    const uint coneAlpha = min(uint(round(saturate(handoff.coneAlpha) * 31.0f)), 31u);
    const uint flags = (handoff.lobe & 3u) | (handoff.nonDelta ? 4u : 0u) | (handoff.reliefBlocked ? 8u : 0u) |
        (handoff.sharp ? 16u : 0u) | ((coneAlpha & 7u) << 5u);
    const float2 direction = RestirPtOctEncode(handoff.direction);
    const uint3 share = uint3(round(saturate(handoff.diffuseShare) * 1023.0f));
    records.Store3(PathTraceSplitDirectRadianceAddress(pixel, 0u), uint3(handoff.identity.instance | (flags << 24u),
        handoff.identity.primitive, asuint(handoff.identity.barycentrics.x)));
    records.Store3(PathTraceSplitDirectRadianceAddress(pixel, 1u), uint3(asuint(handoff.identity.barycentrics.y),
        asuint(direction)));
    records.Store3(PathTraceSplitDirectRadianceAddress(pixel, 2u), uint3(RestirPtPackHalf(handoff.throughput.r) |
        (RestirPtPackHalf(handoff.throughput.g) << 16u), RestirPtPackHalf(handoff.throughput.b) |
        (RestirPtPackHalf(handoff.normalizedHitDistance) << 16u), asuint(handoff.hitDistance)));
    records.Store3(PathTraceSplitDirectRadianceAddress(pixel, 3u), uint3(share.r | (share.g << 10u) | (share.b << 20u) |
        ((coneAlpha >> 3u) << 30u),
        RestirPtPackHalf(handoff.pdfAll) | (RestirPtPackHalf(handoff.survival) << 16u), asuint(handoff.giPdf)));
}

RestirPtHandoff RestirPtLoadHandoff(uint2 pixel)
{
    RWByteAddressBuffer records = ResourceDescriptorHeap[hybridGiSampleIndex];
    const uint3 plane0 = records.Load3(PathTraceSplitDirectRadianceAddress(pixel, 0u));
    const uint3 plane1 = records.Load3(PathTraceSplitDirectRadianceAddress(pixel, 1u));
    const uint3 plane2 = records.Load3(PathTraceSplitDirectRadianceAddress(pixel, 2u));
    const uint3 plane3 = records.Load3(PathTraceSplitDirectRadianceAddress(pixel, 3u));
    const uint flags = plane0.x >> 24u;
    RestirPtHandoff handoff;
    handoff.valid = true;
    handoff.identity.instance = plane0.x & 0xFFFFFFu;
    handoff.identity.primitive = plane0.y;
    handoff.identity.barycentrics = float2(asfloat(plane0.z), asfloat(plane1.x));
    handoff.direction = RestirPtOctDecode(asfloat(plane1.yz));
    handoff.throughput = float3(f16tof32(plane2.x), f16tof32(plane2.x >> 16u), f16tof32(plane2.y));
    handoff.normalizedHitDistance = f16tof32(plane2.y >> 16u);
    handoff.hitDistance = asfloat(plane2.z);
    handoff.diffuseShare = float3(plane3.x & 1023u, (plane3.x >> 10u) & 1023u, (plane3.x >> 20u) & 1023u) * (1.0f / 1023.0f);
    handoff.pdfAll = f16tof32(plane3.y);
    handoff.survival = f16tof32(plane3.y >> 16u);
    handoff.giPdf = asfloat(plane3.z);
    handoff.lobe = flags & 3u;
    handoff.nonDelta = (flags & 4u) != 0u;
    handoff.reliefBlocked = (flags & 8u) != 0u;
    handoff.sharp = (flags & 16u) != 0u;
    handoff.coneAlpha = float(((flags >> 5u) & 7u) | ((plane3.x >> 30u) << 3u)) * (1.0f / 31.0f);
    return handoff;
}

// x2 from K1's hand-off: its position and the payload the closest-hit body computes for x1's ray. False when its instance has no
// transform (then the path ends at x1).
bool RestirPtRebuildHit(RestirPtHandoff handoff, out float3 position, out PathTracePayload payload)
{
    payload = (PathTracePayload)0;
    payload.hitDistance = -1.0f;

    if(!RestirPtVertexPosition(handoff.identity.instance, handoff.identity.primitive, handoff.identity.barycentrics, position))
    {
        return false;
    }

    const RestirPtInstanceTransform transform = RestirPtLoadInstanceTransform(handoff.identity.instance);
    // Memory phase D: x1's continuation cone, as K1 sent it: the camera pixel's cone at x1 (x2 back along x1's ray), widened
    // by x1's lobe. It stays in g_pathTraceHitCone for the caller.
    g_pathTraceHitCone = RayConeScatter(PathTraceRasterPrimaryCone(position - handoff.direction * handoff.hitDistance), 0.0f,
        0.0f, handoff.coneAlpha);
#if defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
    g_restirPtSharpContinuation = handoff.sharp;
#endif
    {
#define PATH_TRACE_HIT_INSTANCE_ID handoff.identity.instance
#define PATH_TRACE_HIT_PRIMITIVE_INDEX handoff.identity.primitive
#define PATH_TRACE_HIT_BARYCENTRICS handoff.identity.barycentrics
#define PATH_TRACE_HIT_WORLD_TO_OBJECT transform.worldToObject
#define PATH_TRACE_HIT_OBJECT_TO_WORLD transform.objectToWorld
#define PATH_TRACE_HIT_WORLD_RAY_DIRECTION handoff.direction
#define PATH_TRACE_HIT_T handoff.hitDistance
#include "../PathTraceClosestHitBody.hlsli"
#undef PATH_TRACE_HIT_INSTANCE_ID
#undef PATH_TRACE_HIT_PRIMITIVE_INDEX
#undef PATH_TRACE_HIT_BARYCENTRICS
#undef PATH_TRACE_HIT_WORLD_TO_OBJECT
#undef PATH_TRACE_HIT_OBJECT_TO_WORLD
#undef PATH_TRACE_HIT_WORLD_RAY_DIRECTION
#undef PATH_TRACE_HIT_T
    }
#if defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
    g_restirPtSharpContinuation = false;
#endif

    return true;
}
#else
struct RestirPtHandoff
{
    bool valid;
};
#endif

// Criterion 1 (and the original's x_(k-1) test) on the sampled lobe: the cosine lobe counts as rough, a delta lobe never,
// the GGX lobe when its smallest alpha (perceptual roughness squared, as the BSDF uses; the base's narrower anisotropic
// axis or a rough coat, PathTraceGlossyMinimumAlpha) reaches alpha_min.
bool RestirPtLobeRough(PathTraceSurface surface, uint lobe)
{
    if(lobe == RESTIR_PT_LOBE_DELTA)
    {
        return false;
    }

    return lobe == RESTIR_PT_LOBE_COSINE || PathTraceGlossyMinimumAlpha(surface) >= restirPtReconnectionRoughness;
}

// A path continuation's trace (capture and every shift's replay): the hit runs the secondary parallax march only when the
// sampled lobe is sharp (not rough by RestirPtLobeRough), so capture and replay see the same surfaces.
void RestirPtTraceContinuation(RayDesc ray, inout PathTracePayload payload, out RestirPtHitIdentity identity,
    PathTraceSurface surface, uint lobe)
{
#if defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
    g_restirPtSharpContinuation = !RestirPtLobeRough(surface, lobe);
#endif
    RestirPtTraceInline(ray, payload, identity, true);
#if defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
    g_restirPtSharpContinuation = false;
#endif
}

// The original criteria's x_k test [P 14]: the material's roughness (GGX alpha) reaches alpha_min, never a delta surface.
// (A diffuse base does not make a sharp specular coat rough: x_k's BSDF, evaluated from a changed incoming direction, must
// be well conditioned, which is what the criterion is for. T-2.1 measured the alternative: J errors up to 217x.)
// M5.4 C4: Eq. 5 [P 7; S 2-5].
bool RestirPtFootprintCriteria()
{
    return (restirPtFlags & RESTIR_PT_FLAG_FOOTPRINT_CRITERIA) != 0u;
}

// Eq. 5's right-hand side for a path whose primary hit is `primary`, seen from `camera`: (c / 100) times the primary
// footprint R_pri^2 = |x0 - x1|^2 / (<n_x1, d_x1x0> / 4 pi) [P 7, Eq. 5; S 2, Eq. 6]. Each path uses its own camera and
// primary (a shift evaluates the destination's). No resolution term, as published.
float RestirPtFootprintThreshold(float3 camera, PathTraceRasterFirstVertex primary)
{
    const float3 offset = primary.position - camera;
    const float cosine = abs(dot(primary.surface.geometricNormal, primary.surface.view));
    return (RESTIR_PT_FOOTPRINT_C / 100.0f) * 4.0f * PI * dot(offset, offset) / max(cosine, 1.0e-6f);
}

// A footprint test, in multiplied form: the footprint 1 / (p G) reaches the threshold, p the marginal directional density
// (the MIS one [S 3]) and G = |cos| / d^2 at the receiving vertex. A zero density is an unbounded footprint (passes).
bool RestirPtFootprintPasses(float density, float cosine, float distance, float threshold)
{
    return density * cosine * threshold <= distance * distance;
}

// The inverse ray footprint at x_k [S 3, Eq. 20], (p_xk(omega_k) G(x_k -> x_(k-1)))^-1, for a BSDF-sampled omega_k: x_k seen
// from x_(k-1) (along omega'), previousCosine = |<n_(x_(k-1)), omega'>|. Footnote 6 [P 8]: skipped for a purely diffuse x_k
// (no specular lobe; the literal reading, M5.4 decision). Emissive x_k and light-sampled omega_k never call it.
bool RestirPtInverseFootprintPasses(PathTraceSurface vertexSurface, float3 outgoing, float previousCosine, float distance,
    float threshold)
{
    if(!vertexSurface.deltaSpecular && !(vertexSurface.specularProbability > 0.0f))
    {
        return true;
    }

    return RestirPtFootprintPasses(PathTracePdf(vertexSurface, outgoing), previousCosine, distance, threshold);
}

// A smooth coat is a delta lobe, so a surface under one is never rough; a rough coat's alpha counts with the base's.
bool RestirPtSurfaceRough(PathTraceSurface surface)
{
    return !surface.deltaSpecular && PathTraceGlossyMinimumAlpha(surface) >= restirPtReconnectionRoughness;
}

float RestirPtLobeDensity(PathTraceSurface surface, uint lobe, float3 direction)
{
    return RestirPtLobeProbability(surface, lobe) * RestirPtLobePdf(surface, lobe, direction);
}

float3 RestirPtDivide(float3 numerator, float3 denominator)
{
    return select(denominator != 0.0f, numerator / denominator, 0.0f);
}

// The prefix's reconnection state: the first qualifying hit vertex x_k so far, the throughput arriving at it, and (once
// x_k has continued) its continuation's direction, lobe weight and density.
// The cached terms are evaluated as a shift evaluates them (T-2.1 round 3): along the vertex-to-vertex direction
// omega' = (x_k - x_(k-1)) / d, not the base path's sampled direction omega, which leaves the offset ray origin and differs
// from omega' by about (ray offset) / d. Contributions (F) are unchanged; only rcRadiance's divisor and the cached Jacobian
// use omega'.
// Bounce kernel optimization (2026-12-02): the hybrid never shifts a path, so it tracks no reconnection vertex. The tracking
// (x_k's rebuild from its hit identity, its surface seen along omega', its lobe terms, the footprint tests and the hit payload
// carried along the path) stayed alive there only because escapes were evaluated at the stored oct16 direction where a shift
// would re-evaluate them; without it escapes take the sampled direction and density (the plain path tracer's estimate).
// Offline DXIL: -20% (base tier) and -25% (layered) instructions; NeonCity bounce kernel 13.38 -> 9.26 ms.
static const bool RESTIR_PT_TRACKS_RECONNECTION = false;

struct RestirPtPrefixState
{
    RestirPtReconnection rc;
    // The prefix throughput times x_(k-1)'s lobe weight along omega'.
    float3 arrive;
    // x_k's continuation direction, and its replayed lobe's weight and density there, with x_k seen along omega'.
    float3 continuationDirection;
    float3 continuationWeight;
    float continuationDensity;
    uint lobes;
    // omega' and x_k's hit payload, to rebuild x_k as a shift sees it.
    float3 reconnectionDirection;
    PathTracePayload vertexPayload;
    // M5.4 C4: |<n_(x_(k-1)), omega'>| and |x_k - x_(k-1)|, for x_k's inverse footprint, and this path's Eq. 5 threshold.
    float previousCosine;
    float reconnectionDistance;
    float footprintThreshold;
};

#if defined(RESTIR_PT_SHARC)
// -----------------------------------------------------------------------------
// The SHARC radiance cache at x3 (Documentation/Rendering/SHARC_ReSTIR_PT_Investigation.md)
// -----------------------------------------------------------------------------
// Every path ends at x3 (uniform termination: whole warps skip x3's work; ending only some lanes saves nothing). Where
// NVIDIA SHARC admits x3 and holds an entry, the path ends with SHARC's multi-bounce outgoing radiance L_cache(x3) as its
// own candidate (length 3, technique cache: RESTIR_PT_END_CACHE); where SHARC refuses x3 or has no entry, the path ends
// with no further light, as depth 2 truncates it. Mirror chains seen from the camera (x1 and x2 continuing by delta
// bounces) are exempt and continue as before, so a mirror seen in a mirror is not black; they are coherent on screen.
// The cache is trained by the NVIDIA SHARC update pass (Renderer: sampled light estimator, unclamped deposits).
// Cache endings are not reused: a shift of one fails, so their domain is estimated by the canonical candidate alone (the
// MIS weights stay a partition of unity), and temporal and spatial reuse keep the cost of conventional paths only.
#include "../SharcNvCommon.hlsli"

SharcParameters RestirPtSharcParameters()
{
    SharcNvConstants constants = (SharcNvConstants)0;
    constants.hashEntriesIndex = restirPtSharcHashEntriesIndex;
    constants.accumulationIndex = restirPtSharcAccumulationIndex;
    constants.resolvedIndex = restirPtSharcResolvedIndex;
    constants.capacity = restirPtSharcCapacity;
    constants.cameraPosition = restirPtSharcCameraPosition;
    constants.sceneScale = restirPtSharcSceneScale;
    constants.radianceScale = restirPtSharcRadianceScale;
    return SharcNvParameters(constants);
}

// The cache's outgoing radiance at x3 (position; geometricNormal facing the ray from x2) for a continuation from x2 by lobe
// over distance, with x2's GGX alpha, under the classic integration's admission rules (PathTraceSharcNvQuery): no delta
// continuation, x3 not purely delta, the segment longer than the voxel diagonal, and a GGX continuation's cone wider than
// the voxel. False when refused, absent (no samples yet) or not finite.
bool RestirPtSharcLookup(float3 position, float3 geometricNormal, bool deltaSurface, uint lobe, float alpha,
    float distance, out float3 radiance)
{
    radiance = float3(0.0f, 0.0f, 0.0f);

    if(restirPtSharcCapacity == 0u || deltaSurface || lobe == RESTIR_PT_LOBE_DELTA)
    {
        return false;
    }

    HashGridParameters grid;
    grid.cameraPosition = restirPtSharcCameraPosition;
    grid.logarithmBase = SHARC_GRID_LOGARITHM_BASE;
    grid.sceneScale = restirPtSharcSceneScale;
    grid.levelBias = SHARC_GRID_LEVEL_BIAS;
    const float voxelSize = HashGridGetVoxelSize(HashGridGetLevel(position, grid), grid);

    if(!(distance > voxelSize * 1.7320508f))
    {
        return false;
    }

    if(lobe == RESTIR_PT_LOBE_GGX)
    {
        const float alphaSquared = alpha * alpha;
        const float spread = alphaSquared < 1.0f ? 2.0f * distance * sqrt(0.5f * alphaSquared / (1.0f - alphaSquared)) :
            1.0e30f;

        if(!(spread > voxelSize))
        {
            return false;
        }
    }

    SharcHitData hit;
    hit.positionWorld = position;
    hit.normalWorld = geometricNormal;
    return SharcGetCachedRadiance(RestirPtSharcParameters(), hit, radiance, false) && all(isfinite(radiance));
}

// Bounce kernel optimization (2026-12-02): x3's inputs to the SHARC lookup, its geometric normal facing the arriving ray and
// whether it is a delta (mirror) surface, exactly as PathTraceBuildSurface and PathTraceFinalizeSurface decide them (the
// same validity tests, the roughness resolved from the ARM or roughness texture, the base and coat mirror tests), without
// the rest of the surface (base color, metallic, layer terms), which the cache never reads. The full build cost ~2.5k DXIL
// instructions and its texture fetches on every path.
bool RestirPtSharcHitInputs(PathTracePayload payload, float3 rayDirection, out float3 geometricNormal, out bool deltaSurface)
{
    const float3 view = -rayDirection;
    geometricNormal = payload.geometricNormal;
    float3 normal = payload.shadingNormal;
    deltaSurface = false;

    if(dot(geometricNormal, view) < 0.0f)
    {
        geometricNormal = -geometricNormal;
        normal = -normal;
    }

    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(payload.materialIndex >= materialCount || !all(isfinite(payload.uv)))
    {
        return false;
    }

    GPUMaterial material = materials[payload.materialIndex];
    float roughness = material.roughness;

    if(material.armTextureIndex != 0xFFFFFFFFu && material.preferARM != 0u)
    {
        Texture2D<float4> armTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.armTextureIndex)];
        roughness = saturate(roughness * RayConeSample(armTexture, materialSampler, payload.uv,
            RayConeHitLogFootprint(payload.rayConeHit)).g);
    }
    else if(material.roughnessTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> roughnessTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.roughnessTextureIndex)];
        roughness = saturate(roughness * RayConeSample(roughnessTexture, materialSampler, payload.uv,
            RayConeHitLogFootprint(payload.rayConeHit)).r);
    }

    if(!isfinite(roughness) || !all(isfinite(view)) || !all(isfinite(normal)) || !all(isfinite(geometricNormal)) ||
        !(dot(geometricNormal, view) > 0.0f) ||
        !(dot(CorrectShadingNormalViewHorizon(normal, geometricNormal, view), view) > 0.0f))
    {
        return false;
    }

    PathTraceSurface surface = (PathTraceSurface)0;
    material.roughness = saturate(roughness);

    // The vertex color routes the mirror tests below read (PathTraceBuildSurface).
    [branch]
    if((material.lobeFlags & GPU_MATERIAL_VERTEX_COLOR) != 0u)
    {
        const uint layerFlags = materials[payload.materialIndex].layerFlags;
        const float4 vertexColor = VertexColorUnpack(payload.vertexColor);
        material.roughness *= MaterialVertexColorScale(layerFlags, vertexColor, VERTEX_COLOR_ROUTE_ROUGHNESS);
        material.coatWeight *= MaterialVertexColorScale(layerFlags, vertexColor, VERTEX_COLOR_ROUTE_COAT);
    }

    // The coat's layer map, which the mirror tests below read (MaterialResolveLayerMaps).
    [branch]
    if((material.lobeFlags & GPU_MATERIAL_LAYER_MAPS) != 0u && (material.lobeFlags & GPU_MATERIAL_LOBE_COAT) != 0u)
    {
        const uint layersTexture = materials[payload.materialIndex].layersTextureIndex;

        if(layersTexture != 0xFFFFFFFFu)
        {
            const float2 coatMap = MaterialLayerMapTexel(layersTexture, materialSampler, payload.uv,
                RayConeHitLogFootprint(payload.rayConeHit)).rg;
            material.coatWeight *= coatMap.r;
            material.coatRoughness *= coatMap.g;
        }
    }

    surface.material = material;
    deltaSurface = PathTraceBaseIsMirror(surface) || (PathTraceCoatWeight(surface) > 0.0f && PathTraceCoatIsMirror(surface));
    return true;
}
#endif

// An NEE candidate's reconnection data at shading vertex v (contribution = throughput * bsdfCos * lightTerm * mis).
// reconnectionSurface: x_k seen along omega' (used when x_k is the shading vertex).
RestirPtReconnection RestirPtNeeReconnection(RestirPtPrefixState prefix, uint vertex, RestirPtNeeParts parts,
    float3 contribution, uint lightType, uint lightIndex, PathTraceSurface reconnectionSurface)
{
    RestirPtReconnection rc = prefix.rc;
    rc.lightType = lightType;
    // M5.4 C4: NEE leaving x_k has a light-sampled omega_k, whose density does not depend on x_(k-1) (Eq. 4b is absent from
    // the Jacobian), so the inverse footprint is skipped (Option B, the Engine interpretation of footnote 6). Test only
    // (A'): the inverse footprint with the BSDF density toward the light; failing it postpones the reconnection to the
    // light vertex (the forced rule), exactly as the shift applies it.
    bool vertexQualifies = prefix.rc.index == vertex;

    if(vertexQualifies && RestirPtFootprintCriteria())
    {
        RestirPtCount(RESTIR_PT_COUNTER_FOOTPRINT + 4u, 1u);

        if((restirPtFlags & RESTIR_PT_FLAG_NEE_INVERSE_PROXY) != 0u)
        {
            RestirPtCount(RESTIR_PT_COUNTER_FOOTPRINT + 5u, 1u);
            vertexQualifies = RestirPtInverseFootprintPasses(reconnectionSurface, parts.direction, prefix.previousCosine,
                prefix.reconnectionDistance, prefix.footprintThreshold);
            RestirPtCount(RESTIR_PT_COUNTER_FOOTPRINT + 6u, vertexQualifies ? 1u : 0u);
        }
    }

    if(vertexQualifies)
    {
        // x_k is the shading vertex: the light sample leaves it (light-sampled, so no continuation density). rcRadiance
        // divides out f_all cos and the MIS weight as a shift recomputes them, with x_k seen along omega'. Where that
        // factor is 0 (the light at x_k's horizon seen along omega'; spec section 5 step 5 rejects f = 0), x_k is not a
        // valid reconnection for this candidate: it is stored replay-only (T-2.1 round 4, decision D2).
        float3 diffuse;
        const float mis = parts.lightPdf > 0.0f ? RestirPtBalanceHeuristic(parts.lightPdf, PathTracePdf(reconnectionSurface,
            parts.direction)) : 1.0f;
        const float3 local = RestirPtBsdfCos(reconnectionSurface, parts.direction, diffuse) * mis;
        rc.wi = parts.direction;
        rc.radiance = RestirPtDivide(contribution, prefix.arrive * local);
        rc.lightPdf = parts.lightPdf;
        rc.captureArrive = PathTraceLuminance(prefix.arrive);
        rc.captureLocal = PathTraceLuminance(local);

        if(!any(local > 0.0f))
        {
            rc.index = 0u;
        }

        return rc;
    }

    if(prefix.rc.index != 0u && prefix.rc.index != vertex)
    {
        // x_k earlier on the prefix: the suffix leaves it along its continuation.
        rc.wi = prefix.continuationDirection;
        rc.radiance = RestirPtDivide(contribution, prefix.arrive * prefix.continuationWeight);
        rc.jacobian = prefix.rc.jacobian * prefix.continuationDensity;
        rc.captureArrive = PathTraceLuminance(prefix.arrive);
        rc.captureLocal = PathTraceLuminance(prefix.continuationWeight);
        return rc;
    }

    // Forced NEE reconnection [P 11]: the light vertex (delta position: the forced rule, J = 1).
    rc.index = vertex + 1u;
    rc.instance = lightIndex;
    rc.wi = parts.direction;
    rc.radiance = parts.lightTerm;
    rc.jacobian = 1.0f;
    rc.lightPdf = parts.lightPdf;

    // T-2.1 P3: a table light's incident radiance is factored out: rcRadiance keeps 1 / p_1 (D1; p_1 depends only on the
    // light index; 1 for a directional table light), so a shift re-evaluates direction, attenuation and visibility from the
    // light index at its own y_(k-1): F' = T' f' Li'(y) / p_1.
    if(parts.tableLight)
    {
        rc.lightType = RESTIR_PT_LIGHT_TABLE;
        rc.radiance = parts.inverseSourcePdf.xxx;
    }

    return rc;
}

// A BSDF-sampled escape's reconnection data at vertex v (contribution = throughput * lobe weight * radiance).
RestirPtReconnection RestirPtEscapeReconnection(RestirPtPrefixState prefix, uint vertex, PathTraceSurface surface,
    RestirPtLobeSample lobeSample, float3 radiance, float3 contribution)
{
    RestirPtReconnection rc = prefix.rc;
    rc.lightType = RESTIR_PT_LIGHT_ENVIRONMENT;

    if(prefix.rc.index != 0u)
    {
        // x_k at or before this vertex: the suffix leaves x_k along its continuation (when x_k is this vertex, the
        // continuation is this escape; its weight and density are x_k's as a shift evaluates them).
        rc.wi = prefix.continuationDirection;
        rc.radiance = RestirPtDivide(contribution, prefix.arrive * prefix.continuationWeight);
        rc.jacobian = prefix.rc.jacobian * prefix.continuationDensity;
        rc.captureArrive = PathTraceLuminance(prefix.arrive);
        rc.captureLocal = PathTraceLuminance(prefix.continuationWeight);
        return rc;
    }

    // Environment endpoint [P 8]: the roughness test only; J = the direction's density ratio.
    if(RestirPtLobeRough(surface, lobeSample.lobe))
    {
        rc.index = vertex + 1u;
        rc.wi = lobeSample.direction;
        rc.radiance = radiance;
        rc.jacobian = RestirPtLobeDensity(surface, lobeSample.lobe, lobeSample.direction);
    }

    return rc;
}


// The initial-sampling split (RT perf rounds 7 and 11): the GPU_MATERIAL_LOBE_* bits of the layered lobes (raw: the base tier folds the names to
// 0), and, in counters builds, path vertices visited at x1, x2, x3, those with a layered material, and (the split's first
// kernel) the pixels it listed and those it traced, at the counter buffer's last 32 to 25th words.
static const uint RESTIR_PT_LAYERED_LOBE_FLAGS = 15u;
static const uint RESTIR_PT_COUNTER_LAYERED = 14384u + 32u - 32u;

#if defined(PATH_TRACE_TRANSMISSION)
// -----------------------------------------------------------------------------
// P-03: opted-in glass in the bounce kernel. At x1 (the raster primary) the transmission share is a delta lobe of its own,
// sampled with probability share * T(cos) (T = 1 - F, thin-walled glass the slab's (1 - F) / (1 + F)), so its weight is the
// tint; the other lobes are scaled by 1 / (1 - that probability). Glass met along a continuation is not a vertex: the
// interfaces are crossed by PathTraceGlassEvent (the Reference's), and the continuation goes on from the last one.
// -----------------------------------------------------------------------------
float RestirPtPrimaryTransmitProbability(PathTraceSurface surface)
{
    const float share = PathTraceGlassTransmissionShare(surface.material);

    if(!(share > 0.0f))
    {
        return 0.0f;
    }

    const float ior = max(surface.material.ior, 1.0001f);
    const float fresnel = OpenPBRDielectricFresnel(saturate(dot(surface.view, surface.normal)), ior);
    const bool thin = (surface.material.opacityFlags & GPU_MATERIAL_OPACITY_THIN_WALLED) != 0u;
    return share * (thin ? (1.0f - fresnel) / (1.0f + fresnel) : 1.0f - fresnel);
}

// P-03 phase 4: rough glass (PATH_TRACE_GLASS_SMOOTH_ROUGHNESS) refracts about a GGX visible normal drawn from random (x1's
// direction numbers: one lobe per vertex). The lobe was chosen with the macro normal's transmittance, so the weight carries
// the microfacet's over it, and Smith G1 of the outgoing direction. The lobe stays labelled delta (an approximation).
RestirPtLobeSample RestirPtPrimaryTransmission(PathTraceSurface surface, float2 random)
{
    RestirPtLobeSample result;
    result.lobe = RESTIR_PT_LOBE_DELTA;
    result.diffuseWeight = float3(0.0f, 0.0f, 0.0f);
    result.pdfAll = 0.0f;
    const bool thin = (surface.material.opacityFlags & GPU_MATERIAL_OPACITY_THIN_WALLED) != 0u;
    const float3 tint = saturate(surface.material.transmissionColor);
    const float ior = max(surface.material.ior, 1.0001f);
    const float roughness = saturate(surface.material.roughness);
    const bool rough = roughness >= PATH_TRACE_GLASS_SMOOTH_ROUGHNESS;
    const float alpha = roughness * roughness;
    float3 normal = surface.normal;
    float scale = 1.0f;

    if(rough)
    {
        normal = PathTraceGlassMicrofacetNormal(surface.normal, -surface.view, alpha, random);
        const float macroFresnel = OpenPBRDielectricFresnel(saturate(dot(surface.view, surface.normal)), ior);
        const float microFresnel = OpenPBRDielectricFresnel(saturate(dot(surface.view, normal)), ior);
        const float macroTransmittance = thin ? (1.0f - macroFresnel) / (1.0f + macroFresnel) : 1.0f - macroFresnel;
        const float microTransmittance = thin ? (1.0f - microFresnel) / (1.0f + microFresnel) : 1.0f - microFresnel;
        scale = microTransmittance / max(macroTransmittance, 1.0e-6f);
    }

    // The camera is outside the glass: entering, n_incident / n_transmitted = 1 / ior.
    float3 direction = -surface.view;

    if(!thin)
    {
        direction = refract(-surface.view, normal, 1.0f / ior);
        direction = dot(direction, direction) > 1.0e-6f ? normalize(direction) : -surface.view;
    }
    else if(rough)
    {
        // Thin-walled: the microfacet's reflection mirrored through the face.
        const float3 mirrored = reflect(-surface.view, normal);
        direction = mirrored - 2.0f * dot(mirrored, surface.normal) * surface.normal;
    }

    if(rough)
    {
        scale *= dot(direction, surface.geometricNormal) < 0.0f ?
            PathTraceSmithG1(alpha, saturate(-dot(direction, surface.normal))) : 0.0f;
    }

    result.direction = direction;
    // A surface tint for thin glass and for thick glass without depth; Beer-Lambert at the exit otherwise.
    result.weight = (thin || !(surface.material.transmissionDepth > 0.0f) ? tint : float3(1.0f, 1.0f, 1.0f)) * scale;
    result.valid = dot(direction, surface.geometricNormal) < 0.0f && any(result.weight > 0.0f);
    return result;
}

// A continuation's hit on opted-in glass (PathTraceGlassEvent's model: exact Fresnel, thin-walled slab sums, surface tint,
// Beer-Lambert on exit, coverage and transmission_weight selection, rough glass's GGX visible normal), with random numbers
// RestirPtRandom(seed, vertex + 32, 4 interface + {0 .. 3}) (a vertex index of their own: none of a vertex's dimensions).
uint RestirPtGlassInterface(PathTracePayload payload, inout RayDesc ray, inout float3 throughput, uint seed,
    uint vertex, inout uint interfaces)
{
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    const uint flags = materials[payload.materialIndex].opacityFlags;

    [branch]
    if((flags & (GPU_MATERIAL_OPACITY_PATH_TRACED | GPU_MATERIAL_OPACITY_FORWARD)) !=
        (GPU_MATERIAL_OPACITY_PATH_TRACED | GPU_MATERIAL_OPACITY_FORWARD))
    {
        return PATH_TRACE_GLASS_NONE;
    }

    const bool thin = (flags & GPU_MATERIAL_OPACITY_THIN_WALLED) != 0u;
    const bool entering = dot(payload.geometricNormal, ray.Direction) < 0.0f;
    const float3 faceNormal = entering ? payload.geometricNormal : -payload.geometricNormal;
    const float3 tint = saturate(materials[payload.materialIndex].transmissionColor);
    const float depth = materials[payload.materialIndex].transmissionDepth;

    if(!thin && depth > 0.0f && !entering)
    {
        throughput *= exp(log(max(tint, 1.0e-4f)) * (payload.hitDistance / (depth * 0.01f)));
    }

    if(interfaces >= PATH_TRACE_GLASS_EVENT_LIMIT)
    {
        return PATH_TRACE_GLASS_STOP;
    }

    // Decal phase P1: decals aimed at the glass take away transmission and reflection (PathTraceGlassEvent's factors).
    float decalTransmission;
    float decalSpecularWeight;
    PathTraceGlassDecalFactors(ray.Origin + ray.Direction * payload.hitDistance, ray.Direction, payload.geometricNormal,
        -1.0f, materials[payload.materialIndex], decalTransmission, decalSpecularWeight);

    const uint glassVertex = vertex + 32u;
    const uint dimension = 4u * interfaces;
    float selection = RestirPtRandom(seed, glassVertex, dimension);
    const float coverage = saturate(materials[payload.materialIndex].geometryOpacity);
    float3 direction = ray.Direction;
    float3 originNormal = -faceNormal;

    if(selection < coverage)
    {
        selection /= max(coverage, 1.0e-6f);

        if(selection >= saturate(materials[payload.materialIndex].transmissionWeight) *
            (1.0f - saturate(materials[payload.materialIndex].metallic)) * decalTransmission)
        {
            return PATH_TRACE_GLASS_NONE;
        }

        float3 normal = payload.shadingNormal;
        normal = dot(normal, faceNormal) < 0.0f ? -normal : normal;
        const float roughness = PathTraceGlassRoughness(materials[payload.materialIndex], payload.uv,
            RayConeHitLogFootprint(payload.rayConeHit));
        const bool rough = roughness >= PATH_TRACE_GLASS_SMOOTH_ROUGHNESS;
        const float alpha = roughness * roughness;
        const float3 macroNormal = normal;

        if(rough)
        {
            normal = PathTraceGlassMicrofacetNormal(macroNormal, ray.Direction, alpha,
                float2(RestirPtRandom(seed, glassVertex, dimension + 2u), RestirPtRandom(seed, glassVertex, dimension + 3u)));
        }

        const float ior = max(materials[payload.materialIndex].ior, 1.0001f);
        const float fresnel = OpenPBRDielectricFresnel(saturate(dot(-ray.Direction, normal)), thin || entering ? ior :
            1.0f / ior);

        if(RestirPtRandom(seed, glassVertex, dimension + 1u) <
            (thin ? 2.0f * fresnel / (1.0f + fresnel) : fresnel) * decalSpecularWeight)
        {
            direction = reflect(ray.Direction, normal);

            if(rough)
            {
                throughput *= dot(direction, faceNormal) > 0.0f ? PathTraceSmithG1(alpha, saturate(dot(direction, macroNormal))) :
                    0.0f;
            }

            direction = dot(direction, faceNormal) > 0.0f ? direction : reflect(ray.Direction, faceNormal);
            originNormal = faceNormal;
            throughput *= MaterialSpecularTintAtHit(materials, payload.materialIndex, materialSampler, payload.uv,
                RayConeHitLogFootprint(payload.rayConeHit));
        }
        else
        {
            if(!thin)
            {
                const float ratio = entering ? 1.0f / ior : ior;
                direction = refract(ray.Direction, normal, ratio);

                if(dot(direction, direction) < 1.0e-6f || dot(direction, faceNormal) >= 0.0f)
                {
                    direction = refract(ray.Direction, faceNormal, ratio);
                }

                direction = dot(direction, direction) < 1.0e-6f ? ray.Direction : normalize(direction);
            }

            if(rough)
            {
                if(thin)
                {
                    const float3 mirrored = reflect(ray.Direction, normal);
                    direction = mirrored - 2.0f * dot(mirrored, faceNormal) * faceNormal;
                }

                throughput *= dot(direction, faceNormal) < 0.0f ? PathTraceSmithG1(alpha, saturate(-dot(direction, macroNormal))) :
                    0.0f;
            }

            if(thin || (!(depth > 0.0f) && entering))
            {
                throughput *= tint;
            }
        }
    }

    ++interfaces;
    ray.Origin = PathTraceOffsetRayOrigin(ray.Origin + ray.Direction * payload.hitDistance, originNormal);
    ray.Direction = direction;
    ray.TMin = 0.0f;
    ray.TMax = PATH_TRACE_DISTANT_LIGHT_DISTANCE;
    return PATH_TRACE_GLASS_CONTINUE;
}
#endif

// p5-emissive-lights: the emissive decals at a path's last hit (where no surface is built: the depth limit, or x3 where SHARC
// ends every path), streamed as the hit's own emission is: weighted against the hitting vertex's light sampling (lightPdf,
// lightSampled) and counted towards the clamp beyond x2.
void RestirPtStreamLastHitDecals(inout RestirPtTreeResult result, PathTracePayload payload, RayDesc ray, RayCone cone,
    float lightPdf, bool lightSampled, float3 throughput, float3 diffuseShare, float survival, uint length, uint lobes,
    bool reliefBlocked, float random)
{
    if(reliefBlocked)
    {
        return;
    }

    const float3 hitPosition = ray.Origin + ray.Direction * payload.hitDistance;
    RayCone hitCone = cone;
    hitCone.width = RayConeWidthAt(cone, payload.hitDistance);
    const float3 decalEmission = PathTraceDecalEmissionAt(payload, ray.Direction, PathTraceDecalsWithLightWeight(
        RestirPtDecalsAt(hitPosition, hitCone), lightPdf, lightSampled, payload.hitDistance));

    if(!any(decalEmission > 0.0f))
    {
        return;
    }

    const float3 contribution = throughput * decalEmission * sceneEmissionScale;
    RestirPtStreamCandidate(result.stream, RestirPtWithReconnection(RestirPtMakeCandidate(contribution, contribution * diffuseShare,
        survival, length, RESTIR_PT_END_EMISSION, 0u), RestirPtNoReconnection(), lobes), random);

    if(length >= 3u && PathTraceLuminance(contribution / survival) > PATH_TRACE_INDIRECT_LUMINANCE_CLAMP)
    {
        ++result.wouldClamp;
    }
}

// -----------------------------------------------------------------------------
// Wavefront W1: x2 shade (K2) -> x2 trace -> x3 shade (ENGINE_PTS_WAVEFRONT=0 keeps K2 tracing its own rays)
// -----------------------------------------------------------------------------

// K2 (x2 shade) stops at x2 once its NEE samples and its continuation are drawn, before any ray: it stores the shadow rays (the
// table lights' sample and the sun's), the continuation x2 -> x3 and the path's state, and queues the path (compacted, per
// class). x2 trace (RestirPtBounceTraceCS) only traces those rays; x3 shade (RestirPtBounceThirdCS) adds what they found,
// rebuilds x3 from its hit record, looks it up in SHARC (or takes its escape) and adds every term in K2's order. Same randoms,
// same rays, same sums: bit-identical. Only paths that end at x3 are deferred (SHARC on); mirror chains, frames with
// directional table lights and paths whose rays leave from more than two distinct origins stay in K2.
#if defined(RESTIR_PT_HYBRID_GI) && defined(RESTIR_PT_VISIBILITY_LAST) && defined(RESTIR_PT_SHARC) && !defined(PTS_WAVEFRONT_OFF)
#define RESTIR_PT_BOUNCE_TAIL 1
#else
#define RESTIR_PT_BOUNCE_TAIL 0
#endif

#if RESTIR_PT_BOUNCE_TAIL
// The record: word w of a slot at (w * pixelCount + slot) * 4 (structure of arrays, so a wave's lanes, which hold neighbouring
// entries, read and write whole lines). A class's entry is its slot (the full class's from the top), so the two classes' lists
// never meet. Groups of words are written only when the flags say they are there.
static const uint RESTIR_PT_TAIL_FLAGS = 0u;
static const uint RESTIR_PT_TAIL_POSITION = 1u;          // x2 (escape origin, GI sample)
static const uint RESTIR_PT_TAIL_ORIGIN_A = 4u;          // ray origins (at most two distinct ones)
static const uint RESTIR_PT_TAIL_ORIGIN_B = 7u;
static const uint RESTIR_PT_TAIL_NORMAL = 10u;           // x2's geometric normal (GI sample)
static const uint RESTIR_PT_TAIL_SHADOW_CONE = 13u;      // the cone the shadow rays' alpha tests read
static const uint RESTIR_PT_TAIL_HIT_DISTANCE = 15u;     // x1's continuation length (extraction)
static const uint RESTIR_PT_TAIL_NORMALIZED = 16u;       // its normalized hit distance
static const uint RESTIR_PT_TAIL_GI_WEIGHT = 17u;        // x1's lobe weight (GI sample)
static const uint RESTIR_PT_TAIL_SHARE = 20u;            // x1's diffuse share (10 bits a channel, as the hand-off)
static const uint RESTIR_PT_TAIL_GI_PDF = 21u;
static const uint RESTIR_PT_TAIL_SUMS = 22u;             // the stream's sum and diffuse sum so far
static const uint RESTIR_PT_TAIL_TABLE = 28u;            // direction, distance, weighted value
static const uint RESTIR_PT_TAIL_SUN = 35u;
static const uint RESTIR_PT_TAIL_CONTINUATION = 42u;     // direction, throughput, survival, pdfAll, x2's GGX alpha, cone
static const uint RESTIR_PT_TAIL_PIXEL = 53u;            // the path's pixel (x | y << 16)
static const uint RESTIR_PT_TAIL_HIT_RECORD = 54u;       // x2 trace's result: x3's instance, primitive, barycentrics, distance
static const uint RESTIR_PT_TAIL_PASSED = 59u;           // the glass tint x2 -> x3 passed (PATH_TRACE_TRANSMISSION)
static const uint RESTIR_PT_TAIL_WORDS = 62u;
// After the records: each class's dispatch arguments for x2 trace and x3 shade (x, y, z, the class's queued count), then
// the queue of deferred slots (class 0 from the front, class 1 from the back).
static const uint RESTIR_PT_TAIL_HEADER_WORDS = 8u;

static const uint RESTIR_PT_TAIL_DEFERRED = 1u;
static const uint RESTIR_PT_TAIL_CONTINUES = 2u;
// bits 2-3: x2's sampled lobe, bits 4-5: x1's
static const uint RESTIR_PT_TAIL_SHARP = 64u;
static const uint RESTIR_PT_TAIL_MESH_LIGHTS = 128u;
static const uint RESTIR_PT_TAIL_HAS_TABLE = 256u;
static const uint RESTIR_PT_TAIL_HAS_SUN = 512u;
static const uint RESTIR_PT_TAIL_HAS_SUMS = 1024u;
static const uint RESTIR_PT_TAIL_COLLECT = 2048u;
static const uint RESTIR_PT_TAIL_TABLE_B = 4096u;
static const uint RESTIR_PT_TAIL_SUN_B = 8192u;
static const uint RESTIR_PT_TAIL_CONTINUATION_B = 16384u;
static const uint RESTIR_PT_TAIL_SHARC = 32768u;
// Set by x2 trace: which shadow rays reached their light, whether the continuation hit, whether it passed tinting glass.
static const uint RESTIR_PT_TAIL_TABLE_VISIBLE = 65536u;
static const uint RESTIR_PT_TAIL_SUN_VISIBLE = 131072u;
static const uint RESTIR_PT_TAIL_HIT_FOUND = 262144u;
static const uint RESTIR_PT_TAIL_PASSED_TINT = 524288u;

// K2's slot this thread writes (set by RestirPtBounceSecondCS).
static uint g_restirPtTailSlot = 0u;

uint RestirPtTailSlot(uint materialClass, uint entry)
{
    return materialClass == 0u ? entry : resolution.x * resolution.y - 1u - entry;
}

uint RestirPtTailAddress(uint slot, uint word)
{
    return (word * (resolution.x * resolution.y) + slot) * 4u;
}

// A class's dispatch arguments (4 words) after the records.
uint RestirPtTailArgumentsAddress(uint materialClass)
{
    return (RESTIR_PT_TAIL_WORDS * (resolution.x * resolution.y) + 4u * materialClass) * 4u;
}

// A class's queued entry: class 0's from the front, class 1's from the back.
uint RestirPtTailQueueAddress(uint materialClass, uint entry)
{
    const uint pixelCount = resolution.x * resolution.y;
    const uint index = materialClass == 0u ? entry : pixelCount - 1u - entry;
    return (RESTIR_PT_TAIL_WORDS * pixelCount + RESTIR_PT_TAIL_HEADER_WORDS + index) * 4u;
}

// Wavefront W1: adds the wave's deferred slots to its class's queue and raises x2 trace's and x3 shade's group rows (the K2
// group shape: RESTIR_PT_BOUNCE_GROUP_ROW groups of RESTIR_PT_BOUNCE_LANES a row). Called by every lane of a K2 wave.
void RestirPtTailEnqueue(uint materialClass, uint slot, bool deferred)
{
    const uint lanes = WaveActiveCountBits(deferred);

    if(lanes == 0u)
    {
        return;
    }

    RWByteAddressBuffer tail = ResourceDescriptorHeap[restirPtBounceTailIndex];
    const uint arguments = RestirPtTailArgumentsAddress(materialClass);
    uint first = 0u;

    if(WaveIsFirstLane())
    {
        tail.InterlockedAdd(arguments + 12u, lanes, first);
        const uint groups = (first + lanes + RESTIR_PT_BOUNCE_LANES - 1u) / RESTIR_PT_BOUNCE_LANES;
        const uint rows = (groups + RESTIR_PT_BOUNCE_GROUP_ROW - 1u) / RESTIR_PT_BOUNCE_GROUP_ROW;
        uint previous;
        tail.InterlockedMax(arguments + 4u, rows, previous);
    }

    const uint entry = WaveReadLaneFirst(first) + WavePrefixCountBits(deferred);

    if(deferred)
    {
        tail.Store(RestirPtTailQueueAddress(materialClass, entry), slot);
    }
}

// The slot a queue entry names, or false past the class's count.
bool RestirPtTailQueued(uint materialClass, uint entry, out uint slot)
{
    RWByteAddressBuffer tail = ResourceDescriptorHeap[restirPtBounceTailIndex];
    slot = 0u;

    if(entry >= tail.Load(RestirPtTailArgumentsAddress(materialClass) + 12u))
    {
        return false;
    }

    slot = tail.Load(RestirPtTailQueueAddress(materialClass, entry));
    return true;
}

void RestirPtTailStore(uint slot, uint word, uint value)
{
    RWByteAddressBuffer tail = ResourceDescriptorHeap[restirPtBounceTailIndex];
    tail.Store(RestirPtTailAddress(slot, word), value);
}

void RestirPtTailStore3(uint slot, uint word, float3 value)
{
    RWByteAddressBuffer tail = ResourceDescriptorHeap[restirPtBounceTailIndex];
    tail.Store(RestirPtTailAddress(slot, word), asuint(value.x));
    tail.Store(RestirPtTailAddress(slot, word + 1u), asuint(value.y));
    tail.Store(RestirPtTailAddress(slot, word + 2u), asuint(value.z));
}

uint RestirPtTailLoad(uint slot, uint word)
{
    RWByteAddressBuffer tail = ResourceDescriptorHeap[restirPtBounceTailIndex];
    return tail.Load(RestirPtTailAddress(slot, word));
}

float3 RestirPtTailLoad3(uint slot, uint word)
{
    RWByteAddressBuffer tail = ResourceDescriptorHeap[restirPtBounceTailIndex];
    return asfloat(uint3(tail.Load(RestirPtTailAddress(slot, word)), tail.Load(RestirPtTailAddress(slot, word + 1u)),
        tail.Load(RestirPtTailAddress(slot, word + 2u))));
}

bool RestirPtSameBits(float3 a, float3 b)
{
    return all(asuint(a) == asuint(b));
}

// Picks the stored origin slot for a ray's origin: A (taken by the first ray), else B (taken by the first that differs from
// A). False when it differs from both (the path then stays in K2).
bool RestirPtTailOrigin(float3 origin, inout uint origins, inout float3 originA, inout float3 originB, out bool useB)
{
    useB = false;

    if(origins == 0u || RestirPtSameBits(origin, originA))
    {
        originA = origin;
        origins = max(origins, 1u);
        return true;
    }

    if(origins == 1u || RestirPtSameBits(origin, originB))
    {
        originB = origin;
        origins = 2u;
        useB = true;
        return true;
    }

    return false;
}


// Wavefront W1, x2 trace: the deferred path's rays and nothing else. The shadow rays (table lights' first, then the sun's) leave
// their visibility in the flags and their glass tint applied to their stored value; the continuation leaves x3's identity and
// distance (or no hit) and the glass it passed. Returns the rays traced (statistics).
void RestirPtTraceTailRays(uint slot, out uint shadowRays, out uint continuationRays)
{
    shadowRays = 0u;
    continuationRays = 0u;
    uint flags = RestirPtTailLoad(slot, RESTIR_PT_TAIL_FLAGS);

    if((flags & (RESTIR_PT_TAIL_HAS_TABLE | RESTIR_PT_TAIL_HAS_SUN)) != 0u)
    {
        RayCone shadowCone;
        shadowCone.width = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_SHADOW_CONE));
        shadowCone.spread = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_SHADOW_CONE + 1u));
        g_visibilityCone = shadowCone;

        [loop]
        for(uint pendingIndex = 0u; pendingIndex < 2u; ++pendingIndex)
        {
            const uint has = pendingIndex == 0u ? RESTIR_PT_TAIL_HAS_TABLE : RESTIR_PT_TAIL_HAS_SUN;

            if((flags & has) == 0u)
            {
                continue;
            }

            const uint word = pendingIndex == 0u ? RESTIR_PT_TAIL_TABLE : RESTIR_PT_TAIL_SUN;
            const uint originB = pendingIndex == 0u ? RESTIR_PT_TAIL_TABLE_B : RESTIR_PT_TAIL_SUN_B;
            const float3 origin = RestirPtTailLoad3(slot, (flags & originB) != 0u ? RESTIR_PT_TAIL_ORIGIN_B :
                RESTIR_PT_TAIL_ORIGIN_A);
            const float3 direction = RestirPtTailLoad3(slot, word);
            const float distance = asfloat(RestirPtTailLoad(slot, word + 3u));
#if defined(PATH_TRACE_TRANSMISSION)
            g_pathTraceShadowTint = float3(1.0f, 1.0f, 1.0f);
#endif

            if(PathTraceVisibleFrom(origin, direction, distance, shadowRays))
            {
                flags |= pendingIndex == 0u ? RESTIR_PT_TAIL_TABLE_VISIBLE : RESTIR_PT_TAIL_SUN_VISIBLE;
#if defined(PATH_TRACE_TRANSMISSION)
                // x3 shade adds value * tint, as K2 would: a tint of 1 leaves the value as it is.
                if(any(g_pathTraceShadowTint != 1.0f))
                {
                    RestirPtTailStore3(slot, word + 4u, RestirPtTailLoad3(slot, word + 4u) * g_pathTraceShadowTint);
                }
#endif
            }
        }
    }

    if((flags & RESTIR_PT_TAIL_CONTINUES) != 0u)
    {
        RayDesc ray;
        ray.Origin = RestirPtTailLoad3(slot, (flags & RESTIR_PT_TAIL_CONTINUATION_B) != 0u ? RESTIR_PT_TAIL_ORIGIN_B :
            RESTIR_PT_TAIL_ORIGIN_A);
        ray.Direction = RestirPtTailLoad3(slot, RESTIR_PT_TAIL_CONTINUATION);
        ray.TMin = 0.0f;
        ray.TMax = PATH_TRACE_DISTANT_LIGHT_DISTANCE;
        RayCone continuationCone;
        continuationCone.width = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_CONTINUATION + 9u));
        continuationCone.spread = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_CONTINUATION + 10u));
        g_pathTraceHitCone = continuationCone;
        g_visibilityCone = continuationCone;
#if defined(PATH_TRACE_TRANSMISSION)
        g_pathTraceAdmitGlass = false;
#endif
        PathTracePayload payload = (PathTracePayload)0;
        payload.hitDistance = -1.0f;
        RestirPtHitIdentity identity;
        RestirPtTraceInline(ray, payload, identity, false);
        ++continuationRays;

        if(payload.hitDistance >= 0.0f)
        {
            flags |= RESTIR_PT_TAIL_HIT_FOUND;
            RestirPtTailStore(slot, RESTIR_PT_TAIL_HIT_RECORD, identity.instance);
            RestirPtTailStore(slot, RESTIR_PT_TAIL_HIT_RECORD + 1u, identity.primitive);
            RestirPtTailStore(slot, RESTIR_PT_TAIL_HIT_RECORD + 2u, asuint(identity.barycentrics.x));
            RestirPtTailStore(slot, RESTIR_PT_TAIL_HIT_RECORD + 3u, asuint(identity.barycentrics.y));
            RestirPtTailStore(slot, RESTIR_PT_TAIL_HIT_RECORD + 4u, asuint(payload.hitDistance));
        }

#if defined(PATH_TRACE_TRANSMISSION)
        if(any(g_restirPtPassedGlassTint != 1.0f))
        {
            flags |= RESTIR_PT_TAIL_PASSED_TINT;
            RestirPtTailStore3(slot, RESTIR_PT_TAIL_PASSED, g_restirPtPassedGlassTint);
        }
#endif
    }

    RestirPtTailStore(slot, RESTIR_PT_TAIL_FLAGS, flags);
}

// Wavefront W1, x3 shade: adds what x2 trace found in K2's order (the visible shadow rays' values, then x3's escape, emission,
// SHARC lookup and decals). x3's payload is rebuilt from its identity with the ray's own direction and distance.
RestirPtTreeResult RestirPtShadeTail(uint slot, uint flags, out float normalizedHitDistance)
{
    RestirPtTreeResult result;
    result.stream = RestirPtEmptyStream();
    result.continuationRays = 0u;
    result.shadowRays = 0u;
    result.wouldClamp = 0u;
    result.deferred = false;
    g_restirPtZeroBits = 0u;

    const uint x2Lobe = (flags >> 2u) & 3u;
    const uint x1Lobe = (flags >> 4u) & 3u;
    const uint lobes = x1Lobe | (x2Lobe << 2u);
    result.primaryHitDistance = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_HIT_DISTANCE));
    result.primarySpecular = x1Lobe != RESTIR_PT_LOBE_COSINE;
    normalizedHitDistance = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_NORMALIZED));
    const float3 position = RestirPtTailLoad3(slot, RESTIR_PT_TAIL_POSITION);
    const uint shareBits = RestirPtTailLoad(slot, RESTIR_PT_TAIL_SHARE);
    const float3 diffuseShare = float3(shareBits & 1023u, (shareBits >> 10u) & 1023u, (shareBits >> 20u) & 1023u) *
        (1.0f / 1023.0f);

    const bool collect = (flags & RESTIR_PT_TAIL_COLLECT) != 0u;
    g_restirPtGiCollect = collect;
    g_restirPtGiValid = collect;
    g_restirPtGiPdf = 0.0f;
    g_restirPtGiSum = float3(0.0f, 0.0f, 0.0f);
    g_restirPtGiDiffuseSum = float3(0.0f, 0.0f, 0.0f);
    g_restirPtGiLobeWeight = float3(0.0f, 0.0f, 0.0f);

    if(collect)
    {
        g_restirPtGiPdf = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_GI_PDF));
        g_restirPtGiLobeWeight = RestirPtTailLoad3(slot, RESTIR_PT_TAIL_GI_WEIGHT);
        g_restirPtGiPosition = position;
        g_restirPtGiNormal = RestirPtTailLoad3(slot, RESTIR_PT_TAIL_NORMAL);
    }

    if((flags & RESTIR_PT_TAIL_HAS_SUMS) != 0u)
    {
        result.stream.sum = RestirPtTailLoad3(slot, RESTIR_PT_TAIL_SUMS);
        result.stream.diffuseSum = RestirPtTailLoad3(slot, RESTIR_PT_TAIL_SUMS + 3u);

        if(collect)
        {
            // While K2 collects, every value it adds goes to both sums alike, from zero: they are equal.
            g_restirPtGiSum = result.stream.sum;
            g_restirPtGiDiffuseSum = result.stream.diffuseSum;
        }
    }

    // The visible shadow rays' values (tinted by x2 trace), table lights' first, then the sun's.
    [loop]
    for(uint pendingIndex = 0u; pendingIndex < 2u; ++pendingIndex)
    {
        const uint visible = pendingIndex == 0u ? RESTIR_PT_TAIL_TABLE_VISIBLE : RESTIR_PT_TAIL_SUN_VISIBLE;

        if((flags & visible) != 0u)
        {
            const float3 value = RestirPtTailLoad3(slot, (pendingIndex == 0u ? RESTIR_PT_TAIL_TABLE : RESTIR_PT_TAIL_SUN) + 4u);
            RestirPtAddToStream(result.stream, value, value * diffuseShare);
        }
    }

    if((flags & RESTIR_PT_TAIL_CONTINUES) == 0u)
    {
        return result;
    }

    RayDesc ray;
    ray.Origin = RestirPtTailLoad3(slot, (flags & RESTIR_PT_TAIL_CONTINUATION_B) != 0u ? RESTIR_PT_TAIL_ORIGIN_B :
        RESTIR_PT_TAIL_ORIGIN_A);
    ray.Direction = RestirPtTailLoad3(slot, RESTIR_PT_TAIL_CONTINUATION);
    ray.TMin = 0.0f;
    ray.TMax = PATH_TRACE_DISTANT_LIGHT_DISTANCE;
    float3 nextThroughput = RestirPtTailLoad3(slot, RESTIR_PT_TAIL_CONTINUATION + 3u);
    const float survival = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_CONTINUATION + 6u));
    const float pdfAll = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_CONTINUATION + 7u));
    const float alpha = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_CONTINUATION + 8u));
    RayCone continuationCone;
    continuationCone.width = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_CONTINUATION + 9u));
    continuationCone.spread = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_CONTINUATION + 10u));
    const bool delta = x2Lobe == RESTIR_PT_LOBE_DELTA;
    const bool meshLights = (flags & RESTIR_PT_TAIL_MESH_LIGHTS) != 0u;
#if defined(PATH_TRACE_TRANSMISSION)
    if((flags & RESTIR_PT_TAIL_PASSED_TINT) != 0u)
    {
        nextThroughput *= RestirPtTailLoad3(slot, RESTIR_PT_TAIL_PASSED);
    }
#endif

    if((flags & RESTIR_PT_TAIL_HIT_FOUND) == 0u)
    {
        const float3 radiance = RestirPtEscapeRadiance(position, ray.Direction, delta, pdfAll);
        const float3 contribution = nextThroughput * radiance;
        RestirPtStreamCandidate(result.stream, RestirPtWithReconnection(RestirPtMakeCandidate(contribution,
            contribution * diffuseShare, survival, 3u, RESTIR_PT_END_ESCAPE, 0u), RestirPtNoReconnection(), lobes), 0.0f);
        return result;
    }

    const uint hitInstance = RestirPtTailLoad(slot, RESTIR_PT_TAIL_HIT_RECORD);
    const uint hitPrimitive = RestirPtTailLoad(slot, RESTIR_PT_TAIL_HIT_RECORD + 1u);
    const float2 hitBarycentrics = asfloat(uint2(RestirPtTailLoad(slot, RESTIR_PT_TAIL_HIT_RECORD + 2u),
        RestirPtTailLoad(slot, RESTIR_PT_TAIL_HIT_RECORD + 3u)));
    const float hitT = asfloat(RestirPtTailLoad(slot, RESTIR_PT_TAIL_HIT_RECORD + 4u));
    const RestirPtInstanceTransform hitTransform = RestirPtLoadInstanceTransform(hitInstance);

    PathTracePayload payload;
    payload.hitDistance = hitT;
    payload.geometricNormal = float3(0.0f, 0.0f, 1.0f);
    payload.shadingNormal = float3(0.0f, 0.0f, 1.0f);
    payload.uv = float2(0.0f, 0.0f);
    payload.materialIndex = 0u;
    payload.rayConeHit = RAY_CONE_HIT_LEVEL_ZERO;
    g_pathTraceHitCone = continuationCone;
    g_visibilityCone = continuationCone;
#if defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
    g_restirPtSharpContinuation = (flags & RESTIR_PT_TAIL_SHARP) != 0u;
#endif
    {
#define PATH_TRACE_HIT_INSTANCE_ID hitInstance
#define PATH_TRACE_HIT_PRIMITIVE_INDEX hitPrimitive
#define PATH_TRACE_HIT_BARYCENTRICS hitBarycentrics
#define PATH_TRACE_HIT_WORLD_TO_OBJECT hitTransform.worldToObject
#define PATH_TRACE_HIT_OBJECT_TO_WORLD hitTransform.objectToWorld
#define PATH_TRACE_HIT_WORLD_RAY_DIRECTION ray.Direction
#define PATH_TRACE_HIT_T hitT
#include "../PathTraceClosestHitBody.hlsli"
#undef PATH_TRACE_HIT_INSTANCE_ID
#undef PATH_TRACE_HIT_PRIMITIVE_INDEX
#undef PATH_TRACE_HIT_BARYCENTRICS
#undef PATH_TRACE_HIT_WORLD_TO_OBJECT
#undef PATH_TRACE_HIT_OBJECT_TO_WORLD
#undef PATH_TRACE_HIT_WORLD_RAY_DIRECTION
#undef PATH_TRACE_HIT_T
    }
#if defined(PATH_TRACE_SURFACE_DETAIL_RELIEF)
    g_restirPtSharpContinuation = false;
#endif

    float3 emission = PathTraceHitEmission(payload);

    if(any(emission > 0.0f))
    {
        emission *= PathTraceMeshLightHitWeight(payload, ray.Direction, delta ? 0.0f : pdfAll, meshLights);
    }

    if(any(emission > 0.0f))
    {
        const float3 contribution = nextThroughput * emission;
        RestirPtStreamCandidate(result.stream, RestirPtWithReconnection(RestirPtMakeCandidate(contribution,
            contribution * diffuseShare, survival, 3u, RESTIR_PT_END_EMISSION, 0u), RestirPtNoReconnection(), lobes), 0.0f);
    }

    if((flags & RESTIR_PT_TAIL_SHARC) != 0u)
    {
        float3 cacheNormal;
        bool cacheDelta;
        float3 cached;

        if(RestirPtSharcHitInputs(payload, ray.Direction, cacheNormal, cacheDelta) && RestirPtSharcLookup(ray.Origin +
            ray.Direction * payload.hitDistance, cacheNormal, cacheDelta, x2Lobe, alpha, payload.hitDistance, cached))
        {
            const float3 contribution = nextThroughput * cached;
            RestirPtStreamCandidate(result.stream, RestirPtWithReconnection(RestirPtMakeCandidate(contribution,
                contribution * diffuseShare, survival, 3u, RESTIR_PT_END_CACHE, 0u), RestirPtNoReconnection(), lobes), 0.0f);
        }
    }

    RestirPtStreamLastHitDecals(result, payload, ray, continuationCone, delta ? 0.0f : pdfAll, meshLights, nextThroughput,
        diffuseShare, survival, 3u, lobes, false, 0.0f);
    return result;
}
#endif

// Which part of the path a kernel traces (always a literal): K1's x1 (a hit leaves in handoff), or K2's x2 onward (from handoff;
// firstVertex is not read).
static const uint RESTIR_PT_STAGE_FIRST = 1u;
static const uint RESTIR_PT_STAGE_SECOND = 2u;

RestirPtTreeResult RestirPtTracePathTree(uint2 pixel, uint sampleIndex, PathTraceRasterFirstVertex firstVertex, uint seed,
    uint stage, inout RestirPtHandoff handoff)
{
    RestirPtTreeResult result;
    result.stream = RestirPtEmptyStream();
    result.continuationRays = 0u;
    result.shadowRays = 0u;
    result.primaryHitDistance = PATH_TRACE_EXTRACTION_NO_SPECULAR;
    result.primarySpecular = false;
    result.wouldClamp = 0u;
    result.deferred = false;
    g_restirPtZeroBits = 0u;
#if defined(RESTIR_PT_HYBRID_GI)
    g_restirPtGiCollect = false;
    g_restirPtGiValid = false;
    g_restirPtGiPdf = 0.0f;
    g_restirPtGiSum = float3(0.0f, 0.0f, 0.0f);
    g_restirPtGiDiffuseSum = float3(0.0f, 0.0f, 0.0f);
#endif

    if(stage != RESTIR_PT_STAGE_SECOND && firstVertex.state == 0)
    {
        // A background pixel: the camera sees the sun and environment directly (k = 1).
        const float3 radiance = PathTraceMissRadiance(float3(0.0f, 0.0f, 0.0f), firstVertex.backgroundDirection, true, 0.0f, true);
        RestirPtStreamCandidate(result.stream, RestirPtMakeCandidate(radiance, float3(0.0f, 0.0f, 0.0f), 1.0f, 1u,
            RESTIR_PT_END_CAMERA, 0u), RestirPtRandom(seed, 0u, RESTIR_PT_DIMENSION_STREAM));
        return result;
    }

    if(stage != RESTIR_PT_STAGE_SECOND && firstVertex.state < 0)
    {
        return result;
    }

#if defined(RTPERF_DISTANT_ROULETTE)
    const PathTraceEnvironment environment = PathTraceFrameEnvironment();
    // RT perf round 5: the environment stream's roulette estimate (RestirPtDistantProbability).
    const float environmentEstimate = PathTraceEnvironmentSamplingEnabled(environment) ?
        RestirPtEnvironmentAverageLuminance(environment) : 0.0f;
#endif

    PathTraceSurface surface = firstVertex.surface;
    // M5.4 C4: this path tree's Eq. 5 threshold (its own camera and primary hit).
    const float footprintThreshold = RESTIR_PT_TRACKS_RECONNECTION && firstVertex.state > 0 ? RestirPtFootprintThreshold(cameraPosition, firstVertex) : 0.0f;
    float3 position = firstVertex.position;
    // Memory phase D (RayCone.hlsli): the ray cone at the current vertex (its width there, the spread of the ray that reached
    // it) and its triangle's curvature. x1 is the raster primary: the camera pixel's cone, curvature unknown (0). K2 sets both
    // from the hand-off below.
    RayCone vertexCone = RayConeNone();

    if(stage != RESTIR_PT_STAGE_SECOND && firstVertex.state > 0)
    {
        vertexCone = PathTraceRasterPrimaryCone(position);
    }

    float vertexCurvature = 0.0f;
#if defined(PATH_TRACE_TRANSMISSION)
    // P-03: x1's transmission (RestirPtPrimaryTransmission, chosen by x1's own lobe random, as the vertex loop reads it),
    // traced through the glass here: interfaces by RestirPtGlassInterface until the ray leaves the glass, so the vertex
    // loop's continuation starts at the last interface. The first hit can be x1's own front face again (the raster primary
    // is lifted off it): passed straight on.
    float primaryTransmitProbability = stage != RESTIR_PT_STAGE_SECOND && firstVertex.state > 0 ? RestirPtPrimaryTransmitProbability(surface) : 0.0f;
    float primaryTransmitScale = 1.0f;

    if((restirPtFlags & RESTIR_PT_FLAG_GLASS_REFLECTION_FLOOR) != 0u &&
        primaryTransmitProbability > 1.0f - RESTIR_PT_GLASS_REFLECTION_FLOOR)
    {
        primaryTransmitScale = primaryTransmitProbability / (1.0f - RESTIR_PT_GLASS_REFLECTION_FLOOR);
        primaryTransmitProbability = 1.0f - RESTIR_PT_GLASS_REFLECTION_FLOOR;
    }

    const bool primaryTransmitChosen = stage != RESTIR_PT_STAGE_SECOND && RestirPtRandom(seed, 1u, RESTIR_PT_DIMENSION_LOBE) < primaryTransmitProbability;
    RayDesc primaryTransmitRay;
    primaryTransmitRay.Origin = PathTraceOffsetRayOrigin(position, -surface.geometricNormal);
    primaryTransmitRay.Direction = float3(0.0f, 0.0f, 1.0f);
    primaryTransmitRay.TMin = 0.0f;
    primaryTransmitRay.TMax = PATH_TRACE_DISTANT_LIGHT_DISTANCE;
    float3 primaryTransmitThroughput = float3(1.0f, 1.0f, 1.0f);

    [branch]
    if(primaryTransmitChosen)
    {
        const RestirPtLobeSample transmission = RestirPtPrimaryTransmission(surface,
            float2(RestirPtRandom(seed, 1u, RESTIR_PT_DIMENSION_DIRECTION), RestirPtRandom(seed, 1u, RESTIR_PT_DIMENSION_DIRECTION + 1u)));
        primaryTransmitRay.Direction = transmission.direction;
        primaryTransmitThroughput = transmission.valid ? primaryTransmitThroughput : float3(0.0f, 0.0f, 0.0f);
        const float liftBound = 1.0e-3f * length(position - cameraPosition) + 1.0e-4f;
        uint interfaces = 0u;
        g_pathTraceAdmitGlass = true;
        // The glass interfaces' cone: x1's own (a refraction keeps the camera pixel's spread).
        g_pathTraceHitCone = vertexCone;
        g_visibilityCone = vertexCone;

        [loop]
        for(uint trace = 0u; trace <= PATH_TRACE_GLASS_EVENT_LIMIT + 1u && any(primaryTransmitThroughput > 0.0f); ++trace)
        {
            PathTracePayload probe;
            probe.hitDistance = -1.0f;
            probe.geometricNormal = float3(0.0f, 0.0f, 1.0f);
            probe.shadingNormal = float3(0.0f, 0.0f, 1.0f);
            probe.uv = float2(0.0f, 0.0f);
            probe.materialIndex = 0u;
            probe.rayConeHit = RAY_CONE_HIT_LEVEL_ZERO;
            RestirPtHitIdentity probeIdentity;
            RestirPtTraceInline(primaryTransmitRay, probe, probeIdentity, true);
            ++result.continuationRays;

            if(probe.hitDistance < 0.0f)
            {
                break;
            }

            if(trace == 0u && probe.hitDistance < liftBound && dot(probe.geometricNormal, primaryTransmitRay.Direction) < 0.0f)
            {
                primaryTransmitRay.Origin += primaryTransmitRay.Direction * (probe.hitDistance + 1.0e-4f);
                continue;
            }

            const uint glassEvent = RestirPtGlassInterface(probe, primaryTransmitRay, primaryTransmitThroughput, seed, 1u,
                interfaces);

            if(glassEvent == PATH_TRACE_GLASS_NONE)
            {
                break;
            }

            if(glassEvent == PATH_TRACE_GLASS_STOP)
            {
                primaryTransmitThroughput = float3(0.0f, 0.0f, 0.0f);
            }
        }

        g_pathTraceAdmitGlass = false;
    }
#endif
    float3 throughput = float3(1.0f, 1.0f, 1.0f);
    float3 diffuseShare = float3(1.0f, 1.0f, 1.0f);
    float survival = 1.0f;
    // M5.1-4: the prefix's reconnection state.
    RestirPtPrefixState prefix = (RestirPtPrefixState)0;

#if defined(RESTIR_PT_HYBRID_GI)
    // K2: x1's continuation as K1 left it, then what the loop below does at x1 after its ray: the GI collection, x2's own
    // emission, and x2's surface.
    if(stage == RESTIR_PT_STAGE_SECOND)
    {
        PathTracePayload payload;
        result.primaryHitDistance = handoff.hitDistance;
        result.primarySpecular = handoff.lobe != RESTIR_PT_LOBE_COSINE;
        throughput = handoff.throughput;
        diffuseShare = handoff.diffuseShare;
        survival = handoff.survival;
        prefix.lobes = handoff.lobe;
        g_restirPtGiPdf = handoff.giPdf;
        g_restirPtGiCollect = handoff.giPdf > 0.0f;
        g_restirPtGiLobeWeight = throughput;

        if(!RestirPtRebuildHit(handoff, position, payload))
        {
            return result;
        }

        // Memory phase D: x2's cone (x1's continuation cone, RestirPtRebuildHit, at x2) and curvature.
        vertexCone.width = RayConeWidthAt(g_pathTraceHitCone, handoff.hitDistance);
        vertexCone.spread = g_pathTraceHitCone.spread;
        vertexCurvature = RayConeHitCurvature(payload.rayConeHit);

        if(!handoff.reliefBlocked)
        {
            float3 emission = PathTraceHitEmission(payload);

            if(any(emission > 0.0f))
            {
                emission *= PathTraceMeshLightHitWeight(payload, handoff.direction, handoff.pdfAll, handoff.nonDelta);
            }

            if(any(emission > 0.0f))
            {
                const float3 contribution = throughput * emission;
                RestirPtStreamCandidate(result.stream, RestirPtMakeCandidate(contribution, contribution * diffuseShare, survival,
                    2u, RESTIR_PT_END_EMISSION, 0u), 0.0f);
            }
        }

        // Path regularization: x2 behind x1's non-delta bounce. Behind clear glass or a mirror the camera sees x2: unchanged.
        g_pathTraceRoughnessFloor = handoff.lobe != RESTIR_PT_LOBE_DELTA ? restirPtRoughnessFloor : 0.0f;
        float3 decalEmission = float3(0.0f, 0.0f, 0.0f);
        const bool built = maxPathDepth >= 2u && PathTraceBuildSurfaceWithDecalEmission(payload, handoff.direction,
            PathTraceDecalsWithLightWeight(RestirPtDecalsAt(position, vertexCone), handoff.pdfAll, handoff.nonDelta,
            handoff.hitDistance), surface, decalEmission);
        g_pathTraceRoughnessFloor = 0.0f;

        if(!built)
        {
            return result;
        }

        // p5-emissive-lights: x2's emissive decals (its surface build resolves them), streamed and weighted as x2's own
        // emission is (above).
        if(!handoff.reliefBlocked && any(decalEmission > 0.0f))
        {
            const float3 contribution = throughput * decalEmission * sceneEmissionScale;
            RestirPtStreamCandidate(result.stream, RestirPtMakeCandidate(contribution, contribution * diffuseShare, survival,
                2u, RESTIR_PT_END_EMISSION, 0u), 0.0f);
        }
    }
#endif

    [loop]
    for(uint vertex = stage == RESTIR_PT_STAGE_SECOND ? 2u : 1u; vertex <= maxPathDepth; ++vertex)
    {
#if defined(RESTIR_PT_HYBRID_GI)
        // x2 of a GI path: the secondary surface the GI sample stores.
        if(vertex == 2u && g_restirPtGiCollect)
        {
            g_restirPtGiPosition = position;
            g_restirPtGiNormal = surface.geometricNormal;
            g_restirPtGiValid = true;
        }
#endif
        const bool hasNonDeltaLobe = !surface.deltaSpecular || surface.deltaProbability < 1.0f;
        // Memory phase D: this vertex's shadow rays and light samples read textures with its cone.
        g_visibilityCone = vertexCone;

        if(RESTIR_PT_COUNTERS_COMPILED && vertex <= 3u)
        {
            // RT perf round 7: how often a path vertex has a layered material (raw lobe bits, which the base tier folds).
            RestirPtCount(RESTIR_PT_COUNTER_LAYERED + vertex - 1u, 1u);
            RestirPtCount(RESTIR_PT_COUNTER_LAYERED + 2u + vertex,
                (surface.material.lobeFlags & RESTIR_PT_LAYERED_LOBE_FLAGS) != 0u ? 1u : 0u);
        }
#if !GPU_MATERIAL_HIT_FEATURES
        // The bounce split's plain K2 shades x3 of a camera mirror chain without the features it compiles out (D7): how many x3
        // it shades, and how many of their materials have one.
        if(RESTIR_PT_COUNTERS_COMPILED && vertex >= 3u)
        {
            RestirPtCount(RESTIR_PT_COUNTER_LAYERED + 6u, 1u);
            RestirPtCount(RESTIR_PT_COUNTER_LAYERED + 7u,
                (surface.material.lobeFlags & GPU_MATERIAL_HIT_FEATURE_FLAGS) != 0u ? 1u : 0u);
        }
#endif
        // A k = 2 candidate's diffuse part is its own lobe split; deeper candidates carry x1's (diffuseShare).
        const bool primary = stage == RESTIR_PT_STAGE_FIRST;
        // M5.1-4: at the reconnection vertex x_k, x_k as a shift sees it (seen along omega'), for its cached terms. If it
        // cannot be built, x_k does not qualify after all (never observed; decision D2).
        PathTraceSurface reconnectionSurface = surface;

        if(RESTIR_PT_TRACKS_RECONNECTION && prefix.rc.index == vertex &&
            !PathTraceBuildSurfaceWithDecals(prefix.vertexPayload, prefix.reconnectionDirection,
                RestirPtDecalsAt(position, vertexCone), reconnectionSurface))
        {
            prefix.rc = RestirPtNoReconnection();
        }

#if defined(RESTIR_PT_VISIBILITY_LAST)
        RestirPtPendingNee pendingTable = RestirPtNoPendingNee();
        RestirPtPendingNee pendingSun = RestirPtNoPendingNee();
        uint pendingDirectional = 0u;
#endif

        // K1 samples no light: the RTXDI direct pass estimates x1's.
        if(hasNonDeltaLobe && stage != RESTIR_PT_STAGE_FIRST)
        {
            float3 diffuse;
            uint lightIndex;
            RestirPtNeeParts parts;
            // The vertex's NEE sum (the clamp indicator only).
            float3 vertexNee = float3(0.0f, 0.0f, 0.0f);

            // Finite table lights: RIS over the light tile.
            float sourceWeight;
            float3 contribution = RestirPtTableLightNee(surface, position, seed, vertex,
                RestirPtSamplesMeshLights(vertex, prefix.lobes),
                RestirPtTileBase(pixel, sampleIndex, vertex),
                result.shadowRays, diffuse, lightIndex, parts, sourceWeight);

            RestirPtApplyPrimaryRelief(primary, firstVertex, parts, contribution, diffuse);

            if(primary && (restirPtFlags & RESTIR_PT_FLAG_INJECT_CANDIDATE_NAN) != 0u && RestirPtInjectedPixel(pixel))
            {
                contribution = asfloat(0x7FC00000u).xxx;
            }


            // RT perf round 8 (RESTIR_PT_MERGED_ENVIRONMENT): the RIS may have selected the environment's candidate.
            const bool environmentSelected = g_restirPtNeeEnvironment;
            RestirPtCandidate tableCandidate = RestirPtWithReconnection(RestirPtMakeCandidate(throughput * contribution,
                primary ? diffuse : throughput * contribution * diffuseShare, survival, vertex + 1u,
                environmentSelected ? RESTIR_PT_END_ENVIRONMENT : RESTIR_PT_END_TABLE, environmentSelected ? 0u : lightIndex),
                RestirPtNeeReconnection(prefix, vertex, parts, throughput * contribution,
                environmentSelected ? RESTIR_PT_LIGHT_ENVIRONMENT : RESTIR_PT_LIGHT_ANALYTIC, environmentSelected ? 0u :
                lightIndex, reconnectionSurface), prefix.lobes);
            tableCandidate.sourceWeight = sourceWeight;
#if defined(RESTIR_PT_VISIBILITY_LAST)
            pendingTable = RestirPtMakePendingNee(tableCandidate, parts.direction, parts.distance);
#else
            RestirPtStreamCandidate(result.stream, tableCandidate,
                RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_STREAM));
#endif
            vertexNee += throughput * contribution * sourceWeight;


            // Hybrid (ENGINE_RESTIR_PT_HYBRID=1): the RTXDI direct pass estimates all of x1's direct light, so x1 samples
            // no directional table light, sun or environment here (the table lights' NEE above returned nothing at x1).
            if(!primary)
            {
            // Loaded here, not once per path: held from the start they were live across x1's rays.
            const PathTraceSun sun = PathTraceFrameSun();
            const LightSamplingConstants sampling = LightSamplingLoadConstants(restirPtLightSamplingIndex);
            const bool samplingValid = restirPtLightSamplingIndex != 0xFFFFFFFFu && sampling.valid != 0u &&
                sampling.tableLightCount == sceneLightCount;
            // The sun and the environment: one MIS-weighted sample each. M5.6 B4 cost attribution (diagnostic only,
            // biased: timing): restirPtDiagnosticFlags bit 0 skips the sun's NEE stream, bit 1 the environment's.
#if !defined(RTPERF_DISTANT_ROULETTE)
            const float sunProbability = 1.0f;
            const float environmentProbability = 1.0f;
            const bool sunRuns = true;
            const bool environmentRuns = true;
#else
            const float localEstimate = g_restirPtTableLocalEstimate;
            const float sunEstimate = PathTraceLuminance(sun.irradiance) * saturate(dot(surface.normal, sun.directionToSun)) *
                INV_PI;
            const float sunProbability = RestirPtDistantProbability(sunEstimate, localEstimate);
            const float environmentProbability = RestirPtDistantProbability(environmentEstimate, localEstimate);
            // One uniform per wave (the first active lane's), so a wave skips a stream together: a lane-by-lane decision
            // leaves almost every wave with some lane running the stream, which then costs the whole wave. Each lane's
            // uniform stays independent of its own path, so each lane's estimate stays unbiased.
            const bool sunRuns = sunProbability >= 1.0f ||
                WaveReadLaneFirst(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_SUN_ROULETTE)) < sunProbability;
            const bool environmentRuns = environmentProbability >= 1.0f ||
                WaveReadLaneFirst(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_ENVIRONMENT_ROULETTE)) <
                environmentProbability;

            if(RESTIR_PT_COUNTERS_COMPILED)
            {
                RestirPtCountDistantRoulette(0u, PathTraceSunHasEnergy(sun), sunRuns, sunProbability, sunEstimate,
                    localEstimate);
                RestirPtCountDistantRoulette(1u, PathTraceEnvironmentSamplingEnabled(environment), environmentRuns,
                    environmentProbability, environmentEstimate, localEstimate);
            }
#endif

            // Directional table lights (enumerated, each its own delta sample and domain), then the sun (one MIS-weighted
            // sample), in that order. Bounce kernel optimization (2026-12-02): one loop with one NEE evaluation, so the
            // kernel carries a single inlined copy of the BSDF evaluation and shadow ray for both (the estimate is unchanged).
            const uint directionalCount = samplingValid ? min(sampling.directionalCount, 8u) : 0u;
            const bool sunSampled = PathTraceSunHasEnergy(sun) && (restirPtDiagnosticFlags & 1u) == 0u && sunRuns;
            const uint distantCount = directionalCount + (sunSampled ? 1u : 0u);

            for(uint distant = 0u; distant < distantCount; ++distant)
            {
                const bool sunSample = distant == directionalCount;
                uint directionalLight = 0u;
                PathTraceLightSample lightSample;
                float cloudShadow = 1.0f;

                if(sunSample)
                {
                    const float2 sunRandom = float2(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_SUN),
                        RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_SUN + 1u));
                    lightSample = PathTraceSampleSun(sun, sunRandom);
                    cloudShadow = SkyFrameCloudShadow(skyFrameInfoIndex, position);
                }
                else
                {
                    directionalLight = LightSamplingDirectionalLight(sampling, distant);
                    lightSample = PathTraceSampleTableLight(SceneLightLoad(sceneLightBufferIndex, directionalLight), position);
                }

                contribution = RestirPtSingleLightNee(surface, position, lightSample, result.shadowRays, diffuse, parts,
                    cloudShadow);
                RestirPtZeroSingleNee(sunSample ? 1u : 0u);
                RestirPtApplyPrimaryRelief(primary, firstVertex, parts, contribution, diffuse);

                if(!sunSample)
                {
                    // P3: a directional table light is rebuilt from its index too (fixed direction; p_1 = 1).
                    parts.incident = lightSample.radiance;
                    parts.inverseSourcePdf = 1.0f;
                    parts.tableLight = true;
                }

                const float probability = sunSample ? sunProbability : 1.0f;
#if defined(RESTIR_PT_VISIBILITY_LAST)
                const RestirPtPendingNee pending = RestirPtMakePendingNee(RestirPtMakeCandidate(throughput * contribution,
                    throughput * contribution * diffuseShare, survival, vertex + 1u, sunSample ? RESTIR_PT_END_SUN :
                    RESTIR_PT_END_DIRECTIONAL, directionalLight), lightSample.direction, lightSample.distance);

                if(sunSample)
                {
                    pendingSun = pending;
                }
                else
                {
                    RWByteAddressBuffer scratch = ResourceDescriptorHeap[hybridGiSampleIndex];
                    scratch.Store(RestirPtPendingAddress(pixel, distant), pending.distance > 0.0f ?
                        RestirPtPackPending(pending.value) : 0u);
                    pendingDirectional = distant + 1u;
                }
#else
                RestirPtStreamCandidate(result.stream, RestirPtWithReconnection(RestirPtMakeCandidate(
                    throughput * contribution, primary ? diffuse : throughput * contribution * diffuseShare,
                    survival * probability, vertex + 1u, sunSample ? RESTIR_PT_END_SUN : RESTIR_PT_END_DIRECTIONAL,
                    directionalLight), RestirPtNeeReconnection(prefix, vertex, parts, throughput * contribution,
                    sunSample ? RESTIR_PT_LIGHT_SUN : RESTIR_PT_LIGHT_ANALYTIC, directionalLight, reconnectionSurface),
                    prefix.lobes), RestirPtRandom(seed, vertex, sunSample ? RESTIR_PT_DIMENSION_STREAM + 1u :
                    RESTIR_PT_DIMENSION_STREAM + 8u + distant));
#endif
                vertexNee += throughput * contribution / probability;
            }

#if !defined(RESTIR_PT_MERGED_ENVIRONMENT)
#if !defined(RTPERF_DISTANT_ROULETTE)
            const PathTraceEnvironment environment = PathTraceFrameEnvironment();
#endif

            if(PathTraceEnvironmentSamplingEnabled(environment) && (restirPtDiagnosticFlags & 2u) == 0u &&
                environmentRuns)
            {
                const float4 environmentRandom = float4(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_ENVIRONMENT),
                    RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_ENVIRONMENT + 1u),
                    RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_ENVIRONMENT + 2u),
                    RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_ENVIRONMENT + 3u));
                g_restirPtSkipVisibility = (restirPtDiagnosticFlags & RESTIR_PT_DIAG_ENV_NO_SHADOW) != 0u;
                contribution = RestirPtSingleLightNee(surface, position, RestirPtSampleEnvironment(environment,
                    environmentRandom), result.shadowRays, diffuse, parts);
                g_restirPtSkipVisibility = false;
                RestirPtZeroSingleNee(2u);
                RestirPtApplyPrimaryRelief(primary, firstVertex, parts, contribution, diffuse);
                RestirPtStreamCandidate(result.stream, RestirPtWithReconnection(RestirPtMakeCandidate(
                    throughput * contribution, primary ? diffuse : throughput * contribution * diffuseShare,
                    survival * environmentProbability, vertex + 1u, RESTIR_PT_END_ENVIRONMENT, 0u),
                    RestirPtNeeReconnection(prefix, vertex, parts, throughput * contribution, RESTIR_PT_LIGHT_ENVIRONMENT, 0u,
                    reconnectionSurface), prefix.lobes), RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_STREAM + 2u));
                vertexNee += throughput * contribution / environmentProbability;
            }
#endif

            }

            if(vertex >= 2u && PathTraceLuminance(vertexNee / survival) > PATH_TRACE_INDIRECT_LUMINANCE_CLAMP)
            {
                ++result.wouldClamp;
            }
        }

        // One lobe, one continuation.
        const float3 lobeRandom = float3(RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_LOBE),
            RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_DIRECTION),
            RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_DIRECTION + 1u));
#if defined(PATH_TRACE_TRANSMISSION)
        // P-03: x1's transmission lobe (RestirPtPrimaryTransmission), selected by the lobe random's own interval.
        RestirPtLobeSample lobeSample;
        const float transmitProbability = primary ? primaryTransmitProbability : 0.0f;
        const bool primaryTransmit = primary && primaryTransmitChosen;

        if(primaryTransmit)
        {
            // The pre-pass's own random numbers (x1's direction dimensions), so the weight matches its direction.
            lobeSample = RestirPtPrimaryTransmission(surface, lobeRandom.yz);
            lobeSample.direction = primaryTransmitRay.Direction;
            lobeSample.weight *= primaryTransmitThroughput * primaryTransmitScale;
            lobeSample.valid = lobeSample.valid && any(lobeSample.weight > 0.0f);
        }

        else
        {
            const float otherProbability = 1.0f - transmitProbability;
            lobeSample = RestirPtSampleLobe(surface, float3((lobeRandom.x - transmitProbability) / otherProbability,
                lobeRandom.yz));
            lobeSample.weight /= otherProbability;
            lobeSample.diffuseWeight /= otherProbability;
        }
#else
        const RestirPtLobeSample lobeSample = RestirPtSampleLobe(surface, lobeRandom);
#endif

#if defined(RESTIR_PT_VISIBILITY_LAST)
        bool continues = lobeSample.valid;
#else
        if(!lobeSample.valid)
        {
            break;
        }

        const bool continues = true;
#endif
        if(primary && continues)
        {
            diffuseShare = RestirPtDiffuseShare(lobeSample);
            result.primarySpecular = lobeSample.lobe != RESTIR_PT_LOBE_COSINE;

        }

        // M5.1-4: the sampled lobes at x1 and x2 (pathFlags bits 20-23), and x_k's continuation once x_k is this vertex.
        if(vertex <= 2u)
        {
            prefix.lobes |= (lobeSample.lobe & 3u) << (2u * (vertex - 1u));
        }

        if(RESTIR_PT_TRACKS_RECONNECTION && prefix.rc.index == vertex)
        {
            // x_k's continuation terms as a shift evaluates them: the sampled lobe lambda_k (stored, P1), with x_k seen
            // along omega', its weight and density toward the base path's continuation direction. Where that lobe has no
            // density or BSDF value there (the direction can fall below the horizon seen along omega'; spec section 5,
            // step 5: reject when f = 0), x_k does not qualify after all: the reconnection is dropped, and a later
            // vertex or the forced NEE rule may qualify (decision D2). Candidates already streamed from x_k's NEE keep
            // their own, valid reconnection.
            const float storedLobeDensity = RestirPtLobeDensity(reconnectionSurface, lobeSample.lobe, lobeSample.direction);
            prefix.rc.vertexLobe = lobeSample.lobe;
            prefix.continuationDirection = lobeSample.direction;
            prefix.continuationWeight = float3(0.0f, 0.0f, 0.0f);
            prefix.continuationDensity = storedLobeDensity;

            if(storedLobeDensity > 0.0f)
            {
                float3 diffuseValue;
                prefix.continuationWeight = RestirPtEvaluateLobe(reconnectionSurface, lobeSample.lobe, lobeSample.direction,
                    diffuseValue) * PathTraceSurfaceCosine(reconnectionSurface, lobeSample.direction) / storedLobeDensity;
            }

            // M5.4 C4: the inverse ray footprint for the BSDF-sampled omega_k (this continuation, or the escape it becomes),
            // with x_k seen along omega' as a shift sees it. Failing it, x_k does not qualify for this path: reconnection
            // is postponed (a later vertex, the environment-endpoint rule, or replay-only).
            bool inversePasses = true;

            if(RestirPtFootprintCriteria() && any(prefix.continuationWeight > 0.0f))
            {
                const bool diffuseOnly = !reconnectionSurface.deltaSpecular &&
                    !(reconnectionSurface.specularProbability > 0.0f);
                RestirPtCount(RESTIR_PT_COUNTER_FOOTPRINT + (diffuseOnly ? 7u : 2u), 1u);
                inversePasses = RestirPtInverseFootprintPasses(reconnectionSurface, lobeSample.direction,
                    prefix.previousCosine, prefix.reconnectionDistance, prefix.footprintThreshold);
                RestirPtCount(RESTIR_PT_COUNTER_FOOTPRINT + 3u, !diffuseOnly && inversePasses ? 1u : 0u);
            }

            if(!any(prefix.continuationWeight > 0.0f) || !inversePasses)
            {
                const uint lobes = prefix.lobes;
                prefix = (RestirPtPrefixState)0;
                prefix.lobes = lobes;
            }
        }

        const bool continuationRough = RestirPtLobeRough(surface, lobeSample.lobe);
#if defined(PATH_TRACE_TRANSMISSION)
        float3 nextThroughput = throughput * lobeSample.weight;
#else
        const float3 nextThroughput = throughput * lobeSample.weight;
#endif

        // Russian roulette after the continuation is sampled, initial sampling only (supplemental section 6): the
        // survival probability enters the candidates' PSS density, never their contribution.
        if(continues && restirPtRouletteFromVertex != 0u && vertex >= restirPtRouletteFromVertex)
        {
            const float continueProbability = min(max(nextThroughput.r, max(nextThroughput.g, nextThroughput.b)), 0.95f);

            if(!(continueProbability > 0.0f) || RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_ROULETTE) >=
                continueProbability)
            {
#if defined(RESTIR_PT_VISIBILITY_LAST)
                continues = false;
#else
                break;
#endif
            }

            survival *= continueProbability;
        }

        // POM B2 (direct light only, decision 8): a continuation into the relief around the raster primary would meet
        // the relief, which the acceleration structure does not hold. Its escape to the sun or sky is direct light and
        // is blocked like the NEE it shares MIS weights with; a bounce goes on, standing in for the light the relief's
        // own walls would reflect (inter-reflection inside the relief is not traced).
        const bool reliefBlocked = primary && continues && RestirPtPrimaryReliefBlocksOther(firstVertex, lobeSample.direction);
#if defined(RESTIR_PT_HYBRID_GI)
        // Whether x1's continuation starts a GI sample if it hits x2 (below), and the sample's density: before the rays, so that
        // x1's surface is not held across them.
        // (RESTIR_PT_HYBRID_GI 0, ENGINE_RESTIR_PT_HYBRID_GI=0: no GI samples; the buffer carries only K1's record and scratch.)
        const bool giBounce = RESTIR_PT_HYBRID_GI != 0 && primary && continues && lobeSample.lobe == RESTIR_PT_LOBE_COSINE && !reliefBlocked &&
            PathTraceSurfaceCosine(surface, lobeSample.direction) > 1.0e-3f;

        if(giBounce)
        {
            g_restirPtGiPdf = RestirPtLobeProbability(surface, lobeSample.lobe) *
                RestirPtLobePdf(surface, lobeSample.lobe, lobeSample.direction);
        }
#endif

#if RESTIR_PT_BOUNCE_TAIL
        // Wavefront W1: a path that ends at x3 (SHARC's ending or the depth limit; or ends here) leaves its rays to x2 trace.
        // Frames with directional table lights keep their pending values in the GI planes, which x3 shade does not read: those
        // stay in K2.
        if(stage == RESTIR_PT_STAGE_SECOND && vertex == 2u && restirPtBounceTailIndex != 0xFFFFFFFFu && pendingDirectional == 0u &&
            (!continues || maxPathDepth == 2u || (maxPathDepth >= 3u && restirPtSharcCapacity != 0u &&
            !(lobeSample.lobe == RESTIR_PT_LOBE_DELTA && (prefix.lobes & 3u) == RESTIR_PT_LOBE_DELTA))))
        {
            const bool hasTable = pendingTable.distance > 0.0f;
            const bool hasSun = pendingSun.distance > 0.0f;
            uint origins = 0u;
            float3 originA = float3(0.0f, 0.0f, 0.0f);
            float3 originB = float3(0.0f, 0.0f, 0.0f);
            bool tableB = false;
            bool sunB = false;
            bool continuationB = false;
            bool placed = true;

            if(hasTable)
            {
                placed = RestirPtTailOrigin(PathTraceSurfaceRayOrigin(position, surface, pendingTable.direction), origins,
                    originA, originB, tableB);
            }

            if(placed && hasSun)
            {
                placed = RestirPtTailOrigin(PathTraceSurfaceRayOrigin(position, surface, pendingSun.direction), origins,
                    originA, originB, sunB);
            }

            if(placed && continues)
            {
                placed = RestirPtTailOrigin(PathTraceSurfaceRayOrigin(position, surface, lobeSample.direction), origins,
                    originA, originB, continuationB);
            }

            if(placed)
            {
                const uint slot = g_restirPtTailSlot;
                const bool hasSums = any(result.stream.sum != 0.0f) || any(result.stream.diffuseSum != 0.0f);
                const bool collect = g_restirPtGiCollect;
                const uint flags = RESTIR_PT_TAIL_DEFERRED | (continues ? RESTIR_PT_TAIL_CONTINUES : 0u) |
                    ((lobeSample.lobe & 3u) << 2u) | ((handoff.lobe & 3u) << 4u) |
                    (!continuationRough ? RESTIR_PT_TAIL_SHARP : 0u) |
                    (hasNonDeltaLobe && RestirPtSamplesMeshLights(vertex, prefix.lobes) ? RESTIR_PT_TAIL_MESH_LIGHTS : 0u) |
                    (hasTable ? RESTIR_PT_TAIL_HAS_TABLE : 0u) | (hasSun ? RESTIR_PT_TAIL_HAS_SUN : 0u) |
                    (hasSums ? RESTIR_PT_TAIL_HAS_SUMS : 0u) | (collect ? RESTIR_PT_TAIL_COLLECT : 0u) |
                    (tableB ? RESTIR_PT_TAIL_TABLE_B : 0u) | (sunB ? RESTIR_PT_TAIL_SUN_B : 0u) |
                    (continuationB ? RESTIR_PT_TAIL_CONTINUATION_B : 0u) |
                    (continues && maxPathDepth >= 3u ? RESTIR_PT_TAIL_SHARC : 0u);
                RestirPtTailStore(slot, RESTIR_PT_TAIL_FLAGS, flags);
                RestirPtTailStore(slot, RESTIR_PT_TAIL_PIXEL, pixel.x | (pixel.y << 16u));
                RestirPtTailStore3(slot, RESTIR_PT_TAIL_POSITION, position);

                if(origins >= 1u)
                {
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_ORIGIN_A, originA);
                }

                if(origins >= 2u)
                {
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_ORIGIN_B, originB);
                }

                RestirPtTailStore(slot, RESTIR_PT_TAIL_HIT_DISTANCE, asuint(handoff.hitDistance));
                RestirPtTailStore(slot, RESTIR_PT_TAIL_NORMALIZED, asuint(handoff.normalizedHitDistance));
                const uint3 share = uint3(round(saturate(diffuseShare) * 1023.0f));
                RestirPtTailStore(slot, RESTIR_PT_TAIL_SHARE, share.r | (share.g << 10u) | (share.b << 20u));

                if(collect)
                {
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_NORMAL, surface.geometricNormal);
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_GI_WEIGHT, g_restirPtGiLobeWeight);
                    RestirPtTailStore(slot, RESTIR_PT_TAIL_GI_PDF, asuint(g_restirPtGiPdf));
                }

                if(hasSums)
                {
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_SUMS, result.stream.sum);
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_SUMS + 3u, result.stream.diffuseSum);
                }

                if(hasTable || hasSun)
                {
                    RestirPtTailStore(slot, RESTIR_PT_TAIL_SHADOW_CONE, asuint(g_visibilityCone.width));
                    RestirPtTailStore(slot, RESTIR_PT_TAIL_SHADOW_CONE + 1u, asuint(g_visibilityCone.spread));
                }

                if(hasTable)
                {
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_TABLE, pendingTable.direction);
                    RestirPtTailStore(slot, RESTIR_PT_TAIL_TABLE + 3u, asuint(pendingTable.distance));
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_TABLE + 4u, pendingTable.value);
                }

                if(hasSun)
                {
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_SUN, pendingSun.direction);
                    RestirPtTailStore(slot, RESTIR_PT_TAIL_SUN + 3u, asuint(pendingSun.distance));
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_SUN + 4u, pendingSun.value);
                }

                if(continues)
                {
                    const RayCone continuationCone = RayConeScatter(vertexCone, 0.0f, vertexCurvature, PathTraceConeAlpha(surface,
                        lobeSample.lobe == RESTIR_PT_LOBE_COSINE, lobeSample.lobe == RESTIR_PT_LOBE_DELTA));
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_CONTINUATION, lobeSample.direction);
                    RestirPtTailStore3(slot, RESTIR_PT_TAIL_CONTINUATION + 3u, nextThroughput);
                    RestirPtTailStore(slot, RESTIR_PT_TAIL_CONTINUATION + 6u, asuint(survival));
                    RestirPtTailStore(slot, RESTIR_PT_TAIL_CONTINUATION + 7u, asuint(lobeSample.pdfAll));
                    RestirPtTailStore(slot, RESTIR_PT_TAIL_CONTINUATION + 8u, asuint(PathTraceGGXAlpha(surface.material.roughness)));
                    RestirPtTailStore(slot, RESTIR_PT_TAIL_CONTINUATION + 9u, asuint(continuationCone.width));
                    RestirPtTailStore(slot, RESTIR_PT_TAIL_CONTINUATION + 10u, asuint(continuationCone.spread));
                }

                result.deferred = true;
                return result;
            }
        }
#endif

#if defined(RESTIR_PT_VISIBILITY_LAST)
        // The vertex's shadow rays, in the order its samples were drawn: the table lights' (or environment's), each directional
        // table light's, the sun's. One loop, so the kernel has one shadow ray.
        const uint pendingCount = stage == RESTIR_PT_STAGE_FIRST ? 0u : pendingDirectional + 2u;

        [loop]
        for(uint pendingIndex = 0u; pendingIndex < pendingCount; ++pendingIndex)
        {
            float pendingDistance = pendingIndex == 0u ? pendingTable.distance : pendingSun.distance;
            float3 pendingDirection = pendingIndex == 0u ? pendingTable.direction : pendingSun.direction;
            float3 pendingValue = pendingIndex == 0u ? pendingTable.value : pendingSun.value;

            [branch]
            if(pendingIndex != 0u && pendingIndex + 1u < pendingCount)
            {
                RWByteAddressBuffer scratch = ResourceDescriptorHeap[hybridGiSampleIndex];
                pendingValue = RestirPtUnpackPending(scratch.Load(RestirPtPendingAddress(pixel, pendingIndex - 1u)));
                pendingDistance = any(pendingValue > 0.0f) ? PATH_TRACE_DISTANT_LIGHT_DISTANCE : 0.0f;
                pendingDirection = PathTraceSampleTableLight(SceneLightLoad(sceneLightBufferIndex, LightSamplingDirectionalLight(
                    LightSamplingLoadConstants(restirPtLightSamplingIndex), pendingIndex - 1u)), position).direction;
            }

            if(!(pendingDistance > 0.0f))
            {
                continue;
            }

#if defined(PATH_TRACE_TRANSMISSION)
            g_pathTraceShadowTint = float3(1.0f, 1.0f, 1.0f);
#endif

            if(PathTraceSurfaceVisible(position, surface, pendingDirection, pendingDistance, result.shadowRays))
            {
#if defined(PATH_TRACE_TRANSMISSION)
                pendingValue *= g_pathTraceShadowTint;
#endif
                RestirPtAddToStream(result.stream, pendingValue, pendingValue * diffuseShare);
            }
        }

        if(!continues)
        {
            break;
        }
#endif


        RayDesc ray;
        ray.Origin = PathTraceSurfaceRayOrigin(position, surface, lobeSample.direction);
#if defined(PATH_TRACE_TRANSMISSION)
        if(primaryTransmit)
        {
            ray.Origin = primaryTransmitRay.Origin;
        }
#endif
        ray.Direction = lobeSample.direction;
        ray.TMin = 0.0f;
        ray.TMax = PATH_TRACE_DISTANT_LIGHT_DISTANCE;

        PathTracePayload payload;
        payload.hitDistance = -1.0f;
        payload.geometricNormal = float3(0.0f, 0.0f, 1.0f);
        payload.shadingNormal = float3(0.0f, 0.0f, 1.0f);
        payload.uv = float2(0.0f, 0.0f);
        payload.materialIndex = 0u;
        payload.rayConeHit = RAY_CONE_HIT_LEVEL_ZERO;
        RestirPtHitIdentity identity;
        // Memory phase D: the continuation's cone, widened here by this vertex's curvature and sampled lobe; its hit, its alpha
        // tests and the reconnection rebuild below read it.
        const float continuationConeAlpha = PathTraceConeAlpha(surface, lobeSample.lobe == RESTIR_PT_LOBE_COSINE,
            lobeSample.lobe == RESTIR_PT_LOBE_DELTA);
        const RayCone continuationCone = RayConeScatter(vertexCone, 0.0f, vertexCurvature, continuationConeAlpha);
        g_pathTraceHitCone = continuationCone;
        g_visibilityCone = continuationCone;
#if defined(PATH_TRACE_TRANSMISSION)
        // P-03: x1's transmission continues from the glass's last interface (traced before the loop); its hit there is
        // admitted even when it is glass (the opaque base PathTraceGlassEvent's selection left to shade).
        g_pathTraceAdmitGlass = primaryTransmit;
#endif
        if(stage == RESTIR_PT_STAGE_FIRST)
        {
            RestirPtTraceInline(ray, payload, identity, false);
        }
        else
        {
            RestirPtTraceContinuation(ray, payload, identity, surface, lobeSample.lobe);
        }

        ++result.continuationRays;
#if defined(PATH_TRACE_TRANSMISSION)
        g_pathTraceAdmitGlass = false;
        // P-03 phase 3: glass this segment passed tints everything after it.
        const float3 passedGlassTint = g_restirPtPassedGlassTint;
        nextThroughput *= passedGlassTint;
#endif

        if(primary)
        {
            result.primaryHitDistance = payload.hitDistance < 0.0f ? PATH_TRACE_HALF_MAXIMUM : payload.hitDistance;
        }

        if(payload.hitDistance < 0.0f)
        {
            if(reliefBlocked)
            {
                break;
            }

            // BSDF-sampled escape: k = vertex + 1, technique BSDF.
            // M5.3 close-out (user-approved 2026-11-22): where a shift re-evaluates this escape from the stored rcWi (an
            // environment endpoint left by this vertex, or x_k = this vertex continuing straight to it; see
            // RestirPtEscapeReconnection), capture evaluates it as the shift does: at the decoded oct16 direction, with
            // the mixture density of the vertex as a shift sees it (x_k along omega'). The same-pixel shift then
            // reproduces F. Other escapes (replay-only, or x_k earlier on the path) are never re-evaluated from rcWi.
            const bool shiftEvaluatesEscape = RESTIR_PT_TRACKS_RECONNECTION && lobeSample.lobe != RESTIR_PT_LOBE_DELTA &&
                (prefix.rc.index == vertex || (prefix.rc.index == 0u && RestirPtLobeRough(surface, lobeSample.lobe)));
            float3 radiance;

            if(shiftEvaluatesEscape)
            {
                const float3 storedDirection = RestirPtStoredDirection(lobeSample.direction);
                const float storedDensity = prefix.rc.index == vertex ? PathTracePdf(reconnectionSurface, storedDirection) :
                    PathTracePdf(surface, storedDirection);
                radiance = RestirPtEscapeRadiance(position, storedDirection, false, storedDensity);
            }
            else
            {
                radiance = RestirPtEscapeRadiance(position, lobeSample.direction, lobeSample.lobe == RESTIR_PT_LOBE_DELTA,
                    lobeSample.pdfAll);
            }

            // Hybrid: a non-delta continuation leaving x1 that escapes is x1's direct light, which the RTXDI direct pass
            // estimated (the sun and the table lights through the non-delta lobes). Only the HDRI's BSDF-sampled share
            // remains, power-heuristic weighted against that pass's HDRI light sample, exactly as ReSTIR DI's indirect pass
            // adds it (PathTraceMissEnvironmentRadiance). A delta continuation keeps its full radiance.
            if(primary && lobeSample.lobe != RESTIR_PT_LOBE_DELTA)
            {
#if RTXDI_ENVIRONMENT_STRATEGY == RTXDI_ENVIRONMENT_STRATEGY_SEPARATE_MIS
                radiance = PathTraceMissEnvironmentRadiance(lobeSample.direction, lobeSample.pdfAll);
#else
                radiance = float3(0.0f, 0.0f, 0.0f);
#endif
            }

            const float3 contribution = nextThroughput * radiance;
            const float3 diffuse = contribution * diffuseShare;
            RestirPtStreamCandidate(result.stream, RestirPtWithReconnection(RestirPtMakeCandidate(contribution, diffuse,
                survival, vertex + 1u, RESTIR_PT_END_ESCAPE, 0u), RestirPtEscapeReconnection(prefix, vertex, surface,
                lobeSample, radiance, contribution), prefix.lobes),
                RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_STREAM + 3u));

            if(vertex >= 2u && PathTraceLuminance(contribution / survival) > PATH_TRACE_INDIRECT_LUMINANCE_CLAMP)
            {
                ++result.wouldClamp;
            }

            break;
        }

#if defined(RESTIR_PT_HYBRID_GI)
        // x1's continuation took the broad lobe and hit x2: collect the path's bounce light for the GI sample (its lobe
        // weight and lobe density at x1, as RestirPtSampleLobe computed them).
        // Grazing bounces (cosine at x1 below 1e-3) stay in this kernel's sum: dividing by their tiny lobe weight would
        // amplify any reconstruction difference in the GI pass.
        if(giBounce)
        {
            g_restirPtGiCollect = true;
            // x1's lobe weight (its throughput is 1), with the glass its ray passed.
            g_restirPtGiLobeWeight = nextThroughput;
        }

        // K1 ends here: K2 evaluates the hit.
        if(stage == RESTIR_PT_STAGE_FIRST)
        {
            handoff.valid = true;
            handoff.identity = identity;
            handoff.direction = lobeSample.direction;
            handoff.hitDistance = payload.hitDistance;
            handoff.throughput = nextThroughput;
            handoff.diffuseShare = diffuseShare;
            handoff.survival = survival;
            handoff.pdfAll = lobeSample.lobe == RESTIR_PT_LOBE_DELTA ? 0.0f : lobeSample.pdfAll;
            handoff.giPdf = giBounce ? g_restirPtGiPdf : 0.0f;
            handoff.lobe = lobeSample.lobe;
            handoff.nonDelta = hasNonDeltaLobe;
            handoff.reliefBlocked = reliefBlocked;
            handoff.sharp = !continuationRough;
            handoff.coneAlpha = continuationConeAlpha;
            return result;
        }
#endif

        // Forward transparency F0: x_(vertex+1)'s own emission through x_vertex's sampled lobe (k = vertex + 1; no MIS:
        // emissive surfaces are not lights, so the RTXDI direct pass never estimates it). Streamed before x3's cache ending
        // (SHARC's entries exclude a vertex's own emission) and before the depth limit, so the last traced ray's hit counts;
        // at x1 after the GI collection starts, so x2's emission is the GI sample's too. A continuation into the relief
        // around the raster primary is direct light the relief blocks.
        if(!reliefBlocked)
        {
            // Emissive mesh lights: weighted against x_vertex's light sampling of the same point, which only x1's (RTXDI's) and
            // a vertex behind a camera delta chain do; others leave mesh lights to these hits (weight 1).
            float3 emission = PathTraceHitEmission(payload);

            if(any(emission > 0.0f))
            {
                emission *= PathTraceMeshLightHitWeight(payload, lobeSample.direction,
                    lobeSample.lobe == RESTIR_PT_LOBE_DELTA ? 0.0f : lobeSample.pdfAll, hasNonDeltaLobe && (primary ||
                    RestirPtSamplesMeshLights(vertex, prefix.lobes)));
            }

            if(any(emission > 0.0f))
            {
                const float3 contribution = nextThroughput * emission;
                const float3 diffuse = contribution * diffuseShare;
                RestirPtStreamCandidate(result.stream, RestirPtWithReconnection(RestirPtMakeCandidate(contribution, diffuse,
                    survival, vertex + 1u, RESTIR_PT_END_EMISSION, 0u), RestirPtNoReconnection(), prefix.lobes),
                    RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_STREAM + 5u));

                if(vertex >= 2u && PathTraceLuminance(contribution / survival) > PATH_TRACE_INDIRECT_LUMINANCE_CLAMP)
                {
                    ++result.wouldClamp;
                }
            }
        }

#if defined(RESTIR_PT_SHARC)
        // SHARC: x2's continuation hit x3 (surface is still x2 here). Every path ends at x3: as the cache candidate where
        // SHARC admits x3 and holds an entry, with no further light otherwise. Mirror chains seen from the camera (x1 and x2
        // both delta) continue as without SHARC. The ending's reconnection data is never read (cache endings are not
        // reused), so x3's reconnection test is skipped.
        if(vertex == 2u && maxPathDepth >= 3u && restirPtSharcCapacity != 0u &&
            !(lobeSample.lobe == RESTIR_PT_LOBE_DELTA && (prefix.lobes & 3u) == RESTIR_PT_LOBE_DELTA))
        {
            float3 cacheNormal;
            bool cacheDelta;
            float3 cached;
            RestirPtCount(RESTIR_PT_COUNTER_SHARC, 1u);

            if(RestirPtSharcHitInputs(payload, ray.Direction, cacheNormal, cacheDelta) && RestirPtSharcLookup(ray.Origin +
                ray.Direction * payload.hitDistance, cacheNormal, cacheDelta, lobeSample.lobe,
                PathTraceGGXAlpha(surface.material.roughness), payload.hitDistance, cached))
            {
                const float3 contribution = nextThroughput * cached;
                RestirPtStreamCandidate(result.stream, RestirPtWithReconnection(RestirPtMakeCandidate(contribution,
                    contribution * diffuseShare, survival, vertex + 1u, RESTIR_PT_END_CACHE, 0u), RestirPtNoReconnection(),
                    prefix.lobes), RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_STREAM + 4u));
                RestirPtCount(RESTIR_PT_COUNTER_SHARC + 1u, 1u);
            }

            RestirPtStreamLastHitDecals(result, payload, ray, continuationCone, lobeSample.lobe == RESTIR_PT_LOBE_DELTA ? 0.0f :
                lobeSample.pdfAll, hasNonDeltaLobe && (primary || RestirPtSamplesMeshLights(vertex, prefix.lobes)),
                nextThroughput, diffuseShare, survival, vertex + 1u, prefix.lobes, reliefBlocked,
                RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_STREAM + 6u));
            break;
        }
#endif

        if(vertex == maxPathDepth)
        {
            RestirPtStreamLastHitDecals(result, payload, ray, continuationCone, lobeSample.lobe == RESTIR_PT_LOBE_DELTA ? 0.0f :
                lobeSample.pdfAll, hasNonDeltaLobe && (primary || RestirPtSamplesMeshLights(vertex, prefix.lobes)),
                nextThroughput, diffuseShare, survival, vertex + 1u, prefix.lobes, reliefBlocked,
                RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_STREAM + 6u));
            break;
        }

        const float3 previousPosition = position;
        position = ray.Origin + ray.Direction * payload.hitDistance;
        // Memory phase D: the next vertex's cone and curvature.
        vertexCone.width = RayConeWidthAt(continuationCone, payload.hitDistance);
        vertexCone.spread = continuationCone.spread;
        vertexCurvature = RayConeHitCurvature(payload.rayConeHit);

        // M5.1-4: x_(vertex+1) is the reconnection vertex when it is the first that meets the original criteria [P 14]:
        // the sampled lobe at x_vertex is rough, |x_vertex x_(vertex+1)| >= d_min, and x_(vertex+1) itself is rough.
        // Its cached terms use the geometry between the vertex positions themselves, as a shift evaluates it: the geometry
        // term, and x_vertex's lobe density and weight along omega' (evaluated here, while surface is still x_vertex).
        // x_(vertex+1) is rebuilt from its hit identity exactly as a shift rebuilds it (position and payload from the
        // per-instance transforms; the traced hit differs in the last bits, which matters at grazing angles). A vertex
        // that cannot be rebuilt, or that omega' puts outside x_vertex's lobe or BSDF (f = 0, specification section 5,
        // step 5), does not qualify (a shift could not reach it).
        float3 reconnectionVertex = position;
        PathTracePayload reconnectionPayload = payload;
        bool reconnectionRebuilt = false;

        if(RESTIR_PT_TRACKS_RECONNECTION && prefix.rc.index == 0u && continuationRough)
        {
            reconnectionRebuilt = RestirPtRebuildVertex(identity.instance, identity.primitive, identity.barycentrics,
                previousPosition, reconnectionVertex, reconnectionPayload);
        }

        float reconnectionDistance;
        const float3 reconnectionDirection = RestirPtReconnectionDirection(previousPosition, reconnectionVertex,
            reconnectionDistance);
        // M5.4 C4: the published criteria drop d_min (and x_k's roughness, below) for Eq. 5's forward ray footprint.
        const bool footprintCriteria = RestirPtFootprintCriteria();
        const bool reconnectionCandidate = reconnectionRebuilt && (footprintCriteria ||
            reconnectionDistance >= restirPtReconnectionMinDistance) && reconnectionDistance > 0.0f;
        float reconnectionDensity = 0.0f;
        float3 reconnectionWeight = float3(0.0f, 0.0f, 0.0f);
        float reconnectionCosine = 0.0f;
        bool forwardPasses = false;
        float previousCosine = 0.0f;

        if(reconnectionCandidate)
        {
            reconnectionDensity = RestirPtLobeDensity(surface, lobeSample.lobe, reconnectionDirection);

            if(reconnectionDensity > 0.0f)
            {
                float3 diffuseValue;
                reconnectionCosine = PathTraceSurfaceCosine(surface, reconnectionDirection);
                reconnectionWeight = RestirPtEvaluateLobe(surface, lobeSample.lobe, reconnectionDirection, diffuseValue) *
                    reconnectionCosine / reconnectionDensity;
            }

            if(footprintCriteria)
            {
                // Eq. 5 forward term at x_(vertex+1): x_vertex's marginal density along omega' times
                // G(x_vertex -> x_(vertex+1)), as RestirPtPairForward evaluates it in a shift.
                const float marginal = PathTracePdf(surface, reconnectionDirection);
                const float vertexCosine = abs(dot(reconnectionPayload.geometricNormal, reconnectionDirection));
                previousCosine = abs(dot(surface.geometricNormal, reconnectionDirection));
                forwardPasses = RestirPtFootprintPasses(marginal, vertexCosine, reconnectionDistance, footprintThreshold);
                RestirPtCount(RESTIR_PT_COUNTER_FOOTPRINT, 1u);
                RestirPtCount(RESTIR_PT_COUNTER_FOOTPRINT + 1u, forwardPasses ? 1u : 0u);
                const float ratio = marginal * vertexCosine * footprintThreshold > 0.0f ? abs(log10(reconnectionDistance *
                    reconnectionDistance / (marginal * vertexCosine * footprintThreshold))) : 1.0e30f;
                const uint proximityBin = ratio < 0.01f ? 0u : ratio < 0.03f ? 1u : ratio < 0.1f ? 2u : ratio < 0.3f ? 3u :
                    ratio < 1.0f ? 4u : 5u;
                RestirPtCount(RESTIR_PT_COUNTER_FOOTPRINT + 8u + proximityBin, 1u);
            }
        }

        // Path regularization: the vertex after this one, behind a non-delta bounce here or at x1.
        const bool onlyDelta = lobeSample.lobe == RESTIR_PT_LOBE_DELTA && (vertex == 1u || (prefix.lobes & 3u) ==
            RESTIR_PT_LOBE_DELTA);
        g_pathTraceRoughnessFloor = onlyDelta ? 0.0f : restirPtRoughnessFloor;
        float3 decalEmission;
        const bool built = PathTraceBuildSurfaceWithDecalEmission(payload, ray.Direction, PathTraceDecalsWithLightWeight(
            RestirPtDecalsAt(position, vertexCone), lobeSample.lobe == RESTIR_PT_LOBE_DELTA ? 0.0f : lobeSample.pdfAll,
            hasNonDeltaLobe && (primary || RestirPtSamplesMeshLights(vertex, prefix.lobes)), payload.hitDistance), surface,
            decalEmission);
        g_pathTraceRoughnessFloor = 0.0f;

        if(!built)
        {
            break;
        }

        // p5-emissive-lights: x_(vertex+1)'s emissive decals, which its surface build resolves (at a path's last hit, where none
        // is built, RestirPtStreamLastHitDecals above), streamed and weighted as its own emission is (above).
        if(!reliefBlocked && any(decalEmission > 0.0f))
        {
            const float3 contribution = nextThroughput * decalEmission * sceneEmissionScale;
            RestirPtStreamCandidate(result.stream, RestirPtWithReconnection(RestirPtMakeCandidate(contribution,
                contribution * diffuseShare, survival, vertex + 1u, RESTIR_PT_END_EMISSION, 0u), RestirPtNoReconnection(),
                prefix.lobes), RestirPtRandom(seed, vertex, RESTIR_PT_DIMENSION_STREAM + 6u));

            if(vertex >= 2u && PathTraceLuminance(contribution / survival) > PATH_TRACE_INDIRECT_LUMINANCE_CLAMP)
            {
                ++result.wouldClamp;
            }
        }

        if(reconnectionCandidate && reconnectionDensity > 0.0f && any(reconnectionWeight > 0.0f) &&
            (footprintCriteria ? forwardPasses : RestirPtSurfaceRough(surface)))
        {
            prefix.rc.index = vertex + 1u;
            prefix.rc.instance = identity.instance;
            prefix.rc.primitive = identity.primitive;
            prefix.rc.barycentrics = identity.barycentrics;
            const float vertexCosine = abs(dot(reconnectionPayload.geometricNormal, reconnectionDirection));
            prefix.rc.jacobian = reconnectionDensity * vertexCosine / (reconnectionDistance * reconnectionDistance);
            prefix.arrive = throughput * reconnectionWeight;
            prefix.reconnectionDirection = reconnectionDirection;
            prefix.vertexPayload = reconnectionPayload;
            prefix.rc.captureDirection = reconnectionDirection;
            prefix.rc.captureCosine = reconnectionCosine;
            prefix.previousCosine = previousCosine;
            prefix.reconnectionDistance = reconnectionDistance;
            prefix.footprintThreshold = footprintThreshold;
        }

        throughput = nextThroughput;
    }

    return result;
}

// -----------------------------------------------------------------------------
// M5.2 temporal neighbour (specification section 6.1)
// -----------------------------------------------------------------------------

// A primary surface from the previous frame's G-buffer, reconstructed as RtxdiBridgeLoadSurface does for ReSTIR GI (the
// previous camera, the previous G-buffer slot): its position, its surface seen from the previous camera, and its linear
// depth along the previous camera's forward axis.
struct RestirPtPrimarySurface
{
    bool valid;
    float3 position;
    PathTraceSurface surface;
    float linearDepth;
};

// The temporal neighbour of pixel b [O TemporalReuse; spec section 6.1]: the motion-vector reprojection with a random
// sub-pixel jitter, then the original's spatial-reuse compatibility test applied to it (decision Q-10): shading normals
// within 60 degrees (dot >= 0.5) and the previous linear depth within 10% of the expected one (current depth plus the
// G-buffer's view-depth change). stage: how far the lookup got (0 no history, 1 outside the view, 2 no previous surface,
// 3 incompatible, 4 accepted).
struct RestirPtTemporalNeighbor
{
    uint stage;
    int2 pixel;
    RestirPtPrimarySurface previous;
    // M5.4 C6: the accepted neighbour came from the dual motion vector; counter words (RESTIR_PT_COUNTER_DUAL + n).
    bool dual;
    uint dualProgress;
};

// History through lighting changes: whether a surface lies inside one of this frame's local lighting discontinuities (a
// light switched or jumped since the committed frame), where history would hold the old light for tens of frames.
bool RestirPtInDiscontinuityRegion(float3 position)
{
    for(uint region = 0u; region < min(restirPtDiscontinuityCount, RESTIR_PT_MAX_DISCONTINUITY_REGIONS); ++region)
    {
        const float4 sphere = restirPtDiscontinuityRegions[region];
        const float3 offset = position - sphere.xyz;

        if(dot(offset, offset) <= sphere.w * sphere.w)
        {
            return true;
        }
    }

    return false;
}

// -----------------------------------------------------------------------------
// Reservoir storage (specification section 7.1)
// -----------------------------------------------------------------------------

// The stored reconnection data of a pixel's reservoir (what M5.2 reads).
RestirPtReconnection RestirPtLoadReconnection(uint2 pixel, out uint flags, out float3 contribution, out uint initSeed)
{
    RWByteAddressBuffer reservoirs = ResourceDescriptorHeap[restirPtReservoirIndex];
    const uint address = (pixel.y * resolution.x + pixel.x) * RESTIR_PT_RESERVOIR_BYTES;
    const uint4 word0 = reservoirs.Load4(address);
    const uint4 word1 = reservoirs.Load4(address + 16u);
    const uint4 word2 = reservoirs.Load4(address + 32u);
    const uint4 word3 = reservoirs.Load4(address + 48u);
    contribution = asfloat(word0.yzw);
    initSeed = word1.x;
    flags = word1.z;
    RestirPtReconnection rc = RestirPtNoReconnection();
    rc.index = (flags >> RESTIR_PT_PATH_RC_INDEX_SHIFT) & 15u;
    rc.instance = word1.w;
    rc.primitive = word2.x;
    rc.barycentrics = float2(asfloat(word1.y), asfloat(word2.y));
    rc.wi = RestirPtOctDecode(RestirPtUnpackUnorm2x16(word2.z));
    rc.radiance = float3(asfloat(word2.w), asfloat(word3.x), asfloat(word3.y));
    rc.jacobian = asfloat(word3.z);
    rc.lightPdf = asfloat(word3.w);
    rc.lightType = (flags >> RESTIR_PT_PATH_LIGHT_TYPE_SHIFT) & 3u;
    rc.vertexLobe = (flags >> RESTIR_PT_PATH_VERTEX_LOBE_SHIFT) & 3u;
    return rc;
}

// -----------------------------------------------------------------------------
// T-2.1 self-shift identity (specification section 12, M5.1-4; test only)
// -----------------------------------------------------------------------------

// -----------------------------------------------------------------------------
// Reconnection visibility (T-2.1 P2)
// -----------------------------------------------------------------------------

// One evaluation of a hit reconnection y_(k-1) -> x_k (specification section 5, step 3): x_(k-1)'s lobe density and
// weight toward previousDirection, x_k's surface as seen along vertexDirection, and x_k's NEE or continuation toward rcWi.
// A shift uses the vertex-to-vertex direction for both; the round-3 counterfactuals put the base path's sampled
// direction in one or both.
struct RestirPtHitEvaluation
{
    // RESTIR_PT_SHIFT_REASON_IDENTITY when evaluated; otherwise PREVIOUS_LOBE, REBUILD or VERTEX_DENSITY.
    uint reason;
    // previousWeight * local * rcRadiance (without the replayed prefix throughput).
    float3 value;
    // P p(previous) G, times x_k's continuation density when x_k continues.
    float jacobian;
    float previousDensity;
    float vertexDensity;
    uint vertexLobe;
    float vertexAlpha;
    float specularProbability;
    float3 vertexNormal;
    // The two factors: x_(k-1)'s lobe weight and x_k's continuation weight (or f_all cos MIS for NEE at x_k).
    float3 previousWeight;
    float3 local;
};

// -----------------------------------------------------------------------------
// M5.2 production shift (specification section 5)
// -----------------------------------------------------------------------------

// The result of shifting a stored sample into a destination primary vertex y1.
struct RestirPtShifted
{
    // The destination produced the path: F' is its PSS integrand and jacobian |du_y / du_x| the reconnection's ratio of
    // destination to source terms (1 for random replay). Otherwise F' = 0 and the sample contributes nothing here.
    bool valid;
    float3 contribution;
    float jacobian;
    // The destination path's reconnection data: the source's, with the cached terms replaced by the destination's (a
    // reservoir that adopts the shifted sample stores this).
    RestirPtReconnection rc;
    // Why the shift failed (RESTIR_PT_SHIFT_REASON_*; IDENTITY when valid).
    uint reason;
};

// M5.4 C4: the forward half of the published criteria at the pair (y_(j-1) -> y_j), as capture applies it: the
// single-vertex roughness of y_(j-1)'s lobe, a positive lobe density and weight along the vertex-to-vertex direction,
// and Eq. 5's forward ray footprint with y_(j-1)'s marginal density. Outputs |<n_(y_(j-1)), omega'>| and the distance
// for y_j's inverse footprint, which needs y_j's outgoing direction (evaluated by the caller once it is known).
bool RestirPtPairForward(PathTraceSurface previousSurface, uint previousLobe, float3 previousPosition, float3 vertexPosition,
    PathTraceSurface vertexSurface, float threshold, out float previousCosine, out float distance)
{
    previousCosine = 0.0f;
    distance = 0.0f;

    if(!RestirPtLobeRough(previousSurface, previousLobe))
    {
        return false;
    }

    const float3 direction = RestirPtReconnectionDirection(previousPosition, vertexPosition, distance);

    if(!(distance > 0.0f))
    {
        return false;
    }

    const float density = RestirPtLobeDensity(previousSurface, previousLobe, direction);
    float3 diffuseValue;

    if(!(density > 0.0f) || !any(RestirPtEvaluateLobe(previousSurface, previousLobe, direction, diffuseValue) > 0.0f))
    {
        return false;
    }

    previousCosine = abs(dot(previousSurface.geometricNormal, direction));
    return RestirPtFootprintPasses(PathTracePdf(previousSurface, direction), abs(dot(vertexSurface.geometricNormal,
        direction)), distance, threshold);
}


// -----------------------------------------------------------------------------
// M5.2 temporal reuse (specification section 6.1)
// -----------------------------------------------------------------------------

// A stored reservoir: W, F (the PSS integrand), initSeed, pathFlags (M in bits 8-15) and the reconnection data.
struct RestirPtStoredReservoir
{
    float unbiasedContributionWeight;
    float3 contribution;
    uint initSeed;
    uint pathFlags;
    RestirPtReconnection rc;
};

// The outcome of temporal resampling for one pixel (sample 0): the selected sample's destination F, its W and its stored
// fields, and diagnostics.
struct RestirPtTemporalResult
{
    float3 contribution;
    float unbiasedContributionWeight;
    uint initSeed;
    uint pathFlags;
    RestirPtReconnection rc;
    bool temporalSelected;
    // M5.5 diagnostics (debug view 2): the canonical sample's MIS weight m_c and the temporal confidence M_t'.
    float canonicalMis;
    float temporalConfidence;
    // Diagnostics: the lookup stage (RestirPtTemporalNeighbor), whether the forward and reverse shifts succeeded.
    uint stage;
    bool forwardValid;
    bool reverseValid;
    // Test A (temporal identity): the neighbour is this pixel, so a static scene's forward shift must reproduce the
    // stored F with J = 1 (within the M5.1 tolerance); whether it did.
    bool identityCandidate;
    bool identity;
    // M5.4 C5: the resampling was deferred to the replay dispatch (nothing else in the result is meaningful).
    bool deferred;
    // The forward shift's reason (RESTIR_PT_SHIFT_REASON_*) and the temporal sample's kind (0 replay-only, 1 light
    // endpoint, 2 environment endpoint, 3 hit reconnection).
    uint forwardReason;
    uint temporalKind;
    // M5.2 C4 round trip (diagnostics variant only): the forward-shifted temporal sample shifted back into the temporal
    // domain. 0 not run, 1 back shift invalid, 2 F mismatch, 3 J_forward J_back != 1, 4 consistent.
    uint roundTrip;
};

// What one self-shift found: the T-2.1 outcome and the round-3 diagnostics (test only).
struct RestirPtShiftResult
{
    // 0 not shifted (replay-only or no reconnection), 1 shifted, 2 the replay or the reconnection failed.
    uint status;
    uint shiftCase;
    uint reason;
    // |F'/F - 1| (luminance) and |J - 1|.
    float error;
    float jacobianError;
    float targetLuminance;
    float shiftedLuminance;
    float jacobian;
    float cachedJacobian;

    // Hit reconnections (hitGeometry: x_k was rebuilt): the geometry, the sampled direction omega against the
    // vertex-to-vertex direction omega', and the densities along each.
    bool hitGeometry;
    float distance;
    float vertexCosine;
    float sampledCosine;
    float shiftCosine;
    float directionAngle;
    float offsetLength;
    float sampledDensity;
    float shiftDensity;
    float sampledVertexDensity;
    float vertexDensity;
    float previousAlpha;
    float vertexAlpha;
    uint previousLobe;
    // The stored lambda_k, and the lobe a re-selection from the seed would pick with x_k seen along omega' (diagnostic).
    uint vertexLobe;
    uint sampledVertexLobe;
    float specularProbability;
    float sampledSpecularProbability;
    bool normalFlip;
    bool previousDensityLost;
    // A visibility failure whose blocker is another triangle of x_k's own mesh (x_k's own triangle is excluded, P2), and
    // the blocker's distance as a fraction of the reconnection's; an edge tie (RESTIR_PT_COUNTER_EDGE_TIE).
    bool visibilitySelfHit;
    bool edgeTie;
    float blockerFraction;
    // Dump detail (round 4): capture's two divisor factors (luminance; unquantized runs), F and F' per channel,
    // rcRadiance, and x_(k-1)'s and x_k's factors along omega'.
    float captureArrive;
    float captureLocal;
    float3 storedRgb;
    float3 shiftedRgb;
    float3 radianceRgb;
    float3 previousWeightRgb;
    float3 localRgb;
    // Stored-word runs: the quantized barycentrics change x_k's material (roughness or base color by more than 1%).
    bool materialChanged;
    // P1: the stored lambda_k differs from the in-register one (must never happen).
    bool storedLobeMismatch;
    // T-2.1b: the stored octahedral rcWi, decoded and re-encoded, differs from the stored bits.
    bool octReencodeMismatch;
    // T-2.1b: the stored rcWi bits are not a fixed point of 8 decode/re-encode cycles.
    bool octCycleUnstable;
    // Round 5 attribution (hit reconnections): capture's and the shift's omega' differ in any bit; the two
    // cos theta_(k-1) values (capture, shift).
    bool directionBitsDiffer;
    float captureCosine;
    float shiftCosineBits;
    // P4: the distant light regenerated (0 none, 1 sun, 2 environment), its angle to the in-register direction, and
    // whether its density differs from the stored lightPdf (or the regeneration failed).
    uint distantLight;
    float distantAngle;
    bool distantPdfMismatch;
    // P3 validation at a different receiver: tested; the light's type; direction and relative radiance errors against the
    // independent restatement; the shift's visibility and the reference (0 occluded, 1 visible, 2 ambiguous).
    bool lightCrossTested;
    uint lightCrossType;
    float lightCrossDirectionError;
    float lightCrossRadianceError;
    bool lightCrossVisible;
    uint lightCrossReference;
    // P2 validation: the cross pair was tested; the verdicts of P2, the offset-endpoint alternative and the plain 0.999 d
    // rule; the reference (0 occluded by another object, 1 visible, 2 ambiguous: another surface within the contact band
    // of x_k, 3 occluded by another triangle of x_k's own mesh).
    bool crossTested;
    bool crossVisible;
    bool crossOffsetEndpointVisible;
    bool crossPreviousRuleVisible;
    uint crossReference;
    // Counterfactual errors (|F'/F - 1|, |J - 1|), evaluated once the reconnection is visible: x_(k-1)'s density and
    // weight along omega; x_k seen along omega; both.
    bool counterfactuals;
    float2 sampledPrevious;
    float2 sampledVertex;
    float2 sampledBoth;

    // The quantization study: the case, the stored rcWi's angular error against the in-register direction, and the vertex
    // that evaluates toward rcWi (its GGX alpha, whether its sampled lobe is the cosine lobe, its |cos| toward rcWi).
    uint quantizationCase;
    float directionError;
    float evaluationAlpha;
    bool evaluationCosineLobe;
    float evaluationCosine;

    // P3, table-light endpoints rebuilt from their index: the light's type (0 point, 1 spot,
    // 2 directional; 3 not run), the result (0 identity, 1 F mismatch, 2 not visible, 3 no incident radiance) and the
    // rebuilt direction's angle to the in-register direction.
    uint lightKind;
    uint lightResult;
    float lightDirectionError;
};

// -----------------------------------------------------------------------------
// T-2.1 diagnostics recording (test only; self-shift runs)
// -----------------------------------------------------------------------------

static const uint RESTIR_PT_GROUP_SIZE = 8u;

#if defined(RESTIR_PT_HYBRID_GI)
// -----------------------------------------------------------------------------
// Entries: the bounce split (R-41), K1 (x1) and K2 (x2 onward), once per sample of the frame
// -----------------------------------------------------------------------------

// K2's group shape, RESTIR_PT_BOUNCE_GROUP_ROW and RESTIR_PT_BOUNCE_LANES, is in RestirPtBounceSortLayout.hlsli.

// One finished sample of a pixel: its GI sample, x1's direct light, the running mean and the extraction outputs, which hold the
// mean of the frame's samples so far. primaryHitDistance: x1's continuation (PATH_TRACE_EXTRACTION_NO_SPECULAR: none).
void RestirPtFinishSample(uint2 pixel, uint sampleOffset, bool surfacePixel, RestirPtTreeResult tree,
    float normalizedHitDistance, inout uint rejectedSamples)
{
    float3 radiance = tree.stream.sum;
    float3 diffuse = tree.stream.diffuseSum;

    if((restirPtFlags & RESTIR_PT_FLAG_INJECT_RESULT_NAN) != 0u && RestirPtInjectedPixel(pixel))
    {
        radiance = asfloat(0x7FC00000u).xxx;
    }

    if(!all(isfinite(radiance)) || any(radiance < 0.0f))
    {
        radiance = float3(0.0f, 0.0f, 0.0f);
        diffuse = float3(0.0f, 0.0f, 0.0f);
        ++rejectedSamples;
    }

    // GI step 1: the diffuse first bounce leaves this sum and becomes the pixel's GI sample (planes 0 x2, 1 its normal, 2 the
    // radiance leaving x2 toward x1, 3 (lobe density at x1, valid)), which the GI shading pass (direct library stage 7) shades.
    // One sample per frame only. Every finished sample writes plane 3: K1's record was there.
    RWByteAddressBuffer giSamples = ResourceDescriptorHeap[hybridGiSampleIndex];
    const bool giStored = g_restirPtGiValid && samplesPerFrame == 1u && surfacePixel && g_restirPtGiPdf > 0.0f &&
        isfinite(g_restirPtGiPdf) && all(isfinite(g_restirPtGiSum)) && all(isfinite(g_restirPtGiDiffuseSum));

    if(giStored)
    {
        radiance = max(radiance - g_restirPtGiSum, 0.0f);
        diffuse = max(diffuse - g_restirPtGiDiffuseSum, 0.0f);
        const float3 giRadiance = select(g_restirPtGiLobeWeight > 0.0f,
            g_restirPtGiSum / max(g_restirPtGiLobeWeight, 1.0e-30f), 0.0f);
        giSamples.Store3(PathTraceSplitDirectRadianceAddress(pixel, 0u), asuint(g_restirPtGiPosition));
        giSamples.Store3(PathTraceSplitDirectRadianceAddress(pixel, 1u), asuint(g_restirPtGiNormal));
        giSamples.Store3(PathTraceSplitDirectRadianceAddress(pixel, 2u), asuint(giRadiance));
    }

    giSamples.Store3(PathTraceSplitDirectRadianceAddress(pixel, 3u),
        uint3(asuint(giStored ? g_restirPtGiPdf : 0.0f), giStored ? 1u : 0u, 0u));

    const bool extract = (restirPtFlags & RESTIR_PT_FLAG_EXTRACT) != 0u;
    diffuse = all(isfinite(diffuse)) ? min(max(diffuse, 0.0f), radiance) : float3(0.0f, 0.0f, 0.0f);

    // x1's direct light: the RTXDI direct pass's estimate for this sample (PathTraceReferencePass::ExecuteReSTIRDISplit).
    if(surfacePixel)
    {
        RWByteAddressBuffer hybridDirect = ResourceDescriptorHeap[splitDirectRadianceIndex];
        const uint hybridAddress = PathTraceSplitDirectRadianceAddress(pixel, sampleOffset);
        const float3 direct = asfloat(hybridDirect.Load3(hybridAddress));

        if(all(isfinite(direct)) && all(direct >= 0.0f))
        {
            radiance += direct;

            if(extract)
            {
                RWByteAddressBuffer hybridDirectDiffuse = ResourceDescriptorHeap[splitDirectDiffuseIndex];
                const float3 directDiffuse = asfloat(hybridDirectDiffuse.Load3(hybridAddress));
                diffuse += all(isfinite(directDiffuse)) ? min(max(directDiffuse, 0.0f), direct) : float3(0.0f, 0.0f, 0.0f);
            }
        }
    }

    const float previousCount = float(accumulatedSamples + sampleOffset);
    float3 mean = radiance / (previousCount + 1.0f);

    if(accumulatedSamples + sampleOffset > 0u)
    {
        mean += accumulationTexture[pixel].rgb * (previousCount / (previousCount + 1.0f));
    }

    accumulationTexture[pixel] = float4(mean, 1.0f);
    outputTexture[pixel] = float4(min(mean, PATH_TRACE_HALF_MAXIMUM), 1.0f);

    if(!extract)
    {
        return;
    }

    float4 diffuseSignal = float4(0.0f, 0.0f, 0.0f, PATH_TRACE_EXTRACTION_NO_DIFFUSE);
    float4 specularSignal = float4(0.0f, 0.0f, 0.0f, PATH_TRACE_EXTRACTION_NO_SPECULAR);
    float rawDiffuseHitDistance = PATH_TRACE_EXTRACTION_NO_DIFFUSE;

    if(surfacePixel)
    {
        diffuseSignal.rgb = diffuse;
        specularSignal.rgb = radiance - diffuse;

        if(tree.primaryHitDistance >= 0.0f)
        {
            if(tree.primarySpecular)
            {
                specularSignal.a = tree.primaryHitDistance;
            }
            else
            {
                diffuseSignal.a = normalizedHitDistance;
                rawDiffuseHitDistance = tree.primaryHitDistance;
            }
        }
    }

    RWTexture2D<float4> diffuseOutput = ResourceDescriptorHeap[diffuseOutputIndex];
    RWTexture2D<float4> specularOutput = ResourceDescriptorHeap[specularOutputIndex];
    const bool raw = (restirPtFlags & RESTIR_PT_FLAG_RAW_DIFFUSE_HIT_DISTANCE) != 0u &&
        rawDiffuseHitDistanceIndex != PATH_TRACE_NO_RAW_DIFFUSE_HIT_DISTANCE;

    // Later samples: means, except the specular hit distance, which is the nearest hit's. (The diffuse distances' mean counts
    // every sample, also those that took another lobe.)
    if(sampleOffset > 0u)
    {
        const float weight = 1.0f / float(sampleOffset + 1u);
        const float4 previousDiffuse = diffuseOutput[pixel];
        const float4 previousSpecular = specularOutput[pixel];
        diffuseSignal.rgb = lerp(previousDiffuse.rgb, diffuseSignal.rgb, weight);
        specularSignal.rgb = lerp(previousSpecular.rgb, specularSignal.rgb, weight);
        diffuseSignal.a = diffuseSignal.a < 0.0f ? previousDiffuse.a : previousDiffuse.a < 0.0f ? diffuseSignal.a :
            lerp(previousDiffuse.a, diffuseSignal.a, weight);
        specularSignal.a = specularSignal.a < 0.0f ? previousSpecular.a : previousSpecular.a < 0.0f ? specularSignal.a :
            min(previousSpecular.a, specularSignal.a);
    }

    if(raw)
    {
        RWTexture2D<float> rawDiffuseHitDistanceOutput = ResourceDescriptorHeap[rawDiffuseHitDistanceIndex];

        if(sampleOffset > 0u)
        {
            const float previousRaw = rawDiffuseHitDistanceOutput[pixel];
            rawDiffuseHitDistance = rawDiffuseHitDistance < 0.0f ? previousRaw : previousRaw < 0.0f ? rawDiffuseHitDistance :
                lerp(previousRaw, rawDiffuseHitDistance, 1.0f / float(sampleOffset + 1u));
        }

        rawDiffuseHitDistanceOutput[pixel] = min(rawDiffuseHitDistance, PATH_TRACE_HALF_MAXIMUM);
    }

    diffuseOutput[pixel] = float4(clamp(diffuseSignal.rgb, -PATH_TRACE_HALF_MAXIMUM, PATH_TRACE_HALF_MAXIMUM),
        min(diffuseSignal.a, PATH_TRACE_HALF_MAXIMUM));
    specularOutput[pixel] = float4(clamp(specularSignal.rgb, -PATH_TRACE_HALF_MAXIMUM, PATH_TRACE_HALF_MAXIMUM),
        min(specularSignal.a, PATH_TRACE_HALF_MAXIMUM));
}

// Statistics as the path tracer keeps them: rays (texels 0-1), completed samples (2-3), rejected samples (4).
void RestirPtBounceStatistics(RestirPtTreeResult tree, uint samples, uint rejected)
{
    const uint rays = tree.continuationRays + tree.shadowRays;
    RestirPtCount(RESTIR_PT_COUNTER_CONTINUATION_RAYS, tree.continuationRays);
    RestirPtCount(RESTIR_PT_COUNTER_SHADOW_RAYS, tree.shadowRays);
    RestirPtCount(RESTIR_PT_COUNTER_CANDIDATES, tree.stream.count);
    RestirPtCount(RESTIR_PT_COUNTER_SAMPLES, samples);
    RestirPtCount(RESTIR_PT_COUNTER_CLAMP_WOULD_ENGAGE, tree.wouldClamp);
    const uint waveRays = WaveActiveSum(rays);
    const uint waveSamples = WaveActiveSum(samples);
    const uint waveRejected = WaveActiveSum(rejected);

    if(WaveIsFirstLane())
    {
        if(waveRays > 0u)
        {
            PathTraceAddStatistic64(0u, waveRays);
        }

        if(waveSamples > 0u)
        {
            PathTraceAddStatistic64(2u, waveSamples);
        }

        if(waveRejected > 0u)
        {
            InterlockedAdd(statisticsTexture[uint2(4u, 0u)], waveRejected);
        }
    }
}

// The bounce split's material classes: 1 (full) for a hit on a material with translucency, a specular map or vertex colors, which
// the plain K2 (0) compiles out (GPU_MATERIAL_HIT_FEATURES). Layer maps need no class: they only feed the layered lobes, which
// no K2 has.
// sortKey: the hit's material index & 255, the bounce split's sort key (T4-D1).
bool RestirPtFullClass(RestirPtHitIdentity identity, out uint sortKey)
{
    StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    const uint materialIndex = ResolveHitMaterial(instances[identity.instance], identity.primitive);
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);
    sortKey = materialIndex & (RESTIR_PT_BOUNCE_SORT_KEYS - 1u);
    return materialIndex < materialCount && (materials[materialIndex].lobeFlags & GPU_MATERIAL_HIT_FEATURE_FLAGS) != 0u;
}

uint RestirPtListAddress(uint materialClass, uint entry)
{
    return RestirPtBounceListAddress(resolution.x * resolution.y, materialClass, entry);
}

// Adds the wave's listed pixels to a class's list, and raises its K2's dispatch arguments (4 words a class: the group counts, of
// which x and z are fixed). A class that is sorted this frame (restirPtBounceSort) also gets each entry's key and the key's
// count, and raises the sort scatter's arguments (the third record, the larger class's groups).
void RestirPtListPixels(uint2 pixel, uint materialClass, bool listed, uint sortKey)
{
    const uint lanes = WaveActiveCountBits(listed);

    if(lanes == 0u)
    {
        return;
    }

    RWByteAddressBuffer arguments = ResourceDescriptorHeap[restirPtRegirPadding.y];
    RWByteAddressBuffer list = ResourceDescriptorHeap[restirPtBounceListIndex];
    const bool sorted = (restirPtBounceSort & (1u << materialClass)) != 0u;
    uint first = 0u;

    if(WaveIsFirstLane())
    {
        list.InterlockedAdd(4u * materialClass, lanes, first);
        const uint groups = (first + lanes + RESTIR_PT_BOUNCE_LANES - 1u) / RESTIR_PT_BOUNCE_LANES;
        uint previous;
        const uint rows = (groups + RESTIR_PT_BOUNCE_GROUP_ROW - 1u) / RESTIR_PT_BOUNCE_GROUP_ROW;
        arguments.InterlockedMax(16u * materialClass + 4u, rows, previous);

        if(sorted)
        {
            arguments.InterlockedMax(36u, rows, previous);
        }
    }

    const uint entry = WaveReadLaneFirst(first) + WavePrefixCountBits(listed);

    if(listed)
    {
        const uint address = RestirPtListAddress(materialClass, entry);
        list.Store(address, pixel.x | (pixel.y << 16u));

        if(sorted)
        {
            // One count per key per wave (few materials would otherwise serialize every lane on one counter).
            const uint pixelCount = resolution.x * resolution.y;
            list.Store(RestirPtBounceKeyAddress(pixelCount, address), sortKey);
            const uint4 sameKey = WaveMatch(sortKey);

            if(WaveMultiPrefixCountBits(true, sameKey) == 0u)
            {
                list.InterlockedAdd(RestirPtBounceCountAddress(pixelCount, materialClass, sortKey),
                    countbits(sameKey.x) + countbits(sameKey.y) + countbits(sameKey.z) + countbits(sameKey.w));
            }
        }
    }
}

// K1: x1's lobe sample and ray. A hit goes to K2 (the record and the list); an escape or a background pixel finishes here.
[numthreads(RESTIR_PT_GROUP_SIZE, RESTIR_PT_GROUP_SIZE, 1)]
void RestirPtBounceFirstCS(uint3 thread : SV_DispatchThreadID)
{
#if defined(PATH_TRACE_TRANSMISSION)
    // P-03: the kernels' path rays pass opted-in glass, except x1's transmission (RestirPtTracePathTree).
    g_pathTraceAdmitGlass = false;
#endif
    const uint2 pixel = thread.xy;
    const uint sampleOffset = restirPtBounceSample;
    const bool active = all(pixel < resolution);
    RestirPtTreeResult tree = (RestirPtTreeResult)0;
    uint rejectedSamples = 0u;
    bool listed = false;
    bool full = false;
    uint sortKey = 0u;
    PathTraceSetLightSampleSeed(pixel, restirPtFrameIndex);

    if(active)
    {
        const uint sampleIndex = accumulatedSamples + sampleOffset;
        const PathTraceRasterFirstVertex firstVertex = PathTraceDecodeRasterFirstVertex(pixel);
        const bool surfacePixel = firstVertex.state > 0;
        const float normalization = surfacePixel && (restirPtFlags & RESTIR_PT_FLAG_EXTRACT) != 0u ?
            PathTraceExtractionDiffuseNormalization(firstVertex.position) : 1.0f;
        RestirPtHandoff handoff = (RestirPtHandoff)0;
        tree = RestirPtTracePathTree(pixel, sampleIndex, firstVertex,
            RestirPtInitialSeed(pixel, sampleIndex), RESTIR_PT_STAGE_FIRST, handoff);
        const float normalizedHitDistance = PathTraceExtractionNormalizedHitDistance(tree.primaryHitDistance, normalization);
        listed = handoff.valid;

        if(listed)
        {
            handoff.normalizedHitDistance = normalizedHitDistance;
            RestirPtStoreHandoff(pixel, handoff);
            full = RestirPtFullClass(handoff.identity, sortKey);
        }
        else
        {
            RestirPtFinishSample(pixel, sampleOffset, surfacePixel, tree, normalizedHitDistance, rejectedSamples);
        }
    }

    RestirPtListPixels(pixel, 0u, listed && !full, sortKey);
    RestirPtListPixels(pixel, 1u, listed && full, sortKey);
    RestirPtBounceStatistics(tree, active ? 1u : 0u, rejectedSamples);
}

// K2: a class's listed pixels' x2 onward, in the sorted list's order when the class is sorted (T4-D1: neighbouring lanes then
// shade the same material at x2, so their bindless material and texture reads hit the same descriptors).
[numthreads(RESTIR_PT_BOUNCE_LANES, 1, 1)]
void RestirPtBounceSecondCS(uint3 thread : SV_DispatchThreadID)
{
#if defined(PATH_TRACE_TRANSMISSION)
    g_pathTraceAdmitGlass = false;
#endif
    const uint entry = thread.y * (RESTIR_PT_BOUNCE_GROUP_ROW * RESTIR_PT_BOUNCE_LANES) + thread.x;
    const uint sampleOffset = restirPtBounceSample;
    RestirPtTreeResult tree = (RestirPtTreeResult)0;
    uint rejectedSamples = 0u;
    RWByteAddressBuffer list = ResourceDescriptorHeap[restirPtBounceListIndex];
    const uint materialClass = GPU_MATERIAL_HIT_FEATURES ? 1u : 0u;

    if(entry < list.Load(4u * materialClass))
    {
        const uint address = RestirPtListAddress(materialClass, entry);
        // A sorted class reads the sorted list, unless the scan skipped its sort this sample (one material dominates it).
        const uint pixelCount = resolution.x * resolution.y;
        const bool sortedList = (restirPtBounceSort & (1u << materialClass)) != 0u &&
            list.Load(RestirPtBounceSortSkipAddress(pixelCount, materialClass)) == 0u;
        const uint packed = list.Load(sortedList ? RestirPtBounceSortedAddress(pixelCount, address) : address);
        const uint2 pixel = uint2(packed & 0xFFFFu, packed >> 16u);
        const uint sampleIndex = accumulatedSamples + sampleOffset;
        PathTraceSetLightSampleSeed(pixel, restirPtFrameIndex);
        RestirPtHandoff handoff = RestirPtLoadHandoff(pixel);
#if RESTIR_PT_BOUNCE_TAIL
        g_restirPtTailSlot = RestirPtTailSlot(materialClass, entry);
#endif
        tree = RestirPtTracePathTree(pixel, sampleIndex, (PathTraceRasterFirstVertex)0,
            RestirPtInitialSeed(pixel, sampleIndex), RESTIR_PT_STAGE_SECOND, handoff);

        if(!tree.deferred)
        {
            RestirPtFinishSample(pixel, sampleOffset, true, tree, handoff.normalizedHitDistance, rejectedSamples);
        }
    }

#if RESTIR_PT_BOUNCE_TAIL
    if(restirPtBounceTailIndex != 0xFFFFFFFFu)
    {
        RestirPtTailEnqueue(materialClass, RestirPtTailSlot(materialClass, entry), tree.deferred);
    }
#endif
    RestirPtBounceStatistics(tree, 0u, rejectedSamples);
}

// Wavefront W1, x2 trace: a class's queued paths' rays (RestirPtTraceTailRays), no shading.
[numthreads(RESTIR_PT_BOUNCE_LANES, 1, 1)]
void RestirPtBounceTraceCS(uint3 thread : SV_DispatchThreadID)
{
#if RESTIR_PT_BOUNCE_TAIL
#if defined(PATH_TRACE_TRANSMISSION)
    g_pathTraceAdmitGlass = false;
#endif
    const uint entry = thread.y * (RESTIR_PT_BOUNCE_GROUP_ROW * RESTIR_PT_BOUNCE_LANES) + thread.x;
    const uint materialClass = GPU_MATERIAL_HIT_FEATURES ? 1u : 0u;
    RestirPtTreeResult tree = (RestirPtTreeResult)0;
    uint slot;

    if(RestirPtTailQueued(materialClass, entry, slot))
    {
        const uint packed = RestirPtTailLoad(slot, RESTIR_PT_TAIL_PIXEL);
        PathTraceSetLightSampleSeed(uint2(packed & 0xFFFFu, packed >> 16u), restirPtFrameIndex);
        RestirPtTraceTailRays(slot, tree.shadowRays, tree.continuationRays);
    }

    RestirPtBounceStatistics(tree, 0u, 0u);
#endif
}

// Wavefront W1, x3 shade: a class's queued paths, from what x2 trace left (RestirPtShadeTail), then the sample's finish.
[numthreads(RESTIR_PT_BOUNCE_LANES, 1, 1)]
void RestirPtBounceThirdCS(uint3 thread : SV_DispatchThreadID)
{
#if RESTIR_PT_BOUNCE_TAIL
#if defined(PATH_TRACE_TRANSMISSION)
    g_pathTraceAdmitGlass = false;
#endif
    const uint entry = thread.y * (RESTIR_PT_BOUNCE_GROUP_ROW * RESTIR_PT_BOUNCE_LANES) + thread.x;
    const uint sampleOffset = restirPtBounceSample;
    const uint materialClass = GPU_MATERIAL_HIT_FEATURES ? 1u : 0u;
    RestirPtTreeResult tree = (RestirPtTreeResult)0;
    uint rejectedSamples = 0u;
    uint slot;

    if(RestirPtTailQueued(materialClass, entry, slot))
    {
        const uint packed = RestirPtTailLoad(slot, RESTIR_PT_TAIL_PIXEL);
        const uint2 pixel = uint2(packed & 0xFFFFu, packed >> 16u);
        PathTraceSetLightSampleSeed(pixel, restirPtFrameIndex);
        float normalizedHitDistance;
        tree = RestirPtShadeTail(slot, RestirPtTailLoad(slot, RESTIR_PT_TAIL_FLAGS), normalizedHitDistance);
        RestirPtFinishSample(pixel, sampleOffset, true, tree, normalizedHitDistance, rejectedSamples);
    }

    RestirPtBounceStatistics(tree, 0u, rejectedSamples);
#endif
}
#endif
