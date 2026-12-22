#pragma once

#include "BRDF.hlsli"
#include "ColorSpace.hlsli"
#include "RayCone.hlsli"

static const uint SurfaceDetailModeNormalOnly = 0u;
static const uint SurfaceDetailModeParallaxOcclusion = 1u;
static const uint SurfaceDetailModeGeometryWithParallaxFallback = 2u;

// OPENPBR_LAYERED_LOBES (default 1) compiles the optional lobes (coat, fuzz, thin film, anisotropy) into the BSDF. Their
// code costs registers even where no material uses them (ReSTIR PT initial sampling measured +4.2 ms on ManyLight_1024),
// so the ReSTIR PT kernels also build a base tier with 0 (ShaderVariantTable.inl), which ReSTIRPTPass runs while no
// published material has one of those lobes. With 0 their flag bits read as 0 here, so every lobe branch folds away.
#ifndef OPENPBR_LAYERED_LOBES
#define OPENPBR_LAYERED_LOBES 1
#endif

// GPU_MATERIAL_HIT_FEATURES (default 1): with 0, translucency, specular maps and vertex colors are compiled out the same way.
// Only the bounce split's plain K2 sets it, which shades hits on materials with none of them (GPU_MATERIAL_HIT_FEATURE_FLAGS,
// RestirPtInitialBody.hlsli).
#ifndef GPU_MATERIAL_HIT_FEATURES
#define GPU_MATERIAL_HIT_FEATURES 1
#endif

// GPUMaterial::lobeFlags (Renderer/ShaderData.h GpuMaterialLobeFlags): which optional OpenPBR lobes a material has, so
// the BSDF skips a lobe's work entirely where its weight is 0.
#if OPENPBR_LAYERED_LOBES
static const uint GPU_MATERIAL_LOBE_COAT = 1u;
static const uint GPU_MATERIAL_LOBE_FUZZ = 2u;
static const uint GPU_MATERIAL_LOBE_THIN_FILM = 4u;
static const uint GPU_MATERIAL_LOBE_ANISOTROPY = 8u;
#else
static const uint GPU_MATERIAL_LOBE_COAT = 0u;
static const uint GPU_MATERIAL_LOBE_FUZZ = 0u;
static const uint GPU_MATERIAL_LOBE_THIN_FILM = 0u;
static const uint GPU_MATERIAL_LOBE_ANISOTROPY = 0u;
#endif
// The coat follows the base's (normal-mapped) shading normal; otherwise it uses the smooth interpolated normal.
static const uint GPU_MATERIAL_COAT_FOLLOWS_BASE_NORMAL = 16u;
// aoDiffuse or aoSpecularWeight is non-zero: the path tracer applies the material AO (Engine extension, see the
// OpenPBR report §9.2).
static const uint GPU_MATERIAL_PATH_TRACED_AO = 32u;
// Silhouette parallax occlusion mapping: the relief may cut the mesh's outline at its silhouette edges
// (SurfaceDetailSilhouette.hlsli).
static const uint GPU_MATERIAL_PARALLAX_SILHOUETTE = 64u;
// Forward transparency F0: the material emits; only then is the emission row read (MaterialEmission).
static const uint GPU_MATERIAL_EMISSION = 128u;
// P-13 subsurface (Renderer/ShaderData.h): the material has subsurface_weight > 0 and no transmission. Its diffuse color
// is the front color (MaterialSubsurfaceFrontColor). SUBSURFACE_TINT: the base color texture also tints the subsurface
// color (Engine option, decision D3). TRANSLUCENT: thin-walled translucency is on (light passes diffusely through the
// sheet; only then is subsurfaceTransmission non-zero and the BSDF's far-side lobe active).
#if GPU_MATERIAL_HIT_FEATURES
static const uint GPU_MATERIAL_TRANSLUCENT = 256u;
#else
static const uint GPU_MATERIAL_TRANSLUCENT = 0u;
#endif
static const uint GPU_MATERIAL_SUBSURFACE = 512u;
static const uint GPU_MATERIAL_SUBSURFACE_TINT = 1024u;
// Layer maps: the material has a specular map (any tier), or one of its layered lobes reads a map or tint (layered tier).
#if GPU_MATERIAL_HIT_FEATURES
static const uint GPU_MATERIAL_SPECULAR_MAP = 2048u;
#else
static const uint GPU_MATERIAL_SPECULAR_MAP = 0u;
#endif
#if OPENPBR_LAYERED_LOBES
static const uint GPU_MATERIAL_LAYER_MAPS = 4096u;
#else
static const uint GPU_MATERIAL_LAYER_MAPS = 0u;
#endif
// Vertex colors: the material uses the mesh's vertex color; a route scales the coat, fuzz or specular weight
// (MaterialVertexColor.hlsli).
#if GPU_MATERIAL_HIT_FEATURES
static const uint GPU_MATERIAL_VERTEX_COLOR = 8192u;
static const uint GPU_MATERIAL_VERTEX_COLOR_LOBES = 16384u;
#else
static const uint GPU_MATERIAL_VERTEX_COLOR = 0u;
static const uint GPU_MATERIAL_VERTEX_COLOR_LOBES = 0u;
#endif
// The raw bits of the features above, whatever this build compiles in.
static const uint GPU_MATERIAL_HIT_FEATURE_FLAGS = 256u | 2048u | 8192u | 16384u;
// The flags above that describe where values come from, not what the surface is.
static const uint GPU_MATERIAL_MAP_FLAGS = 2048u | 4096u | 8192u | 16384u;
// GPUMaterial::layerFlags: the base color texture also multiplies coat_color / fuzz_color.
static const uint GPU_MATERIAL_LAYER_COAT_TINT = 1u;
static const uint GPU_MATERIAL_LAYER_FUZZ_TINT = 2u;
// Vertex colors: RGB tints the base color; from bit 3, 4 bits per channel: the value it multiplies (0 none, 1 AO,
// 2 roughness, 3 coat_weight, 4 fuzz_weight, 5 specular_weight, 6 reserved) and, in the top bit, whether it is inverted.
static const uint GPU_MATERIAL_LAYER_VERTEX_COLOR_TINT = 4u;
static const uint GPU_MATERIAL_LAYER_VERTEX_COLOR_SHIFT = 3u;
// Decals (DC7): the material's decal groups in layerFlags bits 21-28 (MaterialDecalGroup in Renderer/MaterialTypes.h); a decal
// applies where its receiver mask shares a bit with them. Bit 29: the surface accepts accumulation (phase P4).
static const uint GPU_MATERIAL_LAYER_DECAL_GROUP_SHIFT = 21u;
static const uint GPU_MATERIAL_LAYER_DECAL_GROUP_MASK = 0xFFu;
static const uint GPU_MATERIAL_LAYER_ACCEPTS_ACCUMULATION = 1u << 29u;
// Surface accumulation: porosity as unorm8 in lobeFlags bits 24-31 (wetness, phase P4). No lobe test includes these bits.
static const uint GPU_MATERIAL_POROSITY_SHIFT = 24u;

// GPUMaterial::opacityFlags (Renderer/ShaderData.h GpuMaterialOpacityFlags): bits 0-2 the opacity mode (0 opaque,
// 1 masked, 2 blend, 3 additive; 4 unused), then two-sided, solid-for-AIR, thin-walled, shadow cutout, after
// upscaling and forward (the material renders forward: blend, additive or transmission).
static const uint GPU_MATERIAL_OPACITY_MODE_MASK = 7u;
static const uint GPU_MATERIAL_OPACITY_MODE_MASKED = 1u;
static const uint GPU_MATERIAL_OPACITY_MODE_BLEND = 2u;
static const uint GPU_MATERIAL_OPACITY_MODE_ADDITIVE = 3u;
static const uint GPU_MATERIAL_OPACITY_TWO_SIDED = 8u;
static const uint GPU_MATERIAL_OPACITY_AIR_SOLID = 16u;
static const uint GPU_MATERIAL_OPACITY_THIN_WALLED = 32u;
static const uint GPU_MATERIAL_OPACITY_SHADOW_CUTOUT = 64u;
static const uint GPU_MATERIAL_OPACITY_AFTER_UPSCALING = 128u;
static const uint GPU_MATERIAL_OPACITY_FORWARD = 256u;
// The texture coordinate transform is not the identity (MaterialUV): alpha tests load that row too.
static const uint GPU_MATERIAL_OPACITY_UV_TRANSFORM = 512u;
// Forward transparency F3: thick transmission's thickness model is Sphere (clear: Box).
static const uint GPU_MATERIAL_OPACITY_REFRACTION_SPHERE = 1024u;
// Forward transparency: thick transmission refracts the screen copy (opt-in; otherwise it blends like thin glass).
static const uint GPU_MATERIAL_OPACITY_SCREEN_REFRACTION = 2048u;
// P-03: path-traced transmission (opt-in; only the PATH_TRACE_TRANSMISSION variants see it).
static const uint GPU_MATERIAL_OPACITY_PATH_TRACED = 4096u;
// Masked materials, distant cutout (foliage far-cutoff fix 2026-12-06; MaterialDistantCutout): bits 13-14, 0 dithered (from 4 texels
// per pixel), 1 dithered late (from 16), 2 fixed (the cutoff at every distance).
static const uint GPU_MATERIAL_OPACITY_DISTANT_CUTOUT_SHIFT = 13u;
static const uint GPU_MATERIAL_OPACITY_DISTANT_CUTOUT_MASK = 3u;
// P-03 phase 4: path-traced glass at or above this specular_roughness is rough (GGX microfacet transmission); below it, smooth.
static const float PATH_TRACE_GLASS_SMOOTH_ROUGHNESS = 0.02f;

// One material's OpenPBR Surface parameters (Renderer/ShaderData.h has the C++ twin; 304 bytes in 16-byte rows). The
// authored parameters keep their OpenPBR meaning; dielectricF0, coatF0, coatInternalReflection and lobeFlags are
// derived on the CPU (Renderer/OpenPBRMaterialParameters.h).
struct GPUMaterial
{
    uint lobeFlags;
    float roughness;        // specular_roughness (the path tracer replaces it by the resolved texture value)
    float ior;              // specular_ior
    float metallic;         // base_metalness (the path tracer replaces it by the resolved texture value)

    float3 baseColor;
    uint textureIndex;

    float3 specularColor;   // dielectric specular tint and metal F82 edge tint
    uint roughnessTextureIndex;

    float3 coatColor;       // the coat's transmittance squared at normal incidence
    uint metallicTextureIndex;

    float3 fuzzColor;
    uint normalTextureIndex;

    uint armTextureIndex;
    uint preferARM;
    uint aoTextureIndex;
    uint surfaceDetailMode;

    uint heightTextureIndex;
    float heightScale;
    float heightBias;
    float baseWeight;

    float diffuseRoughness;     // base_diffuse_roughness (EON sigma)
    float specularWeight;
    float dielectricF0;         // derived: the base dielectric's Schlick F0 (specular_ior, specular_weight, coat)
    float anisotropy;           // specular_roughness_anisotropy

    float anisotropyRotation;   // radians about the shading normal, from the surface tangent
    float coatWeight;
    float coatRoughness;
    float coatIor;

    float coatDarkening;
    float coatF0;                   // derived: the coat's Schlick F0
    float coatInternalReflection;   // derived: K_r = 1 - (1 - E_F(coat_ior)) / coat_ior^2 (OpenPBR coat darkening)
    float fuzzWeight;

    float fuzzRoughness;
    float thinFilmWeight;
    float thinFilmThickness;    // micrometres
    float thinFilmIor;

    float aoDiffuse;
    float aoSpecularWeight;
    float diffuseOcclusion;     // 1 in the table; the path tracer's surface builders set the AO-to-diffuse factor
    float transmissionDepth;    // OpenPBR transmission_depth, centimetres

    // Masked materials: everything an alpha test reads, in one row (MaterialAlphaTest.hlsli).
    uint opacityTextureIndex;   // 0xFFFFFFFF for none
    float opacityCutoff;
    float geometryOpacity;      // OpenPBR geometry_opacity
    uint opacityFlags;          // GPU_MATERIAL_OPACITY_*

    float3 transmissionColor;   // OpenPBR transmission_color
    float transmissionWeight;   // OpenPBR transmission_weight

    float3 emission;            // emission_luminance (nits) x emission_color
    uint emissionTextureIndex;  // 0xFFFFFFFF for none; multiplies emission (sRGB color)

    float4 uvTransform;         // engine extension: (tiling u, tiling v, offset u, offset v); identity (1, 1, 0, 0)

    // P-13 subsurface (read only where GPU_MATERIAL_SUBSURFACE is set): premultiplied w*S*(1-g)/2 reflected (w*S when
    // not thin-walled) and w*S*(1+g)/2 transmitted (0 unless thin-walled translucent), and the optional subsurface_color
    // texture (sRGB; 0xFFFFFFFF for none).
    float3 subsurfaceReflection;
    float subsurfaceWeight;
    float3 subsurfaceTransmission;
    uint subsurfaceTextureIndex;

    // Layer maps (0xFFFFFFFF for none), read only where GPU_MATERIAL_SPECULAR_MAP or GPU_MATERIAL_LAYER_MAPS is set.
    uint layersTextureIndex;        // R coat_weight, G coat_roughness, B fuzz_weight, A thin_film_thickness
    uint specularTextureIndex;      // RGB specular_color (sRGB), A specular_weight
    uint anisotropyTextureIndex;    // RG tangent-space direction, B specular_roughness_anisotropy
    uint layerFlags;                // GPU_MATERIAL_LAYER_*
};

// The texture coordinate transform (engine extension; MaterialX's texcoord transform): every texture of the material is
// sampled at MaterialUV(material, mesh uv). A UV difference or derivative (an edge, ddx, a tangent-frame axis) takes
// MaterialUVVector (the tiling alone). The identity returns its input untouched (not uv * 1 + 0), so untiled materials
// keep the results they had without the transform. Identity is GPU_MATERIAL_OPACITY_UV_TRANSFORM clear (the CPU sets it
// exactly when the transform isn't (1, 1, 0, 0)), tested in a branch so only tiled materials load the transform row:
// comparing the row itself read it at every path-tracer hit (+0.09 ms PathTraceReference, M).
bool MaterialUVIdentity(GPUMaterial material)
{
    return (material.opacityFlags & GPU_MATERIAL_OPACITY_UV_TRANSFORM) == 0u;
}

float2 MaterialUV(GPUMaterial material, float2 uv)
{
    [branch] if(MaterialUVIdentity(material))
    {
        return uv;
    }
    return uv * material.uvTransform.xy + material.uvTransform.zw;
}

float2 MaterialUVVector(GPUMaterial material, float2 uvDifference)
{
    [branch] if(MaterialUVIdentity(material))
    {
        return uvDifference;
    }
    return uvDifference * material.uvTransform.xy;
}

// Emission (forward transparency F0, decision N2): the radiance a surface emits, emission_luminance x emission_color x
// the emission texture. Zero, without reading the emission row, for materials without GPU_MATERIAL_EMISSION. Emission is
// isotropic and not scaled by anything else: OpenPBR places it under coat and fuzz, which Engine does not attenuate yet.
// logFootprint: the read's log2 UV footprint (RayCone.hlsli; RAY_CONE_LEVEL_ZERO reads level 0).
float3 MaterialEmission(GPUMaterial material, SamplerState materialSampler, float2 uv, float logFootprint)
{
    if((material.lobeFlags & GPU_MATERIAL_EMISSION) == 0u)
    {
        return 0.0f.xxx;
    }

    float3 emission = material.emission;

    if(material.emissionTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> emissionTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.emissionTextureIndex)];
        emission *= WorkingFromAsset(RayConeSample(emissionTexture, materialSampler, uv, logFootprint).rgb);
    }

    return emission;
}

// P-13 subsurface. A subsurface material keeps one diffuse color everywhere the base color went (the G-buffer, every
// hit builder): the front color D = (1 - w) * base_color * base texel + reflected subsurface * subsurface texel, where
// the subsurface texel is the subsurface_color texture (1 without one) times the base color texel when the material
// tints by it (decision D3). Not thin-walled, D is OpenPBR's lerp(base_color, S, w) (decision D2); thin-walled, it is
// the sheet's reflected albedo (1 - w) * base + w * S * (1 - g) / 2. base_weight still scales D in the BSDF.
bool MaterialHasSubsurface(GPUMaterial material)
{
    return (material.lobeFlags & GPU_MATERIAL_SUBSURFACE) != 0u;
}

bool MaterialIsTranslucent(GPUMaterial material)
{
    return (material.lobeFlags & GPU_MATERIAL_TRANSLUCENT) != 0u;
}

// The subsurface texel from an already sampled subsurface_color texture value (1 without the texture).
float3 MaterialSubsurfaceTexel(GPUMaterial material, float3 baseTexel, float3 subsurfaceTextureValue)
{
    return (material.lobeFlags & GPU_MATERIAL_SUBSURFACE_TINT) != 0u ? subsurfaceTextureValue * baseTexel :
        subsurfaceTextureValue;
}

// The subsurface_color texture at a hit (at logFootprint's level, RayCone.hlsli), 1 without one.
float3 MaterialSubsurfaceTextureValue(GPUMaterial material, SamplerState materialSampler, float2 uv, float logFootprint)
{
    if(material.subsurfaceTextureIndex == 0xFFFFFFFFu)
    {
        return 1.0f.xxx;
    }

    Texture2D<float4> subsurfaceTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.subsurfaceTextureIndex)];
    return WorkingFromAsset(RayConeSample(subsurfaceTexture, materialSampler, uv, logFootprint).rgb);
}

// D from base_color x base texel (the color every site already computes) and the subsurface texel.
float3 MaterialSubsurfaceFrontColor(GPUMaterial material, float3 tintedBaseColor, float3 subsurfaceTexel)
{
    return (1.0f - material.subsurfaceWeight) * tintedBaseColor + material.subsurfaceReflection * subsurfaceTexel;
}

// The transmitted albedo w * S * (1 + g) / 2 at a hit where the texels are known (0 unless translucent).
float3 MaterialSubsurfaceTransmission(GPUMaterial material, float3 subsurfaceTexel)
{
    return MaterialIsTranslucent(material) ? material.subsurfaceTransmission * subsurfaceTexel : 0.0f.xxx;
}

// A traced hit's subsurface resolve: returns D and leaves the texel-scaled transmitted albedo in
// material.subsurfaceTransmission (what the BSDF reads). Callers test MaterialHasSubsurface first.
float3 MaterialResolveSubsurfaceAtHit(inout GPUMaterial material, float3 tintedBaseColor, float3 baseTexel,
    SamplerState materialSampler, float2 uv, float logFootprint)
{
    float3 texel = MaterialSubsurfaceTexel(material, baseTexel,
        MaterialSubsurfaceTextureValue(material, materialSampler, uv, logFootprint));
    material.subsurfaceTransmission = MaterialSubsurfaceTransmission(material, texel);
    return MaterialSubsurfaceFrontColor(material, tintedBaseColor, texel);
}

// The transmitted albedo at a raster primary, where only D survives the G-buffer: D divided by its untextured value
// recovers the texel (exact when only the base texture tints both terms; a blend when a subsurface texture differs
// from the base texture). Without any texture the constant is exact.
float3 MaterialSubsurfaceTransmissionFromFront(GPUMaterial material, float3 frontColor)
{
    if(!MaterialIsTranslucent(material))
    {
        return 0.0f.xxx;
    }

    bool textured = (material.lobeFlags & GPU_MATERIAL_SUBSURFACE_TINT) != 0u ||
        material.subsurfaceTextureIndex != 0xFFFFFFFFu;

    if(!textured)
    {
        return material.subsurfaceTransmission;
    }

    float3 untextured = (1.0f - material.subsurfaceWeight) * material.baseColor + material.subsurfaceReflection;
    return material.subsurfaceTransmission * saturate(frontColor / max(untextured, 1.0e-4f));
}

// The material AO the path-traced AO controls read (OpenPBR report §9.2): ARM red where the material prefers ARM (the
// caller already fetched it), otherwise the AO texture, otherwise none.
float OpenPBRMaterialOcclusion(GPUMaterial material, SamplerState materialSampler, float2 uv, bool useARM,
    float sampledARMOcclusion, float logFootprint)
{
    if(useARM)
    {
        return saturate(sampledARMOcclusion);
    }

    if(material.aoTextureIndex != 0xFFFFFFFFu)
    {
        Texture2D<float4> aoTexture = ResourceDescriptorHeap[NonUniformResourceIndex(material.aoTextureIndex)];
        return saturate(RayConeSample(aoTexture, materialSampler, uv, logFootprint).r);
    }

    return 1.0f;
}

// Engine's opt-in path-traced AO (OpenPBR has none; report §9.2), applied once where the path tracer builds a surface
// of a GPU_MATERIAL_PATH_TRACED_AO material. AO to diffuse scales the diffuse albedo, as Omniverse's "AO to diffuse"
// does. AO to specular weight scales specular_weight, Adobe's suggested emulation of micro-occlusion; the derived
// dielectric F0 is linear in specular_weight (Renderer/OpenPBRMaterialParameters.h DielectricF0), so it scales too.
void OpenPBRApplyOcclusion(inout GPUMaterial material, float occlusion)
{
    float ao = saturate(occlusion);
    float specularFactor = lerp(1.0f, ao, saturate(material.aoSpecularWeight));
    material.diffuseOcclusion = lerp(1.0f, ao, saturate(material.aoDiffuse));
    material.specularWeight *= specularFactor;
    material.dielectricF0 *= specularFactor;
}

// Legacy shading (deferred, RT reflections, RTGI, material previews) keeps its metallic-roughness BRDF and maps every
// OpenPBR material onto it: the base dielectric's F0 (from specular_ior and specular_weight) blended towards the metal
// color by metalness, and the weighted base color as the diffuse albedo. Coat, fuzz, thin film and anisotropy are
// path-tracer features; Legacy ignores them (OpenPBR report §4.15).
float3 LegacyMaterialF0(GPUMaterial material, float3 baseColor, float metallic)
{
    float dielectricF0 = saturate(material.dielectricF0);
    return lerp(float3(dielectricF0, dielectricF0, dielectricF0), saturate(material.baseWeight) * baseColor,
        saturate(metallic));
}

float3 LegacyMaterialDiffuseColor(GPUMaterial material, float3 baseColor, float metallic)
{
    return saturate(material.baseWeight) * baseColor * (1.0f - saturate(metallic));
}

// The diffuse reflectance and specular F0 of an OpenPBR material for the denoiser guides (NRD demodulation and DLSS-RR's
// albedo guides), from the resolved base color and metalness, at normal incidence: the diffuse lobe's
// (1 - metalness) base_weight base_color and the metalness mix of the tinted dielectric F0 and the metal F0, both seen
// through the coat (its transmittance (1 - coatF0) coat_color, and the coat's own F0 added to the specular).
void OpenPBRMaterialReflectanceGuide(GPUMaterial material, float3 baseColor, float metallic, out float3 diffuseAlbedo,
    out float3 specularF0)
{
    float metalness = saturate(metallic);
    float3 metalF0 = saturate(saturate(material.baseWeight) * baseColor);
    float dielectricF0 = saturate(material.dielectricF0);
    diffuseAlbedo = (1.0f - metalness) * saturate(material.baseWeight) * baseColor;
    specularF0 = lerp(dielectricF0 * saturate(material.specularColor), saturate(material.specularWeight) * metalF0,
        metalness);

    if((material.lobeFlags & GPU_MATERIAL_LOBE_COAT) != 0u)
    {
        float coatWeight = saturate(material.coatWeight);
        float coatF0 = saturate(material.coatF0);
        float3 throughCoat = lerp(float3(1.0f, 1.0f, 1.0f), (1.0f - coatF0) * saturate(material.coatColor), coatWeight);
        diffuseAlbedo *= throughCoat;
        specularF0 = specularF0 * throughCoat + coatWeight * coatF0;
    }
}

float3 EvaluateMetallicRoughnessDirectBRDF(
    GPUMaterial material,
    float3 baseColor,
    float3 normal,
    float3 directionToLight,
    float3 viewDirection,
    float directionalAlbedoLight,
    float directionalAlbedoView,
    float averageAlbedo)
{
    float metallic =
        saturate(
            material.metallic
        );

    float3 F0 = LegacyMaterialF0(material, baseColor, metallic);
    float3 diffuseColor = LegacyMaterialDiffuseColor(material, baseColor, metallic);

    float3 fresnel =
        EvaluateGGXFresnel(
            directionToLight,
            viewDirection,
            F0
        );

    float3 diffuseBRDF =
        EvaluateEONDiffuse(
            diffuseColor,
            material.diffuseRoughness,
            normal,
            directionToLight,
            viewDirection
        );

    float3 specularBRDF =
        EvaluateGGXSpecular(
            material.roughness,
            normal,
            directionToLight,
            viewDirection,
            F0
        );

    specularBRDF +=
        EvaluateGGXMultipleScatteringSchlick(
            directionalAlbedoLight,
            directionalAlbedoView,
            averageAlbedo,
            F0
        );

    float3 diffuseWeight =
        1.0f - fresnel;

    return
        diffuseWeight *
        diffuseBRDF +
        specularBRDF;
}
