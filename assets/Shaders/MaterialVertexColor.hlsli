#ifndef ENGINE_MATERIAL_VERTEX_COLOR
#define ENGINE_MATERIAL_VERTEX_COLOR

// Vertex colors: a mesh's optional RGBA8 color stream (one dword per vertex, R in the low byte, stored as authored, so RGB is
// sRGB), and what a material's routes (GPUMaterial::layerFlags) do with it. Every route multiplies a value the material already
// has; a mesh without a stream is white.
//
// A material without routes costs one test of its lobe flags (GPU_MATERIAL_VERTEX_COLOR).

#include "MaterialLayerMaps.hlsli"

static const uint VERTEX_COLOR_NONE = 0xFFFFFFFFu;
static const uint VERTEX_COLOR_WHITE = 0xFFFFFFFFu;

static const uint VERTEX_COLOR_ROUTE_OCCLUSION = 1u;
static const uint VERTEX_COLOR_ROUTE_ROUGHNESS = 2u;
static const uint VERTEX_COLOR_ROUTE_COAT = 3u;
static const uint VERTEX_COLOR_ROUTE_FUZZ = 4u;
static const uint VERTEX_COLOR_ROUTE_SPECULAR = 5u;

float4 VertexColorUnpack(uint packed)
{
    return float4((packed >> uint4(0u, 8u, 16u, 24u)) & 255u) * (1.0f / 255.0f);
}

uint VertexColorPack(float4 color)
{
    const uint4 bytes = uint4(saturate(color) * 255.0f + 0.5f);
    return bytes.x | (bytes.y << 8u) | (bytes.z << 16u) | (bytes.w << 24u);
}

// The color at a point of a triangle, interpolated as stored (the rasterizer interpolates the same values).
float4 VertexColorAtPoint(uint bufferIndex, uint3 indices, float3 barycentrics)
{
    if(bufferIndex == VERTEX_COLOR_NONE)
    {
        return float4(1.0f, 1.0f, 1.0f, 1.0f);
    }

    ByteAddressBuffer colors = ResourceDescriptorHeap[NonUniformResourceIndex(bufferIndex)];
    return VertexColorUnpack(colors.Load(indices.x * 4u)) * barycentrics.x +
        VertexColorUnpack(colors.Load(indices.y * 4u)) * barycentrics.y +
        VertexColorUnpack(colors.Load(indices.z * 4u)) * barycentrics.z;
}

// What a color multiplies the base color by (the RGB tint, decoded from sRGB).
float3 MaterialVertexColorTint(uint layerFlags, float4 color)
{
    if((layerFlags & GPU_MATERIAL_LAYER_VERTEX_COLOR_TINT) == 0u)
    {
        return float3(1.0f, 1.0f, 1.0f);
    }

    const float3 encoded = saturate(color.rgb);
    return WorkingFromAsset(select(encoded <= 0.04045f, encoded / 12.92f, pow((encoded + 0.055f) / 1.055f, 2.4f)));
}

// What a color multiplies one value by: the product of the channels routed to it.
float MaterialVertexColorScale(uint layerFlags, float4 color, uint route)
{
    const uint4 bits = layerFlags >> (GPU_MATERIAL_LAYER_VERTEX_COLOR_SHIFT + uint4(0u, 4u, 8u, 12u));
    const float4 value = select((bits & 8u) != 0u, 1.0f - color, color);
    const float4 scale = select((bits & 7u) == route, value, 1.0f);
    return scale.x * scale.y * scale.z * scale.w;
}

// The coat, fuzz and specular routes of a material with GPU_MATERIAL_VERTEX_COLOR_LOBES. Before or after
// MaterialResolveLayerMaps: both only multiply, and both derive the dielectric F0 from the products.
void MaterialResolveVertexColorLobes(inout GPUMaterial material, uint layerFlags, float4 color)
{
    const float specular = MaterialVertexColorScale(layerFlags, color, VERTEX_COLOR_ROUTE_SPECULAR);
    material.specularWeight *= specular;
    material.dielectricF0 *= specular;

#if OPENPBR_LAYERED_LOBES
    material.fuzzWeight *= MaterialVertexColorScale(layerFlags, color, VERTEX_COLOR_ROUTE_FUZZ);

    if((material.lobeFlags & GPU_MATERIAL_LOBE_COAT) != 0u)
    {
        material.coatWeight *= MaterialVertexColorScale(layerFlags, color, VERTEX_COLOR_ROUTE_COAT);
        material.dielectricF0 = MaterialDielectricF0(material.ior, material.specularWeight, material.coatWeight,
            material.coatIor);
    }
#endif
}

// The same at the raster primary, whose G-buffer holds the other routes: its color comes from the vertex color target
// (Renderer::RecordVertexColorPass, white where nothing was drawn), or 0xFFFFFFFF for none.
void MaterialPrimaryVertexColorLobes(uint targetIndex, uint2 pixel, StructuredBuffer<GPUMaterial> materials,
    uint materialIndex, inout GPUMaterial material)
{
    if(targetIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> target = ResourceDescriptorHeap[targetIndex];
        MaterialResolveVertexColorLobes(material, materials[materialIndex].layerFlags, target.Load(int3(pixel, 0)));
    }
}

// Every route but occlusion at a traced hit, for a material with GPU_MATERIAL_VERTEX_COLOR. In one place, before the surface's
// other textures are read, so nothing of the color but its dword outlives it.
void MaterialResolveVertexColorAtHit(inout GPUMaterial material, uint layerFlags, uint packedColor, inout float3 baseTexel)
{
    const float4 color = VertexColorUnpack(packedColor);
    // The tint acts as part of the base color texture.
    baseTexel *= MaterialVertexColorTint(layerFlags, color);
    material.roughness *= MaterialVertexColorScale(layerFlags, color, VERTEX_COLOR_ROUTE_ROUGHNESS);

    if((material.lobeFlags & GPU_MATERIAL_VERTEX_COLOR_LOBES) != 0u)
    {
        MaterialResolveVertexColorLobes(material, layerFlags, color);
    }
}

#endif
