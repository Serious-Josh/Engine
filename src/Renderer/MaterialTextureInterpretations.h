#pragma once

// How each material texture slot is read (sRGB or linear, which channels, import compression), shared by the regular material
// path (FileSceneAssetCatalog, the cook in CookedSurface) and decal materials (SceneDecalCapture, the cook's decal list), so a
// texture used by both loads, compresses and samples the same way (2026-12-21: decal masks became ARM like regular materials).
//
// Packing, as every shader reads it:
//   base colour  sRGB RGB
//   normal       tangent-space normal map (BC5)
//   ARM          linear RGB: R ambient occlusion, G roughness, B metallic; roughness and metallic scale the material's constants
//   emission     sRGB colour

#include "Renderer/ProjectTextureInterpretation.h"

#include <array>
#include <cstddef>

namespace MaterialTextureInterpretations
{
    inline constexpr ProjectTextureInterpretation BaseColor = ProjectTextureInterpretation::SRGBColor;
    inline constexpr ProjectTextureInterpretation Normal = ProjectTextureInterpretation::NormalMap;
    inline constexpr ProjectTextureInterpretation Arm = ProjectTextureInterpretation::LinearData;
    inline constexpr ProjectTextureInterpretation Emission = ProjectTextureInterpretation::SRGBColor;

    // Decal materials keep their colour texture's alpha (the decal's coverage, read in the same fetch as the colour); its RGB is
    // sRGB exactly as a base colour's.
    inline constexpr ProjectTextureInterpretation DecalColor = ProjectTextureInterpretation::SRGBColorAlpha;

    // The decal material texture slots in GPUDecalMaterial order: colour, normal, ARM ("mask" in the file), emission.
    inline constexpr std::size_t DecalTextureSlots = 4;
    inline constexpr std::array<ProjectTextureInterpretation, DecalTextureSlots> Decal = {DecalColor, Normal, Arm, Emission};
}
