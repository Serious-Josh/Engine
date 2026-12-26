#pragma once

#include "Renderer/Material.h"
#include "assets/MaterialAssetData.h"
#include <functional>
#include <string>
#include <type_traits>
#include <vector>

namespace MaterialParameterPropagation
{
    inline void Apply(Material& material, const MaterialAssetData& data) noexcept
    {
        std::copy(data.baseColor.begin(), data.baseColor.end(), material.baseColor);
        material.baseWeight = data.baseWeight;
        material.metallic = data.metallic;
        material.diffuseRoughness = data.diffuseRoughness;

        material.roughness = data.roughness;
        material.ior = data.ior;
        material.specularWeight = data.specularWeight;
        std::copy(data.specularColor.begin(), data.specularColor.end(), material.specularColor);
        material.anisotropy = data.anisotropy;
        // The asset stores degrees; the shaders rotate the tangent by radians.
        material.anisotropyRotation = data.anisotropyRotationDegrees * (3.14159265358979323846f / 180.0f);

        material.coatWeight = data.coatWeight;
        std::copy(data.coatColor.begin(), data.coatColor.end(), material.coatColor);
        material.coatRoughness = data.coatRoughness;
        material.coatIor = data.coatIor;
        material.coatDarkening = data.coatDarkening;
        material.coatFollowsBaseNormal = data.coatFollowsBaseNormal;
        material.coatTintByBaseTexture = data.coatTintByBaseTexture;

        material.fuzzWeight = data.fuzzWeight;
        std::copy(data.fuzzColor.begin(), data.fuzzColor.end(), material.fuzzColor);
        material.fuzzRoughness = data.fuzzRoughness;
        material.fuzzTintByBaseTexture = data.fuzzTintByBaseTexture;

        material.vertexColorTint = data.vertexColorTint;
        std::copy(data.vertexColorRoutes.begin(), data.vertexColorRoutes.end(), material.vertexColorRoutes);
        std::copy(data.vertexColorInverts.begin(), data.vertexColorInverts.end(), material.vertexColorInverts);

        material.thinFilmWeight = data.thinFilmWeight;
        material.thinFilmThickness = data.thinFilmThickness;
        material.thinFilmIor = data.thinFilmIor;

        material.aoDiffuse = data.aoDiffuse;
        material.aoSpecularWeight = data.aoSpecularWeight;

        material.surfaceDetailMode = data.surfaceDetailMode;

        material.heightScale = data.heightScale;
        material.heightBias = data.heightBias;
        material.parallaxSilhouette = data.parallaxSilhouette;
        material.wallTexture = data.wallTexture;
        material.displacementGeometry = data.displacementGeometry;
        material.preferARM = data.preferARM;
        std::copy(data.legacyUvTiling.begin(), data.legacyUvTiling.end(), material.uvTiling);
        std::copy(data.legacyUvOffset.begin(), data.legacyUvOffset.end(), material.uvOffset);

        material.opacityMode = data.opacityMode;
        material.geometryOpacity = data.geometryOpacity;
        material.opacityCutoff = data.opacityCutoff;
        material.twoSided = data.twoSided;
        material.airSolid = data.airSolid;
        material.distantCutout = data.distantCutout;

        material.transmissionWeight = data.transmissionWeight;
        std::copy(data.transmissionColor.begin(), data.transmissionColor.end(), material.transmissionColor);
        material.transmissionDepth = data.transmissionDepth;
        material.thinWalled = data.thinWalled;
        material.refractionModel = data.refractionModel;
        material.screenRefraction = data.screenRefraction;
        material.pathTracedTransmission = data.pathTracedTransmission;
        material.emissionLuminance = data.emissionLuminance;
        std::copy(data.emissionColor.begin(), data.emissionColor.end(), material.emissionColor);
        material.emissionInput = data.emissionInput;
        material.shadowMode = data.shadowMode;
        material.renderOrder = data.renderOrder;
        material.passOrder = data.passOrder;

        material.subsurfaceWeight = data.subsurfaceWeight;
        std::copy(data.subsurfaceColor.begin(), data.subsurfaceColor.end(), material.subsurfaceColor);
        material.subsurfaceAnisotropy = data.subsurfaceAnisotropy;
        material.subsurfaceRadius = data.subsurfaceRadius;
        std::copy(data.subsurfaceRadiusScale.begin(), data.subsurfaceRadiusScale.end(), material.subsurfaceRadiusScale);
        material.subsurfaceTintByBaseTexture = data.subsurfaceTintByBaseTexture;

        material.decalGroups = data.decalGroups;
        material.porosity = data.porosity;
        material.acceptsAccumulation = data.acceptsAccumulation;
    }

    inline bool SameTextures(const MaterialAssetData& left, const MaterialAssetData& right)
    {
        return left.baseColorTexture == right.baseColorTexture && left.normalTexture == right.normalTexture &&
            left.roughnessTexture == right.roughnessTexture && left.metallicTexture == right.metallicTexture &&
            left.armTexture == right.armTexture && left.aoTexture == right.aoTexture && left.heightTexture == right.heightTexture &&
            MaterialOpacityTexture(left) == MaterialOpacityTexture(right) &&
            left.emissionTexture == right.emissionTexture && left.subsurfaceTexture == right.subsurfaceTexture &&
            left.layersTexture == right.layersTexture && left.specularTexture == right.specularTexture &&
            left.anisotropyTexture == right.anisotropyTexture;
    }

    // Called synchronously inside the checked catalog operation. Targets cannot escape this call.
    // Publisher must have a strong rejection guarantee; once it accepts, CPU copies cannot fail.
    inline bool Publish(const std::vector<Material*>& targets, const MaterialAssetData& data,
        std::vector<GPUMaterial> table, const std::function<bool(const std::vector<GPUMaterial>&)>& publisher,
        std::string* error)
    {
        std::vector<Material> replacements;
        replacements.reserve(targets.size());
        std::vector<bool> visited(table.size(), false);

        for(auto* target : targets)
        {
            if(!target || target->gpuIndex >= table.size() || visited[target->gpuIndex])
            {
                if(error)
                {
                    *error = "Invalid or duplicate runtime material index.";
                }

                return false;
            }

            visited[target->gpuIndex] = true;
            Material candidate = *target;
            Apply(candidate, data);
            replacements.push_back(candidate);
            // Preserve all descriptor fields and the existing GPU layout: only the parameter fields (and their
            // derived terms) change.
            candidate.WriteParameters(table[target->gpuIndex]);
        }

        if(targets.empty() || !publisher(table))
        {
            return false;
        }

        static_assert(std::is_nothrow_copy_assignable_v<Material>);

        for(size_t index = 0; index < targets.size(); ++index)
        {
            *targets[index] = replacements[index];
        }

        return true;
    }
}
