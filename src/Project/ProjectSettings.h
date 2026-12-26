#pragma once

#include "Project/PersonalSettingsFile.h"
#include "Scene/PostProcessSettings.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

// Shared project configuration (PS.1): how the game renders and behaves, saved per project in
// <ProjectRoot>/ProjectSettings.json and later cooked into packaged games. Editor-only preferences
// never belong here (EditorPreferences and ProjectWorkspace hold those).
//
// The model is independent of the Editor and renderer: its enums are the project-facing choices,
// serialized by stable names, and PS.2 maps them onto renderer configuration. Every default equals
// Engine's behaviour before Project Settings existed, so a project without the file renders as before.

enum class ProjectLightingMode
{
    Legacy,
    ReferencePathTracer,
    // Raster primary + ReSTIR DI. The standalone raster-primary mode is internal and not selectable.
    PathTracing
};

// AgX is the operator the renderer currently calls ToneMapOperator::Existing.
enum class ProjectToneMapper
{
    AgX,
    GT7
};

// The working color space (decisions CS1-CS3): the primaries the renderer's lighting runs in. Serialized as
// rendering.workingColorSpace ("rec709" | "rec2020"; absent = rec709). Assets and authored colors stay Rec.709 sRGB in both
// (Renderer/ColorSpace.h). Shaders compile with it, so a change applies from the next launch (Editor and built games).
enum class ProjectWorkingColorSpace
{
    Rec709,
    Rec2020
};

enum class ProjectReflectionDenoiser
{
    Nrd,
    Native
};

enum class ProjectPsrMode
{
    Off,
    SingleBounce,
    // Falls back to single-bounce at runtime when the max path depth is below 3.
    TwoBounce
};

enum class ProjectDlssQuality
{
    Quality,
    Balanced,
    Performance
};

// M5.1: Path Tracing's light-transport estimator. ReSTIRDI is production (ReSTIR DI direct light plus the indirect path tracer);
// ReSTIRPTEnhanced is the experimental unified ReSTIR PT Enhanced renderer (configuration B), Editor-only: packaged games
// always render ReSTIRDI.
enum class ProjectPathTraceEstimator
{
    ReSTIRDI,
    ReSTIRPTEnhanced
};

enum class ProjectPathTraceDenoiserView
{
    Normal,
    Temporal,
    Spatial,
    SpatialTemporalDifference,
    EstimatedUncertainty,
    HistoryLength,
    RawExtraction
};

enum class ProjectPathTraceDenoiserSignal
{
    Diffuse,
    Specular
};

struct LegacyRenderingSettings
{
    static constexpr float MinimumContactAOStrength = 0.0f;
    static constexpr float MaximumContactAOStrength = 1.0f;
    static constexpr float MinimumContactAORadius = 0.05f;
    static constexpr float MaximumContactAORadius = 5.0f;

    ProjectReflectionDenoiser reflectionDenoiser = ProjectReflectionDenoiser::Nrd;
    bool contributionLimiter = true;
    bool rtgi = true;
    float rtgiContactAOStrength = 1.0f;
    float rtgiContactAORadius = 2.5f;
    // Ray Tracing mode L2 (R-30): the sun's shadows ray traced (the High option) instead of cascaded shadow maps.
    bool rayTracedSunShadows = false;

    bool operator==(const LegacyRenderingSettings&) const = default;
};

struct PathTracingRenderingSettings
{
    // The ranges of PathTraceReferenceSettings / IsValidPathTraceReferenceSettings.
    static constexpr std::uint32_t MaximumSamplesPerFrame = 64;
    static constexpr std::uint32_t MaximumPathDepth = 64;
    static constexpr std::uint32_t MaximumRouletteDepth = MaximumPathDepth + 1;
    static constexpr std::uint32_t MaximumSampleTarget = 1u << 24;
    static constexpr float MinimumViewExposureStops = -8.0f;
    static constexpr float MaximumViewExposureStops = 16.0f;
    static constexpr float MinimumDifferenceAmplification = 1.0f;
    static constexpr float MaximumDifferenceAmplification = 1024.0f;
    static constexpr float MinimumUncertaintyFloorLog10 = -6.0f;
    static constexpr float MaximumUncertaintyFloorLog10 = -1.0f;

    // Quality.
    std::uint32_t samplesPerFrame = 1;
    std::uint32_t maxPathDepth = 3;
    std::uint32_t rouletteFromDepth = 3;
    // At least samplesPerFrame.
    std::uint32_t sampleTarget = 1u << 16;

    ProjectPsrMode psrMode = ProjectPsrMode::TwoBounce;

    // Path Tracing is denoised by DLSS Ray Reconstruction only (R-45; without it Ray Tracing renders): dlss and dlssQuality
    // select its preset (dlss off: DLAA).
    bool dlss = false;
    ProjectDlssQuality dlssQuality = ProjectDlssQuality::Quality;

    bool cameraJitter = false;
    ProjectPathTraceDenoiserView denoiserView = ProjectPathTraceDenoiserView::Normal;
    ProjectPathTraceDenoiserSignal denoiserSignal = ProjectPathTraceDenoiserSignal::Diffuse;
    float viewExposureStops = 0.0f;
    float differenceAmplification = 16.0f;
    float uncertaintyFloorLog10 = -3.0f;

    bool sharc = false;

    // P-03 (Josh, 2026-12-05): glass materials with "Path-traced transmission" are traced by the path tracer (Path Tracing and
    // Reference) instead of drawn by the forward layer. Off per project; serialized as rendering.pathTracing.transparency.pathTraced.
    bool pathTracedTransparency = false;

    // M5.1: serialized as rendering.pathTracing.estimator ("restirDI" | "restirPTEnhanced"); older files keep ReSTIRDI.
    ProjectPathTraceEstimator estimator = ProjectPathTraceEstimator::ReSTIRDI;

    bool operator==(const PathTracingRenderingSettings&) const = default;
};

// R1.3: the volumetric fog's (environmental haze and AIR mist) cost and resolution, in every lighting mode. Low, Medium and High
// are the fog pass's presets (quarter resolution with 32 or 64 steps, half resolution with 96).
enum class ProjectVolumetricQuality
{
    Low,
    Medium,
    High
};

// What the quality's resolution scales: the frame's render extent (lower under DLSS or a render scale) or the output.
enum class ProjectVolumetricResolutionBasis
{
    Internal,
    Output
};

// The defaults are the Editor's and packaged games' behaviour before R1.3.
struct VolumetricRenderingSettings
{
    ProjectVolumetricQuality quality = ProjectVolumetricQuality::Medium;
    ProjectVolumetricResolutionBasis resolutionBasis = ProjectVolumetricResolutionBasis::Internal;

    bool operator==(const VolumetricRenderingSettings&) const = default;
};

// Physical sky S4 (Physical_Sky_Design_Proposal.md §4.11, §4.12.5): an HDRI sky's resolution. The tier sizes the HDRI sky's
// background equirect (its width; height is half) and its GGX reflection cube (a quarter of the width). 1024 uses the sky's two
// persistent environment sets alone; 2048 and 4096 add one fixed background slot. Read once when the renderer starts (a change
// applies from the next launch), because resizing would mean a release.
enum class ProjectHdriSkyQuality
{
    Q1024,
    Q2048,
    Q4096
};

// The tier's background width in texels.
inline unsigned int HdriSkyBackgroundWidth(ProjectHdriSkyQuality quality)
{
    return quality == ProjectHdriSkyQuality::Q4096 ? 4096u : (quality == ProjectHdriSkyQuality::Q2048 ? 2048u : 1024u);
}

// Physical sky S4 (§4.12.5): the sky's environment sets, for every sky type: the equirect width (lighting, importance sampling and
// the HDRI sky's 1024-quality background) and the GGX reflection cube's size. Read once when the renderer starts.
enum class ProjectSkyEnvironmentResolution
{
    R512,
    R1024,
    R2048
};

enum class ProjectSkyCubeSize
{
    C128,
    C256,
    C512
};

inline unsigned int SkyEnvironmentWidth(ProjectSkyEnvironmentResolution resolution)
{
    return resolution == ProjectSkyEnvironmentResolution::R2048 ? 2048u :
        (resolution == ProjectSkyEnvironmentResolution::R512 ? 512u : 1024u);
}

inline unsigned int SkyCubeSize(ProjectSkyCubeSize size)
{
    return size == ProjectSkyCubeSize::C512 ? 512u : (size == ProjectSkyCubeSize::C128 ? 128u : 256u);
}

// Serialized as rendering.sky; an older file keeps 2048, 1024 and 256.
struct SkyRenderingSettings
{
    ProjectHdriSkyQuality hdriQuality = ProjectHdriSkyQuality::Q2048;
    ProjectSkyEnvironmentResolution environmentResolution = ProjectSkyEnvironmentResolution::R1024;
    ProjectSkyCubeSize reflectionCubeSize = ProjectSkyCubeSize::C256;

    bool operator==(const SkyRenderingSettings&) const = default;
};

// NVIDIA Reflex Low Latency, NVIDIA's three user-facing modes. Off (the default) is Engine's behaviour before Reflex.
enum class ProjectReflexMode
{
    Off,
    On,
    OnBoost
};

// Mode-independent. DLSS Frame Generation runs Reflex at On whatever is saved here (ResolveReflexMode); the saved choice
// applies again when Frame Generation is off.
struct LatencyRenderingSettings
{
    ProjectReflexMode reflex = ProjectReflexMode::Off;

    bool operator==(const LatencyRenderingSettings&) const = default;
};

// FG.3: DLSS Frame Generation (2x), mode-independent. Editor viewport only for now: built games keep the setting and ignore
// it until packaged Frame Generation exists. Serialized as rendering.frameGeneration.enabled; an older file keeps it off.
struct FrameGenerationRenderingSettings
{
    bool enabled = false;

    bool operator==(const FrameGenerationRenderingSettings&) const = default;
};

// Serialized as rendering.levelsOfDetail; an older file keeps 0.
struct LevelOfDetailRenderingSettings
{
    static constexpr float MaximumBias = 4.0f;

    // Each step up draws every mesh's coarser levels at half the distance; each step down at twice.
    float bias = 0.0f;

    // RTX Mega Geometry (RayClusters.h), from the next launch. An older file keeps it off.
    bool megaGeometry = false;

    bool operator==(const LevelOfDetailRenderingSettings&) const = default;
};

// Close-range displacement (GeometryWithParallaxFallback materials). Off renders them with parallax occlusion mapping only.
enum class ProjectDisplacementQuality
{
    Off,
    Low,
    Medium,
    High
};

// Serialized as rendering.displacement; an older file keeps Medium and 256 MB.
struct DisplacementRenderingSettings
{
    static constexpr std::uint32_t MinimumRayTracingBudgetMegabytes = 32;
    static constexpr std::uint32_t MaximumRayTracingBudgetMegabytes = 4096;

    ProjectDisplacementQuality quality = ProjectDisplacementQuality::Medium;
    // GPU memory for all displaced ray tracing meshes; over it, meshes get coarser.
    std::uint32_t rayTracingBudgetMegabytes = 256;

    // The smallest edge drawn, in pixels at the internal resolution (T_px).
    static constexpr float EdgePixels(ProjectDisplacementQuality quality)
    {
        return quality == ProjectDisplacementQuality::High ? 3.0f : quality == ProjectDisplacementQuality::Low ? 6.0f : 4.0f;
    }

    bool operator==(const DisplacementRenderingSettings&) const = default;
};

// Which objects the wind moves (Project Settings, Features): Organic is foliage only (trees, bushes, grass and the trunk and
// branch parts that sway with them), Inorganic everything else (cloth ripple, hanging objects, Threads), All both, None
// nothing (no wind work at all, as ENGINE_WIND=0).
enum class ProjectWindMovement
{
    None,
    Inorganic,
    Organic,
    All
};

// Foliage wind (build/wind step 9): the plants whose wind moves the most pixels get poses of their own (their own wind
// strength and direction) instead of shared ones, within both caps. Serialized as rendering.wind; an older file keeps 256
// plants, 2,000 thousand triangles and All.
struct WindRenderingSettings
{
    static constexpr std::uint32_t MaximumPromotedPlants = 1024;
    static constexpr std::uint32_t MaximumPromotionThousands = 16000;

    ProjectWindMovement movement = ProjectWindMovement::All;
    std::uint32_t promotedPlants = 256;
    // Triangles of the promoted plants' poses moved a frame, in thousands.
    std::uint32_t promotionThousands = 2000;

    bool operator==(const WindRenderingSettings&) const = default;
};

// F-08 HDR display output (Josh, 2026-12-15): how bright the HDR image is. Auto takes the peak from the display and paper white
// (scene and UI white) from the Windows "SDR content brightness" setting; Manual uses the two values below.
enum class ProjectDisplayBrightness
{
    Auto,
    Manual
};

// Working color space CS11 (Josh, 2026-12-21): the gamut HDR output compresses colors into. Auto: the primaries the display
// reports (Display P3 when it reports none or implausible ones). With Auto brightness the gamut is always Auto.
enum class ProjectDisplayGamut
{
    Auto,
    DisplayP3,
    Rec2020
};

// F-08: serialized as rendering.display; an older file keeps HDR output off. HDR output runs only when this is on and the display
// the window is on is in HDR mode in Windows; otherwise output is SDR, unchanged. While HDR runs the tone mapper is GT7 in its HDR
// mode, whatever toneMapper says (AgX has no HDR form); toneMapper applies again in SDR.
struct DisplayRenderingSettings
{
    static constexpr float MinimumPaperWhiteNits = 80.0f;
    static constexpr float MaximumPaperWhiteNits = 500.0f;
    static constexpr float MinimumPeakNits = 400.0f;
    static constexpr float MaximumPeakNits = 10000.0f;

    bool hdrOutput = false;
    ProjectDisplayBrightness brightness = ProjectDisplayBrightness::Auto;
    // Manual brightness only (BT.2408 reference white and a typical HDR1000 peak).
    float paperWhiteNits = 203.0f;
    float peakNits = 1000.0f;
    // CS11, Manual brightness only: rendering.display.gamut ("auto" | "displayP3" | "rec2020"; absent = auto).
    ProjectDisplayGamut gamut = ProjectDisplayGamut::Auto;

    bool operator==(const DisplayRenderingSettings&) const = default;
};

// MP6 feedback 2 (Josh, Project Settings, Matter): the global particle pool every Matter Volume reserves its cap from. Serialized as
// rendering.matter; an older file keeps 262,144. MatterGpu::MinimumPoolCapacity, MaximumPoolCapacity, PoolCapacity and
// BytesPerParticle mirror these.
struct MatterRenderingSettings
{
    static constexpr std::uint32_t MinimumPoolCapacity = 65536;
    static constexpr std::uint32_t MaximumPoolCapacity = 1048576;
    static constexpr std::uint32_t DefaultPoolCapacity = 262144;
    static constexpr std::uint32_t BytesPerParticle = 84;

    std::uint32_t poolCapacity = DefaultPoolCapacity;

    bool operator==(const MatterRenderingSettings&) const = default;
};

struct RenderingSettings
{
    ProjectLightingMode lightingMode = ProjectLightingMode::Legacy;
    ProjectToneMapper toneMapper = ProjectToneMapper::AgX;
    ProjectWorkingColorSpace workingColorSpace = ProjectWorkingColorSpace::Rec709;
    // Both mode sections are always kept, so switching modes never loses the other mode's values.
    LegacyRenderingSettings legacy;
    PathTracingRenderingSettings pathTracing;
    // R1.3: mode-independent.
    VolumetricRenderingSettings volumetrics;
    // Serialized as rendering.latency; an older file keeps Off.
    LatencyRenderingSettings latency;
    FrameGenerationRenderingSettings frameGeneration;
    // Physical sky S4: mode-independent, read at renderer start.
    SkyRenderingSettings sky;
    LevelOfDetailRenderingSettings levelsOfDetail;
    DisplacementRenderingSettings displacement;
    WindRenderingSettings wind;
    // F-08: HDR display output, mode-independent.
    DisplayRenderingSettings display;
    // Post processing (rendering.postProcessing): the project's base look and the quality of the post passes. Every effect off
    // by default (Josh, 2026-12-22); an older file has no group and keeps them off.
    PostProcessingRenderingSettings postProcessing;
    // MP6 feedback 2: Matter's particle pool (Project Settings, Matter).
    MatterRenderingSettings matter;

    bool operator==(const RenderingSettings&) const = default;
};

// SA.1: audio choices that change how FMOD runs. Steam Audio is opt-in per project and read when the project opens
// (before its banks load), so a change applies from the project's next launch.
enum class ProjectSteamAudioRayTracer
{
    Default,
    Embree
};

struct AudioSettings
{
    bool steamAudio = false;
    // Saved as a name, and never rewritten because of what a session could actually run.
    ProjectSteamAudioRayTracer steamAudioRayTracer = ProjectSteamAudioRayTracer::Default;
    // How many times reflection rays bounce: 8, 16, 32 or 64. More gives longer tails and more level, at more simulation cost.
    std::uint32_t steamAudioReflectionBounces = 8;

    bool operator==(const AudioSettings&) const = default;
};

struct ProjectSettings
{
    RenderingSettings rendering;
    AudioSettings audio;

    bool operator==(const ProjectSettings&) const = default;
};

// Checks every field and repairs invalid values in place: out-of-range numbers are clamped, and
// conflicting combinations resolve as the Debug panel would. Each repair adds a warning. Returns
// true when nothing needed repair.
bool ValidateProjectSettings(ProjectSettings& settings, std::vector<std::string>* warnings = nullptr);

// Stable serialized names; enum values are never written.
std::string_view ToSerializedName(ProjectLightingMode value);
std::string_view ToSerializedName(ProjectToneMapper value);
std::string_view ToSerializedName(ProjectWorkingColorSpace value);
std::string_view ToSerializedName(ProjectReflectionDenoiser value);
std::string_view ToSerializedName(ProjectPsrMode value);
std::string_view ToSerializedName(ProjectDlssQuality value);
std::string_view ToSerializedName(ProjectPathTraceEstimator value);
std::string_view ToSerializedName(ProjectPathTraceDenoiserView value);
std::string_view ToSerializedName(ProjectPathTraceDenoiserSignal value);
std::string_view ToSerializedName(ProjectVolumetricQuality value);
std::string_view ToSerializedName(ProjectVolumetricResolutionBasis value);
std::string_view ToSerializedName(ProjectReflexMode value);
std::string_view ToSerializedName(ProjectHdriSkyQuality value);
std::string_view ToSerializedName(ProjectSkyEnvironmentResolution value);
std::string_view ToSerializedName(ProjectSkyCubeSize value);
std::string_view ToSerializedName(ProjectDisplacementQuality value);
std::string_view ToSerializedName(ProjectWindMovement value);
std::string_view ToSerializedName(ProjectDisplayBrightness value);
std::string_view ToSerializedName(ProjectDisplayGamut value);
std::string_view ToSerializedName(ProjectPostQuality value);

// ProjectSettings.json as loaded: the effective settings, why they look the way they do, and the
// retained document whose unknown members a later save writes back.
struct LoadedProjectSettings
{
    static constexpr std::string_view kFormatName = "EngineProjectSettings";
    static constexpr int kCurrentVersion = 1;

    ProjectSettings settings;
    // Missing and Malformed use defaults; UnsupportedVersion and Unreadable are read-only for the
    // session, so their file is never replaced.
    PersonalSettingsFile::Status status = PersonalSettingsFile::Status::Missing;
    // Malformed-file details and per-field recoveries, in a form a user can act on.
    std::vector<std::string> warnings;
    nlohmann::json document = nlohmann::json::object();

    bool IsReadOnly() const noexcept { return !PersonalSettingsFile::MayReplace(status); }
    // A valid file whose fields needed repair (the file itself is unchanged until a save).
    bool WasRecovered() const noexcept { return status == PersonalSettingsFile::Status::Loaded && !warnings.empty(); }
};

namespace ProjectSettingsFile
{
    // Parses text as loaded from disk. A malformed document or newer version yields defaults.
    LoadedProjectSettings Parse(std::string_view text);

    // Reads the file (never writes). A missing file yields defaults with status Missing.
    LoadedProjectSettings Load(const std::filesystem::path& path);

    // The document a save writes: the retained document with every known field replaced.
    std::string Serialize(const ProjectSettings& settings, const nlohmann::json& retainedDocument);

    // Validates `settings`, then replaces the file atomically. Refuses read-only states; a malformed
    // original is first preserved as <name>.invalid. On success `loaded` describes the saved file.
    bool Save(const std::filesystem::path& path, LoadedProjectSettings& loaded, ProjectSettings settings,
        std::string& errorMessage);
}
