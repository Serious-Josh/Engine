#ifndef ENGINE_MATERIAL_LAYER_MAPS
#define ENGINE_MATERIAL_LAYER_MAPS

// Layer texture maps: the Specular, Layers and Anisotropy maps and the two base-texture tints, resolved into a surface's
// GPUMaterial copy before PathTraceFinalizeSurface. Every map multiplies its constant, so a material's lobes are the
// constants' (a map can only switch a lobe off), and nothing else of the path tracer knows about the maps.
//   Specular    sRGB RGB specular_color, A specular_weight (any tier)
//   Layers      linear R coat_weight, G coat_roughness, B fuzz_weight, A thin_film_thickness (layered tier)
//   Anisotropy  linear RG tangent-space direction in [0, 1], B specular_roughness_anisotropy (layered tier)
//
// A material without maps costs one test of its lobe flags: the map row of the material table is read only behind it.

#include "MaterialLighting.hlsli"

// The logFootprint of a read at texture level 0 (every traced hit), instead of a raster pixel's log2 UV footprint.
static const float MATERIAL_LAYER_MAP_LEVEL_ZERO = -1000.0f;

// The layer map UV target (Renderer::RecordLayerMapPass, RGBA16 UNORM): a pixel's final texture coordinates (after tiling and
// parallax, wrapped), its log2 UV footprint and whether it was written. Only surfaces of mapped materials are written.
static const float MATERIAL_LAYER_MAP_FOOTPRINT_MINIMUM = -24.0f;
static const float MATERIAL_LAYER_MAP_FOOTPRINT_RANGE = 32.0f;

float4 MaterialEncodeLayerMapUV(float2 uv, float logFootprint)
{
    const float footprint = (logFootprint - MATERIAL_LAYER_MAP_FOOTPRINT_MINIMUM) / MATERIAL_LAYER_MAP_FOOTPRINT_RANGE;
    return all(isfinite(uv)) ? float4(frac(uv), saturate(footprint), 1.0f) : float4(0.0f, 0.0f, 0.0f, 0.0f);
}

// log2 of a pixel's width in UV from its UV derivatives: the geometric mean of the footprint's axes (a sharper read than its
// long axis at grazing angles, which the DLSS jitter averages), at most two levels below the long axis.
float MaterialLayerMapFootprint(float2 uvDx, float2 uvDy, float mipBias)
{
    const float area = abs(uvDx.x * uvDy.y - uvDx.y * uvDy.x);
    const float longAxis = max(dot(uvDx, uvDx), dot(uvDy, uvDy));
    return max(0.5f * log2(max(area, 1.0e-30f)), 0.5f * log2(max(longAxis, 1.0e-30f)) - 2.0f) + mipBias;
}

bool MaterialLoadLayerMapUV(uint targetIndex, uint2 pixel, out float2 uv, out float logFootprint)
{
    uv = float2(0.0f, 0.0f);
    logFootprint = 0.0f;

    if(targetIndex == 0xFFFFFFFFu)
    {
        return false;
    }

    Texture2D<float4> target = ResourceDescriptorHeap[targetIndex];
    const float4 encoded = target.Load(int3(pixel, 0));
    uv = encoded.xy;
    logFootprint = encoded.z * MATERIAL_LAYER_MAP_FOOTPRINT_RANGE + MATERIAL_LAYER_MAP_FOOTPRINT_MINIMUM;
    return encoded.w > 0.0f;
}

bool MaterialHasLayerMaps(uint lobeFlags)
{
    return (lobeFlags & (GPU_MATERIAL_SPECULAR_MAP | GPU_MATERIAL_LAYER_MAPS)) != 0u;
}

// A map's texel. logFootprint is log2 of the pixel's width in UV, which is the texture level once scaled by the texture's
// size, or MATERIAL_LAYER_MAP_LEVEL_ZERO.
float4 MaterialLayerMapTexel(uint textureIndex, SamplerState mapSampler, float2 uv, float logFootprint)
{
    Texture2D<float4> map = ResourceDescriptorHeap[NonUniformResourceIndex(textureIndex)];

    if(logFootprint <= MATERIAL_LAYER_MAP_LEVEL_ZERO)
    {
        return map.SampleLevel(mapSampler, uv, 0.0f);
    }

    uint width;
    uint height;
    map.GetDimensions(width, height);
    const float level = max(logFootprint + log2(float(max(width, height))), 0.0f);
    return map.SampleLevel(mapSampler, uv, level);
}

// The specular tint of a material alone, for the glass interfaces, which read nothing else of the maps.
float3 MaterialSpecularTintAtHit(StructuredBuffer<GPUMaterial> materials, uint materialIndex, SamplerState mapSampler,
    float2 uv)
{
    float3 tint = saturate(materials[materialIndex].specularColor);

    [branch]
    if((materials[materialIndex].lobeFlags & GPU_MATERIAL_SPECULAR_MAP) != 0u)
    {
        tint *= MaterialLayerMapTexel(materials[materialIndex].specularTextureIndex, mapSampler, uv,
            MATERIAL_LAYER_MAP_LEVEL_ZERO).rgb;
    }

    return tint;
}

// Renderer/OpenPBRMaterialParameters.h's DielectricF0: the base dielectric under a coat of this weight.
float MaterialDielectricF0(float ior, float specularWeight, float coatWeight, float coatIor)
{
    const float baseIor = clamp(ior, 1.0e-3f, 1.0e3f);
    const float outerIor = clamp(coatIor, 1.0e-3f, 1.0e3f);
    const float coatedRatio = outerIor > baseIor ? outerIor / baseIor : baseIor / outerIor;
    const float ratio = baseIor + (coatedRatio - baseIor) * saturate(coatWeight);
    const float root = (ratio - 1.0f) / (ratio + 1.0f);
    return min(max(specularWeight, 0.0f) * root * root, 1.0f);
}

// Scales material by its maps at uv. baseColor is the surface's resolved base colour, which the tints multiply by. Call it
// before OpenPBRApplyOcclusion, which scales the specular weight and dielectric F0 this leaves.
void MaterialResolveLayerMaps(inout GPUMaterial material, StructuredBuffer<GPUMaterial> materials, uint materialIndex,
    float3 baseColor, SamplerState mapSampler, float2 uv, float logFootprint)
{
    // The map row is read through materials, inside the branches, because a read through the copy would be part of it.
    [branch]
    if((material.lobeFlags & GPU_MATERIAL_SPECULAR_MAP) != 0u)
    {
        const float4 specular = MaterialLayerMapTexel(materials[materialIndex].specularTextureIndex, mapSampler, uv,
            logFootprint);
        material.specularColor *= specular.rgb;
        material.specularWeight *= specular.a;
        material.dielectricF0 *= specular.a;
    }

#if OPENPBR_LAYERED_LOBES
    [branch]
    if((material.lobeFlags & GPU_MATERIAL_LAYER_MAPS) != 0u)
    {
        const bool coat = (material.lobeFlags & GPU_MATERIAL_LOBE_COAT) != 0u;
        const uint layersTexture = materials[materialIndex].layersTextureIndex;
        const uint anisotropyTexture = materials[materialIndex].anisotropyTextureIndex;
        const uint layerFlags = materials[materialIndex].layerFlags;

        if(layersTexture != 0xFFFFFFFFu)
        {
            const float4 layers = MaterialLayerMapTexel(layersTexture, mapSampler, uv, logFootprint);
            material.fuzzWeight *= layers.b;
            material.thinFilmThickness *= layers.a;

            if(coat)
            {
                material.coatWeight *= layers.r;
                material.coatRoughness *= layers.g;
                material.dielectricF0 = MaterialDielectricF0(material.ior, material.specularWeight, material.coatWeight,
                    material.coatIor);
            }
        }

        if(anisotropyTexture != 0xFFFFFFFFu && (material.lobeFlags & GPU_MATERIAL_LOBE_ANISOTROPY) != 0u)
        {
            material.anisotropy *= MaterialLayerMapTexel(anisotropyTexture, mapSampler, uv, logFootprint).b;
        }

        if((layerFlags & GPU_MATERIAL_LAYER_COAT_TINT) != 0u)
        {
            material.coatColor *= saturate(baseColor);
        }

        if((layerFlags & GPU_MATERIAL_LAYER_FUZZ_TINT) != 0u)
        {
            material.fuzzColor *= saturate(baseColor);
        }
    }
#endif
}

// The anisotropy tangent an Anisotropy map turns: tangent itself without a map or direction. normal and tangent are the
// interpolated frame, orthonormal; handedness is the bitangent's sign, as for normal maps.
float3 MaterialAnisotropyMapTangent(StructuredBuffer<GPUMaterial> materials, uint materialIndex, SamplerState mapSampler,
    float2 uv, float logFootprint, float3 normal, float3 tangent, float handedness)
{
    [branch]
    if((materials[materialIndex].lobeFlags & GPU_MATERIAL_LAYER_MAPS) == 0u)
    {
        return tangent;
    }

    const uint anisotropyTexture = materials[materialIndex].anisotropyTextureIndex;

    if(anisotropyTexture == 0xFFFFFFFFu)
    {
        return tangent;
    }

    const float2 direction = MaterialLayerMapTexel(anisotropyTexture, mapSampler, uv, logFootprint).rg * 2.0f - 1.0f;
    const float3 bitangent = cross(normal, tangent) * (handedness < 0.0f ? -1.0f : 1.0f);
    const float3 turned = tangent * direction.x + bitangent * direction.y;
    const float lengthSquared = dot(turned, turned);
    return lengthSquared > 1.0e-4f ? turned * rsqrt(lengthSquared) : tangent;
}

#endif
