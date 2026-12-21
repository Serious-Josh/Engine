#pragma once

// The ways a project texture is read (ProjectTextureLoader.h): its own header so code without the D3D12 texture types (tests,
// MaterialTextureInterpretations.h) can name them.

#include <cstdint>

enum class ProjectTextureInterpretation
{
    SRGBColor,
    LinearData,
    NormalMap,
    // Masked materials: one-channel opacity (alpha, else greyscale red) with coverage-preserving mips, BC4 where the size
    // allows (R8 otherwise). Renderer/OpacityTexturePreparation.h.
    Opacity,
    // M-13: single-channel data read from .r (roughness, metallic, AO, height). Linear like LinearData; its own value so
    // the automatic import compression (T3) can pick BC4 instead of BC1. Appended so cooked values 0-3 keep their meaning.
    ScalarData,
    // Layer maps: linear data in up to four channels, alpha included (the Layers and Anisotropy maps). Automatic import
    // compression BC7. Appended, so cooked values 0-4 keep their meaning.
    PackedData,
    // Layer maps: sRGB colour with linear data in alpha (the Specular map). Automatic import compression BC7.
    SRGBColorAlpha
};

// Whether a texture's alpha channel is sampled as data, so block compression must keep it.
inline bool TextureInterpretationUsesAlpha(ProjectTextureInterpretation interpretation)
{
    return interpretation == ProjectTextureInterpretation::PackedData ||
        interpretation == ProjectTextureInterpretation::SRGBColorAlpha;
}

// Whether a texture samples as sRGB unless its import settings say otherwise.
inline bool TextureInterpretationIsSRGB(ProjectTextureInterpretation interpretation)
{
    return interpretation == ProjectTextureInterpretation::SRGBColor ||
        interpretation == ProjectTextureInterpretation::SRGBColorAlpha;
}
