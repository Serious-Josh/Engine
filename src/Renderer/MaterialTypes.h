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

// Parallax relief (wall texture walk, 2026-12-10; design displacement-stretch/Displaced_Wall_Texture_Stretch_Design.md): where
// the texture on a steep relief wall comes from. Off: the step's edge texels smeared down the wall (as before). RaisedSide: the
// texture continues from the raised side's top edge down the wall, as far into the raised surface as the point is down the
// wall (the default). LowerSide: the lower surface's texture rises up the wall. Split: the top half from the raised side, the
// bottom half from the lower side, dithered between them. GPUMaterial::layerFlags keeps 2 bits for it.
enum class MaterialWallTexture : std::uint32_t
{
    Off = 0,
    RaisedSide = 1,
    LowerSide = 2,
    Split = 3
};

// Close-range displacement (GeometryWithParallaxFallback): the material's "Geometry" settings. Saved as
// displacementGeometry only when they differ from these defaults.
struct MaterialDisplacementGeometry
{
    static constexpr float MinimumScale = 0.25f;
    static constexpr float MaximumScale = 4.0f;
    static constexpr float MinimumMorphSmoothness = 0.5f;
    static constexpr float MaximumMorphSmoothness = 4.0f;

    // Smaller triangles near the camera (2 = edges half as long; never below 3 pixels).
    float detail = 1.0f;
    // How far displaced geometry reaches before parallax takes over (2 = twice the distance).
    float geometryRange = 1.0f;
    // The ray tracing mesh's density (2 = half the 3 cm finest edge).
    float rayDetail = 1.0f;
    // How gradually new detail grows in, in octaves of distance (1 = over a doubling of distance).
    float morphSmoothness = 1.0f;
    // Renders as ParallaxOcclusion (no displaced geometry, also in ray tracing).
    bool forceParallax = false;
    // UV seams flatten to the mesh surface (for heights that do not match across a seam).
    bool seamFade = false;
    // Open edges flatten to the mesh surface, so the relief meets what lies beside the mesh (on by default).
    bool openEdgeFade = true;

    bool operator==(const MaterialDisplacementGeometry&) const = default;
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
// blending and changes nothing yet. Accumulation (decal phase P4) adds the channel to an accumulation amount instead: red grime,
// green soot, blue dust, alpha wetness (0-2), on surfaces that accept accumulation. GPUMaterial::layerFlags keeps 3 bits for it.
enum class MaterialVertexColorRoute : std::uint32_t
{
    None = 0,
    Occlusion = 1,
    Roughness = 2,
    CoatWeight = 3,
    FuzzWeight = 4,
    SpecularWeight = 5,
    BlendMask = 6,
    Accumulation = 7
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

// Decals (decision DC7, design build/decals/Decal_System_Design.md §9): the eight decal groups. A material belongs to some
// groups, a decal has a receiver mask, and the decal applies where the two share a bit.
namespace MaterialDecalGroup
{
    inline constexpr std::uint8_t Structure = 1u << 0u;
    inline constexpr std::uint8_t Floor = 1u << 1u;
    inline constexpr std::uint8_t Props = 1u << 2u;
    inline constexpr std::uint8_t Vehicles = 1u << 3u;
    inline constexpr std::uint8_t Glass = 1u << 4u;
    inline constexpr std::uint8_t Foliage = 1u << 5u;
    inline constexpr std::uint8_t Characters = 1u << 6u;
    inline constexpr std::uint8_t Custom = 1u << 7u;
    inline constexpr std::uint8_t All = 0xFFu;
    // Every group but Glass and Foliage: an ordinary material's groups and a new decal's receiver mask.
    inline constexpr std::uint8_t Default = All & ~(Glass | Foliage);
    inline constexpr unsigned int Count = 8u;

    inline constexpr const char* Names[Count] = {"Structure", "Floor", "Props", "Vehicles", "Glass", "Foliage", "Characters",
        "Custom"};
}

// A material's decal groups when it does not set its own: forward (transparent) materials are Glass; masked two-sided materials
// are Foliage (wind is a mesh option, so the material cannot see it; leaves and grass are the masked two-sided case); every other
// material is in every group but Glass and Foliage.
inline std::uint8_t MaterialAutomaticDecalGroups(MaterialOpacityMode mode, float transmissionWeight, bool twoSided)
{
    if(MaterialRendersForward(mode, transmissionWeight))
    {
        return MaterialDecalGroup::Glass;
    }

    if(mode == MaterialOpacityMode::Masked && twoSided)
    {
        return MaterialDecalGroup::Foliage;
    }

    return MaterialDecalGroup::Default;
}

// Surface accumulation (DC3 §8.2) when a material sets no porosity of its own: porous dielectrics (0.5), non-porous metals.
inline float MaterialAutomaticPorosity(float metallic)
{
    const float clampedMetallic = metallic < 0.0f ? 0.0f : (metallic > 1.0f ? 1.0f : metallic);
    return 0.5f * (1.0f - clampedMetallic);
}
