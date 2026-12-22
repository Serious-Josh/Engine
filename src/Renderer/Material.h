#pragma once

#include "Renderer/ColorPurity.h"
#include "Renderer/ColorSpace.h"
#include "Renderer/ShaderData.h"
#include "Renderer/Texture.h"
#include "Renderer/MaterialTypes.h"
#include "Renderer/OpenPBRMaterialParameters.h"

#include <climits>
#include <optional>
#include <algorithm>
#include <cmath>
#include <cstdlib>

class Pipeline;

// Thin-walled translucency (P-13) A/B switch: ENGINE_THIN_TRANSLUCENCY=0 turns all of P-13's subsurface off (every
// material publishes as if subsurface_weight were 0: the pre-P-13 look). Read once per process, at first use.
inline bool ThinTranslucencyEnabled()
{
    static const bool enabled = []()
    {
        const char* value = std::getenv("ENGINE_THIN_TRANSLUCENCY");
        return !(value && value[0] == '0');
    }();
    return enabled;
}

// Whether a published material renders with parallax occlusion mapping: SurfaceDetailUsesParallax in
// assets/Shaders/SurfaceDetail.hlsli, which this must match (the renderer picks the G-buffer pipeline with it).
// GeometryWithParallaxFallback renders as its fallback until displaced geometry exists.
inline bool SurfaceDetailUsesParallax(const GPUMaterial& material)
{
    const bool parallaxMode =
        material.surfaceDetailMode == static_cast<std::uint32_t>(SurfaceDetailMode::ParallaxOcclusion) ||
        material.surfaceDetailMode == static_cast<std::uint32_t>(SurfaceDetailMode::GeometryWithParallaxFallback);

    return parallaxMode && material.heightTextureIndex != UINT_MAX && std::abs(material.heightScale) > 1.0e-6f;
}

// Close-range displacement: whether a published material asks for displaced geometry (mode 2 with a height). Where the
// geometry pass cannot displace a draw (forward or deforming draws, far objects, no mesh shaders) it renders with
// parallax occlusion mapping, as SurfaceDetailUsesParallax says.
inline bool GpuMaterialDisplaced(const GPUMaterial& material)
{
    return material.surfaceDetailMode == static_cast<std::uint32_t>(SurfaceDetailMode::GeometryWithParallaxFallback) &&
        material.heightTextureIndex != UINT_MAX && std::abs(material.heightScale) > 1.0e-6f;
}

// A runtime material: OpenPBR Surface parameters (OpenPBR 1.1.2 names in comments) plus its texture bindings. The
// asset form is MaterialAssetData; MaterialParameterPropagation copies one into the other.
struct Material
{
    Pipeline* pipeline = nullptr;

    Texture* texture = nullptr;
    Texture* normalTexture = nullptr;
    Texture* roughnessTexture = nullptr;
    Texture* metallicTexture = nullptr;

    Texture* armTexture = nullptr;
    Texture* aoTexture = nullptr;
    Texture* heightTexture = nullptr;
    // Masked materials: the opacity texture (an opacity map or the base color's alpha, prepared as
    // ProjectTextureInterpretation::Opacity); null for opaque materials.
    Texture* opacityTexture = nullptr;
    // Emission (forward transparency F0): the emission color texture (sRGB color), or null.
    Texture* emissionTexture = nullptr;
    // Subsurface (P-13): the subsurface color texture (sRGB color), or null.
    Texture* subsurfaceTexture = nullptr;
    // Layer maps, or null: layers (coat weight and roughness, fuzz weight, film thickness), specular (color and weight) and
    // anisotropy (direction and strength). See GPUMaterial.
    Texture* layersTexture = nullptr;
    Texture* specularTexture = nullptr;
    Texture* anisotropyTexture = nullptr;
    // Layered prep (F5): the material's asset names a height texture, resident or still streaming in (heightTexture is the
    // fallback meanwhile), so the ReSTIR PT tier it needs is known from its definition before the texture arrives.
    bool heightTextureAssigned = false;

    SurfaceDetailMode surfaceDetailMode = SurfaceDetailMode::NormalOnly;

    float heightScale = 0.0f;
    float heightBias = 0.0f;

    bool preferARM = true;

    // The texture coordinate transform (see MaterialAssetData): uv * uvTiling + uvOffset.
    float uvTiling[2] = {1.0f, 1.0f};
    float uvOffset[2] = {0.0f, 0.0f};

    // Base: base_color, base_weight, base_metalness, base_diffuse_roughness.
    float baseColor[3] = {1.0f, 1.0f, 1.0f};
    float baseWeight = 1.0f;
    float metallic = 0.0f;
    float diffuseRoughness = 0.0f;

    // Specular: specular_roughness, specular_ior, specular_weight, specular_color, specular_roughness_anisotropy and
    // its rotation (radians about the shading normal, from the surface tangent).
    float roughness = 0.5f;
    float ior = 1.5f;
    float specularWeight = 1.0f;
    float specularColor[3] = {1.0f, 1.0f, 1.0f};
    float anisotropy = 0.0f;
    float anisotropyRotation = 0.0f;

    // Coat: coat_weight, coat_color, coat_roughness, coat_ior, coat_darkening; the coat normal follows the base's
    // normal map, or the smooth interpolated normal.
    float coatWeight = 0.0f;
    float coatColor[3] = {1.0f, 1.0f, 1.0f};
    float coatRoughness = 0.0f;
    float coatIor = OpenPBRMaterialParameters::DefaultCoatIor;
    float coatDarkening = 1.0f;
    bool coatFollowsBaseNormal = false;
    // Engine option: the base color texture also multiplies coat_color.
    bool coatTintByBaseTexture = false;
    // Silhouette parallax occlusion mapping: with parallax, the relief cuts the mesh's outline at its open and sharp
    // edges (the default; off keeps the mesh's straight outline).
    bool parallaxSilhouette = true;
    // Parallax relief: where the texture on steep relief walls comes from (MaterialWallTexture).
    MaterialWallTexture wallTexture = MaterialWallTexture::RaisedSide;
    // Close-range displacement: see MaterialAssetData.
    MaterialDisplacementGeometry displacementGeometry;

    // Fuzz: fuzz_weight, fuzz_color, fuzz_roughness.
    float fuzzWeight = 0.0f;
    float fuzzColor[3] = {1.0f, 1.0f, 1.0f};
    float fuzzRoughness = OpenPBRMaterialParameters::DefaultFuzzRoughness;
    // Engine option: the base color texture also multiplies fuzz_color.
    bool fuzzTintByBaseTexture = false;

    // Vertex colors: RGB tints the base color, and the value each channel (R, G, B, A) multiplies, inverted or not.
    bool vertexColorTint = false;
    MaterialVertexColorRoute vertexColorRoutes[4] = {};
    bool vertexColorInverts[4] = {};

    // Thin film: thin_film_weight, thin_film_thickness (micrometres), thin_film_ior.
    float thinFilmWeight = 0.0f;
    float thinFilmThickness = OpenPBRMaterialParameters::DefaultThinFilmThickness;
    float thinFilmIor = OpenPBRMaterialParameters::DefaultThinFilmIor;

    // Engine extension (not OpenPBR): how much the material AO map affects path tracing, as a darkening of the
    // diffuse albedo and of specular_weight. Legacy shading always applies the AO map to indirect lighting.
    float aoDiffuse = 0.0f;
    float aoSpecularWeight = 0.0f;

    // Opacity (masked materials): see MaterialAssetData.
    MaterialOpacityMode opacityMode = MaterialOpacityMode::Opaque;
    float geometryOpacity = 1.0f;
    float opacityCutoff = 0.5f;
    bool twoSided = false;
    bool airSolid = false;
    MaterialDistantCutout distantCutout = MaterialDistantCutout::Dithered;

    // Transmission, emission and the forward materials' settings: see MaterialAssetData. Emission is
    // emission_luminance (nits) x emission_color.
    float transmissionWeight = 0.0f;
    float transmissionColor[3] = {1.0f, 1.0f, 1.0f};
    float transmissionDepth = 0.0f;
    bool thinWalled = false;
    MaterialRefractionModel refractionModel = MaterialRefractionModel::Box;
    bool screenRefraction = false;
    bool pathTracedTransmission = false;
    float emissionLuminance = 0.0f;
    float emissionColor[3] = {1.0f, 1.0f, 1.0f};
    // CS10/CS10c: how emissionColor is read and its purity (MaterialAssetData::emissionInput).
    ColorInput emissionInput;
    MaterialShadowMode shadowMode = MaterialShadowMode::None;
    int renderOrder = 0;
    MaterialPassOrder passOrder = MaterialPassOrder::Default;

    // Subsurface (P-13): see MaterialAssetData. The radius fields are not uploaded.
    float subsurfaceWeight = 0.0f;
    float subsurfaceColor[3] = {0.8f, 0.8f, 0.8f};
    float subsurfaceAnisotropy = 0.0f;
    float subsurfaceRadius = 1.0f;
    float subsurfaceRadiusScale[3] = {1.0f, 0.5f, 0.25f};
    bool subsurfaceTintByBaseTexture = false;

    // Decals and surface accumulation: see MaterialAssetData (empty: the automatic value).
    std::optional<std::uint8_t> decalGroups;
    std::optional<float> porosity;
    std::optional<bool> acceptsAccumulation;

    unsigned int gpuIndex = 0;
    // Memory expansion phase C: the table slot's generation when this material took it (Renderer::HasPublishedMaterial
    // compares it, so a copy kept from a retired material never matches a later occupant of the same slot).
    std::uint32_t gpuGeneration = 0;

    // Writes every parameter field of data (everything but the texture descriptor indices), including the derived
    // terms, so a material table update and a full rebuild produce the same record.
    void WriteParameters(GPUMaterial& data) const
    {
        data.roughness = roughness;
        data.ior = ior;
        data.metallic = metallic;

        for(size_t component = 0; component < 3; ++component)
        {
            data.baseColor[component] = baseColor[component];
            data.specularColor[component] = specularColor[component];
            data.coatColor[component] = coatColor[component];
            data.fuzzColor[component] = fuzzColor[component];
        }

        data.preferARM = preferARM ? 1u : 0u;
        // "Force POM" publishes a displaced material as ParallaxOcclusion: no displaced geometry anywhere.
        data.surfaceDetailMode = static_cast<uint32_t>(
            surfaceDetailMode == SurfaceDetailMode::GeometryWithParallaxFallback && displacementGeometry.forceParallax ?
            SurfaceDetailMode::ParallaxOcclusion : surfaceDetailMode);
        data.heightScale = heightScale;
        data.heightBias = heightBias;

        data.baseWeight = baseWeight;
        data.diffuseRoughness = diffuseRoughness;
        data.specularWeight = specularWeight;
        data.anisotropy = anisotropy;
        data.anisotropyRotation = anisotropyRotation;

        data.coatWeight = coatWeight;
        data.coatRoughness = coatRoughness;
        data.coatIor = coatIor;
        data.coatDarkening = coatDarkening;

        data.fuzzWeight = fuzzWeight;
        data.fuzzRoughness = fuzzRoughness;

        data.thinFilmWeight = thinFilmWeight;
        data.thinFilmThickness = thinFilmThickness;
        data.thinFilmIor = thinFilmIor;

        data.aoDiffuse = aoDiffuse;
        data.aoSpecularWeight = aoSpecularWeight;
        data.diffuseOcclusion = 1.0f;
        data.transmissionDepth = transmissionDepth;

        data.opacityCutoff = opacityCutoff;
        data.geometryOpacity = geometryOpacity;
        data.opacityFlags = OpacityFlags();

        for(size_t component = 0; component < 3; ++component)
        {
            data.transmissionColor[component] = transmissionColor[component];
            data.emission[component] = emissionLuminance * emissionColor[component];
        }

        data.transmissionWeight = transmissionWeight;

        // Subsurface (P-13), premultiplied by subsurface_weight: OpenPBR Eq. 84 splits the thin-walled sheet's albedo S into
        // S (1 - g) / 2 reflected and S (1 + g) / 2 transmitted; a material that is not thin-walled is diffuse with
        // lerp(base_color, S, w) (decision D2), and one without the translucency flag transmits nothing.
        const float weight = HasSubsurface() ? std::clamp(subsurfaceWeight, 0.0f, 1.0f) : 0.0f;
        const float scatter = std::clamp(subsurfaceAnisotropy, -1.0f, 1.0f);
        const float reflected = thinWalled ? 0.5f * (1.0f - scatter) : 1.0f;
        const float transmitted = IsThinTranslucent() ? 0.5f * (1.0f + scatter) : 0.0f;

        for(size_t component = 0; component < 3; ++component)
        {
            const float color = std::clamp(subsurfaceColor[component], 0.0f, 1.0f);
            data.subsurfaceReflection[component] = weight * color * reflected;
            data.subsurfaceTransmission[component] = weight * color * transmitted;
        }

        data.subsurfaceWeight = weight;

        data.uvTransform[0] = uvTiling[0];
        data.uvTransform[1] = uvTiling[1];
        data.uvTransform[2] = uvOffset[0];
        data.uvTransform[3] = uvOffset[1];

        // Derived terms.
        data.dielectricF0 = OpenPBRMaterialParameters::DielectricF0(ior, specularWeight, coatWeight, coatIor);
        data.coatF0 = OpenPBRMaterialParameters::CoatF0(coatIor);
        data.coatInternalReflection = OpenPBRMaterialParameters::CoatInternalReflection(coatIor);
        data.lobeFlags = LobeFlags() | PorosityBits();
        data.layerFlags = LayerFlags() | DecalFlags();

        // Working color space: authored colors are Rec.709 sRGB in every mode; the record holds them in the working space
        // (unchanged in Rec.709 mode). Rec.709 values in [0, 1] stay in [0, 1], so albedo limits hold.
        for(float* color : {data.baseColor, data.specularColor, data.coatColor, data.fuzzColor, data.transmissionColor,
            data.emission, data.subsurfaceReflection, data.subsurfaceTransmission})
        {
            ColorSpace::WorkingFromAsset(color);
        }

        // CS10/CS10c: an emission color with another input mode or a purity (the default took the line above).
        if(const ColorInput input = ColorSpace::WithTestPurity(emissionInput); !input.IsDefault())
        {
            float emission[3] = {emissionColor[0], emissionColor[1], emissionColor[2]};
            ColorSpace::WorkingFromAuthored(emission, input);

            for(size_t component = 0; component < 3; ++component)
            {
                data.emission[component] = emissionLuminance * emission[component];
            }
        }
    }

    // The decal groups this material is in (MaterialDecalGroup bits).
    std::uint8_t ResolvedDecalGroups() const
    {
        return decalGroups ? *decalGroups : MaterialAutomaticDecalGroups(opacityMode, transmissionWeight, twoSided);
    }

    float ResolvedPorosity() const
    {
        const float value = porosity ? *porosity : MaterialAutomaticPorosity(metallic);
        return std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
    }

    bool ResolvedAcceptsAccumulation() const
    {
        return acceptsAccumulation ? *acceptsAccumulation : ResolvedDecalGroups() != MaterialDecalGroup::Foliage;
    }

    // GPUMaterial::layerFlags bits 21-29 (GpuMaterialLayerFlags::DecalGroupMask, AcceptsAccumulation).
    unsigned int DecalFlags() const
    {
        unsigned int flags = static_cast<unsigned int>(ResolvedDecalGroups()) << GpuMaterialLayerFlags::DecalGroupShift;

        if(ResolvedAcceptsAccumulation())
        {
            flags |= GpuMaterialLayerFlags::AcceptsAccumulation;
        }

        return flags;
    }

    // GPUMaterial::lobeFlags bits 24-31: porosity as unorm8.
    unsigned int PorosityBits() const
    {
        const unsigned int quantized = static_cast<unsigned int>(std::lround(ResolvedPorosity() * 255.0f));
        return (quantized & 0xFFu) << GpuMaterialLobeFlags::PorosityShift;
    }

    bool IsMasked() const
    {
        return opacityMode == MaterialOpacityMode::Masked;
    }

    bool IsForward() const
    {
        return MaterialRendersForward(opacityMode, transmissionWeight);
    }

    // Subsurface (P-13): subsurface_weight > 0 on a material without transmission (glass ignores subsurface). Off for
    // every material under ENGINE_THIN_TRANSLUCENCY=0, which renders as before P-13 (no front color change, no forced
    // two-sided draw, no transmission).
    bool HasSubsurface() const
    {
        return ThinTranslucencyEnabled() && subsurfaceWeight > 0.0f && transmissionWeight <= 0.0f;
    }

    // Thin-walled translucency: light passes diffusely through a thin-walled, non-forward subsurface sheet that is not a
    // pure metal and whose subsurface color is not black. Such a material always renders both faces. Metalness is not
    // tested here: base_metalness 1 is also the multiplier of a metallic or ARM texture (all Foliage leaves), so the
    // shaders scale the far side by (1 - metalness) per texel instead, which leaves a pure metal transmitting nothing.
    bool IsThinTranslucent() const
    {
        return thinWalled && HasSubsurface() && !IsForward() &&
            (std::max)({subsurfaceColor[0], subsurfaceColor[1], subsurfaceColor[2]}) > 0.0f;
    }

    bool IsEmissive() const
    {
        return emissionLuminance > 0.0f &&
            (emissionColor[0] > 0.0f || emissionColor[1] > 0.0f || emissionColor[2] > 0.0f);
    }

    // Whether the texture coordinate transform is anything but the identity (tiling 1, offset 0).
    bool HasUvTransform() const
    {
        return uvTiling[0] != 1.0f || uvTiling[1] != 1.0f || uvOffset[0] != 0.0f || uvOffset[1] != 0.0f;
    }

    unsigned int OpacityFlags() const
    {
        unsigned int flags = static_cast<unsigned int>(opacityMode) & GpuMaterialOpacityFlags::ModeMask;

        // Thin-walled translucency needs a sheet the light can enter from either side (design §6).
        if(twoSided || IsThinTranslucent())
        {
            flags |= GpuMaterialOpacityFlags::TwoSided;
        }

        if(airSolid)
        {
            flags |= GpuMaterialOpacityFlags::AirSolid;
        }

        if(thinWalled)
        {
            flags |= GpuMaterialOpacityFlags::ThinWalled;
        }

        if(refractionModel == MaterialRefractionModel::Sphere)
        {
            flags |= GpuMaterialOpacityFlags::RefractionSphere;
        }

        if(screenRefraction)
        {
            flags |= GpuMaterialOpacityFlags::ScreenRefraction;
        }

        if(pathTracedTransmission && transmissionWeight > 0.0f)
        {
            flags |= GpuMaterialOpacityFlags::PathTraced;
        }

        if(shadowMode == MaterialShadowMode::Cutout)
        {
            flags |= GpuMaterialOpacityFlags::ShadowCutout;
        }

        flags |= static_cast<unsigned int>(distantCutout) << GpuMaterialOpacityFlags::DistantCutoutShift;

        if(passOrder == MaterialPassOrder::AfterUpscaling)
        {
            flags |= GpuMaterialOpacityFlags::AfterUpscaling;
        }

        if(IsForward())
        {
            flags |= GpuMaterialOpacityFlags::Forward;
        }

        if(HasUvTransform())
        {
            flags |= GpuMaterialOpacityFlags::UvTransform;
        }

        return flags;
    }

    unsigned int LobeFlags() const
    {
        unsigned int flags = 0u;

        if(coatWeight > 0.0f)
        {
            flags |= GpuMaterialLobeFlags::Coat;
        }

        if(fuzzWeight > 0.0f)
        {
            flags |= GpuMaterialLobeFlags::Fuzz;
        }

        if(thinFilmWeight > 0.0f && thinFilmThickness > 0.0f)
        {
            flags |= GpuMaterialLobeFlags::ThinFilm;
        }

        if(anisotropy > 0.0f)
        {
            flags |= GpuMaterialLobeFlags::Anisotropy;
        }

        if(coatFollowsBaseNormal)
        {
            flags |= GpuMaterialLobeFlags::CoatFollowsBaseNormal;
        }

        if(aoDiffuse > 0.0f || aoSpecularWeight > 0.0f)
        {
            flags |= GpuMaterialLobeFlags::PathTracedAO;
        }

        if(parallaxSilhouette)
        {
            flags |= GpuMaterialLobeFlags::ParallaxSilhouette;
        }

        if(IsEmissive())
        {
            flags |= GpuMaterialLobeFlags::Emission;
        }

        if(HasSubsurface())
        {
            flags |= GpuMaterialLobeFlags::Subsurface;

            if(subsurfaceTintByBaseTexture)
            {
                flags |= GpuMaterialLobeFlags::SubsurfaceTint;
            }

            // ENGINE_THIN_TRANSLUCENCY=0 (A/B switch) keeps every other subsurface term but transmits nothing.
            if(IsThinTranslucent() && ThinTranslucencyEnabled())
            {
                flags |= GpuMaterialLobeFlags::Translucent;
            }
        }

        if(specularTexture)
        {
            flags |= GpuMaterialLobeFlags::SpecularMap;
        }

        if(HasLayerMaps(flags))
        {
            flags |= GpuMaterialLobeFlags::LayerMaps;
        }

        return flags | VertexColorFlags(flags);
    }

    // Vertex colors: the lobe flags of the routes that change something. Routes multiply constants, so a coat or fuzz route of
    // a material without that lobe changes nothing.
    unsigned int VertexColorFlags(unsigned int flags) const
    {
        const bool coat = (flags & GpuMaterialLobeFlags::Coat) != 0u;
        const bool fuzz = (flags & GpuMaterialLobeFlags::Fuzz) != 0u;
        unsigned int colorFlags = vertexColorTint ? GpuMaterialLobeFlags::VertexColor : 0u;

        for(const MaterialVertexColorRoute route : vertexColorRoutes)
        {
            // Accumulation amounts reach the raster primary through the vertex color target too (DecalResolve.hlsl).
            const bool lobe = (route == MaterialVertexColorRoute::CoatWeight && coat) ||
                (route == MaterialVertexColorRoute::FuzzWeight && fuzz) ||
                (route == MaterialVertexColorRoute::SpecularWeight && specularWeight > 0.0f) ||
                (route == MaterialVertexColorRoute::Accumulation && ResolvedAcceptsAccumulation());

            if(lobe)
            {
                colorFlags |= GpuMaterialLobeFlags::VertexColor | GpuMaterialLobeFlags::VertexColorLobes;
            }
            else if(route == MaterialVertexColorRoute::Occlusion || route == MaterialVertexColorRoute::Roughness)
            {
                colorFlags |= GpuMaterialLobeFlags::VertexColor;
            }
        }

        return colorFlags;
    }

    // Layer maps: whether a layered lobe the material has (its lobe flags) reads the layers map, the anisotropy map or a tint.
    // Maps multiply constants, so a map of a lobe whose constant is 0 changes nothing.
    bool HasLayerMaps(unsigned int flags) const
    {
        const bool coat = (flags & GpuMaterialLobeFlags::Coat) != 0u;
        const bool fuzz = (flags & GpuMaterialLobeFlags::Fuzz) != 0u;
        const bool thinFilm = (flags & GpuMaterialLobeFlags::ThinFilm) != 0u;
        const bool anisotropic = (flags & GpuMaterialLobeFlags::Anisotropy) != 0u;

        return (layersTexture && (coat || fuzz || thinFilm)) || (anisotropyTexture && anisotropic) ||
            (coatTintByBaseTexture && coat) || (fuzzTintByBaseTexture && fuzz);
    }

    unsigned int LayerFlags() const
    {
        unsigned int flags = 0u;

        if(coatTintByBaseTexture)
        {
            flags |= GpuMaterialLayerFlags::CoatTintByBaseTexture;
        }

        if(fuzzTintByBaseTexture)
        {
            flags |= GpuMaterialLayerFlags::FuzzTintByBaseTexture;
        }

        if(vertexColorTint)
        {
            flags |= GpuMaterialLayerFlags::VertexColorTint;
        }

        for(unsigned int channel = 0u; channel < 4u; ++channel)
        {
            const unsigned int bits = static_cast<unsigned int>(vertexColorRoutes[channel]) |
                (vertexColorInverts[channel] ? GpuMaterialLayerFlags::VertexColorInvert : 0u);
            flags |= bits << (GpuMaterialLayerFlags::VertexColorRouteShift +
                channel * GpuMaterialLayerFlags::VertexColorChannelBits);
        }

        flags |= static_cast<unsigned int>(wallTexture) << GpuMaterialLayerFlags::WallTextureShift;
        return flags;
    }

    GPUMaterial GetGPUData() const
    {
        GPUMaterial data{};
        WriteParameters(data);

        data.textureIndex = texture ? texture->GetDescriptorIndex() : UINT_MAX;
        data.normalTextureIndex = normalTexture ? normalTexture->GetDescriptorIndex() : UINT_MAX;
        data.roughnessTextureIndex = roughnessTexture ? roughnessTexture->GetDescriptorIndex() : UINT_MAX;
        data.metallicTextureIndex = metallicTexture ? metallicTexture->GetDescriptorIndex() : UINT_MAX;

        data.armTextureIndex = armTexture ? armTexture->GetDescriptorIndex() : UINT_MAX;
        data.aoTextureIndex = aoTexture ? aoTexture->GetDescriptorIndex() : UINT_MAX;
        data.heightTextureIndex = heightTexture ? heightTexture->GetDescriptorIndex() : UINT_MAX;
        data.opacityTextureIndex = opacityTexture ? opacityTexture->GetDescriptorIndex() : UINT_MAX;
        data.emissionTextureIndex = emissionTexture ? emissionTexture->GetDescriptorIndex() : UINT_MAX;
        data.subsurfaceTextureIndex = subsurfaceTexture ? subsurfaceTexture->GetDescriptorIndex() : UINT_MAX;
        data.layersTextureIndex = layersTexture ? layersTexture->GetDescriptorIndex() : UINT_MAX;
        data.specularTextureIndex = specularTexture ? specularTexture->GetDescriptorIndex() : UINT_MAX;
        data.anisotropyTextureIndex = anisotropyTexture ? anisotropyTexture->GetDescriptorIndex() : UINT_MAX;

        return data;
    }
};

// Forward transparency: whether a published material renders in the forward pass instead of the opaque paths (the
// GPU-record form of MaterialRendersForward).
inline bool GpuMaterialRendersForward(const GPUMaterial& material)
{
    return (material.opacityFlags & GpuMaterialOpacityFlags::Forward) != 0u;
}

// Emission: whether a published material emits light (Material::IsEmissive, recorded as GpuMaterialLobeFlags::Emission).
inline bool GpuMaterialEmits(const GPUMaterial& material)
{
    return (material.lobeFlags & GpuMaterialLobeFlags::Emission) != 0u;
}

// Thin-walled translucency (P-13): whether a published material transmits light through its sheet.
inline bool GpuMaterialTranslucent(const GPUMaterial& material)
{
    return (material.lobeFlags & GpuMaterialLobeFlags::Translucent) != 0u;
}
