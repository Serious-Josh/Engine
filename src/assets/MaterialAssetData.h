#pragma once

#include "Renderer/MaterialTypes.h"
#include "Renderer/ColorPurity.h"
#include "Renderer/OpenPBRMaterialParameters.h"

#include <array>
#include <optional>
#include <string>

// A material asset's authored parameters: the OpenPBR Surface model (OpenPBR 1.1.2) plus Engine's surface-detail and
// texture bindings. MaterialAssetSerializer stores it as schema 2 under OpenPBR's parameter names and migrates the
// schema-1 material models (metallic-roughness, dielectric, conductor) on load.
struct MaterialAssetData
{
    // Base: base_color, base_weight, base_metalness, base_diffuse_roughness.
    std::array<float, 3> baseColor = {1.0f, 1.0f, 1.0f};
    float baseWeight = 1.0f;
    float metallic = 0.0f;
    float diffuseRoughness = 0.0f;

    // Specular: specular_roughness, specular_ior, specular_weight, specular_color,
    // specular_roughness_anisotropy and its rotation in degrees.
    float roughness = 0.5f;
    float ior = 1.5f;
    float specularWeight = 1.0f;
    std::array<float, 3> specularColor = {1.0f, 1.0f, 1.0f};
    float anisotropy = 0.0f;
    float anisotropyRotationDegrees = 0.0f;

    // Coat: coat_weight, coat_color, coat_roughness, coat_ior, coat_darkening, and whether the coat follows the base
    // normal map (otherwise it uses the smooth interpolated normal, the default).
    float coatWeight = 0.0f;
    std::array<float, 3> coatColor = {1.0f, 1.0f, 1.0f};
    float coatRoughness = 0.0f;
    float coatIor = OpenPBRMaterialParameters::DefaultCoatIor;
    float coatDarkening = 1.0f;
    bool coatFollowsBaseNormal = false;

    // Fuzz: fuzz_weight, fuzz_color, fuzz_roughness.
    float fuzzWeight = 0.0f;
    std::array<float, 3> fuzzColor = {1.0f, 1.0f, 1.0f};
    float fuzzRoughness = OpenPBRMaterialParameters::DefaultFuzzRoughness;

    // Thin film: thin_film_weight, thin_film_thickness (micrometres), thin_film_ior.
    float thinFilmWeight = 0.0f;
    float thinFilmThickness = OpenPBRMaterialParameters::DefaultThinFilmThickness;
    float thinFilmIor = OpenPBRMaterialParameters::DefaultThinFilmIor;

    // Engine extension: how much the AO map affects path tracing (0 = not at all, the OpenPBR behaviour).
    float aoDiffuse = 0.0f;
    float aoSpecularWeight = 0.0f;

    SurfaceDetailMode surfaceDetailMode = SurfaceDetailMode::NormalOnly;

    float heightScale = 0.0f;
    float heightBias = 0.0f;
    // Engine extension: with parallax, the relief cuts the mesh's outline at its open and sharp edges (silhouette
    // parallax occlusion mapping). On by default.
    bool parallaxSilhouette = true;
    // Engine extension: with parallax, where the texture on steep relief walls comes from (MaterialWallTexture). Raised
    // side by default, also for materials saved before the option existed (Josh 2026-12-10, decision S1).
    MaterialWallTexture wallTexture = MaterialWallTexture::RaisedSide;
    // Engine extension: close-range displacement's Geometry settings (GeometryWithParallaxFallback only).
    MaterialDisplacementGeometry displacementGeometry;

    bool preferARM = true;

    // Legacy (UV tiling per object, decision U1, Josh 2026-12-24): materials no longer author a texture coordinate transform;
    // meshes (per-slot defaults) and objects (per-slot overrides, SurfaceUVComponent) own tiling. A material saved before
    // that may still carry "uvTiling"/"uvOffset": they are read here, still applied by the material's GPU row (uv * tiling +
    // offset) so unmigrated content looks the same, kept on save until the Editor's migration moves them onto the objects'
    // slots (SurfaceUV::MigrateLegacyMaterialTiling) and clears them. Nothing edits them. Tiling is positive.
    std::array<float, 2> legacyUvTiling = {1.0f, 1.0f};
    std::array<float, 2> legacyUvOffset = {0.0f, 0.0f};

    bool HasLegacyUvTransform() const noexcept
    {
        return legacyUvTiling != std::array<float, 2>{1.0f, 1.0f} || legacyUvOffset != std::array<float, 2>{0.0f, 0.0f};
    }

    // Opacity (masked materials): Opaque, or Masked where opacity (opacityTexture, or the base color texture's alpha
    // when none, times geometry_opacity) below opacityCutoff is a hole. twoSided renders both faces in raster (allowed
    // on opaque materials too). airSolid: masked surfaces are open to AIR wind and mist unless this is set.
    MaterialOpacityMode opacityMode = MaterialOpacityMode::Opaque;
    float geometryOpacity = 1.0f;
    float opacityCutoff = 0.5f;
    bool twoSided = false;
    bool airSolid = false;

    // Transmission (forward transparency F0): transmission_weight, transmission_color, transmission_depth (centimetres;
    // 0 means the color is a constant tint) and geometry_thin_walled. specular_ior and specular_roughness are the
    // Masked only (foliage far-cutoff fix 2026-12-06, Engine extension): the alpha test far away on DLSS frames
    // (MaterialDistantCutout). Dithered keeps thin strands (fences) from vanishing; foliage uses Fixed.
    MaterialDistantCutout distantCutout = MaterialDistantCutout::Dithered;

    // fields above. Any transmission makes the material forward (MaterialRendersForward).
    float transmissionWeight = 0.0f;
    std::array<float, 3> transmissionColor = {1.0f, 1.0f, 1.0f};
    float transmissionDepth = 0.0f;
    bool thinWalled = false;
    // Engine extension (forward transparency F3): the thickness model of thick transmission (MaterialRefractionModel).
    MaterialRefractionModel refractionModel = MaterialRefractionModel::Box;
    // Engine extension (Josh 2026-12-05 21:58Z): thick transmission refracts a copy of the screen behind it. Off: it blends over
    // the denoised frame like thin glass (tint and absorption kept); the raster refraction reads the frame before denoising, so
    // it is noisy in path-traced modes. Until path-traced transparency, refraction is opt-in.
    bool screenRefraction = false;
    // Engine extension (P-03, Josh 2026-12-05): the path tracer traces this glass (real refraction, absorption, tinted shadows)
    // when the project's path-traced transparency is on. Otherwise, and in the other lighting modes, the forward layer draws it.
    bool pathTracedTransmission = false;

    // Subsurface (P-13): subsurface_weight, subsurface_color, subsurface_scatter_anisotropy, subsurface_radius (scene
    // length units) and subsurface_radius_scale, OpenPBR names and defaults. With geometry_thin_walled the sheet reflects
    // w S (1 - g) / 2 and transmits w S (1 + g) / 2 diffusely (OpenPBR Eq. 84; thin-walled translucency); without it,
    // until volumetric subsurface exists, the material is diffuse with albedo lerp(base_color, S, w) (decision D2). The
    // radius fields are stored for OpenPBR round trips only. A material with transmission ignores subsurface.
    float subsurfaceWeight = 0.0f;
    std::array<float, 3> subsurfaceColor = {0.8f, 0.8f, 0.8f};
    float subsurfaceAnisotropy = 0.0f;
    float subsurfaceRadius = 1.0f;
    std::array<float, 3> subsurfaceRadiusScale = {1.0f, 0.5f, 0.25f};
    // Engine extension (decision D3): the subsurface color is also multiplied by the base color texture (foliage, printed
    // paper). Off is pure OpenPBR; the Inspector presets turn it on.
    bool subsurfaceTintByBaseTexture = false;

    // Engine extension: the base color texture also multiplies coat_color (stained lacquer) or fuzz_color (dyed velvet). Off
    // is pure OpenPBR.
    bool coatTintByBaseTexture = false;
    bool fuzzTintByBaseTexture = false;

    // Engine extension, vertex colors: the mesh's color RGB multiplies the base color (tint), and each channel (R, G, B, A)
    // may multiply another value, inverted (1 - channel) if asked. A mesh without colors is white.
    bool vertexColorTint = false;
    std::array<MaterialVertexColorRoute, 4> vertexColorRoutes = {};
    std::array<bool, 4> vertexColorInverts = {};

    // Emission (decision N2): emission_luminance in nits times emission_color (times the emission texture when set).
    float emissionLuminance = 0.0f;
    std::array<float, 3> emissionColor = {1.0f, 1.0f, 1.0f};
    // Working color space CS10/CS10c: how emission_color is read (sRGB, Display P3, Rec.2020 or Wavelength; not Kelvin) and
    // its purity. Stored as emission_color_input / _wavelength / _purity, each only when not the default.
    ColorInput emissionInput;

    // Forward materials only: shadow casting (decision N4), the render-order key (sorted after distance) and the pass
    // they draw in.
    MaterialShadowMode shadowMode = MaterialShadowMode::None;
    int renderOrder = 0;
    MaterialPassOrder passOrder = MaterialPassOrder::Default;

    // Engine extension, decals and surface accumulation (decal design DC3/DC7): the decal groups this material belongs to
    // (MaterialDecalGroup bits; empty: MaterialAutomaticDecalGroups), its porosity for wetness (0-1; empty:
    // MaterialAutomaticPorosity) and whether grime, soot, dust and wetness may accumulate on it (empty: yes, unless its groups
    // are only Foliage). Porosity and accumulation are stored now and applied from decal phase P4.
    std::optional<std::uint8_t> decalGroups;
    std::optional<float> porosity;
    std::optional<bool> acceptsAccumulation;

    std::optional<std::string> baseColorTexture;
    std::optional<std::string> normalTexture;
    std::optional<std::string> roughnessTexture;
    std::optional<std::string> metallicTexture;
    std::optional<std::string> armTexture;
    std::optional<std::string> aoTexture;
    std::optional<std::string> heightTexture;
    // The opacity map (any image: its alpha when the image has one, otherwise its red channel). Empty on a Masked
    // material means the base color texture's alpha (MaterialOpacityTexture).
    std::optional<std::string> opacityTexture;
    // The emission color texture (sRGB color like the base color; it multiplies emission_color).
    std::optional<std::string> emissionTexture;
    // The subsurface color texture (P-13, decision D3; sRGB color like the base color; it multiplies subsurface_color).
    std::optional<std::string> subsurfaceTexture;
    // Layer maps; every channel multiplies its constant. Layers (linear): R coat_weight, G coat_roughness, B fuzz_weight,
    // A thin_film_thickness. Specular (glTF KHR_materials_specular): RGB specular_color (sRGB), A specular_weight.
    // Anisotropy (glTF KHR_materials_anisotropy): RG the direction in tangent space, B specular_roughness_anisotropy; the
    // anisotropy rotation turns that direction.
    std::optional<std::string> layersTexture;
    std::optional<std::string> specularTexture;
    std::optional<std::string> anisotropyTexture;
};

// The texture a material's opacity comes from: the opacity map, or for a Masked or Blend material without one, the base
// color texture (prepared as ProjectTextureInterpretation::Opacity, which extracts its alpha). Empty for an opaque or
// additive material, so those never load an opacity texture.
inline std::optional<std::string> MaterialOpacityTexture(const MaterialAssetData& material)
{
    if(material.opacityMode != MaterialOpacityMode::Masked && material.opacityMode != MaterialOpacityMode::Blend)
    {
        return std::nullopt;
    }

    if(material.opacityTexture.has_value())
    {
        return material.opacityTexture;
    }

    return material.baseColorTexture;
}
