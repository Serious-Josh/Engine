#pragma once

// Masked materials (M3): the one alpha test every ray uses (inline RayQuery loops and the DXR any-hit shaders), so ray
// traced shadows, bounces, GI, reuse visibility and the reference agree with the raster cutout (Triangle.hlsl
// ResolveGBuffer).
//
// Only non-opaque candidates reach it: instances whose slot materials include a masked one (or, forward transparency F0,
// a forward one) are traced with D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE
// (RayTracingSceneResources::ApplyOpacityFlags). Every other instance is opaque, so opaque scenes never run this code.
//
// The opacity texture is read at mip 0 with a bilinear filter written out from four texel loads (wrap addressing). The
// result is then the same in every pass whatever sampler it binds, and an opacity micromap baker can evaluate the same
// function. UVs are the flat mesh UVs: ray tracing does not apply POM.

#include "MaterialLighting.hlsli"
#include "RayTracingInstanceData.hlsli"

float MaterialAlphaTestTexel(Texture2D<float4> opacityTexture, int2 texel, int2 size)
{
    // Wrap addressing, also for negative coordinates.
    return opacityTexture.Load(int3(((texel % size) + size) % size, 0)).r;
}

float MaterialAlphaTestSample(Texture2D<float4> opacityTexture, float2 uv)
{
    uint width;
    uint height;
    opacityTexture.GetDimensions(width, height);
    const int2 size = int2(max(width, 1u), max(height, 1u));
    // Texel centres at half-integers, as a linear sampler places them.
    const float2 position = uv * float2(size) - 0.5f;
    const float2 base = floor(position);
    const float2 weight = position - base;
    const int2 texel = int2(base);
    const float top = lerp(MaterialAlphaTestTexel(opacityTexture, texel, size),
        MaterialAlphaTestTexel(opacityTexture, texel + int2(1, 0), size), weight.x);
    const float bottom = lerp(MaterialAlphaTestTexel(opacityTexture, texel + int2(0, 1), size),
        MaterialAlphaTestTexel(opacityTexture, texel + int2(1, 1), size), weight.x);
    return lerp(top, bottom, weight.y);
}

// True when the candidate hit is solid: its material is not masked, or the opacity at the hit is at or above the cutoff.
// instanceDataIndex and materialBufferIndex are the descriptor heap indices of the RayTracingInstanceData and GPUMaterial
// tables the caller already uses. shadowRay: the caller is a shadow ray (SHADOW_RAY_MASK), for which a forward material with
// shadow mode Cutout is solid where its opacity reaches the cutoff (F4, decision N4).
#if defined(PATH_TRACE_TRANSMISSION)
// P-03: whether path rays (not shadow rays) hit opted-in glass: the Reference's do (true, also in its any-hit shaders); the
// bounce kernel admits it for x1's transmission only, the direct pass's retrace never (they set it false).
static bool g_pathTraceAdmitGlass = true;
#endif

bool MaterialAlphaTestCandidate(uint instanceDataIndex, uint materialBufferIndex, uint instanceID, uint primitiveIndex,
    float2 barycentrics, bool shadowRay)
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

        // The texture coordinate transform's row only for a material that has one (the identity needs no load).
        if((opacityFlags & GPU_MATERIAL_OPACITY_UV_TRANSFORM) != 0u)
        {
            const float4 uvTransform = materials[materialIndex].uvTransform;
            uv = uv * uvTransform.xy + uvTransform.zw;
        }

        Texture2D<float4> opacityTexture = ResourceDescriptorHeap[NonUniformResourceIndex(opacityTextureIndex)];
        opacity *= MaterialAlphaTestSample(opacityTexture, uv);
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
               CANDIDATE_TRIANGLE_INDEX(query), (query).CandidateTriangleBarycentrics(), (shadowRay))) \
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
        (attributes).barycentrics, (shadowRay))) \
    { \
        IgnoreHit(); \
    }
#define MATERIAL_ALPHA_TEST_ANY_HIT(instanceDataIndex, materialBufferIndex, attributes) \
    MATERIAL_ALPHA_TEST_ANY_HIT_RAY(instanceDataIndex, materialBufferIndex, attributes, false)
#define MATERIAL_ALPHA_TEST_ANY_HIT_SHADOW(instanceDataIndex, materialBufferIndex, attributes) \
    MATERIAL_ALPHA_TEST_ANY_HIT_RAY(instanceDataIndex, materialBufferIndex, attributes, true)
