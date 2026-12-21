#pragma once

#include "Renderer/Material.h"
#include "Renderer/ShaderData.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstddef>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

// What a whole-table revision changes.
enum class MaterialRevisionKind
{
    // Anything: lighting and history start over.
    Edit,
    // A streamed World's textures arriving in their materials: content, but lighting and history stay (each arrival would
    // otherwise restart the denoiser for the whole picture, seen as a flash).
    StreamedTextures,
    // Memory expansion phase E: texture descriptors naming the same content (a mip-streamed texture recreated at another mip
    // count): nothing that follows the content changes.
    BindingOnly
};

// CPU bookkeeping only. Slot completion/acquisition remains CommandContext's responsibility.
template<size_t SlotCount>
struct MaterialTablePublication
{
    std::vector<GPUMaterial> desired;

    std::uint64_t revision = 0;

    std::array<std::uint64_t, SlotCount> published{};

    std::uint64_t lastSubmitted = 0;

    // Memory expansion phase E: the revision whose records last changed in anything but the texture descriptors of a
    // binding-only revision (a streamed texture recreated at another mip count: the same content, a new SRV), and the
    // newest such revision a submitted frame carried. Lighting, history and cache keys follow these, so a mip swap resets
    // nothing.
    std::uint64_t contentRevision = 0;
    std::uint64_t lastSubmittedContent = 0;

    // Streaming: the newest content revision that changed a record in use. A row that a material joins or leaves (a Level
    // streaming in or out) is read by no surface already on screen, so it resets neither lighting nor history; the geometry
    // using it has its own, regional invalidation.
    std::uint64_t editRevision = 0;
    std::uint64_t lastSubmittedEdit = 0;

    // Whether two records differ only in their texture descriptors.
    static bool SameExceptTextureBindings(GPUMaterial left, GPUMaterial right)
    {
        for(GPUMaterial* record : {&left, &right})
        {
            record->textureIndex = record->normalTextureIndex = record->roughnessTextureIndex = 0;
            record->metallicTextureIndex = record->armTextureIndex = record->aoTextureIndex = 0;
            record->heightTextureIndex = record->opacityTextureIndex = record->emissionTextureIndex = 0;
            record->subsurfaceTextureIndex = record->layersTextureIndex = record->specularTextureIndex = 0;
            record->anisotropyTextureIndex = 0;
        }

        return std::memcmp(&left, &right, sizeof(GPUMaterial)) == 0;
    }

    // OpenPBR tiers: whether a desired material has a coat, fuzz, thin film or anisotropy, so ReSTIR PT must run its
    // layered kernels (ReSTIRPTPass::SetLayeredMaterials).
    bool layeredLobes = false;

    // POM B2: whether a desired material renders with parallax occlusion mapping, so ReSTIR PT must run its parallax
    // kernels (the relief's own shadow at the raster primary, ReSTIRPTPass::SetMaterialTier).
    bool parallax = false;

    // Forward transparency F0: whether a desired material emits (GpuMaterialLobeFlags::Emission), so the renderer
    // creates and records the emission target and pass. Without one, frames record nothing new.
    bool emissive = false;

    // Decal phase P4: whether a desired material routes a vertex colour channel to accumulation amounts, so the decal resolve
    // and the decal tables run even without decals or bricks.
    bool vertexAmounts = false;

    static bool UsesVertexAmounts(const std::vector<GPUMaterial>& materials)
    {
        return std::any_of(materials.begin(), materials.end(), [](const GPUMaterial& material)
        {
            for(unsigned int channel = 0u; channel < 4u; ++channel)
            {
                const unsigned int route = (material.layerFlags >> (GpuMaterialLayerFlags::VertexColorRouteShift +
                    channel * GpuMaterialLayerFlags::VertexColorChannelBits)) & GpuMaterialLayerFlags::VertexColorRouteMask;

                if(route == static_cast<unsigned int>(MaterialVertexColorRoute::Accumulation) &&
                    (material.layerFlags & GpuMaterialLayerFlags::AcceptsAccumulation) != 0u)
                {
                    return true;
                }
            }

            return false;
        });
    }

    static bool UsesParallax(const std::vector<GPUMaterial>& materials)
    {
        return std::any_of(materials.begin(), materials.end(),
            [](const GPUMaterial& material) { return SurfaceDetailUsesParallax(material); });
    }

    static bool UsesEmission(const std::vector<GPUMaterial>& materials)
    {
        return std::any_of(materials.begin(), materials.end(),
            [](const GPUMaterial& material) { return GpuMaterialEmits(material); });
    }

    static bool UsesLayeredLobes(const std::vector<GPUMaterial>& materials)
    {
        constexpr unsigned int layered = GpuMaterialLobeFlags::Coat | GpuMaterialLobeFlags::Fuzz |
            GpuMaterialLobeFlags::ThinFilm | GpuMaterialLobeFlags::Anisotropy;

        for(const GPUMaterial& material : materials)
        {
            if((material.lobeFlags & layered) != 0u)
            {
                return true;
            }
        }

        return false;
    }

    static bool Valid(const GPUMaterial& material)
    {
        constexpr unsigned int knownLobeFlags = GpuMaterialLobeFlags::Coat | GpuMaterialLobeFlags::Fuzz |
            GpuMaterialLobeFlags::ThinFilm | GpuMaterialLobeFlags::Anisotropy |
            GpuMaterialLobeFlags::CoatFollowsBaseNormal | GpuMaterialLobeFlags::PathTracedAO |
            GpuMaterialLobeFlags::ParallaxSilhouette | GpuMaterialLobeFlags::Emission | GpuMaterialLobeFlags::Translucent |
            GpuMaterialLobeFlags::Subsurface | GpuMaterialLobeFlags::SubsurfaceTint |
            GpuMaterialLobeFlags::SpecularMap | GpuMaterialLobeFlags::LayerMaps |
            GpuMaterialLobeFlags::VertexColor | GpuMaterialLobeFlags::VertexColorLobes | GpuMaterialLobeFlags::PorosityMask;

        constexpr unsigned int knownLayerFlags = GpuMaterialLayerFlags::CoatTintByBaseTexture |
            GpuMaterialLayerFlags::FuzzTintByBaseTexture | GpuMaterialLayerFlags::VertexColorTint |
            GpuMaterialLayerFlags::VertexColorChannelsMask | GpuMaterialLayerFlags::WallTextureMask |
            GpuMaterialLayerFlags::DecalGroupMask | GpuMaterialLayerFlags::AcceptsAccumulation;

        constexpr unsigned int knownOpacityFlags = GpuMaterialOpacityFlags::ModeMask |
            GpuMaterialOpacityFlags::TwoSided | GpuMaterialOpacityFlags::AirSolid |
            GpuMaterialOpacityFlags::ThinWalled | GpuMaterialOpacityFlags::ShadowCutout |
            GpuMaterialOpacityFlags::AfterUpscaling | GpuMaterialOpacityFlags::Forward |
            GpuMaterialOpacityFlags::UvTransform | GpuMaterialOpacityFlags::RefractionSphere |
            GpuMaterialOpacityFlags::ScreenRefraction | GpuMaterialOpacityFlags::PathTraced |
            GpuMaterialOpacityFlags::DistantCutoutMask;

        if((material.lobeFlags & ~knownLobeFlags) != 0u || material.preferARM > 1 || material.surfaceDetailMode > 2 ||
           (material.opacityFlags & ~knownOpacityFlags) != 0u || (material.layerFlags & ~knownLayerFlags) != 0u ||
           (material.opacityFlags & GpuMaterialOpacityFlags::ModeMask) > static_cast<unsigned int>(MaterialOpacityMode::Additive) ||
           ((material.opacityFlags & GpuMaterialOpacityFlags::DistantCutoutMask) >> GpuMaterialOpacityFlags::DistantCutoutShift) >
               static_cast<unsigned int>(MaterialDistantCutout::Fixed) ||
           !std::isfinite(material.opacityCutoff) || !std::isfinite(material.geometryOpacity))
        {
            return false;
        }

        const float scalars[] = {material.roughness, material.ior, material.metallic, material.heightScale,
            material.heightBias, material.baseWeight, material.diffuseRoughness, material.specularWeight,
            material.dielectricF0, material.anisotropy, material.anisotropyRotation, material.coatWeight,
            material.coatRoughness, material.coatIor, material.coatDarkening, material.coatF0,
            material.coatInternalReflection, material.fuzzWeight, material.fuzzRoughness, material.thinFilmWeight,
            material.thinFilmThickness, material.thinFilmIor, material.aoDiffuse, material.aoSpecularWeight,
            material.diffuseOcclusion, material.transmissionDepth, material.transmissionWeight, material.uvTransform[0],
            material.uvTransform[1], material.uvTransform[2], material.uvTransform[3], material.subsurfaceWeight};

        for(float value : scalars)
        {
            if(!std::isfinite(value))
            {
                return false;
            }
        }

        for(size_t index = 0; index < 3; ++index)
        {
            if(!std::isfinite(material.baseColor[index]) || !std::isfinite(material.specularColor[index]) ||
               !std::isfinite(material.coatColor[index]) || !std::isfinite(material.fuzzColor[index]) ||
               !std::isfinite(material.transmissionColor[index]) || !std::isfinite(material.emission[index]) ||
               !std::isfinite(material.subsurfaceReflection[index]) || !std::isfinite(material.subsurfaceTransmission[index]))
            {
                return false;
            }
        }

        return true;
    }

    // BindingOnly: the records must equal the desired table's except for texture descriptors.
    bool SetSnapshot(const std::vector<GPUMaterial>& records, bool allowTextureBindings = false,
        MaterialRevisionKind kind = MaterialRevisionKind::Edit)
    {
        const bool bindingOnly = kind == MaterialRevisionKind::BindingOnly;

        if(records.empty() || (!desired.empty() && records.size() != desired.size()) ||
           revision == (std::numeric_limits<std::uint64_t>::max)() || (bindingOnly && desired.empty()))
        {
            return false;
        }

        if(bindingOnly)
        {
            for(size_t index = 0; index < records.size(); ++index)
            {
                if(!SameExceptTextureBindings(records[index], desired[index]))
                {
                    return false;
                }
            }
        }

        for(size_t index = 0; index < records.size(); ++index)
        {
            if(!Valid(records[index]))
            {
                return false;
            }

            if(!desired.empty() && !allowTextureBindings)
            {
                const auto& old = desired[index];
                const auto& next = records[index];
                // Parameter publication only: binding/resource retirement is a later checkpoint.
                if(old.textureIndex != next.textureIndex || old.normalTextureIndex != next.normalTextureIndex ||
                   old.roughnessTextureIndex != next.roughnessTextureIndex || old.metallicTextureIndex != next.metallicTextureIndex ||
                   old.armTextureIndex != next.armTextureIndex || old.aoTextureIndex != next.aoTextureIndex ||
                   old.heightTextureIndex != next.heightTextureIndex || old.opacityTextureIndex != next.opacityTextureIndex ||
                   old.opacityFlags != next.opacityFlags || old.emissionTextureIndex != next.emissionTextureIndex ||
                   old.subsurfaceTextureIndex != next.subsurfaceTextureIndex ||
                   old.layersTextureIndex != next.layersTextureIndex || old.specularTextureIndex != next.specularTextureIndex ||
                   old.anisotropyTextureIndex != next.anisotropyTextureIndex)
                {
                    return false;
                }
            }
        }

        if(!desired.empty() && std::memcmp(records.data(), desired.data(), records.size() * sizeof(GPUMaterial)) == 0)
        {
            return true;
        }

        auto copy = records; // Strong guarantee: allocation failure cannot partially replace the desired table.
        desired.swap(copy);
        layeredLobes = UsesLayeredLobes(desired);
        parallax = UsesParallax(desired);
        emissive = UsesEmission(desired);
        vertexAmounts = UsesVertexAmounts(desired);
        ++revision;

        if(!bindingOnly)
        {
            contentRevision = revision;
        }

        if(kind == MaterialRevisionKind::Edit)
        {
            editRevision = revision;
        }

        return true;
    }

    void ConfirmSubmission(size_t slot, std::uint64_t recordedRevision)
    {
        if(slot < SlotCount && recordedRevision != 0 && recordedRevision <= revision)
        {
            published[slot] = recordedRevision;
            lastSubmitted = recordedRevision;
            // The content the recorded revision carried: contentRevision unless the content changed after the recording.
            lastSubmittedContent = contentRevision <= recordedRevision ? contentRevision :
                (std::max)(lastSubmittedContent, recordedRevision);
            lastSubmittedEdit = editRevision <= recordedRevision ? editRevision : (std::max)(lastSubmittedEdit, recordedRevision);
        }
    }

    // Memory expansion phase C: a retired slot gets a neutral record (no texture descriptors) and a reused one its new
    // material's record; the table keeps its size.
    bool Replace(size_t index, const GPUMaterial& record)
    {
        if(index >= desired.size() || !Valid(record) || revision == UINT64_MAX) return false;
        auto copy = desired;
        copy[index] = record;
        desired.swap(copy);
        layeredLobes = UsesLayeredLobes(desired);
        parallax = UsesParallax(desired);
        emissive = UsesEmission(desired);
        vertexAmounts = UsesVertexAmounts(desired);
        ++revision;
        contentRevision = revision;
        return true;
    }

    // Streaming phase 1 (p1-01): a batch of new materials in one revision, into retired rows and rows appended in order.
    bool Admit(const std::vector<std::pair<size_t, GPUMaterial>>& records, size_t limit)
    {
        if(desired.empty() || records.empty() || revision == UINT64_MAX) return false;
        auto copy = desired;
        for(const auto& [index, record] : records)
        {
            if(index > copy.size() || index >= limit || !Valid(record)) return false;
            if(index == copy.size()) copy.push_back(record); else copy[index] = record;
        }
        desired.swap(copy);
        layeredLobes = UsesLayeredLobes(desired);
        parallax = UsesParallax(desired);
        emissive = UsesEmission(desired);
        vertexAmounts = UsesVertexAmounts(desired);
        ++revision;
        contentRevision = revision;
        return true;
    }

    // Admission appends when no retired slot is free; parameter/texture revisions keep their fixed-count API.
    bool Append(const GPUMaterial& record, size_t limit)
    {
        if(desired.empty() || desired.size() >= limit || !Valid(record) || revision == UINT64_MAX) return false;
        auto copy = desired;
        copy.push_back(record);
        desired.swap(copy);
        layeredLobes = UsesLayeredLobes(desired);
        parallax = UsesParallax(desired);
        emissive = UsesEmission(desired);
        vertexAmounts = UsesVertexAmounts(desired);
        ++revision;
        contentRevision = revision;
        return true;
    }
};
