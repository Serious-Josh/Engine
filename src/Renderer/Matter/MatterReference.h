#pragma once

#include "Math/Vector3.h"

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

// Matter MP0: the CPU side of the pool's bookkeeping, and a CPU reference of the kernel math the tests check against
// (assets/Shaders/Matter.hlsli and MatterUpdate.hlsl mirror these functions; keep them identical).
struct MatterSubstanceGpu;

namespace MatterReference
{
// The pool's ranges: each volume owns one contiguous range of particle slots. First fit over the free ranges, which merge when
// freed, so an unloading volume frees exactly its range and nothing else moves.
class RangeAllocator
{
public:
    explicit RangeAllocator(std::uint32_t capacity);

    // The base of a free range of `count` slots (the lowest that fits), or none.
    std::optional<std::uint32_t> Allocate(std::uint32_t count);
    void Free(std::uint32_t base, std::uint32_t count);

    std::uint32_t Capacity() const noexcept
    {
        return m_capacity;
    }

    std::uint32_t Reserved() const noexcept
    {
        return m_reserved;
    }

    // Free ranges, by base (for the tests).
    struct Range
    {
        std::uint32_t base = 0;
        std::uint32_t count = 0;
    };

    const std::vector<Range>& FreeRanges() const noexcept
    {
        return m_free;
    }

private:
    std::uint32_t m_capacity = 0;
    std::uint32_t m_reserved = 0;
    std::vector<Range> m_free;
};

inline constexpr std::uint32_t HistogramBins = 32;

// The eviction histogram's bin of an importance (log2 over [2^-16, 2^16)).
std::uint32_t ImportanceBin(float importance);

// CSMatterArgs: to make room for `need` particles, every particle in bins below `bin` goes, and a `fraction` of bin `bin`.
// No eviction (need <= 0): bin is UINT32_MAX.
struct EvictionThreshold
{
    std::uint32_t bin = UINT32_MAX;
    float fraction = 0.0f;
};

EvictionThreshold FindEvictionThreshold(const std::array<std::uint32_t, HistogramBins>& histogram, std::int64_t need);

// The air's density (kg/m³) at a temperature (K), at sea-level pressure.
float AirDensity(float temperature);

// Matter MP1 (§6.3): the drag. The particle's Reynolds number against the air, the Schiller-Naumann correction f = Cd Re / 24 (the
// Stokes limit at small Re, quadratic drag (Cd 0.44) above Re 1000; continuous there), the shape class's factor (sphere, flake, fibre,
// plate), the substance's drag factor and, for droplets, their flattening (1 + 0.1 per mm of diameter above 1 mm: fits the
// Gunn-Kinzer terminal velocities from 0.2 to 5 mm within 8 %).
float ShapeDragFactor(std::uint32_t shape);
float LiquidOblateness(float radius);
float Reynolds(float radius, float airDensity, float relativeSpeed);
float DragCorrection(float reynolds);
// The substance's whole drag multiplier: shape class x drag factor (x oblateness for a droplet, which depends on the radius).
float DragScale(std::uint32_t shape, float dragFactor, bool liquid, float radius);
// The drag's relaxation time (s): density d^2 / (18 mu f scale).
float DragRelaxationTime(float radius, float density, float dragScale, float airDensity, float relativeSpeed);
// Still-air terminal speed (m/s, positive down) by fixed-point iteration of the relaxation time (the tests' Gunn-Kinzer check).
float TerminalSpeed(float radius, float density, std::uint32_t shape, float dragFactor, bool liquid, float airTemperature,
    float gravity = 9.81f);

// Sub-grid turbulence (§6.3): an ABC (Arnold-Beltrami-Childress) flow of two octaves, exactly divergence-free, drifting with time;
// magnitude about 1. Its strength comes from the air: the resolved shear across the AIR cell and the gusts on the wind, so still
// air stays still.
Vector3 CurlField(const Vector3& position, float time);
float TurbulenceStrength(float shear, float gustStrength, float windSpeed);

// Substeps of one update: each moves at most half the collision thickness (at most 4).
inline constexpr float CollisionThickness = 0.1f;
inline constexpr std::uint32_t MaximumSubsteps = 4;
std::uint32_t SubstepCount(float speed, float seconds);

// Microphysics (§6.4). Saturation vapour pressure over water (Magnus, Pa); the saturation ratio at a local temperature when the
// ambient air (at ambientTemperature) has relative humidity `humidity` (its vapour carried unchanged); the growth coefficient G(T)
// (m^2/s) of r dr/dt = G (S - 1); the ventilation factor of a moving droplet (Frossling).
float SaturationPressure(float temperature);
float Saturation(float humidity, float ambientTemperature, float localTemperature);
float GrowthCoefficient(float temperature);
float Ventilation(float reynolds);
// The droplet's radius after `seconds` of d(r^2)/dt = 2 G (S - 1) f; 0 when it evaporated (below 1 um).
inline constexpr float EvaporatedRadius = 1.0e-6f;
float Evaporate(float radius, float saturation, float temperature, float reynolds, float seconds);
// The supercooling delay (s) of a droplet at `temperature` below its melting point: long just below it, about half a second 15 K
// below; the freeze timer advances by seconds / delay and the droplet freezes at 1.
float FreezeDelay(float temperature, float meltingPoint);
// Convective heat transfer coefficient (W/(m^2 K), Ranz-Marshall Nusselt) and the linearized radiative one (Stefan-Boltzmann).
float HeatTransferCoefficient(float radius, float reynolds);
float RadiativeCoefficient(float temperature, float airTemperature, float emissivity);
// Combustion: a burning particle releases this heat per kilogram burned, and keeps this share of it (an assumed constant: charcoal's
// heat of combustion and a retained fraction that holds a 0.5 mm ember near 1000 K in still air).
inline constexpr float CombustionHeat = 3.0e7f;
inline constexpr float CombustionRetained = 0.15f;
// A burning particle turns into its product (or burns out) once this share of its mass burned.
inline constexpr float BurnedOut = 0.8f;

struct ThermalState
{
    float temperature = 293.15f;
    float mass = 0.0f;
    float radius = 0.0f;
    // Burned share (combustion) or melted share (melting), 0 to 1.
    float fraction = 0.0f;
};

struct ThermalSubstance
{
    float density = 1000.0f;
    float specificHeat = 1000.0f;
    float emissivity = 0.9f;
    float ignitionTemperature = 600.0f;
    float burnRate = 0.0f;
    bool thermal = false;
    bool combustion = false;
};

// One thermal step: exponential relaxation toward the equilibrium temperature (air, raised by the retained combustion heat while
// burning) at the convective + radiative rate; burning (above ignition) removes burnRate x area of mass and advances the burned
// share. Returns whether it burned this step. Radius follows the mass.
bool ThermalStep(ThermalState& state, const ThermalSubstance& substance, float airTemperature, float reynolds, float seconds);

// What a combustion substance becomes after a step: keeps burning, turns into its product, or is gone (no product: burns out).
enum class CombustionOutcome : std::uint8_t
{
    Burning,
    Product,
    BurnedOut
};

CombustionOutcome CombustionResult(bool burning, float burnedFraction, bool hasProduct);

// Tiers (§6.5), per volume per frame. Pinned tiers (MatterTier Full / Reduced / Minimal) map to Full / Half / Coast; Auto chooses
// Coast off screen, Full when the volume is large on screen (projected radius x importance >= 48 px) or holds the camera, else Half.
// Frozen (a volume of a loaded but inactive level) never runs.
enum class Tier : std::uint32_t
{
    Full = 0,
    Half = 1,
    Coast = 2,
    Frozen = 3
};

inline constexpr float FullTierPixels = 48.0f;
Tier ChooseTier(std::uint32_t pinned, bool frozen, bool onScreen, bool cameraInside, float projectedPixels, float importanceScale);
std::uint32_t TierPeriod(Tier tier);
// Whether the volume in pool slot `slot` simulates this frame (its period's frames are staggered by slot).
bool StepsThisFrame(Tier tier, std::uint64_t frame, std::uint32_t slot);

// Clusters (§6.6): an emitter this far from the camera spawns particles standing for N real ones (a power of two, 1 to 64).
inline constexpr float ClusterDistance = 25.0f;
inline constexpr std::uint32_t MaximumCluster = 64;
std::uint32_t ClusterMultiplicity(float distance);

// The hero rays' budget (§7): one atomic counter per frame; a claim past the budget fails (the particle falls back to the AIR mask).
inline constexpr std::uint32_t RayBudget = 32768;
bool ClaimRay(std::uint32_t& counter, std::uint32_t rays = 1, std::uint32_t budget = RayBudget);

// The receiver class of a surface from its perceptual roughness (the G-buffer material's alpha): 0 smooth, 1 default, 2 rough; and
// the class's restitution and friction multipliers.
std::uint32_t ReceiverClass(float roughness, bool known);
float ReceiverRestitution(std::uint32_t receiver);
float ReceiverFriction(std::uint32_t receiver);

// A droplet meeting a surface (§7): shatters when big and fast and it has a product, slides on steep surfaces, falls past
// overhangs, otherwise takes the substance's own response.
enum class DropletContact : std::uint8_t
{
    Shatter,
    Slide,
    Overhang,
    Own
};

inline constexpr float ShatterRadius = 5.0e-4f;
inline constexpr float ShatterSpeed = 2.5f;
DropletContact ClassifyDroplet(float radius, float impactSpeed, float normalUp, bool hasProduct);

// One exact step of exponential relaxation toward `air` under a constant acceleration; returns the displacement.
Vector3 DragStep(Vector3& velocity, const Vector3& air, const Vector3& acceleration, float relaxation, float seconds);

// The volume edge (MatterEdge's values) for a particle at `local` (unit cube coordinates) moving at `velocity`; `normals` are the
// +x, +y, +z faces' outward world normals. False: the particle dies (Kill, and Fold until MP3).
bool ApplyEdge(std::uint32_t edge, Vector3& local, Vector3& velocity, const std::array<Vector3, 3>& normals, float restitution);

// The emitter's new particles this frame: the rate's accumulated whole particles, the bursts due, at most its spawn-rate cap allows.
struct SpawnClock
{
    double accumulated = 0.0;
    double burstTimer = 0.0;
    bool started = false;
};

std::uint32_t AdvanceSpawnClock(SpawnClock& clock, float deltaSeconds, float rate, std::uint32_t burstCount, float burstInterval,
    float rateCap);

// MP2 look (§10).
// Blackbody emission: Planck's spectral radiance integrated against the CIE 1931 2-degree luminosity function (Wyman, Sloan and
// Shirley's multi-lobe fit) for Y in cd/m^2 (683 lm/W), the chromaticity on the Planckian locus (Krystek's fit); then the working
// space's linear RGB (D65). Colors outside the space's gamut (the
// reddest glow in Rec.709) lose their negative component and are rescaled to keep their luminance.
std::array<double, 3> BlackbodyXyz(double temperature);
std::array<float, 3> BlackbodyRgb(double temperature, bool rec2020);
// The GPU table (MatterGpu::BlackbodyEntries float4: rgb cd/m^2 per unit emissivity, a = Y), linear in temperature from
// MatterGpu::BlackbodyMinimum to BlackbodyMaximum; and the table's linearly interpolated value at `temperature` (0 below the minimum).
std::vector<float> BlackbodyTable(bool rec2020);
std::array<float, 3> SampleBlackbody(const std::vector<float>& table, float temperature);
// xy chromaticity of an XYZ triple, and of a working-space RGB (back through the space's matrix).
std::array<double, 2> Chromaticity(const std::array<double, 3>& xyz);
std::array<double, 2> RgbChromaticity(const std::array<float, 3>& rgb, bool rec2020);

// Phase functions (sr^-1, normalized over the sphere). cosine: between the direction to the light and the direction to the camera
// (1: lit from behind the camera, -1: backlit). Diffuse sphere: a Lambertian ball's exact phase function; isotropic:
// 1 / 4 pi; Henyey-Greenstein with asymmetry g (> 0 forward scattering: a backlit droplet glows).
float Phase(std::uint32_t phaseClass, float g, float cosine);

// MP3c (MD22): the expected mass (kg) of one particle spawned log-uniform in [radiusMinimum, radiusMaximum] that is an aerosol
// (radius under aerosolRadius; others count 0), at `density` (kg/m^3). The emitter's aerosol mass rate divides by it.
double ExpectedAerosolMass(float radiusMinimum, float radiusMaximum, float aerosolRadius, float density);

// Streaks: the on-screen length (pixels) a particle moving `pixelsPerSecond` across the screen sweeps while the shutter is open
// (shutter angle / 360 of the frame time; 360 degrees: the whole frame-to-frame path).
float StreakPixels(float pixelsPerSecond, float shutterAngleDegrees, float frameSeconds);
// The drawn opacity scale of a sprite of radius r stretched by a streak of `streakPixels` (energy kept: the covered area grows by
// (2r + L) / 2r).
float StreakOpacity(float radiusPixels, float streakPixels);

// MD18: the smallest drawn sprite (radius in pixels; 0.75: about 1.5 px wide). A smaller particle is drawn this size with its
// opacity scaled by the area ratio, so radius^2 x opacity (its brightness on screen) is unchanged.
inline constexpr float MinimumRadiusPixels = 0.75f;
struct DrawnSize
{
    float radiusScale = 1.0f;
    float opacityScale = 1.0f;
};
// MD20: readability (0-1, the substance's) floors the opacity scale; 0 is the physical rule exactly.
DrawnSize MinimumSize(float radiusPixels, float minimumPixels = MinimumRadiusPixels, float readability = 0.0f);

// MP3a (MD21): aerosols. A new particle smaller than its substance's aerosol radius never becomes a grain: its mass goes into the
// AIR mist through the source buffer (Matter.hlsli MatterFoldAerosol, AirMist.hlsl CSMistSource), as quantity = mass x the fold
// density per kg (mist density x m^3), which lands in one cell's fluid as density = quantity / (cell volume x fluid sub-cells / 64).
bool IsAerosol(float radius, float aerosolRadius);
float AerosolQuantity(float massKg, float foldDensityPerKg);
float AerosolCellDensity(float quantity, float cellSize, std::uint32_t fluidSubcells);
// The source buffer: one entry per touched AIR cell, at most this many cells a frame (the rest of the frame's aerosol mass is lost
// and counted), in a table of twice that many slots.
inline constexpr std::uint32_t AerosolSourceCells = 4096;
inline constexpr std::uint32_t AerosolSourceSlots = 2 * AerosolSourceCells;
inline constexpr std::uint32_t AerosolSourceProbes = 16;
// An absolute AIR cell's key (never 0): each coordinate modulo 1024 (the window is far smaller, so keys are unique within it), and
// the cell nearest `minimum` that has that key.
std::uint32_t AerosolCellKey(std::int32_t x, std::int32_t y, std::int32_t z);
std::array<std::int32_t, 3> AerosolKeyCell(std::uint32_t key, const std::array<std::int32_t, 3>& minimum);

// Glint motes: massless sparkles where the aerosol cloud is both dense and lit, within GlintRange of the camera. Each frame
// GlintCandidates points per aerosol emitter (within GlintSourceRange of it) are tried; one spawns with GlintSpawnProbability, and at
// most GlintMaximum live.
inline constexpr std::uint32_t GlintMaximum = 4096;
inline constexpr std::uint32_t GlintCandidates = 256;
inline constexpr float GlintRange = 10.0f;
// The candidates are drawn within this distance of their aerosol emitter (where its cloud is densest).
inline constexpr float GlintSourceRange = 3.0f;
// MP3 (design 8.2): Unfold: candidates within UnfoldRange of the camera in an Unfold volume (Full tier), UnfoldCandidates per volume and
// at most UnfoldMaximumPerFrame in all; each spawns with probability 1 - exp(-(density - threshold) / threshold) and takes its mass
// from the mist. Unfolded particles are UnfoldRadiusRatio times the substance's aerosol radius at the most (at least just above it).
inline constexpr float UnfoldRange = 10.0f;
inline constexpr std::uint32_t UnfoldCandidates = 256;
inline constexpr std::uint32_t UnfoldMaximumPerFrame = 1024;
inline constexpr std::uint32_t UnfoldCapacity = 2048;
inline constexpr float UnfoldRadiusRatio = 4.0f;
// MP3 (steam): a parcel folds at its emitter's parcel fold speed, or at this age (s) at the latest.
inline constexpr float ParcelMaximumAge = 2.0f;
// MP3 (steam): a parcel has no net weight and the drag of a body this radius (m), so a jet carries over a metre or two.
inline constexpr float ParcelDragRadius = 0.0015f;
// MP3 (design 6.7): the largest velocity change one frame's two-way momentum gives an AIR cell (m/s; AirMist.hlsl CSMistSource).
inline constexpr float CouplingMaximumVelocityChange = 5.0f;
// MP4 (design §9 Lift): candidate surface points per Lift emitter a frame, and in all.
inline constexpr std::uint32_t LiftCandidates = 256;
inline constexpr std::uint32_t LiftMaximumPerFrame = 1024;
// MP4 (MD17, MD21; Matter.hlsli MATTER_MIST_SETTLE_RATE ..): mist deposit candidate cells per volume a frame, and in all (the
// condensing cells' cap); beaded drops' radius (m).
inline constexpr std::uint32_t MistDepositCandidates = 2048;
inline constexpr std::uint32_t MistDepositMaximumPerFrame = 4096;
inline constexpr float BeadRadius = 0.0015f;
inline constexpr std::uint32_t MistDepositCapacity = 1024;
// MP4 (MD17): surface temperature boxes a frame.
inline constexpr std::uint32_t TemperatureBoxes = 64;
// MP4 (MD16): paint canvas tiles Matter creates a frame and keeps at once (its oldest is merged into the volume past that).
inline constexpr std::uint32_t CanvasTilesPerFrame = 4;
inline constexpr std::uint32_t CanvasTilesOwned = 64;
inline constexpr float GlintLifetime = 2.0f;
// Mist density at which a fully lit candidate spawns with probability 1 - 1/e.
inline constexpr float GlintDensityScale = 0.5f;
// The light term's floor where the sun does not reach (local lights decide what is seen, at draw time).
inline constexpr float GlintShadeFloor = 0.25f;
// density: the AIR mist density at the candidate; sunVisibility: the haze cache's sun visibility there (0-1).
float GlintSpawnProbability(float density, float sunVisibility);
// The glint row of an aerosol substance (the row after it): massless, GlintLifetime, Henyey-Greenstein g 0.9, its look.
MatterSubstanceGpu GlintSubstance(const MatterSubstanceGpu& parent);

// MP6 (design §11): precipitation in the World's camera-attached weather volume.
enum class Precipitation : std::uint32_t
{
    None = 0,
    Rain = 1,
    Snow = 2
};

// The weather volume's size (m: x, y, z), centred on the camera; toroidal across x and z (Wrap), drops end at its floor and roof.
inline constexpr float WeatherVolumeSize[3] = {48.0f, 24.0f, 48.0f};
// The share of the volume's cap the falling drops aim for at heavy rates; lighter falls take the square root of their share of
// HeavyRain / HeavySnow (mm/h of water), at least WeatherMinimumShare.
inline constexpr float WeatherBudgetShare = 0.8f;
inline constexpr float HeavyRain = 16.0f;
inline constexpr float HeavySnow = 4.0f;
inline constexpr float WeatherMinimumShare = 0.1f;
// Spawn density is full within this horizontal distance of the camera and falls as (range / d)^2 beyond it, where each drop stands
// for that many more (drawn as a cluster).
inline constexpr float WeatherNearRange = 25.0f;
// The shelter grid (CSMatterWeatherShelter): columns per side and their size (m), covering the volume's footprint.
inline constexpr std::uint32_t ShelterColumns = 64;
inline constexpr float ShelterCell = 0.75f;
// Weather drops that come to rest, or slide farther than this from the camera, end at once and wet the surface.
inline constexpr float WeatherSlideRange = 6.0f;
// Diameter ranges (m) of raindrops and snowflakes.
inline constexpr float RainDiameterMinimum = 0.2e-3f;
inline constexpr float RainDiameterMaximum = 6.0e-3f;
inline constexpr float SnowDiameterMinimum = 0.5e-3f;
inline constexpr float SnowDiameterMaximum = 15.0e-3f;

// Marshall and Palmer (1948): N(D) = N0 exp(-Lambda D), Lambda = 4.1 R^-0.21 per mm of diameter (R: mm/h). Per metre.
float RainSlope(float mmPerHour);
// Gunn and Kinzer (1949), as fitted by Atlas, Srivastava and Sekhon (1973): v = 9.65 - 10.3 exp(-0.6 D[mm]) m/s. Diameter in m.
float RainTerminalSpeed(float diameter);
// Snow: wet, clumping flakes near 0 C (0 at -3 C or colder, 1 at +1 C or warmer; temperature in K).
float SnowWetness(float temperature);
// Gunn and Marshall (1958): Lambda = 2.55 R^-0.48 per mm of melted diameter; flakes are 3 (dry) to 4.5 (wet) times wider. Per metre of
// flake diameter.
float SnowSlope(float mmPerHour, float wetness);
// Locatelli and Hobbs (1974) aggregates: 0.8 D^0.16 dry, 1.7 D^0.2 wet (D in mm), by wetness. Diameter in m.
float SnowTerminalSpeed(float diameter, float wetness);
// The fall speed of a drop or flake of this diameter (m).
float PrecipitationSpeed(Precipitation kind, float diameter, float wetness);

// One fall's size distribution and counts. N0 is set so the mass falling matches the rate (1 mm/h of water is 1 kg per square metre
// an hour) for drops or flakes of the row's density.
struct PrecipitationSpawn
{
    Precipitation kind = Precipitation::None;
    float mmPerHour = 0.0f;
    // Per metre of diameter; the diameter range (m); the flakes' wetness.
    float slope = 0.0f;
    float diameterMinimum = 0.0f;
    float diameterMaximum = 0.0f;
    float wetness = 0.0f;
    // Real drops or flakes crossing a square metre a second, in a cubic metre of air, and their mean fall speed (flux / concentration).
    double flux = 0.0;
    double concentration = 0.0;
    float meanSpeed = 0.0f;
    // The fastest (the largest diameter): the spawn's flux weighting accepts a diameter with probability speed / speedMaximum.
    float speedMaximum = 0.0f;
};

PrecipitationSpawn DescribePrecipitation(Precipitation kind, float mmPerHour, float temperature, float density);

// The spawn weight at a horizontal distance from the camera (1 within WeatherNearRange, then (range / d)^2), and its mean over a top
// face of these half extents.
float WeatherSpawnWeight(float distance);
float MeanWeatherSpawnWeight(float halfX, float halfZ);

// How the weather volume spawns: particles a second it aims for (steady count = target), spawn threads a second (each tries one point
// on the top face, kept with its spawn weight), and the real drops each thread stands for (a kept drop at weight w carries
// realPerThread / w as its multiplicity, so the real flux is exact). `fallHeight`: the mean fall from the top face (m).
struct WeatherPlan
{
    std::uint32_t target = 0;
    double particlesPerSecond = 0.0;
    double threadsPerSecond = 0.0;
    double realPerThread = 1.0;
};

WeatherPlan PlanWeather(const PrecipitationSpawn& spawn, std::uint32_t capacity, float fallHeight);

// MP6 (design 12.4, the water system's interface): the spray a body hitting water throws up (a crown splash). The water within a
// splash time ImpactSprayTime under the impact's area moves at the impact speed; ImpactSprayShare of that mass leaves as spray, at
// 0.2-0.8 of the impact speed, in drops of 0.5-2.5 mm; it is emitted as parcels (Matter particles, each standing for
// ImpactSprayParcelMass of water) up to ImpactSprayMaximumParcels. Below ImpactSprayMinimumSpeed nothing is thrown.
inline constexpr float ImpactSprayTime = 0.02f;
inline constexpr float ImpactSprayShare = 0.1f;
inline constexpr float ImpactSprayParcelMass = 0.05f;
inline constexpr std::uint32_t ImpactSprayMaximumParcels = 256;
inline constexpr float ImpactSprayMinimumSpeed = 1.0f;
inline constexpr float ImpactSprayMaximumSpeed = 60.0f;

struct ImpactSprayPlan
{
    std::uint32_t parcels = 0;
    float massKg = 0.0f;
    float speedMinimum = 0.0f;
    float speedMaximum = 0.0f;
    float radiusMinimum = 0.25e-3f;
    float radiusMaximum = 1.25e-3f;
};

ImpactSprayPlan ImpactSpray(float speed, float area);
}
