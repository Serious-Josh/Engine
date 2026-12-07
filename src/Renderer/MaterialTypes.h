#pragma once

#include <cstdint>

enum class SurfaceDetailMode : std::uint32_t
{
    NormalOnly = 0,
    ParallaxOcclusion = 1,
    GeometryWithParallaxFallback = 2
};

// How a material's surface covers it (masked materials, 2026-12-03; forward transparency F0, 2026-12-04). Opaque
// everywhere; Masked: each point is solid or a hole, by its opacity (opacity texture x geometry_opacity) against the
// cutoff; Blend: that opacity is OpenPBR's linear coverage blend; Additive (an Engine extension, not OpenPBR): the
// surface only adds its emission, with no coverage. Blend and Additive render in the forward pass. Value 4 is unused
// (Premultiplied was dropped); GPUMaterial::opacityFlags keeps 3 bits for the mode.
enum class MaterialOpacityMode : std::uint32_t
{
    Opaque = 0,
    Masked = 1,
    Blend = 2,
    Additive = 3
};

// Forward transparency (decision N4): whether a forward material casts shadows. None by default; Cutout treats opacity at
// or above the cutoff as solid for shadow rays (the masked alpha test).
enum class MaterialShadowMode : std::uint32_t
{
    None = 0,
    Cutout = 1
};

// Masked materials (foliage far-cutoff fix 2026-12-06): the alpha test far away, on DLSS frames (Triangle.hlsl
// MaskedFarCutoff). Dithered: past 4 opacity texels per pixel the cutoff fades into per-pixel noise so thin strands (chain-link
// fences) keep their density instead of vanishing. Dithered late: the same from 16 texels. Fixed: the cutoff at every distance
// (foliage, whose coverage-preserving mips keep the leaves; the noise turned small leaflets into a grain).
enum class MaterialDistantCutout : std::uint32_t
{
    Dithered = 0,
    DitheredLate = 1,
    Fixed = 2
};

// Vertex colours: the material value one channel of the mesh's vertex colour multiplies. BlendMask is reserved for material
// blending and changes nothing yet. GPUMaterial::layerFlags keeps 3 bits for it.
enum class MaterialVertexColorRoute : std::uint32_t
{
    None = 0,
    Occlusion = 1,
    Roughness = 2,
    CoatWeight = 3,
    FuzzWeight = 4,
    SpecularWeight = 5,
    BlendMask = 6
};

// Forward transparency: when a forward material is drawn. Default: at render resolution after the fog composite, before
// DLSS. AfterUpscaling: at output resolution after DLSS (thin lines, wires; opt-in).
enum class MaterialPassOrder : std::uint32_t
{
    Default = 0,
    AfterUpscaling = 1
};

// Forward transparency F3 (design §7.3): how a thick (not thin-walled) transmissive material estimates the distance light travels
// inside it, for the refraction offset and Beer-Lambert (Unity HDRP's models). Box: a slab as thick as the object's smallest extent.
// Sphere: a ball whose diameter is that extent.
enum class MaterialRefractionModel : std::uint32_t
{
    Box = 0,
    Sphere = 1
};

// The one rule for which materials leave the opaque paths (G-buffer, occluders, ray-traced scene) and render in the
// forward pass: Blend or Additive coverage, or any OpenPBR transmission (transmission_weight > 0), whatever the mode.
inline bool MaterialRendersForward(MaterialOpacityMode mode, float transmissionWeight)
{
    return mode == MaterialOpacityMode::Blend || mode == MaterialOpacityMode::Additive || transmissionWeight > 0.0f;
}
