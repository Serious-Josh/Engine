#include "MaterialLighting.hlsli"

struct VSInput
{
    float3 position : POSITION;
};

struct VSOutput
{
    float4 position : SV_POSITION;
};

cbuffer CameraConstants : register(b1)
{
    row_major float4x4 viewProjection;
    row_major float4x4 previousViewProjection;
    row_major float4x4 view;
    row_major float4x4 previousView;
};

cbuffer ObjectConstants : register(b2)
{
    row_major float4x4 model;
    row_major float4x4 previousModel;
    row_major float4x4 normalMatrix;
};

VSOutput VSMain(VSInput input)
{
    VSOutput output;

    float4 worldPosition = mul(model, float4(input.position, 1.0f));
    output.position = mul(viewProjection, worldPosition);

    return output;
}

float PSMain(VSOutput input) : SV_Target0
{
    return 1.0f;
}

// Masked materials (SelectionMaskPass variants): the selection outline and the overlay depth follow the holes. The
// material's record, by the same descriptor and index the G-buffer pass reads (flat UV: no parallax shift here; the
// material's texture coordinate transform applies).
cbuffer MaskMaterialConstants : register(b0)
{
    uint maskMaterialBufferIndex;
    uint maskMaterialIndex;
};

SamplerState maskSampler : register(s0);

struct VSInputMasked
{
    float3 position : POSITION;
    float2 uv : TEXCOORD;
};

struct VSOutputMasked
{
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD;
};

VSOutputMasked VSMainMasked(VSInputMasked input)
{
    VSOutputMasked output;
    float4 worldPosition = mul(model, float4(input.position, 1.0f));
    output.position = mul(viewProjection, worldPosition);
    output.uv = input.uv;
    return output;
}

float PSMainMasked(VSOutputMasked input) : SV_Target0
{
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[maskMaterialBufferIndex];
    GPUMaterial material = materials[maskMaterialIndex];
    float opacity = material.geometryOpacity;

    if(material.opacityTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> opacityTexture = ResourceDescriptorHeap[material.opacityTextureIndex];
        opacity *= opacityTexture.Sample(maskSampler, MaterialUV(material, input.uv)).r;
    }

    if(opacity < material.opacityCutoff)
    {
        discard;
    }

    return 1.0f;
}

// Haze depth step 1: the packaged overlay depth prepass writes depth only (no mask target is bound). The masked variant
// keeps PSMainMasked's alpha test.
void PSDepthOnly(VSOutput input)
{
}

void PSDepthOnlyMasked(VSOutputMasked input)
{
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[maskMaterialBufferIndex];
    GPUMaterial material = materials[maskMaterialIndex];
    float opacity = material.geometryOpacity;

    if(material.opacityTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> opacityTexture = ResourceDescriptorHeap[material.opacityTextureIndex];
        opacity *= opacityTexture.Sample(maskSampler, MaterialUV(material, input.uv)).r;
    }

    if(opacity < material.opacityCutoff)
    {
        discard;
    }
}
