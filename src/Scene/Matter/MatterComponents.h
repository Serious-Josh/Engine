#pragma once

#include "Math/Vector3.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Matter particle system, phase MP0 (build/matter/Matter_Design_MP0_Extract.md §5, §12; decision MD1): the two authored components.
//
// Nothing exists outside a Matter Volume. A volume is the unit of culling, streaming, budgets, sorting (one transparent object per
// volume) and Save State. Its box is the object's own transform: the unit cube [-0.5, 0.5]^3 before rotation and scale (as decals).
// Every emitter belongs to exactly one volume: the volume on its own object or its nearest ancestor's, else the volume whose box
// contains it. An emitter outside every volume emits nothing (the Editor warns).

// What happens to a particle that leaves the volume's box (persisted as a name and as u32; never renumber).
enum class MatterEdge : std::uint32_t
{
    // The particle dies; its mass is counted as lost.
    Kill = 0,
    // The face is a wall: the particle bounces or slides by its substance's response.
    Collide = 1,
    // Folds into AIR mist with its mass kept (substances with a fold density; others die). Evicted particles fold too.
    Fold = 2,
    // Re-enters at the opposite face (a camera-attached weather volume; toroidal).
    Wrap = 3
};

// The simulation tier (persisted; never renumber). Auto lets distance and visibility choose; the others pin it.
enum class MatterTier : std::uint32_t
{
    Auto = 0,
    Full = 1,
    Reduced = 2,
    Minimal = 3
};

// MP6 (design §11): what a weather volume rains or snows (persisted as a name and as u32; never renumber). Field: the World's Weather
// at the camera (none when the Weather is off); Rain and Snow pin it at weatherRate.
enum class MatterPrecipitation : std::uint32_t
{
    Field = 0,
    Rain = 1,
    Snow = 2
};

struct MatterVolumeComponent
{
    // The largest cap a volume or emitter may author (MP6 feedback 2: the largest global pool, MatterRenderingSettings::
    // MaximumPoolCapacity; the project's pool, Project Settings, Matter, clamps it at run time), the default caps and the smallest.
    static constexpr std::uint32_t MaximumCapacity = 1048576;
    static constexpr std::uint32_t DefaultCapacity = 16384;
    static constexpr std::uint32_t DefaultWeatherCapacity = 65536;
    static constexpr std::uint32_t MinimumCapacity = 64;
    static constexpr float MaximumImportanceBias = 8.0f;
    // MP3 (design 8.2): the default and largest Unfold threshold (AIR mist density).
    static constexpr float DefaultUnfoldThreshold = 0.02f;
    static constexpr float MaximumUnfoldThreshold = 100.0f;
    // MP6: a pinned precipitation's default and largest rate (mm/h of water).
    static constexpr float DefaultWeatherRate = 4.0f;
    static constexpr float MaximumWeatherRate = 200.0f;

    bool enabled = true;
    MatterEdge edge = MatterEdge::Kill;
    // Live particles at most; new particles beyond it replace the least important ones.
    std::uint32_t capacity = DefaultCapacity;
    // Added to the log2 importance of this volume's particles against other volumes (0 = neutral).
    float importanceBias = 0.0f;
    MatterTier tier = MatterTier::Auto;
    // Particles feel AIR's wind (and, from MP3, push it back). Off: the volume reads only the ambient wind.
    bool airCoupling = true;
    // MP2: drawn at half the render resolution and composited with a depth-aware upsample (soft volumes: smoke, dust, steam).
    bool halfResolution = false;
    // MP6 (design §11): a weather volume: camera-attached (48 x 24 x 48 m around the camera; its box and edge are not used, it wraps),
    // it rains or snows by weatherPrecipitation. One a World (the first); without one, Engine makes it when the Weather precipitates.
    // Its default cap is DefaultWeatherCapacity.
    bool weather = false;
    MatterPrecipitation weatherPrecipitation = MatterPrecipitation::Field;
    float weatherRate = DefaultWeatherRate;
    // MP6 (design 12.2) Save State: volumes are Session by default (particles live for the session, not in saved games); Save keeps
    // their live particles in saved games.
    bool save = false;
    // MP3 (design 8.2): Unfold: near the camera (MatterReference::UnfoldRange), AIR mist denser than unfoldThreshold beads into
    // particles of unfoldSubstance (asset:<uuid> of a .substance with a fold density), whose mass leaves the mist. Full tier only.
    bool unfold = false;
    std::string unfoldSubstance;
    float unfoldThreshold = DefaultUnfoldThreshold;
    // MP4 (design 19.4, MD17): AIR mist in the box settles on floors as dust and, when warmer than the surface, condenses onto it as
    // wetness (and beads into drops of mistDepositSubstance, asset:<uuid> of a .substance with a fold density). In a game session.
    bool mistDeposit = false;
    std::string mistDepositSubstance;

    bool operator==(const MatterVolumeComponent&) const = default;
};

// Persisted as a name and as u32; never renumber. Mesh surface and surface patch come in a later phase.
enum class MatterEmitterShape : std::uint32_t
{
    Point = 0,
    Box = 1,
    Sphere = 2
};

// The emitter's module stack (§12): stored now, modules run from MP2. Persisted as a name; never renumber.
enum class MatterModuleType : std::uint32_t
{
    // Color over life (non-physical cases only): parameters are the end color (rgb) and the curve exponent.
    ColorOverLife = 0,
    // Spin: parameters are the minimum and maximum spin (rad/s).
    Spin = 1,
    // Size jitter: parameter 0 is the relative jitter.
    SizeJitter = 2,
    // Sub-emitter on event: `reference` names the emitter object, parameter 0 the event (0 impact, 1 death), 1 the count.
    SubEmitter = 3
};

struct MatterEmitterModule
{
    MatterModuleType type = MatterModuleType::ColorOverLife;
    bool enabled = true;
    float parameters[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    std::string reference;

    bool operator==(const MatterEmitterModule& other) const
    {
        return type == other.type && enabled == other.enabled && parameters[0] == other.parameters[0] &&
            parameters[1] == other.parameters[1] && parameters[2] == other.parameters[2] && parameters[3] == other.parameters[3] &&
            reference == other.reference;
    }
};

struct MatterEmitterComponent
{
    static constexpr std::uint32_t DefaultCapacity = 4096;
    static constexpr std::uint32_t MaximumBurst = 65536;
    static constexpr float MaximumRate = 100000.0f;
    static constexpr float DefaultRateCap = 20000.0f;
    static constexpr float MaximumSpeed = 200.0f;
    static constexpr float MinimumRadius = 1.0e-6f;
    static constexpr float MaximumRadius = 0.05f;
    static constexpr float MinimumTemperature = 1.0f;
    static constexpr float MaximumTemperature = 6000.0f;
    static constexpr float MaximumExtent = 256.0f;
    static constexpr std::uint32_t MaximumModules = 16;
    // MP3c (MD22): the largest aerosol mass rate, kg/s (1 kg/s: a thick dust storm source).
    static constexpr float MaximumAerosolMassRate = 1.0f;
    // MP6 feedback: the largest cloud density limit (AIR mist density; at Mist opacity 1, 100 hides things about 3 cm away).
    static constexpr float MaximumAerosolDensityLimit = 100.0f;
    // MP3: the largest air heating (kelvin above the surrounding air) and fold or fade distance (m).
    static constexpr float MaximumAirHeating = 1000.0f;
    static constexpr float MaximumDistance = 10000.0f;
    static constexpr float DefaultParcelFoldSpeed = 1.0f;
    static constexpr float MaximumParcelFoldSpeed = 100.0f;

    bool enabled = true;
    // asset:<uuid> of a .substance; empty emits nothing.
    std::string substance;
    MatterEmitterShape shape = MatterEmitterShape::Point;
    // Box: half its size along the object's axes (scale ignored). Sphere: its radius. Both are kept, so switching never loses either.
    Vector3 halfExtents{0.25f, 0.25f, 0.25f};
    float radius = 0.25f;
    // Particles per second, and a burst of `burstCount` every `burstInterval` seconds (0: one burst when the emitter starts).
    float rate = 50.0f;
    std::uint32_t burstCount = 0;
    float burstInterval = 0.0f;
    // At most this many live particles from this emitter, and at most this many new ones per second (whatever the rate and bursts).
    std::uint32_t capacity = DefaultCapacity;
    float rateCap = DefaultRateCap;
    // MP6 feedback 3: at its cap the emitter makes room by ending its oldest particles, so it keeps emitting (a steady stream that
    // starves at its cap otherwise pauses until enough of its particles die). Off: spawns past the cap are refused.
    bool evictOldestAtCap = false;
    // Initial velocity: along the object's local `direction` (normalized when used), a speed uniform in [speedMinimum, speedMaximum],
    // spread uniformly over a cone of `spreadDegrees` half-angle.
    Vector3 direction{0.0f, 1.0f, 0.0f};
    float speedMinimum = 0.5f;
    float speedMaximum = 1.0f;
    float spreadDegrees = 15.0f;
    // Initial temperature, kelvin, uniform in [minimum, maximum].
    float temperatureMinimum = 293.15f;
    float temperatureMaximum = 293.15f;
    // Initial radius, metres (1 µm to 5 cm), log-uniform in [minimum, maximum].
    float radiusMinimum = 0.0005f;
    float radiusMaximum = 0.001f;
    // MP3c (MD22, Josh's option A): the mass per second (kg/s) this emitter's aerosols put into AIR's mist, so its cloud thickness is
    // set directly. 0: physical (each aerosol's own mass, which for micron particles is a thin cloud). Only aerosols (particles under
    // the substance's aerosol size) carry it; the emitter's rate still sets how many points the mass is spread from.
    float aerosolMassRate = 0.0f;
    // MP6 feedback (Josh, 2026-12-25: "general stagnant dust shouldn't be this dense"): the AIR mist density this emitter's cloud
    // settles at (0: no limit). Its aerosols put in less mist the denser the air at the emitter already is (none at the limit), so in
    // still air the cloud stops thickening instead of piling up. Mist density d dims light by exp(-d x Mist opacity) per metre.
    float aerosolDensityLimit = 0.0f;
    // MP3 (design 6.7): two-way ("strong"): the particles push AIR back (their drag reaction) and give it their heat, inside AIR's
    // window. Off (the default): the air moves the particles only.
    bool twoWay = false;
    // MP3: heats the AIR cells at the emitter toward this many kelvin above the surrounding air (0: none), so a brazier's or vent's
    // smoke rises on AIR's buoyancy. Needs AIR with mist on (the source buffer).
    float airHeating = 0.0f;
    // MP3 (design 8.1): past this distance from the camera (m; 0: never) its particles fold into AIR mist (substances with a fold
    // density), and past fadeDistance (m; 0: never) they fade out over the last fifth.
    float foldDistance = 0.0f;
    float fadeDistance = 0.0f;
    // MP3 (steam): a two-way emitter's aerosols stay particles ("parcels", each standing for many droplets: the aerosol mass rate's
    // mass) until slower than this against the air (m/s), or older than MatterReference::ParcelMaximumAge, then fold into mist.
    float parcelFoldSpeed = DefaultParcelFoldSpeed;
    // MP4 (design 9 Lift): instead of emitting, the emitter's shape lifts its substance's accumulated deposit (dust, ash, snow)
    // wherever AIR's wind over a surface beats the substance's lift threshold. In a game session.
    bool liftFromSurfaces = false;
    std::vector<MatterEmitterModule> modules;

    // Vector3 has no operator==, so the comparison is written out.
    bool operator==(const MatterEmitterComponent& other) const
    {
        const auto same = [](const Vector3& left, const Vector3& right)
        {
            return left.x == right.x && left.y == right.y && left.z == right.z;
        };

        return enabled == other.enabled && substance == other.substance && shape == other.shape &&
            same(halfExtents, other.halfExtents) && radius == other.radius && rate == other.rate && burstCount == other.burstCount &&
            burstInterval == other.burstInterval && capacity == other.capacity && rateCap == other.rateCap &&
            evictOldestAtCap == other.evictOldestAtCap &&
            same(direction, other.direction) && speedMinimum == other.speedMinimum && speedMaximum == other.speedMaximum &&
            spreadDegrees == other.spreadDegrees && temperatureMinimum == other.temperatureMinimum &&
            temperatureMaximum == other.temperatureMaximum && radiusMinimum == other.radiusMinimum &&
            radiusMaximum == other.radiusMaximum && aerosolMassRate == other.aerosolMassRate &&
            aerosolDensityLimit == other.aerosolDensityLimit && twoWay == other.twoWay &&
            airHeating == other.airHeating && foldDistance == other.foldDistance && fadeDistance == other.fadeDistance &&
            parcelFoldSpeed == other.parcelFoldSpeed && liftFromSurfaces == other.liftFromSurfaces && modules == other.modules;
    }
};

// MP4 (MD17): a Matter Surface: the object's surfaces are held at this temperature (degrees C) for condensation (a cold pipe, a
// window in winter). Its box is the object's world bounds. Without one a surface is at the air's temperature.
// AIR humidity H3 (RC_Brief_H3_H4.md): how much heat a Matter Surface's faces hold per area, for AIR's surface skin
// (AirHumidity::ThermalMasses: about 4, 8, 30 and 200 kJ/m^2 K).
enum class MatterThermalMass : std::uint32_t
{
    ThinMetal = 0,
    Glass = 1,
    WoodOrPlaster = 2,
    StoneOrConcrete = 3
};

struct MatterSurfaceComponent
{
    static constexpr float MinimumTemperature = -100.0f;
    static constexpr float MaximumTemperature = 1000.0f;

    bool enabled = true;
    float temperature = 5.0f;
    MatterThermalMass thermalMass = MatterThermalMass::StoneOrConcrete;

    bool operator==(const MatterSurfaceComponent&) const = default;
};

bool ValidateMatterVolume(const MatterVolumeComponent& volume, std::string* error = nullptr);
bool ValidateMatterEmitter(const MatterEmitterComponent& emitter, std::string* error = nullptr);
bool ValidateMatterSurface(const MatterSurfaceComponent& surface, std::string* error = nullptr);

const char* MatterEdgeName(MatterEdge edge) noexcept;
const char* MatterTierName(MatterTier tier) noexcept;
const char* MatterEmitterShapeName(MatterEmitterShape shape) noexcept;
const char* MatterModuleTypeName(MatterModuleType type) noexcept;

// The module stack as compact JSON (the Custom field codec) and back.
std::string MatterModulesToJson(const std::vector<MatterEmitterModule>& modules);
bool MatterModulesFromJson(std::string_view json, std::vector<MatterEmitterModule>& modules, std::string& error);
std::vector<std::byte> MatterModulesToBytes(const std::vector<MatterEmitterModule>& modules);
bool MatterModulesFromBytes(std::span<const std::byte> bytes, std::vector<MatterEmitterModule>& modules, std::string& error);
