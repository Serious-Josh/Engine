#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "Renderer/ColorPurity.h"

class ProjectPaths;
class ProjectAssetRegistry;

// Matter particle system, phase MP0 (build/matter/Matter_Design_MP0_Extract.md §6.2, decision MD2): a substance is a data asset, the
// physical constants of one kind of matter plus the switches of the behaviours the update kernel runs for it. Every particle is the
// same base particle; a substance never adds code, only data. Water, Ice, Soot, Ember, Spark, Dust, Ash and Grit are the v1 presets.
//
// MP0 reads the motion constants (density, drag shape and factor, surface response, lifetime, importance weight, albedo); every other
// constant is stored and serialized now and used by the phase named beside it.
//
// The appearance (sprite atlas, sprite shape, color variance, streak rule, blend) is part of the substance (the simpler of the two
// options the brief allows): appearance never changes physics, and one asset per substance keeps references and the cook simple.

// Feature switches (bits; persisted as names, never renumber). The kernel runs a behaviour only when its bit is set.
namespace SubstanceFeature
{
    // Evaporate / condense, freeze / melt (MP1).
    inline constexpr std::uint32_t PhaseChange = 1u << 0;
    // Heat exchange with the air, radiative cooling, blackbody glow (MP1 / MP2).
    inline constexpr std::uint32_t Thermal = 1u << 1;
    // Burns while hot and turns its mass into the product substance (ember -> ash; MP1).
    inline constexpr std::uint32_t Combustion = 1u << 2;
    // Deposits into a surface channel, leaves a mark, sticks, slides, shatters, splashes (MP4).
    inline constexpr std::uint32_t Surface = 1u << 3;
    // Picked up off surfaces by moving air (MP1).
    inline constexpr std::uint32_t Lift = 1u << 4;
    // May become an RTXDI light (MP5).
    inline constexpr std::uint32_t Light = 1u << 5;
    // Reports impacts for sound (MP5).
    inline constexpr std::uint32_t Sound = 1u << 6;
    // Two-way push on AIR, folds into mist (MP3).
    inline constexpr std::uint32_t Coupling = 1u << 7;
    // Reserved for later water work; unused.
    inline constexpr std::uint32_t Liquid = 1u << 8;
    inline constexpr std::uint32_t All = (1u << 9) - 1u;
}

// The drag shape class (persisted as a name, stored on the GPU; never renumber).
enum class SubstanceShape : std::uint8_t
{
    Sphere = 0,
    Flake = 1,
    Fiber = 2,
    Plate = 3
};

// What a particle does when it meets a surface (persisted as a name, stored on the GPU; never renumber).
enum class SubstanceResponse : std::uint8_t
{
    // Reflects with the restitution (normal part) and the friction (tangential part).
    Bounce = 0,
    // Loses its normal velocity and slides with the friction.
    Slide = 1,
    // Stops and rests on the surface.
    Stick = 2
};

// The surface channel a deposit goes to (MP4; persisted as a name, never renumber).
enum class SubstanceDepositChannel : std::uint8_t
{
    None = 0,
    Grime = 1,
    Soot = 2,
    Dust = 3,
    Wet = 4,
    Snow = 5,
    Ice = 6
};

// How the sprite composites (persisted as a name, stored on the GPU; never renumber). Blend particles are depth sorted within their
// volume; Additive ones are not.
enum class SubstanceBlend : std::uint8_t
{
    Blend = 0,
    Additive = 1
};

// The sprite's procedural shape when it has no atlas texture (persisted as a name, stored on the GPU; never renumber).
enum class SubstanceSpriteShape : std::uint8_t
{
    SoftDisc = 0,
    HardDisc = 1,
    Flake = 2
};

// The streak rule (MP2: stretched along the screen velocity by the camera's shutter angle).
enum class SubstanceStreak : std::uint8_t
{
    None = 0,
    Velocity = 1
};

struct SubstanceAppearance
{
    // Optional asset:<uuid> Texture of the sprite atlas (atlasColumns x atlasRows frames; each particle draws one frame, chosen by its
    // seed; alpha is the coverage, RGB tints the light); empty draws the procedural shape.
    std::string spriteTexture;
    std::uint32_t atlasColumns = 1;
    std::uint32_t atlasRows = 1;
    SubstanceSpriteShape spriteShape = SubstanceSpriteShape::SoftDisc;
    // Each particle's albedo varies by up to this fraction (0 = all alike).
    float colorVariance = 0.1f;
    SubstanceStreak streak = SubstanceStreak::None;
    SubstanceBlend blend = SubstanceBlend::Blend;
    // The drawn sprite's radius over the physical radius (a fine droplet is drawn bigger than it is, so it covers a pixel); 1 = true size.
    float drawScale = 1.0f;
    // MP2: near large droplets show the scene behind them refracted (a tiny ball lens; reads the glass color copy). Opt-in.
    bool lens = false;
    // MD20 (non-physical): 0 is physical (a particle smaller than the minimum on-screen size fades to keep its true brightness); up
    // to 1 it keeps that much opacity at least, so the substance stays readable at a distance (brighter than physical).
    float readability = 0.0f;
    // MP6 feedback 2 (non-physical): 0 is physical. Up to 1, a particle drawn over a background brighter than itself is darkened to
    // at most (1 - 0.6 x this) of the background's luminance, so sunlit rain still reads over a sunlit pale floor.
    float backgroundContrast = 0.0f;
    // MP6 feedback 3 (non-physical): 1 is physical. Scales the blackbody glow the particles draw and the ember lights they cast, so
    // embers can read (and light their surroundings) in daylight; 0 turns the glow off.
    float glowGain = 1.0f;
    static constexpr float MaximumGlowGain = 100000.0f;

    bool operator==(const SubstanceAppearance&) const = default;
};

struct SubstanceData
{
    std::uint32_t features = 0;

    // Bulk density of the particle's material, kg/m^3.
    float density = 1000.0f;
    SubstanceShape shape = SubstanceShape::Sphere;
    // Multiplies the shape's drag (1 = the shape's own).
    float dragFactor = 1.0f;
    // Specific heat, J/(kg K).
    float specificHeat = 1000.0f;
    // Latent heats (J/kg) and phase-change temperatures (K), MP1.
    float latentHeatFusion = 0.0f;
    float latentHeatVaporization = 0.0f;
    float meltingPoint = 273.15f;
    float boilingPoint = 373.15f;
    // The substances it turns into when it freezes, melts or boils away (asset:<uuid>, empty = none), MP1.
    std::string frozenSubstance;
    std::string meltedSubstance;
    float emissivity = 0.9f;
    // Combustion (MP1): ignition temperature (K), burn rate (kg/(m^2 s)) and the product substance.
    float ignitionTemperature = 600.0f;
    float burnRate = 0.0f;
    std::string productSubstance;
    // Optics: albedo (linear, in `albedoInput`'s primaries; converted to the working space at load), absorption and the droplet
    // refractive index (0: not refractive; MP2).
    std::array<float, 3> albedo = {0.5f, 0.5f, 0.5f};
    ColorInput albedoInput;
    float absorption = 0.0f;
    float refractiveIndex = 0.0f;
    // Surface response (MP0 depth collision): restitution and friction 0-1.
    SubstanceResponse response = SubstanceResponse::Bounce;
    float restitution = 0.3f;
    float friction = 0.5f;
    // Deposit (MP4): channel, amount per kg, impact decal set (asset:<uuid> decal material), impact sound event (FMOD path; MP5).
    // MP4: depositPerKg is the channel's fraction of full scale per kg/m^2 deposited (wetness: 1 = the channel's 255, wetness 2).
    // The impact mark: impactDecal's size (m across) and lifetime (s; 0: until something removes it).
    SubstanceDepositChannel depositChannel = SubstanceDepositChannel::None;
    float depositPerKg = 0.0f;
    std::string impactDecal;
    std::string impactSound;
    float markSize = 0.05f;
    float markLifetime = 30.0f;
    // Fold target (MP3): the AIR mist it folds into, color (linear, `foldMistInput`'s primaries) and density per kg.
    std::array<float, 3> foldMistColor = {1.0f, 1.0f, 1.0f};
    ColorInput foldMistInput;
    float foldDensityPerKg = 0.0f;
    // MP3a (MD21): particles of this substance with a radius under this (m) never become grains: their mass goes into the fold
    // target's AIR mist instead (when foldDensityPerKg > 0). 0: always grains. MP3c: a radius, as an emitter's Radius (MP3a stored
    // the diameter as "aerosolDiameter"; such files are read and halved).
    static constexpr float DefaultAerosolRadius = 25.0e-6f;
    static constexpr float MaximumAerosolRadius = 0.5e-3f;
    float aerosolRadius = DefaultAerosolRadius;
    // MP5: may become an RTXDI light.
    bool canLight = false;
    // Eviction (§5.4): how much one particle of this substance matters, against others in the same volume.
    float importanceWeight = 1.0f;
    // The air speed (m/s) above which a resting particle lifts off (Lift, MP1).
    float liftThreshold = 2.0f;
    // MP0 age limit, seconds: a particle dies at this age (later phases add physical deaths: evaporation, burning out).
    float lifetime = 10.0f;

    SubstanceAppearance appearance;

    bool operator==(const SubstanceData&) const = default;
};

namespace Substances
{
inline constexpr std::wstring_view FileExtension = L".substance";
inline constexpr int SchemaVersion = 1;

// Limits (Validate).
inline constexpr float MinimumDensity = 0.1f;
inline constexpr float MaximumDensity = 25000.0f;
inline constexpr float MaximumLifetime = 3600.0f;
// MP4: an impact mark's size (m across).
inline constexpr float MinimumMarkSize = 0.005f;
inline constexpr float MaximumMarkSize = 4.0f;
inline constexpr std::uint32_t MaximumAtlasFrames = 64;

const char* FeatureName(std::uint32_t bit);
const char* ShapeName(SubstanceShape shape);
const char* ResponseName(SubstanceResponse response);
const char* DepositChannelName(SubstanceDepositChannel channel);
const char* BlendName(SubstanceBlend blend);
const char* SpriteShapeName(SubstanceSpriteShape shape);
const char* StreakName(SubstanceStreak streak);

// The v1 presets, by name ("Water", "Ice", "Soot", "Ember", "Spark", "Dust", "Ash", "Grit").
inline constexpr std::array<std::string_view, 8> PresetNames = {"Water", "Ice", "Soot", "Ember", "Spark", "Dust", "Ash", "Grit"};
std::optional<SubstanceData> Preset(std::string_view name);

// Every value finite and in range, every reference a canonical asset reference, colors in linear sRGB / P3 / Rec.2020 input modes.
bool Validate(const SubstanceData& substance, std::string* error = nullptr);

// Every key is written (the presets are self-describing); reading takes absent keys from the defaults.
nlohmann::json Serialize(const SubstanceData& substance);
bool Deserialize(const nlohmann::json& document, SubstanceData& substance, std::string* error = nullptr);
// Written beside the file and renamed over it.
bool SaveToFile(const SubstanceData& substance, const std::filesystem::path& path, std::string* error = nullptr);
bool LoadFromFile(const std::filesystem::path& path, SubstanceData& substance, std::string* error = nullptr);

// A packaged game's substance is an archive Resource entry holding the substance's JSON (the same keys as the file).
inline constexpr std::uint32_t PackagedPayloadVersion = 1;
inline constexpr std::size_t PackagedLimit = 64 * 1024;
std::vector<std::byte> EncodePackaged(const SubstanceData& substance);
bool DecodePackaged(std::span<const std::byte> bytes, SubstanceData& substance, std::string* error = nullptr);

// The asset references a substance names (product, phase-change targets, sprite texture, impact decal), for the cook.
std::vector<std::string> ReferencedAssets(const SubstanceData& substance);

// Creates the file at a project-relative path, registers it and persists the registry; returns its "asset:<uuid>" reference.
// Nothing changes on failure, and an existing file is never replaced.
std::optional<std::string> CreateAsset(const ProjectPaths& paths, ProjectAssetRegistry& registry,
    const std::filesystem::path& relativePath, const SubstanceData& substance, std::string* error = nullptr);
}
