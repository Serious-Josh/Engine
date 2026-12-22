#pragma once

// Masked materials (M3): the one alpha test every ray uses (inline RayQuery loops and the DXR any-hit shaders), so ray
// traced shadows, bounces, GI, reuse visibility and the reference agree with the raster cutout (Triangle.hlsl
// ResolveGBuffer).
//
// Only non-opaque candidates reach it: instances whose slot materials include a masked one (or, forward transparency F0,
// a forward one) are traced with D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE
// (RayTracingSceneResources::ApplyOpacityFlags). Every other instance is opaque, so opaque scenes never run this code.
//
// The opacity texture is read with a bilinear filter written out from four texel loads (wrap addressing). The result is then
// the same in every pass whatever sampler it binds, and an opacity micromap baker can evaluate the same function (at level 0).
// UVs are the flat mesh UVs: ray tracing does not apply POM.
//
// Memory phase D: where the caller set a ray cone (g_visibilityCone, RayCone.hlsli), the test reads the opacity mip nearest the
// cone's footprint at the candidate (one level, never blended, so a candidate's verdict stays stable). Masked opacity textures
// have coverage-preserving mips (OpacityTexturePreparation.h), so fences and leaves keep their density. Without a cone (the
// Reference, DXR any-hit shaders, the opacity micromap baker) it reads level 0 as before.

#include "MaterialLighting.hlsli"
#include "RayTracingInstanceData.hlsli"
#include "RayCone.hlsli"

// PT speed-up item 12: the scene has triangle geometry only (every BLAS is D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES or the NVAPI
// triangle / OMM-triangle types; no AABBs, Threads included), so the path tracing RayQuery templates skip procedural primitives:
// the compiler drops their candidate handling. Same hits. ENGINE_PTS_RQFLAGS=0 compiles PTS_RQFLAGS_OFF (template flags as before).
#if defined(PTS_RQFLAGS_OFF)
#define PTS_RQ_SKIP_PROCEDURAL 0
#else
#define PTS_RQ_SKIP_PROCEDURAL RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES
#endif

float MaterialAlphaTestTexel(Texture2D<float4> opacityTexture, int2 texel, int2 size, uint level)
{
    // Wrap addressing, also for negative coordinates.
    return opacityTexture.Load(int3(((texel % size) + size) % size, level)).r;
}

// logFootprint: the candidate's log2 UV footprint (RAY_CONE_LEVEL_ZERO: level 0).
float MaterialAlphaTestSample(Texture2D<float4> opacityTexture, float2 uv, float logFootprint)
{
    uint width;
    uint height;
    uint levels;
    opacityTexture.GetDimensions(0u, width, height, levels);
    uint level = 0u;

    [branch]
    if(!RayConeLevelZero(logFootprint))
    {
        level = min(uint(RayConeTextureLevel(width, height, logFootprint) + 0.5f), max(levels, 1u) - 1u);
        width = max(width >> level, 1u);
        height = max(height >> level, 1u);
    }

    const int2 size = int2(max(width, 1u), max(height, 1u));
    // Texel centres at half-integers, as a linear sampler places them.
    const float2 position = uv * float2(size) - 0.5f;
    const float2 base = floor(position);
    const float2 weight = position - base;
    const int2 texel = int2(base);
    const float top = lerp(MaterialAlphaTestTexel(opacityTexture, texel, size, level),
        MaterialAlphaTestTexel(opacityTexture, texel + int2(1, 0), size, level), weight.x);
    const float bottom = lerp(MaterialAlphaTestTexel(opacityTexture, texel + int2(0, 1), size, level),
        MaterialAlphaTestTexel(opacityTexture, texel + int2(1, 1), size, level), weight.x);
    return lerp(top, bottom, weight.y);
}

// True when the candidate hit is solid: its material is not masked, or the opacity at the hit is at or above the cutoff.
// instanceDataIndex and materialBufferIndex are the descriptor heap indices of the RayTracingInstanceData and GPUMaterial
// tables the caller already uses. shadowRay: the caller is a shadow ray (SHADOW_RAY_MASK), for which a forward material with
// shadow mode Cutout is solid where its opacity reaches the cutoff (F4, decision N4). t: the candidate's ray parameter and
// objectToWorld its instance's transform, for the ray cone's footprint (only read when g_visibilityCone is set; t < 0 reads
// level 0).
#if defined(PATH_TRACE_TRANSMISSION)
// P-03: whether path rays (not shadow rays) hit opted-in glass: the Reference's do (true, also in its any-hit shaders); the
// bounce kernel admits it for x1's transmission only, the direct pass's retrace never (they set it false).
static bool g_pathTraceAdmitGlass = true;
#endif

bool MaterialAlphaTestCandidate(uint instanceDataIndex, uint materialBufferIndex, uint instanceID, uint primitiveIndex,
    float2 barycentrics, bool shadowRay, float t, float3x3 objectToWorld)
{
    StructuredBuffer<RayTracingInstanceData> instances = ResourceDescriptorHeap[instanceDataIndex];
    const RayTracingInstanceData instance = instances[instanceID];
    const uint materialIndex = ResolveHitMaterial(instance, primitiveIndex);
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    uint materialCount;
    uint materialStride;
    materials.GetDimensions(materialCount, materialStride);

    if(materialIndex >= materialCount)
    {
        return true;
    }

    // Only the opacity row is read before the early out.
    const uint opacityFlags = materials[materialIndex].opacityFlags;

    // Forward transparency F0 (decision D7): forward materials (blend, additive, transmission) are not part of the opaque
    // scene, so no ray hits them. Their instances are traced as non-opaque (Renderer::UpdateMaskedMaterials), and their
    // opacity micromaps mark the triangles fully transparent, so with micromaps this test never sees them.
    // F4 Cutout shadows: a shadow ray alpha-tests a Cutout forward material as a masked one (its coverage opacity, opacity
    // texture and cutoff); every other ray still skips it.
    if((opacityFlags & GPU_MATERIAL_OPACITY_FORWARD) != 0u)
    {
#if defined(PATH_TRACE_TRANSMISSION)
        // P-03: the path tracer's rays hit opted-in glass where g_pathTraceAdmitGlass says so (its micromaps are off, so
        // every candidate reaches this test); shadow rays pass it and are tinted (PathTraceVisible).
        if(!shadowRay && g_pathTraceAdmitGlass && (opacityFlags & GPU_MATERIAL_OPACITY_PATH_TRACED) != 0u)
        {
            return true;
        }
#endif

        if(!shadowRay || (opacityFlags & GPU_MATERIAL_OPACITY_SHADOW_CUTOUT) == 0u)
        {
            return false;
        }
    }
    else if((opacityFlags & GPU_MATERIAL_OPACITY_MODE_MASK) != GPU_MATERIAL_OPACITY_MODE_MASKED)
    {
        return true;
    }

    float opacity = materials[materialIndex].geometryOpacity;
    const uint opacityTextureIndex = materials[materialIndex].opacityTextureIndex;

    if(opacityTextureIndex != 0xFFFFFFFFu)
    {
        uint3 indices = uint3(primitiveIndex * 3u, primitiveIndex * 3u + 1u, primitiveIndex * 3u + 2u);

        if(instance.indexed != 0u)
        {
            ByteAddressBuffer indexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.indexBufferIndex)];
            indices = indexBuffer.Load3(primitiveIndex * 3u * 4u);
        }

        ByteAddressBuffer vertexBuffer = ResourceDescriptorHeap[NonUniformResourceIndex(instance.vertexBufferIndex)];
        const float2 uv0 = asfloat(vertexBuffer.Load2(indices.x * instance.vertexStride + instance.uvOffset));
        const float2 uv1 = asfloat(vertexBuffer.Load2(indices.y * instance.vertexStride + instance.uvOffset));
        const float2 uv2 = asfloat(vertexBuffer.Load2(indices.z * instance.vertexStride + instance.uvOffset));
        float2 uv = uv0 * (1.0f - barycentrics.x - barycentrics.y) + uv1 * barycentrics.x + uv2 * barycentrics.y;
        float2 uvScale = float2(1.0f, 1.0f);

        // The texture coordinate transform's row only for a material that has one (the identity needs no load).
        if((opacityFlags & GPU_MATERIAL_OPACITY_UV_TRANSFORM) != 0u)
        {
            const float4 uvTransform = materials[materialIndex].uvTransform;
            uv = uv * uvTransform.xy + uvTransform.zw;
            uvScale = uvTransform.xy;
        }

        // Memory phase D: the cone's footprint at the candidate (its world triangle against its UV triangle).
        float logFootprint = RAY_CONE_LEVEL_ZERO;

        [branch]
        if(t >= 0.0f && RayConeValid(g_visibilityCone))
        {
            const float3 p0 = asfloat(vertexBuffer.Load3(indices.x * instance.vertexStride));
            const float3 p1 = asfloat(vertexBuffer.Load3(indices.y * instance.vertexStride));
            const float3 p2 = asfloat(vertexBuffer.Load3(indices.z * instance.vertexStride));
            const float3 worldEdge1 = mul(objectToWorld, p1 - p0);
            const float3 worldEdge2 = mul(objectToWorld, p2 - p0);
            const float3 normal = cross(worldEdge1, worldEdge2);
            const float worldArea = length(normal);
            const float2 uvEdge1 = (uv1 - uv0) * uvScale;
            const float2 uvEdge2 = (uv2 - uv0) * uvScale;
            // The obliquity is left out (the ray's direction is not passed): a sharper, never blurrier read.
            logFootprint = RayConeLogFootprint(RayConeWidthAt(g_visibilityCone, t), abs(uvEdge1.x * uvEdge2.y -
                uvEdge1.y * uvEdge2.x), worldArea, 1.0f);
        }

        Texture2D<float4> opacityTexture = ResourceDescriptorHeap[NonUniformResourceIndex(opacityTextureIndex)];
        opacity *= MaterialAlphaTestSample(opacityTexture, uv, logFootprint);
    }

    return opacity >= materials[materialIndex].opacityCutoff;
}

// The candidate loop of an inline RayQuery: commits a non-opaque triangle only where it is solid. Every inline site that
// can see masked geometry uses this, so they cannot drift apart. The _SHADOW form is for shadow rays (SHADOW_RAY_MASK).
#define MATERIAL_ALPHA_TEST_PROCEED_RAY(query, instanceDataIndex, materialBufferIndex, shadowRay) \
    while((query).Proceed()) \
    { \
        if((query).CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE && \
           MaterialAlphaTestCandidate((instanceDataIndex), (materialBufferIndex), (query).CandidateInstanceID(), \
               CANDIDATE_TRIANGLE_INDEX(query), (query).CandidateTriangleBarycentrics(), (shadowRay), \
               (query).CandidateTriangleRayT(), (float3x3)(query).CandidateObjectToWorld3x4())) \
        { \
            (query).CommitNonOpaqueTriangleHit(); \
        } \
    }
#define MATERIAL_ALPHA_TEST_PROCEED(query, instanceDataIndex, materialBufferIndex) \
    MATERIAL_ALPHA_TEST_PROCEED_RAY(query, instanceDataIndex, materialBufferIndex, false)
#define MATERIAL_ALPHA_TEST_PROCEED_SHADOW(query, instanceDataIndex, materialBufferIndex) \
    MATERIAL_ALPHA_TEST_PROCEED_RAY(query, instanceDataIndex, materialBufferIndex, true)

// The body of a DXR any-hit shader: ignores the hit where the surface is cut out. The _SHADOW form is for the any-hit of a
// shadow ray's hit group.
#define MATERIAL_ALPHA_TEST_ANY_HIT_RAY(instanceDataIndex, materialBufferIndex, attributes, shadowRay) \
    if(!MaterialAlphaTestCandidate((instanceDataIndex), (materialBufferIndex), InstanceID(), HIT_TRIANGLE_INDEX(), \
        (attributes).barycentrics, (shadowRay), RayTCurrent(), (float3x3)ObjectToWorld3x4())) \
    { \
        IgnoreHit(); \
    }
#define MATERIAL_ALPHA_TEST_ANY_HIT(instanceDataIndex, materialBufferIndex, attributes) \
    MATERIAL_ALPHA_TEST_ANY_HIT_RAY(instanceDataIndex, materialBufferIndex, attributes, false)
#define MATERIAL_ALPHA_TEST_ANY_HIT_SHADOW(instanceDataIndex, materialBufferIndex, attributes) \
    MATERIAL_ALPHA_TEST_ANY_HIT_RAY(instanceDataIndex, materialBufferIndex, attributes, true)
