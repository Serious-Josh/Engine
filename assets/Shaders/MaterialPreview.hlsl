// Isolated fixed-material preview. No production shader or scene table changes.
#include "MaterialLighting.hlsli"
#include "SurfaceDetail.hlsli"
#include "VertexPacking.hlsli"

cbuffer GeometryConstants : register(b0)
{
    row_major float4x4 previewViewProjection;
    // The model transform's top three rows (it is affine): 12 DWORDs, which leaves room for the material's UV transform.
    row_major float3x4 previewModel;
    float4 previewCameraPosition;
};

cbuffer LightingConstants : register(b1)
{
    uint materialIndex;
    uint normalIndex;
    uint positionIndex;
    uint brdfIndex;
    uint averageIndex;
    float3 cameraPosition;
    uint geometricIndex;
    // Asset editor tabs (MaterialPreviewRenderer's PreviewFlags): 0 for the Inspector and thumbnails.
    uint previewFlags;
};

static const uint PreviewFlagUnlit = 1u;
static const uint PreviewFlagSky = 2u;

// The ground plane's G-buffer marker: position.w (coverage elsewhere, never above 1).
static const float PreviewGroundCoverage = 2.0f;
// Asset editor stage 2 (P5-1): a mesh's unselected submeshes (neutral grey), drawn with previewCameraPosition.w = 3.
static const float PreviewNeutralCoverage = 3.0f;

SamplerState sampler0 : register(s0);
// The fields of the previewed GPUMaterial its Legacy shading reads (MaterialPreviewRenderer's
// PreviewMaterialConstants): the full OpenPBR record no longer fits the 64-DWORD root signature beside the geometry
// constants, so the renderer sends this subset and PreviewMaterial rebuilds a GPUMaterial from it.
struct PreviewMaterialConstants
{
    float3 baseColor;
    uint textureIndex;

    float roughness;
    float metallic;
    float baseWeight;
    float diffuseRoughness;

    float dielectricF0;
    uint roughnessTextureIndex;
    uint metallicTextureIndex;
    uint normalTextureIndex;

    uint armTextureIndex;
    // Subsurface (P-13): the subsurface color texture (0xFFFFFFFF for none). preferARM is bit 31 of surfaceDetailMode, the
    // wall texture bits 29-30.
    uint subsurfaceTextureIndex;
    uint aoTextureIndex;
    uint surfaceDetailMode;

    uint heightTextureIndex;
    float heightScale;
    float heightBias;
    // Subsurface (P-13): the reflected subsurface albedo, 10-bit unorm per channel (bits 0-29); bit 30: the base color
    // texture tints the subsurface color; bit 31: the material has subsurface.
    uint subsurfaceReflection;

    uint opacityTextureIndex;
    float opacityCutoff;
    float geometryOpacity;
    uint opacityFlags;

    // Forward transparency F0: emission (nits x color, already at the reference exposure's render scale) and its
    // texture.
    float3 emission;
    uint emissionTextureIndex;

    // The texture coordinate transform (GPUMaterial::uvTransform).
    float4 uvTransform;
};

ConstantBuffer<PreviewMaterialConstants> previewMaterialConstants : register(b2);

GPUMaterial PreviewMaterial()
{
    GPUMaterial material = (GPUMaterial)0;
    material.diffuseOcclusion = 1.0f;
    material.baseColor = previewMaterialConstants.baseColor;
    material.textureIndex = previewMaterialConstants.textureIndex;
    material.roughness = previewMaterialConstants.roughness;
    material.metallic = previewMaterialConstants.metallic;
    material.baseWeight = previewMaterialConstants.baseWeight;
    material.diffuseRoughness = previewMaterialConstants.diffuseRoughness;
    material.dielectricF0 = previewMaterialConstants.dielectricF0;
    material.roughnessTextureIndex = previewMaterialConstants.roughnessTextureIndex;
    material.metallicTextureIndex = previewMaterialConstants.metallicTextureIndex;
    material.normalTextureIndex = previewMaterialConstants.normalTextureIndex;
    material.armTextureIndex = previewMaterialConstants.armTextureIndex;
    material.preferARM = previewMaterialConstants.surfaceDetailMode >> 31;
    material.aoTextureIndex = previewMaterialConstants.aoTextureIndex;
    // Bits 0-7 the surface detail mode; bits 29-30 the wall texture (GPUMaterial::layerFlags bits 19-20).
    material.surfaceDetailMode = previewMaterialConstants.surfaceDetailMode & 0xFFu;
    material.layerFlags = ((previewMaterialConstants.surfaceDetailMode >> 29u) & 3u) << SurfaceDetailWallTextureShift;
    material.subsurfaceTextureIndex = previewMaterialConstants.subsurfaceTextureIndex;
    material.heightTextureIndex = previewMaterialConstants.heightTextureIndex;
    material.heightScale = previewMaterialConstants.heightScale;
    material.heightBias = previewMaterialConstants.heightBias;
    material.opacityTextureIndex = previewMaterialConstants.opacityTextureIndex;
    material.opacityCutoff = previewMaterialConstants.opacityCutoff;
    material.geometryOpacity = previewMaterialConstants.geometryOpacity;
    material.opacityFlags = previewMaterialConstants.opacityFlags;
    material.emission = previewMaterialConstants.emission;
    material.emissionTextureIndex = previewMaterialConstants.emissionTextureIndex;
    material.uvTransform = previewMaterialConstants.uvTransform;
    material.specularWeight = 1.0f;
    material.specularColor = float3(1.0f, 1.0f, 1.0f);
    return material;
}

struct SphereInput
{
    float3 position : POSITION;
    uint normal : NORMAL;
    uint tangent : TANGENT;
    float2 uv : TEXCOORD0;
};

struct SphereOutput
{
    float4 position : SV_POSITION;
    float3 worldPosition : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float4 tangent : TEXCOORD2;
    float2 uv : TEXCOORD3;
};

SphereOutput SphereVS(SphereInput input)
{
    SphereOutput output;
    float4 worldPosition = float4(mul(previewModel, float4(input.position, 1.0f)), 1.0f);
    output.position = mul(previewViewProjection, worldPosition);
    output.worldPosition = worldPosition.xyz;
    const float4 tangent = DecodeVertexTangent(input.tangent);
    output.normal = mul((float3x3)previewModel, DecodeVertexNormal(input.normal));
    output.tangent = float4(mul((float3x3)previewModel, tangent.xyz), tangent.w);
    output.uv = input.uv;
    return output;
}

struct GBufferOutput
{
    float4 material : SV_Target0;
    float4 surface : SV_Target1;
    float4 position : SV_Target2;
    float4 geometricNormal : SV_Target3;
};

// The surface detail (parallax UV) of a preview pixel; masked materials discard their holes. Shared by the G-buffer and
// emission passes, so both see the same surface.
SurfaceDetailResult PreviewSurface(SphereOutput input, GPUMaterial previewMaterial)
{
    // Match production: derivatives precede material-dependent control flow.
    float3 positionDx = ddx(input.worldPosition);
    float3 positionDy = ddy(input.worldPosition);
    float2 uvDx = ddx(input.uv);
    float2 uvDy = ddy(input.uv);
    GPUMaterial material = previewMaterial;

    // The material's texture coordinate transform, as the scene's G-buffer pass applies it.
    input.uv = MaterialUV(material, input.uv);
    uvDx = MaterialUVVector(material, uvDx);
    uvDy = MaterialUVVector(material, uvDy);

    // The same parallax occlusion mapping as the scene's G-buffer pass (SurfaceDetail.hlsli).
    SurfaceDetailResult detail;
    detail.uv = input.uv;
    detail.height = 0.0f;
    detail.viewCosine = 0.0f;
    detail.fade = 0.0f;
    detail.displaced = false;
    detail.explicitGradients = false;
    detail.uvDx = uvDx;
    detail.uvDy = uvDy;
    detail.heightSlope = float2(0.0f, 0.0f);
    detail.wallNormal = float3(0.0f, 0.0f, 1.0f);

    if(SurfaceDetailUsesParallax(material))
    {
        float3 toCamera = previewCameraPosition.xyz - input.worldPosition;
        float distanceSquared = dot(toCamera, toCamera);

        if(distanceSquared > 1.0e-8f)
        {
            detail = SurfaceDetailResolve(material, sampler0, input.uv, uvDx, uvDy, positionDx, positionDy,
                input.normal, input.tangent, toCamera * rsqrt(distanceSquared), 0.0f);
            SurfaceDetailWallWalk(material, sampler0, detail, input.normal, input.tangent, positionDx, positionDy, uvDx, uvDy,
                input.position.xy);
        }
    }

    // Masked materials: holes where opacity falls below the cutoff (the background checker shows through).
    if((previewMaterial.opacityFlags & GPU_MATERIAL_OPACITY_MODE_MASK) == GPU_MATERIAL_OPACITY_MODE_MASKED)
    {
        float opacity = previewMaterial.geometryOpacity;

        if(previewMaterial.opacityTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> texture = ResourceDescriptorHeap[previewMaterial.opacityTextureIndex];
            opacity *= SurfaceDetailSample(texture, sampler0, detail, 0.0f).r;
        }

        if(opacity < previewMaterial.opacityCutoff)
        {
            discard;
        }
    }

    return detail;
}

GBufferOutput SpherePS(SphereOutput input, bool isFrontFace : SV_IsFrontFace)
{
    GBufferOutput output;
    const GPUMaterial previewMaterial = PreviewMaterial();
    const SurfaceDetailResult detail = PreviewSurface(input, previewMaterial);

    float3 baseColor = previewMaterial.baseColor;
    float roughness = previewMaterial.roughness;
    float metallic = saturate(previewMaterial.metallic);
    float ao = 1.0f;

    float3 baseTexel = 1.0f.xxx;

    if(previewMaterial.textureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> texture = ResourceDescriptorHeap[previewMaterial.textureIndex];
        baseTexel = WorkingFromAsset(SurfaceDetailSample(texture, sampler0, detail, 0.0f).rgb);
        baseColor *= baseTexel;
    }

    // Subsurface (P-13): the front color (the reflected part only; thumbnails show no transmission), as
    // MaterialSubsurfaceFrontColor: baseColor already holds (1 - w) base color x base texel.
    if((previewMaterialConstants.subsurfaceReflection & 0x80000000u) != 0u)
    {
        const uint packed = previewMaterialConstants.subsurfaceReflection;
        float3 subsurfaceTexel = 1.0f.xxx;

        if(previewMaterial.subsurfaceTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> texture = ResourceDescriptorHeap[previewMaterial.subsurfaceTextureIndex];
            subsurfaceTexel = WorkingFromAsset(SurfaceDetailSample(texture, sampler0, detail, 0.0f).rgb);
        }

        if((packed & 0x40000000u) != 0u)
        {
            subsurfaceTexel *= baseTexel;
        }

        baseColor += float3(packed & 1023u, (packed >> 10) & 1023u, (packed >> 20) & 1023u) / 1023.0f * subsurfaceTexel;
    }

    bool useARM = previewMaterial.armTextureIndex != 0xFFFFFFFFu && previewMaterial.preferARM != 0u;

    if(useARM)
    {
        Texture2D<float4> texture = ResourceDescriptorHeap[previewMaterial.armTextureIndex];
        float3 arm = SurfaceDetailSample(texture, sampler0, detail, 0.0f).rgb;
        ao = saturate(arm.r);
        roughness = saturate(roughness * arm.g);
        metallic = saturate(metallic * arm.b);
    }
    else
    {
        if(previewMaterial.roughnessTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> texture = ResourceDescriptorHeap[previewMaterial.roughnessTextureIndex];
            roughness = saturate(roughness * SurfaceDetailSample(texture, sampler0, detail, 0.0f).r);
        }

        if(previewMaterial.metallicTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> texture = ResourceDescriptorHeap[previewMaterial.metallicTextureIndex];
            metallic = saturate(metallic * SurfaceDetailSample(texture, sampler0, detail, 0.0f).r);
        }

        if(previewMaterial.aoTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> texture = ResourceDescriptorHeap[previewMaterial.aoTextureIndex];
            ao = saturate(SurfaceDetailSample(texture, sampler0, detail, 0.0f).r);
        }
    }

    float3 N = normalize(input.normal);

    // Two-sided materials: a back face (seen through a hole) is shaded with its own facing normal.
    if(!isFrontFace)
    {
        N = -N;
    }

    float3 mappedNormal = N;

    if(previewMaterial.normalTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> texture = ResourceDescriptorHeap[previewMaterial.normalTextureIndex];
        float2 xy = SurfaceDetailSample(texture, sampler0, detail, 0.0f).rg * 2.0f - 1.0f;
        float3 sampledNormal = SurfaceDetailOnWall(detail, float3(xy, sqrt(saturate(1.0f - dot(xy, xy)))));
        float3 tangent = input.tangent.xyz - N * dot(N, input.tangent.xyz);
        float tangentLength = dot(tangent, tangent);

        if(all(isfinite(N)) && all(isfinite(tangent)) && isfinite(tangentLength) && tangentLength > 1.0e-8f)
        {
            if(all(isfinite(sampledNormal)) && isfinite(input.tangent.w) && abs(input.tangent.w) > 1.0e-8f)
            {
                float3 T = normalize(tangent);
                float3 B = cross(N, T) * input.tangent.w;
                float3 candidate = T * sampledNormal.x + B * sampledNormal.y + N * sampledNormal.z;
                float lengthSquared = dot(candidate, candidate);

                if(all(isfinite(candidate)) && isfinite(lengthSquared) && lengthSquared > 1.0e-8f)
                {
                    mappedNormal = normalize(candidate);
                }
            }
        }
    }

    output.material = float4(baseColor, roughness);
    output.surface = float4(mappedNormal, ao);
    // Private preview attachment: world position, not scene motion/history.
    // Forward transparency F1: a forward material's coverage in w (never 0: 0 marks the background), 1 otherwise.
    float coverage = 1.0f;

    if((previewMaterial.opacityFlags & GPU_MATERIAL_OPACITY_FORWARD) != 0u)
    {
        coverage = saturate(previewMaterial.geometryOpacity);

        if(previewMaterial.opacityTextureIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> texture = ResourceDescriptorHeap[previewMaterial.opacityTextureIndex];
            coverage *= saturate(SurfaceDetailSample(texture, sampler0, detail, 0.0f).r);
        }

        coverage = max(coverage, 1.0f / 1024.0f);
    }

    // Asset editor tabs: the ground plane is drawn with previewCameraPosition.w = 2 (1 for every other draw).
    if(previewCameraPosition.w > 2.5f)
    {
        coverage = PreviewNeutralCoverage;
    }
    else if(previewCameraPosition.w > 1.5f)
    {
        coverage = PreviewGroundCoverage;
    }

    output.position = float4(input.worldPosition, coverage);
    output.geometricNormal = float4(N, metallic);
    return output;
}

// Asset editor tabs: wireframe lines, a constant color drawn over the lit image (or the background).
float4 WireframePS(SphereOutput input) : SV_Target0
{
    return float4(0.55f, 0.75f, 1.0f, 1.0f);
}

// Forward transparency F0: emissive materials' emission, drawn after the lighting pass with the same geometry and depth
// (EQUAL, additive), so thumbnails show the glow. Emission is two-sided, like the scene's.
float4 SphereEmissionPS(SphereOutput input) : SV_Target0
{
    const GPUMaterial previewMaterial = PreviewMaterial();
    const SurfaceDetailResult detail = PreviewSurface(input, previewMaterial);
    float3 emission = previewMaterial.emission;

    if(previewMaterial.emissionTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> texture = ResourceDescriptorHeap[previewMaterial.emissionTextureIndex];
        emission *= WorkingFromAsset(SurfaceDetailSample(texture, sampler0, detail, 0.0f).rgb);
    }

    return float4(max(emission, 0.0f), 1.0f);
}

float4 LightingVS(uint vertexID : SV_VertexID) : SV_POSITION
{
    float2 uv = float2((vertexID << 1) & 2, vertexID & 2);
    return float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
}

// Forward transparency F1: forward materials' transmission (weight, color), for their thumbnails' composite.
cbuffer PreviewTransmissionConstants : register(b3)
{
    float previewTransmissionWeight;
    float3 previewTransmissionColor;
};

float4 LightingPS(float4 position : SV_POSITION) : SV_Target0
{
    Texture2D<float4> positions = ResourceDescriptorHeap[positionIndex];
    float4 world = positions.Load(int3(int2(position.xy), 0));
    const uint opacityFlags = previewMaterialConstants.opacityFlags;
    // P5-1: a mesh's unselected submeshes take a neutral material, never the previewed one's lobes or transparency.
    const bool neutralPart = world.w > 2.5f;
    const bool forward = !neutralPart && (opacityFlags & GPU_MATERIAL_OPACITY_FORWARD) != 0u;
    uint2 cell = uint2(position.xy) / 16u;
    // Masked and forward materials show a checker behind them so their holes and transparency read as such.
    const float3 checker = ((cell.x + cell.y) & 1u) != 0u ? float3(0.045f, 0.045f, 0.045f) : float3(0.018f, 0.018f, 0.018f);
    const bool sky = (previewFlags & PreviewFlagSky) != 0u;

    if(world.w == 0.0f && sky)
    {
        // The Sky preset's background: a vertical gradient (screen space; the orbit view stays roughly level).
        uint width;
        uint height;
        positions.GetDimensions(width, height);
        const float up = saturate(1.0f - position.y / max(float(height), 1.0f));
        return float4(lerp(float3(0.16f, 0.15f, 0.14f), float3(0.20f, 0.32f, 0.55f), up), 1.0f);
    }

    if(world.w == 0.0f)
    {
        if(forward || (opacityFlags & GPU_MATERIAL_OPACITY_MODE_MASK) == GPU_MATERIAL_OPACITY_MODE_MASKED)
        {
            return float4(checker, 1.0f);
        }

        return float4(0.018f, 0.018f, 0.018f, 1.0f);
    }

    // Additive: only its emission (the emission pass adds it), nothing behind is dimmed.
    if(forward && (opacityFlags & GPU_MATERIAL_OPACITY_MODE_MASK) == GPU_MATERIAL_OPACITY_MODE_ADDITIVE)
    {
        return float4(checker, 1.0f);
    }

    Texture2D<float4> normals = ResourceDescriptorHeap[normalIndex];
    Texture2D<float4> materials = ResourceDescriptorHeap[materialIndex];
    Texture2D<float4> geometry = ResourceDescriptorHeap[geometricIndex];
    Texture2D<float2> brdf = ResourceDescriptorHeap[brdfIndex];
    Texture2D<float> average = ResourceDescriptorHeap[averageIndex];
    float4 surface = normals.Load(int3(int2(position.xy), 0));
    float3 N = normalize(surface.xyz);
    float3 V = normalize(cameraPosition - world.xyz);
    float4 sampled = materials.Load(int3(int2(position.xy), 0));

    // Asset editor tabs: the ground plane, a neutral grid lit by the preset (never the previewed material).
    if(world.w > 1.5f && world.w < 2.5f)
    {
        const float2 cells = world.xz * 2.0f;
        const float2 grid = abs(frac(cells + 0.5f) - 0.5f) / max(fwidth(cells), 1.0e-4f);
        const float gridLine = 1.0f - saturate(min(grid.x, grid.y));
        const float fade = saturate(1.0f - length(world.xz) / 6.0f);
        const float3 groundColor = lerp(0.16f, 0.30f, gridLine).xxx;
        const float lit = sky ? 0.35f + 0.9f * saturate(dot(N, normalize(float3(0.4f, 0.8f, -0.3f)))) :
            0.25f + 0.6f * saturate(N.y);
        const float3 background = sky ? float3(0.16f, 0.15f, 0.14f) : float3(0.018f, 0.018f, 0.018f);
        return float4(lerp(background, groundColor * lit, fade), 1.0f);
    }

    // Asset editor tabs: Unlit shows the surface color (emission is added by its own pass).
    if((previewFlags & PreviewFlagUnlit) != 0u)
    {
        return float4(sampled.rgb, 1.0f);
    }

    GPUMaterial material = PreviewMaterial();

    if(neutralPart)
    {
        material = (GPUMaterial)0;
        material.diffuseOcclusion = 1.0f;
        material.baseWeight = 1.0f;
        material.dielectricF0 = 0.04f;
        material.specularWeight = 1.0f;
        material.specularColor = float3(1.0f, 1.0f, 1.0f);
    }
    material.baseColor = sampled.rgb;
    material.roughness = sampled.a;
    material.metallic = geometry.Load(int3(int2(position.xy), 0)).a;
    float2 viewAlbedo = brdf.SampleLevel(sampler0, float2(saturate(dot(N, V)), material.roughness), 0);
    float averageAlbedo = average.SampleLevel(sampler0, float2(material.roughness, 0.5f), 0);
    float3 radiance = lerp(material.baseColor, LegacyMaterialF0(material, material.baseColor, material.metallic),
        material.metallic) * 0.05f * surface.a; // AO affects ambient only, never studio direct lighting.
    float3 lights[3] = {
        normalize(float3(-3.0f, 4.0f, -4.0f)),
        normalize(float3(4.0f, 1.0f, -1.0f)),
        normalize(float3(1.0f, 3.0f, 4.0f))};
    float strengths[3] = {3.5f, 1.2f, 2.0f};

    // Asset editor tabs, Sky preset: hemisphere sky light (blue above, warm ground below) and one sun; the studio's
    // other two lights are off.
    if(sky)
    {
        const float3 ambient = lerp(float3(0.16f, 0.15f, 0.14f), float3(0.20f, 0.32f, 0.55f), N.y * 0.5f + 0.5f);
        radiance = lerp(material.baseColor, LegacyMaterialF0(material, material.baseColor, material.metallic),
            material.metallic) * ambient * 2.0f * surface.a;
        lights[0] = normalize(float3(0.4f, 0.8f, -0.3f));
        strengths[0] = 4.0f;
        strengths[1] = 0.0f;
        strengths[2] = 0.0f;
    }

    for(uint index = 0; index < 3; ++index)
    {
        float NdotL = saturate(dot(N, lights[index]));
        float2 lightAlbedo = brdf.SampleLevel(sampler0, float2(NdotL, material.roughness), 0);
        // The preview uses Legacy's metallic-roughness BRDF for every OpenPBR material (coat, fuzz and thin film are
        // path-tracer lobes; OpenPBR report §9.1).
        float3 directBRDF = EvaluateMetallicRoughnessDirectBRDF(
            material, material.baseColor, N, lights[index], V,
            lightAlbedo.x + lightAlbedo.y, viewAlbedo.x + viewAlbedo.y, averageAlbedo);

        radiance += directBRDF * NdotL * strengths[index];
    }

    // Forward transparency F1: the forward pass's composite over the checker (ForwardTransparency.hlsl PSForward): coverage c, the
    // transmitting fraction w of the dielectric base, which keeps only its specular reflection.
    if(forward)
    {
        const float coverage = world.w;
        const float weight = saturate(previewTransmissionWeight) * (1.0f - saturate(material.metallic));
        GPUMaterial dielectric = material;
        dielectric.baseColor = float3(0.0f, 0.0f, 0.0f);
        dielectric.metallic = 0.0f;
        float3 specular = float3(0.0f, 0.0f, 0.0f);

        for(uint index = 0; index < 3; ++index)
        {
            float NdotL = saturate(dot(N, lights[index]));
            float2 lightAlbedo = brdf.SampleLevel(sampler0, float2(NdotL, material.roughness), 0);
            specular += EvaluateMetallicRoughnessDirectBRDF(dielectric, dielectric.baseColor, N, lights[index], V,
                lightAlbedo.x + lightAlbedo.y, viewAlbedo.x + viewAlbedo.y, averageAlbedo) * NdotL * strengths[index];
        }

        const float specularAlbedo = saturate(material.dielectricF0 * viewAlbedo.x + viewAlbedo.y);
        const float3 transmittance = (1.0f - coverage) +
            coverage * weight * (1.0f - specularAlbedo) * saturate(previewTransmissionColor);
        radiance = checker * transmittance + coverage * lerp(radiance, specular, weight);
    }

    return float4(radiance, 1.0f);
}
