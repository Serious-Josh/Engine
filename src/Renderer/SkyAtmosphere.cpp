#include "Renderer/SkyAtmosphere.h"
#include "Renderer/ColorSpace.h"

#include "Core/Log.h"
#include "Debug/MemoryRegistry.h"
#include "Renderer/MemoryBudget.h"
#include "Renderer/Shader/ShaderLibrary.h"
#include "Renderer/SkyAtmosphereModel.h"
#include "Renderer/SkyHdriPreparation.h"
#include "Renderer/UploadBuffer.h"
#include "Scene/PhotometricUnits.h"

#include <DirectXPackedVector.h>

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string_view>
#include <atomic>
#include <thread>
#include <vector>

namespace
{
    // Clouds pass 2 (Josh 14:45Z, a minute's hang after 'Initial environment'): the cloud kernels share SkyAtmosphere.hlsl, and
    // after any change to it the three that march the clouds (CSCloudEnvironment, CSCloudTrace, CSCloudTraceRevealed) take ~13 s
    // each in DXC; compiled one after another on the main thread that was ~40 s of a 49 s start (a warm start: 5.8 s). They are
    // compiled into the persistent DXIL cache first on worker threads, each with its own ShaderLibrary (one thread per library,
    // as the ReSTIR PT worker does), so the pipelines below are cache hits. A warm cache costs a cache read per entry; packaged
    // builds have no compiler (skipped). ENGINE_CLOUDS_SERIAL_COMPILE=1 skips the warm-up.
    void WarmCloudShaderCache(const ShaderLibrary& shaderLibrary, std::span<const char* const> entryPoints)
    {
        if(shaderLibrary.IsPackaged() || std::getenv("ENGINE_CLOUDS_SERIAL_COMPILE") != nullptr)
        {
            return;
        }

        const std::filesystem::path root = shaderLibrary.GetShaderRoot();
        std::atomic<std::size_t> next{0};
        const auto compile = [&]()
        {
            try
            {
                ShaderLibrary privateLibrary;

                if(!privateLibrary.Initialize(root))
                {
                    return;
                }

                for(std::size_t index = next++; index < entryPoints.size(); index = next++)
                {
                    ShaderDescription description{};
                    description.path = "SkyAtmosphere.hlsl";
                    description.entryPoint = entryPoints[index];
                    description.stage = ShaderStage::Compute;
                    privateLibrary.Load(description);
                }
            }
            catch(...)
            {
                // The main thread's load below compiles (and reports) whatever the warm-up did not.
            }
        };

        const unsigned int threadCount = static_cast<unsigned int>((std::min<std::size_t>)(entryPoints.size(),
            std::clamp((std::max)(std::thread::hardware_concurrency(), 1u) / 2u, 1u, 8u)));
        std::vector<std::thread> threads;

        for(unsigned int thread = 1; thread < threadCount; ++thread)
        {
            threads.emplace_back(compile);
        }

        compile();

        for(std::thread& thread : threads)
        {
            thread.join();
        }
    }

    // Clouds pass 2 (Josh 16:11Z): on by default; ENGINE_CLOUDS_NUBIS_EROSION=0 at start turns it off.
    std::atomic<bool> g_cloudNubisErosion{[] { const char* value = std::getenv("ENGINE_CLOUDS_NUBIS_EROSION"); return !(value && *value == '0'); }()};
}

void SetCloudNubisErosion(bool enabled) noexcept
{
    g_cloudNubisErosion.store(enabled, std::memory_order_relaxed);
}

bool GetCloudNubisErosion() noexcept
{
    return g_cloudNubisErosion.load(std::memory_order_relaxed);
}

namespace
{
    // Clouds pass 2, volume look (Josh 20:08-20:12Z, the painted look; on by default since the Ultra captures 20:46-21:05Z): the shader's parts as a mask
    // (1 RAMP, 2 LIGHT, 4 AO, 8 CAULI, 16 NEAR, 32 GLOW; SkyClouds.hlsli). ENGINE_CLOUDS_VOLUME_LOOK=0 turns it off, unset or 1 all on,
    // another mask picks parts.
    std::atomic<unsigned int> g_cloudVolumeLook{[]
    {
        const char* value = std::getenv("ENGINE_CLOUDS_VOLUME_LOOK");
        const unsigned long mask = value ? std::strtoul(value, nullptr, 0) : 1ul;
        return static_cast<unsigned int>(mask == 1ul ? 63ul : (mask & 127ul));
    }()};

    // Part 64, the look on stratocumulus decks (SkyClouds.hlsli): on with the look; ENGINE_CLOUDS_VOLUME_TYPES=0 at start turns it off.
    const bool g_cloudVolumeTypes = [] { const char* value = std::getenv("ENGINE_CLOUDS_VOLUME_TYPES"); return !(value && *value == '0'); }();
}

void SetCloudVolumeLook(unsigned int mask) noexcept
{
    g_cloudVolumeLook.store(mask & 127u, std::memory_order_relaxed);
}

unsigned int GetCloudVolumeLook() noexcept
{
    const unsigned int mask = g_cloudVolumeLook.load(std::memory_order_relaxed);
    return mask != 0u && g_cloudVolumeTypes ? (mask | 64u) : mask;
}

namespace
{
    // Clouds pass 2 (Josh 22:41Z, stripes and boxes in the far field cumulus at Ultra): on by default; ENGINE_CLOUDS_GRAIN_FIX=0 off.
    bool CloudGrainFixOn()
    {
        static const bool on = [] { const char* value = std::getenv("ENGINE_CLOUDS_GRAIN_FIX"); return !(value && value[0] == '0'); }();
        return on;
    }

    // Volume look density falloff (Josh 21:38Z): how deep the translucent outer layer of the big cumulus goes, as a multiple of
    // the original depth (1); 3 by default (Josh 22:00Z: "3x seems to be the sweet spot"). ENGINE_CLOUDS_VOLUME_FALLOFF=<multiple>
    // sets the start value; the Editor's slider changes it live.
    std::atomic<float> g_cloudVolumeFalloff{[]
    {
        const char* value = std::getenv("ENGINE_CLOUDS_VOLUME_FALLOFF");
        return value ? std::clamp(static_cast<float>(std::atof(value)), CloudVolumeFalloffMinimum, CloudVolumeFalloffMaximum) : CloudVolumeFalloffDefault;
    }()};
}

void SetCloudVolumeFalloff(float multiple) noexcept
{
    g_cloudVolumeFalloff.store(std::clamp(multiple, CloudVolumeFalloffMinimum, CloudVolumeFalloffMaximum), std::memory_order_relaxed);
}

float GetCloudVolumeFalloff() noexcept
{
    return g_cloudVolumeFalloff.load(std::memory_order_relaxed);
}

namespace
{
    std::atomic<bool> g_cloudStratocumulusRelief{[]
    {
        // Off by default again since 2026-12-16 22:41Z (Josh: the relief looked very bad; the deck's own per-cell tops replace it);
        // ENGINE_CLOUDS_SC_RELIEF=1 at start turns it on.
        const char* value = std::getenv("ENGINE_CLOUDS_SC_RELIEF");
        return value != nullptr && value[0] == '1';
    }()};
}

void SetCloudStratocumulusRelief(bool enabled) noexcept
{
    g_cloudStratocumulusRelief.store(enabled, std::memory_order_relaxed);
}

bool GetCloudStratocumulusRelief() noexcept
{
    return g_cloudStratocumulusRelief.load(std::memory_order_relaxed);
}

namespace
{
    std::atomic<bool> g_cloudCumulonimbusTowers{[]
    {
        // On by default since 2026-12-16 (Ultra/Medium A/B from above and below); ENGINE_CLOUDS_CB_TOWERS=0 at start turns it off.
        const char* value = std::getenv("ENGINE_CLOUDS_CB_TOWERS");
        return !(value != nullptr && value[0] == '0');
    }()};
}

void SetCloudCumulonimbusTowers(bool enabled) noexcept
{
    g_cloudCumulonimbusTowers.store(enabled, std::memory_order_relaxed);
}

bool GetCloudCumulonimbusTowers() noexcept
{
    return g_cloudCumulonimbusTowers.load(std::memory_order_relaxed);
}

namespace
{
    // Storm field A (Josh 20:14Z, experiment, off by default until his check): the stratocumulus relief's packed cells and rows.
    // ENGINE_CLOUDS_SC_CELLS=1 at start turns it on.
    std::atomic<bool> g_cloudStratocumulusCells{[]
    {
        const char* value = std::getenv("ENGINE_CLOUDS_SC_CELLS");
        return value != nullptr && value[0] != '0';
    }()};
}

void SetCloudStratocumulusCells(bool enabled) noexcept
{
    g_cloudStratocumulusCells.store(enabled, std::memory_order_relaxed);
}

bool GetCloudStratocumulusCells() noexcept
{
    return g_cloudStratocumulusCells.load(std::memory_order_relaxed);
}

namespace
{
    // Ten types T2 (on by default, coordinator 21:07Z; in Josh's check after T6): the multiply scattered sunlight's slow tail falls
    // off as a thick slab's diffuse transmission, 1 / (1 + 0.075 tau), not its square (nimbostratus and storm bases were black from
    // below; sunlit tops unchanged). ENGINE_CLOUDS_DIFFUSION=0 at start turns it off.
    const bool g_cloudDiffusionTail = []
    {
        const char* value = std::getenv("ENGINE_CLOUDS_DIFFUSION");
        return value == nullptr || value[0] != '0';
    }();
}

namespace
{
    // Overlapping layers (Josh 22:43Z): volumetric layers that share heights are marched together (SkyCloudSpans merges their
    // spans), on by default while being verified; ENGINE_CLOUDS_OVERLAP=0 at start marches each layer's span alone (the old order).
    const bool g_cloudOverlap = []
    {
        const char* value = std::getenv("ENGINE_CLOUDS_OVERLAP");
        return value == nullptr || value[0] != '0';
    }();
}

namespace
{
    // Ten types T4 (multicell storms, on by default; Josh checks after T6): a developed Cb tower gets four daughter towers on its
    // upwind side, from cumulus to congestus (SkyCloudStormShape). ENGINE_CLOUDS_CB_MULTICELL=0 at start turns it off.
    const bool g_cloudMulticell = []
    {
        const char* value = std::getenv("ENGINE_CLOUDS_CB_MULTICELL");
        return value == nullptr || value[0] != '0';
    }();
}

namespace
{
    // Mirrors SkyAtmosphere.hlsl's SkyAtmosphereConstants (HLSL packing: each float3 shares its 16-byte register with the next
    // scalar). Distances in kilometres, coefficients per kilometre.
    struct SkyAtmosphereConstants
    {
        float bottomRadius;
        float topRadius;
        float rayleighDensityScale;
        float mieDensityScale;

        float rayleighScattering[3];
        float miePhaseG;

        float rayleighExtinction[3];
        float ozoneCenter;

        float mieScattering[3];
        float ozoneHalfWidth;

        float mieExtinction[3];
        float multipleScatteringFactor;

        float ozoneAbsorption[3];
        float cameraAltitude;

        float groundAlbedo[3];
        float skyLuminanceFactor;

        float directionToSun[3];
        std::uint32_t showGroundBelowHorizon;

        float sunIrradiance[3];
        std::uint32_t sampleBelowHorizon;

        std::uint32_t transmittanceWidth;
        std::uint32_t transmittanceHeight;
        std::uint32_t multipleScatteringSize;
        std::uint32_t environmentWidth;

        std::uint32_t environmentHeight;
        std::uint32_t transmittanceIndex;
        std::uint32_t transmittanceOutputIndex;
        std::uint32_t multipleScatteringIndex;

        std::uint32_t multipleScatteringOutputIndex;
        std::uint32_t environmentIndex;
        std::uint32_t environmentOutputIndex;
        std::uint32_t conditionalCdfIndex;

        std::uint32_t marginalCdfIndex;
        std::uint32_t rowWeightsIndex;
        std::uint32_t skyViewOutputIndex;
        std::uint32_t skyViewWidth;

        std::uint32_t skyViewHeight;
        std::uint32_t aerialOutputIndex;
        float aerialMaxDistance;
        std::uint32_t aerialSlices;

        Matrix4 aerialInverseViewProjection;

        float aerialCameraPosition[3];
        float aerialPadding;

        float horizonTint[3];
        float colorSaturation;

        float zenithTint[3];
        float horizonZenithShift;

        // S5 (§14.1): the moon (single scattering only) and the night sky.
        float directionToMoon[3];
        std::uint32_t moonEnabled;

        float moonIrradiance[3];
        // The airglow's zenith radiance and the stars' mean radiance, in render units (cd/m^2 x the render scale x the intensity).
        float airglowRadiance;

        float starMeanRadiance;
        // Radians about +Y.
        float planetRotation;
        // S5 (§14.3): the set's cloud environment map (in-scatter, background transmittance), composited by CSEnvironment.
        std::uint32_t cloudEnvironmentIndex;
        std::uint32_t cloudEnvironmentWidth;

        std::uint32_t cloudEnvironmentHeight;
        // Sun behind clouds (2026-11-25): the cosine of the cone around the sun and the moon in which the clouds' march carries on
        // past its early-out (above 1: none).
        float cloudDiskCosine;
        std::uint32_t nightPadding[2];

        // Custom sky SK-2: the sun's glow in the environment bake (SkyGlowRadiance).
        float glowRadiance[3];
        float glowRadius;

        float glowFalloff;
        std::uint32_t glowTextureIndex;
        float glowTextureNormalization;
        // CK6: the sun's angular radius (radians), and whether the sun's terms average over its disk.
        float sunAngularRadius;

        std::uint32_t sunDiskAverage;
        std::uint32_t glowEnabled;
        std::uint32_t customSkyPadding[2];
    };

    static_assert(sizeof(SkyAtmosphereConstants) == 448, "SkyAtmosphereConstants must match the HLSL cbuffer layout.");

    // S5: the star field's mean irradiance over the sphere, lux (the distribution SkyFrame.hlsli draws: about 9,000 stars to
    // magnitude 6.5, N(<m) proportional to 10^(0.43 m), E(m) = 2.54e-6 * 10^(-0.4 m) lux), as mean radiance cd/m^2.
    constexpr double StarFieldMeanLuminance = 3.08e-5;

    // S5: SkyAtmosphere.hlsl's SkyCloudConstants (b1) and one layer of it.
    struct SkyCloudLayerConstants
    {
        float bottomRadius;
        float topRadius;
        float coverage;
        float density;

        float shapeFrequency;
        float detailFrequency;
        float erosion;
        float shapeFactor;

        float albedo[3];
        float multipleScattering;

        float phaseForward;
        float phaseBackward;
        float phaseBlend;
        float ambientStrength;

        float windOffset[2];
        std::uint32_t kind;
        std::uint32_t castShadows;

        // Cloud rebuild K1: the wind's unit direction and speed (km/s), the type's row in the type LUT, the type's shaping.
        float windDirection[2];
        float windSpeed;
        float typeRow;

        float anvil;
        float skew;
        float curlStrength;
        float islandWeight;

        float streak;
        float darkEdge;
        float weatherSwing;
        // K2: 1 / the integral of the first octave's max-of-lobes phase.
        float phaseNormalization;

        // Atmosphere S-20: the layer's index in the Weather Field (NoFieldLayer: its own values), whether the field's form drives the
        // type within the slot family, and log2 of the envelope's cumulus size factor.
        std::uint32_t fieldLayer;
        std::uint32_t fieldForm;
        float fieldEnvelopeSize;
        // Ten types T3: the species (bits 0-7) and variety (bits 8-15), 0 where they do not apply to the type.
        std::uint32_t speciesVariety;
    };

    static_assert(sizeof(SkyCloudLayerConstants) == 144, "SkyCloudLayer must match the HLSL cbuffer layout.");

    constexpr std::uint32_t NoFieldLayer = 0xFFFFFFFFu;

    struct SkyCloudConstants
    {
        SkyCloudLayerConstants layers[PhysicalSkySettings::MaximumCloudLayers];

        std::uint32_t layerCount;
        std::uint32_t shapeNoiseIndex;
        std::uint32_t detailNoiseIndex;
        std::uint32_t ambientIndex;

        float cameraWorldKm[2];
        std::uint32_t frame;
        std::uint32_t historyValid;

        // Camera-relative (the camera at the origin; the Sparse fix, 2026-11-25).
        Matrix4 inverseViewProjection;
        Matrix4 previousViewProjection;

        // The camera's move since the previous frame (metres).
        float cameraMove[3];
        float historyScale;

        std::uint32_t traceWidth;
        std::uint32_t traceHeight;
        std::uint32_t width;
        std::uint32_t height;

        std::uint32_t traceOutputIndex;
        std::uint32_t traceDepthOutputIndex;
        std::uint32_t historyIndex;
        std::uint32_t historyDepthIndex;

        std::uint32_t outputIndex;
        std::uint32_t depthOutputIndex;
        std::uint32_t traceIndex;
        std::uint32_t traceDepthIndex;

        float shadowOrigin[2];
        float shadowExtent;
        float shadowReferenceY;

        std::uint32_t shadowOutputIndex;
        std::uint32_t shadowSize;
        std::uint32_t noiseOutputIndex;
        std::uint32_t noiseSize;

        std::uint32_t environmentOutputIndex;
        std::uint32_t environmentOutputWidth;
        std::uint32_t environmentOutputHeight;
        float seaLevel;

        // Cloud rebuild K1: the curl field, the weather map and the type LUT.
        std::uint32_t curlNoiseIndex;
        std::uint32_t weatherIndex;
        std::uint32_t typeLutIndex;
        // Diagnostics: bit 0 marches every camera pixel with jitter 0.5 (ENGINE_DIAG_CLOUDS_FIXED_JITTER=1).
        std::uint32_t debugFlags;

        // Generation: the mip being written and mip 0's size; the wind time and the march's step scale.
        std::uint32_t noiseMip;
        std::uint32_t noiseBaseSize;
        float timeSeconds;
        float stepScale;

        // Cloud rebuild K2: the light volume (SRV, UAV, the first slice this dispatch writes) and the environment map's first row.
        std::uint32_t lightVolumeIndex;
        std::uint32_t lightVolumeOutputIndex;
        std::uint32_t lightVolumeSliceStart;
        std::uint32_t environmentRowStart;

        // World km of the volume's (min x, min z) corner, its extent, and the altitude of its bottom (km).
        float lightVolumeOrigin[2];
        float lightVolumeExtent;
        float lightVolumeBottom;

        // Its height (km), size, slices and whether the camera passes may read it (0: the light march instead).
        float lightVolumeHeight;
        std::uint32_t lightVolumeSize;
        std::uint32_t lightVolumeSlices;
        std::uint32_t lightVolumeValid;

        // Cloud rebuild K3: the scene depth's camera-relative inverse view-projection, the depth (0xFFFFFFFF: none), its size and
        // the traced block's size; the wind's time step, the tier's step budget, whether the jitter moves, the tier.
        Matrix4 depthInverseViewProjection;
        std::uint32_t sceneDepthIndex;
        std::uint32_t sceneWidth;
        std::uint32_t sceneHeight;
        std::uint32_t blockSize;
        float timeDelta;
        std::uint32_t maxSteps;
        std::uint32_t animatedJitter;
        std::uint32_t qualityTier;

        // Cloud rebuild K3b: the revealed pixels' trace and depth (UAVs, then SRVs), the per-frame counter and its cap.
        std::uint32_t revealedOutputIndex;
        std::uint32_t revealedDepthOutputIndex;
        std::uint32_t revealedIndex;
        std::uint32_t revealedDepthIndex;
        std::uint32_t revealCounterIndex;
        std::uint32_t revealCap;
        // Clouds pass 2: the DLSS motion vectors the clouds' motion pass adds to.
        std::uint32_t motionOutputIndex;
        // Clouds pass 2: experiment switches past the debug flags (bit 0: cumulonimbus towers).
        std::uint32_t experimentFlags;

        // Atmosphere S-20: the Weather Field's atlases, the states' slots and blend, each grid's corner, texel and width, and the
        // mean column beyond the Regional grid ([layer][part]).
        std::uint32_t fieldLocalIndex;
        std::uint32_t fieldRegionalIndex;
        std::uint32_t fieldOlderState;
        std::uint32_t fieldNewerState;

        float fieldLocalOrigin[2];
        float fieldLocalCell;
        std::uint32_t fieldLocalSize;

        float fieldRegionalOrigin[2];
        float fieldRegionalCell;
        std::uint32_t fieldRegionalSize;

        float fieldBlend;
        std::uint32_t fieldActive;
        std::uint32_t fieldPad[2];

        float fieldMean[Weather::RenderLayerCount * 2][4];

        // Clouds pass 2 (Josh 18:25Z): the older state's own grids and mean (the fields above are the newer state's): a state on
        // other grids (the provisional simulated start's against the full start's) draws exactly as it did until the blend moves.
        float fieldOlderLocalOrigin[2];
        float fieldOlderLocalCell;
        std::uint32_t fieldOlderLocalSize;

        float fieldOlderRegionalOrigin[2];
        float fieldOlderRegionalCell;
        std::uint32_t fieldOlderRegionalSize;

        float fieldOlderMean[Weather::RenderLayerCount * 2][4];
    };

    static_assert(sizeof(SkyCloudConstants) == 992 + 6 * 144 + 4 * 16 + 4 * 16 + Weather::RenderLayerCount * 2 * 16 + 2 * 16 +
        Weather::RenderLayerCount * 2 * 16, "SkyCloudConstants must match the HLSL cbuffer layout.");

    // Cloud rebuild K3: what each Cloud Quality tier traces. Low and Medium trace one pixel of each 4x4 block of the half-resolution
    // cloud image a frame, High and Ultra one of each 2x2 block; the step budget (at the horizon; half looking straight up or down)
    // and the step scale (coarse and fine steps alike).
    struct CloudQualityTier
    {
        unsigned int blockSize;
        unsigned int maxSteps;
        float stepScale;
    };

    constexpr CloudQualityTier CloudQualityTiers[] = {
        {4, 96, 1.4f},   // Low
        {4, 112, 1.15f}, // Medium
        {2, 160, 1.0f},  // High
        {2, 256, 0.75f}, // Ultra
        {1, 4096, 1.0f}, // Reference: every output pixel, no budget beyond a safety cap
    };

    // The scene's tier, or ENGINE_CLOUDS_QUALITY=low|medium|high|ultra|reference (diagnostics: the timing series of every tier).
    CloudQuality EffectiveCloudQuality(CloudQuality scene)
    {
        static const int forced = []
        {
            const char* value = std::getenv("ENGINE_CLOUDS_QUALITY");

            if(!value)
            {
                return -1;
            }

            const std::string_view text(value);
            return text == "low" ? 0 : text == "medium" ? 1 : text == "high" ? 2 : text == "ultra" ? 3 : text == "reference" ? 4 : -1;
        }();
        return forced >= 0 ? static_cast<CloudQuality>(forced) : scene;
    }

    // SkyCloudComposite.hlsl's constants.
    struct CloudCompositeConstants
    {
        Matrix4 inverseViewProjection;

        float cameraPosition[3];
        std::uint32_t depthIndex;

        std::uint32_t cloudIndex;
        std::uint32_t cloudDepthIndex;
        // Clouds pass 2: the jittered pixel's offset in the unjittered cloud image (uv).
        float cloudUvOffset[2];
    };

    static_assert(sizeof(CloudCompositeConstants) == 96, "CloudCompositeConstants must match the HLSL cbuffer layout.");

    // SkyFrame.hlsli's SkyFrameInfoData (a StructuredBuffer element: tightly packed).
    struct SkyFrameInfoData
    {
        std::uint32_t flags;
        std::uint32_t transmittanceIndex;
        std::uint32_t transmittanceWidth;
        std::uint32_t transmittanceHeight;

        float bottomRadius;
        float topRadius;
        float cameraAltitude;
        float starRadiance;

        float planetRotation;
        float starDiskRadius;
        std::uint32_t cloudShadowIndex;
        std::uint32_t cloudEnvironmentIndex;

        float cloudShadowOrigin[2];
        float cloudShadowInvExtent;
        float cloudShadowReferenceY;

        float directionToSun[3];
        std::uint32_t cloudShadowSize;

        float directionToMoon[3];
        float moonCosRadius;

        float moonDiskRadiance[3];
        std::uint32_t cloudEnvironmentWidth;

        std::uint32_t cloudEnvironmentHeight;
        // S5B.
        std::uint32_t moonCloudShadowIndex;
        std::uint32_t padding[2];

        // Clouds pass 2: the shadow-casting layers' bottom and top (world y, metres).
        float cloudShadowBottomY;
        float cloudShadowTopY;
        std::uint32_t padding2[2];

        // Custom sky SK-1: the sun's and the moon's disk look.
        struct DiskStyle
        {
            std::uint32_t textureIndex;
            std::uint32_t cells;
            float limbDarkening;
            float normalization;

            float peak;
            float rotationCos;
            float rotationSin;
            std::uint32_t padding;
        };

        DiskStyle sunStyle;
        DiskStyle moonStyle;

        // Custom sky SK-2: the sun's glow drawn per pixel.
        float glowRadiance[3];
        float glowRadius;

        float glowFalloff;
        std::uint32_t glowTextureIndex;
        float glowTextureNormalization;
        float sunAngularRadius;
    };

    static_assert(sizeof(SkyFrameInfoData) == 240, "SkyFrameInfoData must match SkyFrame.hlsli.");

    // SkyAerialPerspective.hlsl's composite constants.
    struct AerialCompositeConstants
    {
        Matrix4 inverseViewProjection;

        float cameraPosition[3];
        std::uint32_t depthIndex;

        std::uint32_t volumeIndex;
        std::uint32_t slices;
        std::uint32_t tiles;
        float maxDistance;

        std::uint32_t hazeVisibilityIndex;
        std::uint32_t padding[3];
    };

    static_assert(sizeof(AerialCompositeConstants) == 112, "AerialCompositeConstants must match the HLSL cbuffer layout.");

    constexpr D3D12_RESOURCE_STATES ShaderRead =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

    // Render-target views one set's passes create: equirect mips 1..N, six faces of every cube mip, the irradiance faces and six
    // faces of every multiscatter mip.
    unsigned int RenderTargetViewsPerSet(const EnvironmentMap::PersistentSkyLayout& layout)
    {
        const unsigned int equirectMips = EnvironmentMap::SourceMipLevels(layout.width, layout.height);
        return (equirectMips - 1) + 6 * layout.cubemapMipLevels + 6 + 6 * layout.multiscatterMipLevels;
    }

    // S4: the HDRI background slot at a quality (0 at 1024): its equirect's mips and its cube's faces, and the cube's mip count.
    unsigned int BackgroundCubeMipLevels(unsigned int width)
    {
        return EnvironmentMap::SourceMipLevels(width / 4, width / 4);
    }

    unsigned int BackgroundRenderTargetViews(unsigned int width, unsigned int setWidth)
    {
        if(width <= setWidth)
        {
            return 0;
        }

        return (EnvironmentMap::SourceMipLevels(width, width / 2) - 1) + 6 * BackgroundCubeMipLevels(width);
    }

    // The background cube's per-frame budget, estimated with S0.5's precompute cost model (texel-samples at its sustained rate),
    // and the sky variant's samples per texel (SkyEquirectangularToCubemap.hlsl: mip 0 copies, the terminal mip averages 2,048
    // directions, every other mip prefilters with 256).
    // Measured on the RTX 4080 (S4 hdriswitch): the slices cost about 1.8x this estimate, so 400 estimated is about 0.7 ms.
    constexpr double BackgroundCubeMicrosecondsPerFrame = 400.0;
    constexpr double SamplesPerMicrosecond = 64000.0;

    std::uint64_t BackgroundCubeSamplesPerTexel(unsigned int mip, unsigned int mipLevels)
    {
        if(mip == 0)
        {
            return 1;
        }

        return mip + 1 == mipLevels ? 2048 : 256;
    }

    // Copies `rows` RGBA16F rows of `width` texels, starting at row `firstRow` of the texels, through a staging buffer into mip 0
    // of a texture (already in COPY_DEST).
    void CopyRowsThroughStaging(ID3D12GraphicsCommandList* commandList, ID3D12Resource* staging, std::byte* mapped,
        const std::uint16_t* texels, unsigned int width, unsigned int firstRow, unsigned int rows, ID3D12Resource* destination)
    {
        const std::size_t rowBytes = std::size_t(width) * 4 * sizeof(std::uint16_t);
        std::memcpy(mapped, texels + std::size_t(firstRow) * width * 4, rowBytes * rows);

        D3D12_TEXTURE_COPY_LOCATION target{};
        target.pResource = destination;
        target.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        target.SubresourceIndex = 0;

        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = staging;
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint.Offset = 0;
        source.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        source.PlacedFootprint.Footprint.Width = width;
        source.PlacedFootprint.Footprint.Height = rows;
        source.PlacedFootprint.Footprint.Depth = 1;
        source.PlacedFootprint.Footprint.RowPitch = UINT(rowBytes);
        commandList->CopyTextureRegion(&target, 0, firstRow, 0, &source, nullptr);
    }

    std::uint64_t AllocationBytes(ID3D12Device* device, ID3D12Resource* resource)
    {
        if(!device || !resource)
        {
            return 0;
        }

        const D3D12_RESOURCE_DESC description = resource->GetDesc();
        return device->GetResourceAllocationInfo(0, 1, &description).SizeInBytes;
    }

    void CopyChannels(const std::array<float, 3>& source, float (&target)[3], double scale)
    {
        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            target[channel] = float(double(source[channel]) * scale);
        }
    }

    // Authored colors (Rec.709, picker values) in the working color space; coefficients use CopyChannels.
    void CopyColor(const std::array<float, 3>& source, float (&target)[3])
    {
        CopyChannels(source, target, 1.0);
        ColorSpace::WorkingFromAsset(target);
    }

    void CopyChannelSums(const std::array<float, 3>& first, const std::array<float, 3>& second, float (&target)[3], double scale)
    {
        for(std::size_t channel = 0; channel < 3; ++channel)
        {
            target[channel] = float((double(first[channel]) + double(second[channel])) * scale);
        }
    }

    // The direction toward the sun, from the direction its light travels; straight up for a degenerate direction.
    Vector3 DirectionToSun(const Vector3& lightDirection)
    {
        const double length = std::sqrt(double(lightDirection.x) * lightDirection.x + double(lightDirection.y) * lightDirection.y +
            double(lightDirection.z) * lightDirection.z);

        if(!(length > 0.0) || !std::isfinite(length))
        {
            return {0.0f, 1.0f, 0.0f};
        }

        return {float(-lightDirection.x / length), float(-lightDirection.y / length), float(-lightDirection.z / length)};
    }

    // The largest channel's change relative to the larger value's largest channel (0 when both are black).
    double RelativeChange(const Vector3& left, const Vector3& right)
    {
        const double scale = (std::max)({std::abs(double(left.x)), std::abs(double(left.y)), std::abs(double(left.z)),
            std::abs(double(right.x)), std::abs(double(right.y)), std::abs(double(right.z))});
        const double change = (std::max)({std::abs(double(left.x) - right.x), std::abs(double(left.y) - right.y),
            std::abs(double(left.z) - right.z)});
        return scale > 0.0 ? change / scale : 0.0;
    }

    // A custom sky revert switch set to 0.
    bool CustomSkySwitchedOff(const char* name);

    // Custom sky (large suns): the planet hides the part of a sun or moon disk below the horizon (before, the disk was drawn over
    // the ground; unnoticeable at 0.27 degrees, obvious at 5). ENGINE_SUN_DISK_GROUND=0 draws it over the ground again.
    bool DiskGroundOcclusion()
    {
        static const bool on = !CustomSkySwitchedOff("ENGINE_SUN_DISK_GROUND");
        return on;
    }

    bool CustomSkySwitchedOff(const char* name)
    {
        const char* value = std::getenv(name);
        return value && std::strcmp(value, "0") == 0;
    }

    SkyAtmosphereConstants MakeConstants(const SkyAtmosphere::BakeInputs& inputs, const EnvironmentMap::PersistentSkyLayout& layout)
    {
        const PhysicalSkySettings& sky = inputs.settings;
        // The settings store coefficients per metre; the shaders work per kilometre.
        constexpr double PerKilometre = 1000.0;

        SkyAtmosphereConstants constants{};
        constants.bottomRadius = sky.planetRadiusKm;
        constants.topRadius = float(double(sky.planetRadiusKm) + double(sky.atmosphereHeightKm));
        constants.rayleighDensityScale = float(1.0 / double(sky.rayleighScaleHeightKm));
        constants.mieDensityScale = float(1.0 / double(sky.mieScaleHeightKm));
        // Working color space CS4: the medium at the working space's wavelengths (Rec.709: the stored values).
        const SkyAtmosphereModel::Coefficients medium = SkyAtmosphereModel::WorkingCoefficients(sky);
        CopyChannels(medium.rayleighScattering, constants.rayleighScattering, PerKilometre);
        CopyChannelSums(medium.rayleighScattering, medium.rayleighAbsorption, constants.rayleighExtinction, PerKilometre);
        CopyChannels(medium.mieScattering, constants.mieScattering, PerKilometre);
        CopyChannelSums(medium.mieScattering, medium.mieAbsorption, constants.mieExtinction, PerKilometre);
        CopyChannels(medium.ozoneAbsorption, constants.ozoneAbsorption, PerKilometre);
        constants.miePhaseG = sky.mieAnisotropy;
        // HDRP's tent: it starts at the minimum altitude and peaks at half the layer width.
        constants.ozoneHalfWidth = 0.5f * sky.ozoneLayerWidthKm;
        constants.ozoneCenter = sky.ozoneMinimumAltitudeKm + constants.ozoneHalfWidth;
        constants.multipleScatteringFactor = sky.multipleScattering;
        CopyColor(sky.groundAlbedo, constants.groundAlbedo);
        constants.cameraAltitude = float(inputs.cameraAltitudeMeters / 1000.0);
        constants.skyLuminanceFactor = float(PhysicalSkyLuminanceFactor(sky));

        const Vector3 toSun = DirectionToSun(inputs.sunDirection);
        constants.directionToSun[0] = toSun.x;
        constants.directionToSun[1] = toSun.y;
        constants.directionToSun[2] = toSun.z;
        constants.sunIrradiance[0] = inputs.sunIrradiance.x;
        constants.sunIrradiance[1] = inputs.sunIrradiance.y;
        constants.sunIrradiance[2] = inputs.sunIrradiance.z;
        constants.showGroundBelowHorizon = sky.showGroundBelowHorizon ? 1u : 0u;
        constants.sampleBelowHorizon = sky.sampleBelowHorizon ? 1u : 0u;

        constants.transmittanceWidth = SkyAtmosphere::TransmittanceWidth;
        constants.transmittanceHeight = SkyAtmosphere::TransmittanceHeight;
        constants.multipleScatteringSize = SkyAtmosphere::MultipleScatteringSize;
        constants.environmentWidth = layout.width;
        constants.environmentHeight = layout.height;
        constants.skyViewWidth = SkyAtmosphere::SkyViewWidth;
        constants.skyViewHeight = SkyAtmosphere::SkyViewHeight;
        constants.aerialMaxDistance = SkyAtmosphere::AerialMaxDistanceKm;
        constants.aerialSlices = SkyAtmosphere::AerialSlices;
        constants.aerialInverseViewProjection = Matrix4::Identity();
        CopyColor(sky.horizonTint, constants.horizonTint);
        CopyColor(sky.zenithTint, constants.zenithTint);
        constants.colorSaturation = sky.colorSaturation;
        constants.horizonZenithShift = sky.horizonZenithShift;

        // S5: the moon and the night sky (render units at the inputs' reference exposure).
        const Vector3 toMoon = DirectionToSun(inputs.moonDirection);
        constants.directionToMoon[0] = toMoon.x;
        constants.directionToMoon[1] = toMoon.y;
        constants.directionToMoon[2] = toMoon.z;
        constants.moonIrradiance[0] = inputs.moonIrradiance.x;
        constants.moonIrradiance[1] = inputs.moonIrradiance.y;
        constants.moonIrradiance[2] = inputs.moonIrradiance.z;
        constants.moonEnabled = (inputs.moonIrradiance.x > 0.0f || inputs.moonIrradiance.y > 0.0f || inputs.moonIrradiance.z > 0.0f) ?
            1u : 0u;
        const double renderScale = Photometry::RenderScale(double(inputs.referenceEV100));
        constants.airglowRadiance = float(double(sky.airglowLuminance) * renderScale * double(sky.nightSkyIntensity));
        constants.starMeanRadiance = float(StarFieldMeanLuminance * renderScale * double(sky.nightSkyIntensity));
        constants.planetRotation = float(double(sky.planetRotationDegrees) * 3.14159265358979323846 / 180.0);
        constants.cloudEnvironmentIndex = 0xFFFFFFFFu;
        constants.cloudDiskCosine = 2.0f;

        // Custom sky SK-2 / CK6. Revert switches: ENGINE_SUN_GLOW=0 (no glow), ENGINE_SKY_DISK_AVERAGE=0 (point sun for the sky).
        static const bool glowSwitchedOff = CustomSkySwitchedOff("ENGINE_SUN_GLOW");
        static const bool averageSwitchedOff = CustomSkySwitchedOff("ENGINE_SKY_DISK_AVERAGE");
        constants.sunAngularRadius = inputs.sunAngularRadius;
        constants.sunDiskAverage = !averageSwitchedOff && inputs.sunAngularRadius > SkyAtmosphere::DiskAverageMinimumRadius ? 1u : 0u;
        constants.glowEnabled = !glowSwitchedOff && inputs.glow.Active() ? 1u : 0u;
        constants.glowRadiance[0] = inputs.glow.radiance.x;
        constants.glowRadiance[1] = inputs.glow.radiance.y;
        constants.glowRadiance[2] = inputs.glow.radiance.z;
        constants.glowRadius = inputs.glow.radius;
        constants.glowFalloff = inputs.glow.falloff;
        constants.glowTextureIndex = inputs.glow.textureIndex;
        constants.glowTextureNormalization = inputs.glow.textureNormalization;
        return constants;
    }

    void UnorderedAccessBarrier(ID3D12GraphicsCommandList* commandList, ID3D12Resource* resource)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        barrier.UAV.pResource = resource;
        commandList->ResourceBarrier(1, &barrier);
    }

    // The CDF buffers live in COMMON between bakes, as an HDRI's do (readers promote them implicitly); a bake writes them as
    // unordered access and returns them to COMMON.
    void TransitionBuffers(ID3D12GraphicsCommandList* commandList, std::initializer_list<ID3D12Resource*> buffers,
        D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        for(ID3D12Resource* buffer : buffers)
        {
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = buffer;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            barrier.Transition.StateBefore = before;
            barrier.Transition.StateAfter = after;
            commandList->ResourceBarrier(1, &barrier);
        }
    }

    unsigned int GroupCount(unsigned int size, unsigned int groupSize)
    {
        return (size + groupSize - 1) / groupSize;
    }
    // Cloud rebuild K1 (DESIGN.md §4.1): each type's weather shaping, in CloudType order from Stratus (SkyClouds.hlsli's type LUT
    // holds the height profiles):
    //   anvil         0-1, how far the coverage spreads toward the top (Cumulonimbus anvils)
    //   skew          the tops' downwind lean as a share of the layer's thickness
    //   curlStrength  the curl distortion of the detail (detail periods; wispy bases)
    //   islandWeight  0-1, how much the weather's island channel splits the coverage into separate puffs
    //   streak        the shape's stretch along the wind (cirrus streaks; 1 none)
    //   darkEdge      0-1, the dark-edge (in-scatter probability) strength (K2)
    //   weatherSwing  how far the weather map moves the coverage around the layer's own
    //   smoothDeck    0-1, how smooth and diffuse a volumetric deck of the type is (ns-look: stratus, nimbostratus, altostratus have
    //                 no cells or billows; SkyClouds.hlsli)
    struct CloudTypeShape
    {
        float anvil;
        float skew;
        float curlStrength;
        float islandWeight;
        float streak;
        float darkEdge;
        float weatherSwing;
        float smoothDeck;
    };

    constexpr CloudTypeShape CloudTypeShapes[] = {
        {0.0f, 0.0f, 0.3f, 0.0f, 1.0f, 0.3f, 0.5f, 1.0f},    // Stratus
        {0.0f, 0.05f, 0.4f, 0.25f, 1.0f, 0.6f, 0.8f, 0.0f},  // Stratocumulus
        {0.0f, 0.12f, 0.5f, 0.8f, 1.0f, 1.0f, 1.0f, 0.0f},   // Cumulus
        {1.0f, 0.35f, 0.5f, 0.5f, 1.0f, 0.8f, 0.8f, 0.0f},   // Cumulonimbus
        {0.0f, 0.0f, 0.3f, 0.35f, 1.0f, 0.5f, 0.9f, 0.0f},   // Altocumulus
        {0.0f, 0.0f, 0.8f, 0.0f, 4.0f, 0.2f, 1.0f, 0.0f},    // Cirrus
        // Ten types (2026-12-16): Nimbostratus and Altostratus smooth and uniform, Cirrostratus a long-streaked veil, Cirrocumulus
        // islands of tiny cells.
        {0.0f, 0.0f, 0.2f, 0.0f, 1.0f, 0.3f, 0.4f, 1.0f},    // Nimbostratus
        {0.0f, 0.0f, 0.2f, 0.0f, 1.0f, 0.3f, 0.3f, 1.0f},    // Altostratus
        {0.0f, 0.0f, 0.3f, 0.0f, 2.0f, 0.1f, 0.3f, 0.0f},    // Cirrostratus
        {0.0f, 0.0f, 0.3f, 0.2f, 1.0f, 0.3f, 0.9f, 0.0f}};   // Cirrocumulus

    static_assert(std::size(CloudTypeShapes) == static_cast<std::size_t>(LastCloudType),
        "CloudTypeShapes has one entry per cloud type.");

    // K2: the integral over the sphere of max(w HG(gF), (1 - w) HG(gB)) (each lobe integrates to 1, so this is at most 1).
    double MaxLobePhaseIntegral(float forward, float backward, float blend)
    {
        const auto henyeyGreenstein = [](double g, double cosine)
        {
            const double g2 = g * g;
            return (1.0 - g2) / (4.0 * 3.14159265358979323846 * std::pow((std::max)(1.0 + g2 - 2.0 * g * cosine, 1.0e-4), 1.5));
        };
        constexpr int Steps = 2048;
        double sum = 0.0;

        for(int index = 0; index < Steps; ++index)
        {
            const double cosine = -1.0 + (double(index) + 0.5) * 2.0 / double(Steps);
            sum += (std::max)(double(blend) * henyeyGreenstein(forward, cosine),
                (1.0 - double(blend)) * henyeyGreenstein(backward, cosine));
        }

        // dOmega = 2 pi d(cos theta).
        return (std::max)(sum * 2.0 / double(Steps) * 2.0 * 3.14159265358979323846, 1.0e-3);
    }

    // K2: a pass's view of the light volume (deduced type: SkyAtmosphere::CloudLightVolume).
    template<typename LightVolume>
    void FillLightVolume(SkyCloudConstants& constants, const LightVolume& volume, double extentKm, unsigned int size,
        unsigned int slices)
    {
        constants.lightVolumeIndex = volume.srv;
        constants.lightVolumeOutputIndex = volume.uav;
        constants.lightVolumeOrigin[0] = float(volume.originXKm);
        constants.lightVolumeOrigin[1] = float(volume.originZKm);
        constants.lightVolumeExtent = float(extentKm);
        constants.lightVolumeBottom = volume.bottomKm;
        constants.lightVolumeHeight = volume.topKm - volume.bottomKm;
        constants.lightVolumeSize = size;
        constants.lightVolumeSlices = slices;
        // Diagnostics: ENGINE_DIAG_CLOUDS_NO_LIGHT_VOLUME=1 lights every pass with the light march.
        static const bool noVolume = std::getenv("ENGINE_DIAG_CLOUDS_NO_LIGHT_VOLUME") != nullptr;
        constants.lightVolumeValid = volume.valid && !noVolume ? 1u : 0u;
    }

    // log2 of the Look G cumulus size factor (MakeCloudConstants) of a depth and cover.
    float CumulusSizeLog2(double depthKm, double cover)
    {
        return float(std::log2(std::clamp(depthKm / 2.5, 0.25, 4.0)) + 3.0 * (cover - 0.45));
    }

    // The clouds' constants for a sky at a time and camera (world metres); the passes' indices are the caller's.
    SkyCloudConstants MakeCloudConstants(const PhysicalSkySettings& sky, double timeSeconds, double cameraX, double cameraZ,
        const SkyAtmosphere::WeatherBinding& weather = {})
    {
        SkyCloudConstants constants{};
        constants.layerCount = static_cast<std::uint32_t>((std::min)(sky.cloudLayers.size(), PhysicalSkySettings::MaximumCloudLayers));
        constants.cameraWorldKm[0] = float(cameraX / 1000.0);
        constants.cameraWorldKm[1] = float(cameraZ / 1000.0);
        constants.inverseViewProjection = Matrix4::Identity();
        constants.previousViewProjection = Matrix4::Identity();
        constants.historyScale = 1.0f;
        constants.seaLevel = sky.seaLevelMeters;

        for(std::uint32_t index = 0; index < constants.layerCount; ++index)
        {
            const CloudLayerSettings& layer = sky.cloudLayers[index];
            SkyCloudLayerConstants& target = constants.layers[index];
            // Ten types (Josh 20:22Z: altocumulus volumetric, a sheet on Low): the Low tier draws a volumetric altocumulus as a 2D sheet
            // at its middle.
            const bool lowAltocumulus = layer.kind == CloudLayerKind::Volumetric && ResolveCloudType(layer) == CloudType::Altocumulus &&
                EffectiveCloudQuality(sky.cloudQuality) == CloudQuality::Low;
            const bool sheet = layer.kind == CloudLayerKind::Layer || lowAltocumulus;
            const double sheetLiftKm = lowAltocumulus ? 0.5 * double(layer.thicknessKm) : 0.0;
            target.bottomRadius = float(double(sky.planetRadiusKm) + double(layer.altitudeKm) + sheetLiftKm);
            target.topRadius = float(double(sky.planetRadiusKm) + double(layer.altitudeKm) + sheetLiftKm +
                (sheet ? 0.0 : double(layer.thicknessKm)));
            target.coverage = layer.coverage;
            // A Low-tier altocumulus sheet's optical depth: a tenth of the shell's full-density depth (its cells are eroded and
            // mostly far below full density; the 0.6 km 60 /km preset gives 3.6, the sheet preset's is 2.5).
            target.density = lowAltocumulus ? float(double(layer.density) * double(layer.thicknessKm) * 0.1) : layer.density;
            target.shapeFrequency = 1.0f / layer.shapeScaleKm;
            target.detailFrequency = 1.0f / layer.detailScaleKm;
            target.erosion = layer.erosion;
            target.shapeFactor = layer.shapeFactor;
            CopyColor(layer.albedo, target.albedo);
            target.multipleScattering = layer.multipleScattering;
            target.phaseForward = layer.phaseForward;
            target.phaseBackward = layer.phaseBackward;
            target.phaseBlend = layer.phaseBlend;
            target.ambientStrength = layer.ambientStrength;
            // The noise moves with the wind: the pattern at x at time t is the pattern at x - v t at time 0 (km).
            const double angle = double(layer.windDirectionDegrees) * 3.14159265358979323846 / 180.0;
            const double travelled = double(layer.windSpeedMetersPerSecond) * timeSeconds / 1000.0;
            target.windOffset[0] = float(-travelled * std::cos(angle));
            target.windOffset[1] = float(-travelled * std::sin(angle));
            target.kind = sheet ? 0u : 1u;
            target.castShadows = layer.castShadows ? 1u : 0u;
            // Cloud rebuild K1: the wind and the type's shaping (CloudTypeShapes; the LUT row is the type's index less Automatic).
            target.windDirection[0] = float(std::cos(angle));
            target.windDirection[1] = float(std::sin(angle));
            target.windSpeed = float(double(layer.windSpeedMetersPerSecond) / 1000.0);
            const CloudType type = ResolveCloudType(layer);
            const CloudTypeShape& shape = CloudTypeShapes[static_cast<std::size_t>(type) - 1];
            target.typeRow = (float(static_cast<unsigned int>(type) - 1u) + 0.5f) / 16.0f;
            target.speciesVariety = (CloudSpeciesApplies(type, layer.species) ? static_cast<std::uint32_t>(layer.species) : 0u) |
                ((CloudVarietyApplies(type, layer.variety) ? static_cast<std::uint32_t>(layer.variety) : 0u) << 8u);
            // ns-look: the type's smooth deck in bits 24-31 (x/255); fractus and castellanus keep their torn and turreted shapes.
            const bool ragged = layer.species == CloudSpecies::Fractus || layer.species == CloudSpecies::Castellanus;
            target.speciesVariety |= static_cast<std::uint32_t>(std::lround((sheet || ragged ? 0.0f : shape.smoothDeck) * 255.0f)) << 24u;
            // Reference look G (Josh 23:40Z): cumulus sizes follow the convection, not only the hand-set scale. Cell spacing grows
            // with the convective layer's depth (the layer's thickness: cloud base at the lifting condensation level, top at the
            // inversion) and the cover merges cells into larger heaps (low cover: separate small cells; higher cover: percolating,
            // merged clusters). The layer's shape scale is the size at the reference state, a 2.5 km deep layer at 0.45 cover (the
            // default layer, First File-backed Scene); around it the scale goes as depth / 2.5 km x 2^(3 (cover - 0.45)):
            // 0.55x at 0.17 cover, 0.74x at 0.3, 1.35x at 0.6 (S-20's simulated atmosphere can feed depth and cover per region later).
            if(type == CloudType::Cumulus && !sheet)
            {
                const double depthFactor = std::clamp(double(layer.thicknessKm) / 2.5, 0.25, 4.0);
                target.shapeFrequency /= float(depthFactor * std::exp2(3.0 * (double(layer.coverage) - 0.45)));
                // Ten types T3: the cumulus species' sizes: humilis 0.6x (small fair-weather cells), congestus 1.3x (big heaps);
                // the shader narrows their heights (the regional size field).
                const double speciesSize = layer.species == CloudSpecies::Humilis ? 0.6 : layer.species == CloudSpecies::Congestus ? 1.3 :
                    1.0;
                target.shapeFrequency /= float(speciesSize);
            }
            target.anvil = shape.anvil;
            // The lean grows with the layer's thickness (km over the whole layer).
            target.skew = shape.skew * (sheet ? 0.0f : layer.thicknessKm);
            target.curlStrength = shape.curlStrength;
            target.islandWeight = shape.islandWeight;
            target.streak = shape.streak;
            target.darkEdge = shape.darkEdge;
            target.weatherSwing = shape.weatherSwing;
            // K2: the phase is the larger of the two weighted Henyey-Greenstein lobes, kept normalized.
            target.phaseNormalization = float(1.0 / MaxLobePhaseIntegral(layer.phaseForward, layer.phaseBackward, layer.phaseBlend));
            target.fieldLayer = NoFieldLayer;
            target.fieldEnvelopeSize = CumulusSizeLog2(layer.thicknessKm, layer.coverage);

            // Stormy look (Josh 22:41Z, "sitting under a glass ceiling": every stratocumulus cell topped out at the layer's top). A
            // volumetric stratocumulus deck's shell gets headroom above its nominal top (half its thickness, at most 0.5 km, clear of
            // the next layer and the atmosphere), so cells can bulge above it; the shader reads the nominal top as a fraction of the
            // shell (bits 16-23 of speciesVariety, x/255).
            if(!sheet && (type == CloudType::Nimbostratus || (type == CloudType::Stratocumulus && layer.species != CloudSpecies::Castellanus)) &&
                layer.thicknessKm > 0.0f)
            {
                const double topKm = double(layer.altitudeKm) + double(layer.thicknessKm);
                double roomKm = double(sky.atmosphereHeightKm) - 0.1 - topKm;

                // (With overlapping layers marched together the next layer may share the headroom.)
                if(!g_cloudOverlap && index + 1 < constants.layerCount)
                {
                    roomKm = (std::min)(roomKm, double(sky.cloudLayers[index + 1].altitudeKm) - 0.05 - topKm);
                }

                const double headroomKm = std::clamp((std::min)(0.5 * double(layer.thicknessKm), 0.5), 0.0, (std::max)(roomKm, 0.0));

                if(headroomKm > 0.01)
                {
                    const double nominal = double(layer.thicknessKm) / (double(layer.thicknessKm) + headroomKm);
                    target.topRadius = float(double(target.topRadius) + headroomKm);
                    target.speciesVariety |= static_cast<std::uint32_t>(std::clamp(std::lround(nominal * 255.0), 1L, 255L)) << 16u;
                }
            }
        }

        // Atmosphere S-20: the weather frame applies only while its layers are the sky's (the Engine substituted them; between an
        // envelope change and the rebuild publishing it the layers differ, and the clouds draw from their own values meanwhile). Its
        // wind drift is integrated on the weather clock (a changing wind never jumps the pattern), and its field drives the layers'
        // columns once the atlases hold both of its states.
        const Weather::RenderFrame* weatherFrame = weather.frame;
        const bool weatherMatches = weatherFrame && weatherFrame->layers.size() == constants.layerCount &&
            std::equal(weatherFrame->layers.begin(), weatherFrame->layers.end(), sky.cloudLayers.begin());

        if(weatherMatches)
        {
            const bool field = weather.ready && weatherFrame->fieldActive && weatherFrame->older && weatherFrame->newer;

            for(std::uint32_t index = 0; index < constants.layerCount; ++index)
            {
                SkyCloudLayerConstants& target = constants.layers[index];
                // The layers' own formula (above) with the frame's wind and drift base.
                const double angle = double(weatherFrame->windDirectionDegrees[index]) * 3.14159265358979323846 / 180.0;
                const double travelled = double(weatherFrame->windSpeedMetersPerSecond[index]) * timeSeconds / 1000.0;
                target.windOffset[0] = float(weatherFrame->windBaseKm[index][0] - travelled * std::cos(angle));
                target.windOffset[1] = float(weatherFrame->windBaseKm[index][1] - travelled * std::sin(angle));
                target.windDirection[0] = float(std::cos(angle));
                target.windDirection[1] = float(std::sin(angle));
                target.windSpeed = float(double(weatherFrame->windSpeedMetersPerSecond[index]) / 1000.0);

                if(field)
                {
                    target.fieldLayer = index;
                    target.fieldForm = weatherFrame->formDriven[index] ? 1u : 0u;
                }
            }

            if(field)
            {
                const auto bindGrid = [](const Weather::GpuGrid& grid, float (&origin)[2], float& cell, std::uint32_t& size)
                {
                    origin[0] = grid.originXKm;
                    origin[1] = grid.originZKm;
                    cell = grid.cellKm;
                    size = grid.width;
                };

                const Weather::GpuState& newer = *weatherFrame->newer;
                constants.fieldLocalIndex = weather.localIndex;
                constants.fieldRegionalIndex = weather.regionalIndex;
                constants.fieldOlderState = weather.olderSlot;
                constants.fieldNewerState = weather.newerSlot;
                const Weather::GpuState& older = *weatherFrame->older;
                bindGrid(newer.local, constants.fieldLocalOrigin, constants.fieldLocalCell, constants.fieldLocalSize);
                bindGrid(newer.regional, constants.fieldRegionalOrigin, constants.fieldRegionalCell, constants.fieldRegionalSize);
                bindGrid(older.local, constants.fieldOlderLocalOrigin, constants.fieldOlderLocalCell, constants.fieldOlderLocalSize);
                bindGrid(older.regional, constants.fieldOlderRegionalOrigin, constants.fieldOlderRegionalCell,
                    constants.fieldOlderRegionalSize);
                constants.fieldBlend = std::clamp(weatherFrame->blend, 0.0f, 1.0f);
                constants.fieldActive = 1u;

                // The mean beyond the Regional grid: each state's for the shader, the two blended for the layer sizes below.
                float blendedMean[Weather::RenderLayerCount * 2][4];

                for(std::size_t layer = 0; layer < Weather::RenderLayerCount; ++layer)
                {
                    for(std::size_t part = 0; part < Weather::GpuState::PartsPerLayer; ++part)
                    {
                        for(std::size_t channel = 0; channel < 4; ++channel)
                        {
                            const float from = older.mean[layer][part][channel];
                            const float to = newer.mean[layer][part][channel];
                            constants.fieldOlderMean[layer * 2 + part][channel] = from;
                            constants.fieldMean[layer * 2 + part][channel] = to;
                            blendedMean[layer * 2 + part][channel] = from + (to - from) * constants.fieldBlend;
                        }
                    }
                }

                // Visuals pass 2: a field layer's shell is its envelope (the slot's lowest base to its highest top anywhere in the
                // field, plus slack), not its clouds' depth: a 10 km convective envelope over 1 km cumulus sized the cells 4x the
                // reference and leaned the tops by the whole envelope. The cumulus size law and the lean take the mean column's depth
                // and cover; each column's own departure from it is the shader's (fieldEnvelopeSize, the regional field's shift).
                for(std::uint32_t index = 0; index < constants.layerCount; ++index)
                {
                    const CloudLayerSettings& layer = sky.cloudLayers[index];
                    SkyCloudLayerConstants& target = constants.layers[index];

                    if(layer.kind == CloudLayerKind::Layer)
                    {
                        continue;
                    }

                    const float* mean = blendedMean[index * 2];
                    const double meanDepth = std::clamp(double(mean[1]), 0.1, double(layer.thicknessKm));
                    const double meanCover = std::clamp(double(mean[2]), 0.0, 1.0);
                    const CloudType type = ResolveCloudType(layer);
                    target.skew = CloudTypeShapes[static_cast<std::size_t>(type) - 1].skew * float(meanDepth);

                    if(type == CloudType::Cumulus)
                    {
                        const double depthFactor = std::clamp(meanDepth / 2.5, 0.25, 4.0);
                        target.shapeFrequency = float(1.0 / (double(layer.shapeScaleKm) * depthFactor * std::exp2(3.0 * (meanCover - 0.45))));
                        target.fieldEnvelopeSize = CumulusSizeLog2(meanDepth, meanCover);
                    }
                }
            }
        }

        constants.timeSeconds = float(std::fmod(timeSeconds, 86400.0));
        constants.stepScale = 1.0f;
        static const bool fixedJitter = std::getenv("ENGINE_DIAG_CLOUDS_FIXED_JITTER") != nullptr;
        // Volume look: the density falloff's multiple x16 in the flags' bits 24-30 (16 = 1x ... 96 = 6x).
        const auto VolumeRampCode = []
        {
            return static_cast<unsigned int>(std::lround(GetCloudVolumeFalloff() * 16.0f)) & 127u;
        };
        // K2: ENGINE_CLOUDS_DARK_EDGES=0 turns the dark edges off (the energy gate).
        static const bool noDarkEdges = [] { const char* value = std::getenv("ENGINE_CLOUDS_DARK_EDGES"); return value && *value == '0'; }();
        // Diagnostics: ENGINE_DIAG_CLOUDS_SHADOW_MARCH=1 draws the ground shadows with the march instead of the light volume.
        static const bool shadowMarch = std::getenv("ENGINE_DIAG_CLOUDS_SHADOW_MARCH") != nullptr;
        // K3 A/B: ENGINE_CLOUDS_STEP=sqrt takes the fine step as 0.08 sqrt(distance) km on every tier. Medium's default since 2026-12-18
        // (-1.9 ms over 4 scenes); ENGINE_CLOUDS_STEP=linear keeps Medium's linear step (experiment bit 22).
        static const char* stepValue = std::getenv("ENGINE_CLOUDS_STEP");
        static const bool sqrtStep = stepValue && std::string_view(stepValue) == "sqrt";
        static const bool linearStep = stepValue && std::string_view(stepValue) == "linear";
        // Approximate pass C (2026-12-17): ENGINE_CLOUDS_FAR_SPLIT=1: Ultra/High trace clouds past 8-16 km at Medium's rate.
        // Medium parity (2026-12-17): ENGINE_CLOUDS_SPAN_RESERVE=1: a ray keeps a share of its steps for every later volumetric layer.
        // Weather clouds at Medium march 160 steps (Josh's card 23:32Z); ENGINE_CLOUDS_WEATHER_STEPS=0 keeps 112, =192 marches 192.
        static const char* weatherStepsValue = std::getenv("ENGINE_CLOUDS_WEATHER_STEPS");
        static const bool weatherSteps = !(weatherStepsValue && *weatherStepsValue == '0');
        static const bool weatherSteps192 = weatherStepsValue && std::string_view(weatherStepsValue) == "192";
        // Far-noise mip at Medium: 4x by default since 2026-12-18; ENGINE_CLOUDS_FAR_MIP=2 for 2x, =1 off.
        static const unsigned int farMipBits = [] { const char* value = std::getenv("ENGINE_CLOUDS_FAR_MIP");
            return value && *value == '1' ? 0u : (value && *value == '2' ? 1048576u : 2097152u); }();
        // Weather species (2026-12-18): ENGINE_WEATHER_SPECIES=0 turns off the sim's stratus fractus columns (bit 23).
        // Item 3 (2026-12-18): ENGINE_CLOUDS_TOWER_LOBES=0 turns off the storm towers' stacked heaps and dome crown (bit 24).
        static const bool towerLobes = [] { const char* value = std::getenv("ENGINE_CLOUDS_TOWER_LOBES"); return !(value && *value == '0'); }();
        // Item 3: ENGINE_CLOUDS_FRACTUS_SHREDS=0 turns off stratus fractus' torn shreds (bit 25).
        static const bool fractusShreds = [] { const char* value = std::getenv("ENGINE_CLOUDS_FRACTUS_SHREDS"); return !(value && *value == '0'); }();
        // Item 4: ENGINE_CLOUDS_RAIN=0 turns off the rain shafts (bit 26), ENGINE_CLOUDS_SCUD=0 the scud under storm bases (bit 27).
        static const bool rainShafts = [] { const char* value = std::getenv("ENGINE_CLOUDS_RAIN"); return !(value && *value == '0'); }();
        static const bool stormScud = [] { const char* value = std::getenv("ENGINE_CLOUDS_SCUD"); return !(value && *value == '0'); }();
        // ns-look (2026-12-18): ENGINE_CLOUDS_SMOOTH_DECKS=0 turns off the smooth nimbostratus / stratus / altostratus decks and their
        // scud (bit 28), ENGINE_CLOUDS_SMOOTH_LIGHT=0 only their cheaper near light samples (bit 29).
        static const bool smoothDecks = [] { const char* value = std::getenv("ENGINE_CLOUDS_SMOOTH_DECKS"); return !(value && *value == '0'); }();
        static const bool smoothLight = [] { const char* value = std::getenv("ENGINE_CLOUDS_SMOOTH_LIGHT"); return !(value && *value == '0'); }();
        static const bool weatherSpecies = [] { const char* value = std::getenv("ENGINE_WEATHER_SPECIES"); return !(value && *value == '0'); }();
        static const bool motionBlend = [] { const char* value = std::getenv("ENGINE_CLOUDS_MOTION_BLEND"); return !(value && *value == '0'); }();
    static const bool steepHalving = [] { const char* value = std::getenv("ENGINE_CLOUDS_STEEP_HALVING"); return value && *value == '1'; }();
    static const bool spanReserve = [] { const char* value = std::getenv("ENGINE_CLOUDS_SPAN_RESERVE"); return value && *value == '1'; }();
        // Diagnostic: ENGINE_DIAG_CLOUDS_POWDER=<0-1> overrides the scene's powder effect (A/B captures without editing scenes).
        static const float diagPowder = [] { const char* value = std::getenv("ENGINE_DIAG_CLOUDS_POWDER"); return value && *value ? static_cast<float>(std::atof(value)) : -1.0f; }();
        static const bool farSplit = [] { const char* value = std::getenv("ENGINE_CLOUDS_FAR_SPLIT"); return value && *value == '1'; }();
        constants.experimentFlags = (GetCloudCumulonimbusTowers() ? 1u : 0u) | (GetCloudStratocumulusCells() ? 2u : 0u) |
            (g_cloudDiffusionTail ? 4u : 0u) | (g_cloudMulticell ? 8u : 0u) | (g_cloudOverlap ? 16u : 0u) |
            (farSplit ? 32u : 0u) | (spanReserve ? 64u : 0u) | (steepHalving ? 128u : 0u) | (weatherSteps ? 0u : 131072u) | (motionBlend ? 0u : 262144u) | (weatherSteps192 ? 524288u : 0u) | farMipBits | (linearStep ? 4194304u : 0u) | (weatherSpecies ? 0u : 8388608u) | (towerLobes ? 0u : 16777216u) | (fractusShreds ? 0u : 33554432u) | (rainShafts ? 0u : 67108864u) | (stormScud ? 0u : 134217728u) |
            (smoothDecks ? 0u : 268435456u) | (smoothLight ? 0u : 536870912u) |
            // Powder effect: the scene's 0-1 in bits 8-15 (x255).
            (static_cast<std::uint32_t>(std::clamp(diagPowder >= 0.0f ? diagPowder : sky.cloudPowder, 0.0f, 1.0f) * 255.0f + 0.5f) << 8u) |
            (sky.cloudPowderAllDirections ? 65536u : 0u);
        constants.debugFlags = (fixedJitter ? 1u : 0u) | (noDarkEdges ? 2u : 0u) | (shadowMarch ? 4u : 0u) | (sqrtStep ? 8u : 0u) |
            (std::getenv("ENGINE_DIAG_CLOUDS_SHOW_FILL") ? 16u : 0u) |
            (std::getenv("ENGINE_DIAG_CLOUDS_NO_DEPTH_LIMIT") ? 32u : 0u) | (std::getenv("ENGINE_DIAG_CLOUDS_NO_BLEND") ? 64u : 0u) |
            (std::getenv("ENGINE_DIAG_CLOUDS_NO_WIND_REPROJECTION") ? 256u : 0u) | (CloudGrainFixOn() ? 128u : 0u) |
            (std::getenv("ENGINE_DIAG_CLOUDS_SHOW_REVEALED") ? 512u : 0u) | (std::getenv("ENGINE_DIAG_CLOUDS_NO_REVEAL") ? 1024u : 0u) |
            (std::getenv("ENGINE_DIAG_CLOUDS_NO_SELF_CLAMP") ? 2048u : 0u) |
            (std::getenv("ENGINE_DIAG_CLOUDS_NO_ESTIMATE") ? 4096u : 0u) | (GetCloudNubisErosion() ? 8192u : 0u) |
            (std::getenv("ENGINE_DIAG_CLOUDS_ESTIMATE_ALWAYS") ? 16384u : 0u) |
            (std::getenv("ENGINE_DIAG_CLOUDS_NO_FIELD_STEP_CAP") ? 32768u : 0u) |
            (std::getenv("ENGINE_DIAG_CLOUDS_OLD_FIELD_PROBE") ? 65536u : 0u) | (GetCloudVolumeLook() << 17u) | (VolumeRampCode() << 24u) |
            (GetCloudStratocumulusRelief() ? 0x80000000u : 0u);
        constants.sceneDepthIndex = 0xFFFFFFFFu;
        constants.blockSize = 4;
        constants.maxSteps = 128;
        constants.depthInverseViewProjection = Matrix4::Identity();
        return constants;
    }
}

void SkyAtmosphere::Fail(const std::string& message)
{
    m_failure = message;
    Log::Error("Physical sky unavailable: " + message);
}

bool SkyAtmosphere::CreatePipeline(ID3D12Device* device, ShaderLibrary& shaderLibrary, const char* entryPoint,
    ComputePipeline& pipeline)
{
    ShaderDescription shaderDescription{};
    shaderDescription.path = "SkyAtmosphere.hlsl";
    shaderDescription.entryPoint = entryPoint;
    shaderDescription.stage = ShaderStage::Compute;
    Shader* shader = shaderLibrary.Load(shaderDescription);

    if(!shader)
    {
        return false;
    }

    ComputePipelineDescription description{};
    description.computeShader = shader;

    RootParameterDescription constants{};
    constants.type = RootParameterType::ConstantBuffer;
    constants.shaderRegister = 0;
    constants.visibility = D3D12_SHADER_VISIBILITY_ALL;
    description.rootParameters.push_back(constants);

    // The LUT coordinates are remapped to texel centres, so a linear clamped sampler reads them exactly.
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    description.staticSamplers.push_back(sampler);

    return pipeline.Initialize(device, description);
}

bool SkyAtmosphere::Initialize(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& resourceHeap,
    const ResourceSizes& sizes)
{
    unsigned int hdriBackgroundWidth = sizes.hdriBackgroundWidth;
    const unsigned int frameCount = sizes.frameCount;
    if(m_initialized)
    {
        return true;
    }

    m_failure.clear();
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    if(!device)
    {
        Fail("no device.");
        return false;
    }

    // Stage 1: the render-target views of both sets, in a heap of their own.
    if(hdriBackgroundWidth != 1024 && hdriBackgroundWidth != 2048 && hdriBackgroundWidth != 4096)
    {
        Log::Warning("Physical sky: invalid HDRI sky quality " + std::to_string(hdriBackgroundWidth) + "; using 2048.");
        hdriBackgroundWidth = 2048;
    }

    // S4 (§4.12.5): the sets' sizes for the session.
    m_layout = EnvironmentMap::PersistentSkyLayout{};
    const bool validWidth = sizes.environmentWidth == 512 || sizes.environmentWidth == 1024 || sizes.environmentWidth == 2048;
    const bool validCube = sizes.cubeSize == 128 || sizes.cubeSize == 256 || sizes.cubeSize == 512;

    if(!validWidth || !validCube)
    {
        Log::Warning("Physical sky: invalid environment size " + std::to_string(sizes.environmentWidth) + " or cube size " +
            std::to_string(sizes.cubeSize) + "; using 1024 and 256.");
    }

    m_layout.width = validWidth ? sizes.environmentWidth : 1024u;
    m_layout.height = m_layout.width / 2;
    m_layout.cubemapSize = validCube ? sizes.cubeSize : 256u;
    m_layout.cubemapMipLevels = EnvironmentMap::SourceMipLevels(m_layout.cubemapSize, m_layout.cubemapSize);
    m_stagingSlotBytes = (std::max)(HdriStagingBytes, std::size_t(m_layout.width) * m_layout.height * 4 * sizeof(std::uint16_t));

    if(!m_rtvHeap.Initialize(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
        2 * RenderTargetViewsPerSet(m_layout) + BackgroundRenderTargetViews(hdriBackgroundWidth, m_layout.width), false))
    {
        Fail("its render-target view heap could not be created.");
        return false;
    }

    // Stage 2: the LUTs, written by unordered access and read by the bake.
    const bool lutsCreated =
        m_transmittanceLut.Initialize(device, TransmittanceWidth, TransmittanceHeight, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, ShaderRead) &&
        m_transmittanceLut.CreateSRV(device, resourceHeap) && m_transmittanceLut.CreateUAV(device, resourceHeap) &&
        m_multipleScatteringLut.Initialize(device, MultipleScatteringSize, MultipleScatteringSize, 1, 1,
            DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, ShaderRead) &&
        m_multipleScatteringLut.CreateSRV(device, resourceHeap) && m_multipleScatteringLut.CreateUAV(device, resourceHeap) &&
        m_rowWeights.InitializeUnorderedStorage(device, 2 * sizeof(std::uint32_t), m_layout.height, resourceHeap) &&
        m_aerialVolume.Initialize(device, AerialTiles * AerialSlices, 2 * AerialTiles, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, ShaderRead) &&
        m_aerialVolume.CreateSRV(device, resourceHeap) && m_aerialVolume.CreateUAV(device, resourceHeap);

    if(!lutsCreated)
    {
        Fail("its LUTs could not be created.");
        Shutdown();
        return false;
    }

    // Stage 3: the two environment sets and their precompute passes. The cube passes use the sky's sample counts (the Sky*.hlsl
    // variants of the HDRI path's shaders).
    for(EnvironmentSet& set : m_sets)
    {
        EnvironmentMap& environment = set.environment;
        const bool setCreated = environment.InitializePersistentSky(device, resourceHeap, m_layout) &&
            set.skyView.Initialize(device, SkyViewWidth, SkyViewHeight, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, ShaderRead) &&
            set.skyView.CreateSRV(device, resourceHeap) && set.skyView.CreateUAV(device, resourceHeap) &&
            set.mipPass.Initialize(device, shaderLibrary, m_rtvHeap, environment.GetSourceTexture()) &&
            set.cubemapPass.Initialize(device, shaderLibrary, m_rtvHeap, environment.GetCubemap(),
                "SkyEquirectangularToCubemap.hlsl") &&
            set.diffusePass.Initialize(device, shaderLibrary, m_rtvHeap, environment.GetDiffuseIrradiance(),
                "SkyDiffuseIrradiance.hlsl") &&
            set.multiscatterPass.Initialize(device, shaderLibrary, m_rtvHeap, environment.GetGGXMultiscatterIrradiance(),
                "SkyGGXMultiscatterIrradiance.hlsl");

        if(!setCreated)
        {
            Fail("an environment set or its precompute passes could not be created.");
            Shutdown();
            return false;
        }
    }

    // Stage 4: the bake's compute pipelines.
    const bool pipelinesCreated = CreatePipeline(device, shaderLibrary, "CSTransmittance", m_transmittancePipeline) &&
        CreatePipeline(device, shaderLibrary, "CSMultipleScattering", m_multipleScatteringPipeline) &&
        CreatePipeline(device, shaderLibrary, "CSEnvironment", m_environmentPipeline) &&
        CreatePipeline(device, shaderLibrary, "CSImportanceRows", m_importanceRowsPipeline) &&
        CreatePipeline(device, shaderLibrary, "CSImportanceMarginal", m_importanceMarginalPipeline) &&
        CreatePipeline(device, shaderLibrary, "CSSkyView", m_skyViewPipeline) &&
        CreatePipeline(device, shaderLibrary, "CSAerialPerspective", m_aerialPipeline) &&
        CreateAerialComposite(device, shaderLibrary);

    if(!pipelinesCreated)
    {
        Fail("its compute pipelines could not be created.");
        Shutdown();
        return false;
    }

    // Stage 5 (S4): the HDRI staging and background slot.
    if(!CreateHdriResources(device, shaderLibrary, resourceHeap, hdriBackgroundWidth, frameCount))
    {
        Fail("its HDRI staging or background slot could not be created.");
        Shutdown();
        return false;
    }

    // Stage 6 (S5): the clouds' volumes, maps, shadow plane, frame information buffer and pipelines.
    if(!CreateCloudResources(device, shaderLibrary, resourceHeap))
    {
        Fail("its cloud resources could not be created.");
        Shutdown();
        return false;
    }

    // Stage 7 (S5B): the irradiance cube's read-back buffer (the lighting-cut test).
    if(!CreateIrradianceReadback(device))
    {
        Fail("its irradiance read-back buffer could not be created.");
        Shutdown();
        return false;
    }

    m_initialized = true;
    Log::Info("Physical sky resources allocated for the session: two " + std::to_string(m_layout.width) + "x" +
        std::to_string(m_layout.height) + " environment sets, " + std::to_string(m_layout.cubemapSize) + " cube, LUTs " +
        std::to_string(TransmittanceWidth) + "x" + std::to_string(TransmittanceHeight) + " and " +
        std::to_string(MultipleScatteringSize) + "x" + std::to_string(MultipleScatteringSize) + ".");
    char residency[256];
    std::snprintf(residency, sizeof(residency),
        "HDRI sky quality %u: background slot %s (%.2f MiB), upload staging %zu x %.0f MiB (%.2f MiB, upload heap).",
        hdriBackgroundWidth, m_background.width ? (std::to_string(m_background.width) + "x" + std::to_string(m_background.height) +
        " equirect + " + std::to_string(m_background.cubeSize) + " cube").c_str() : "none (the sets serve it)",
        double(m_backgroundBytes) / double(1u << 20), m_hdriStaging.size(), double(m_stagingSlotBytes) / double(1u << 20),
        double(m_stagingBytes) / double(1u << 20));
    Log::Info(residency);
    return true;
}

bool SkyAtmosphere::CreateHdriResources(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& resourceHeap,
    unsigned int hdriBackgroundWidth, unsigned int frameCount)
{
    // Upload heap, one buffer per frame slot, mapped for the session (the CPU writes only a slot whose previous submission has
    // completed).
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = m_stagingSlotBytes;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    m_hdriStaging.assign((std::max)(frameCount, 1u), nullptr);
    m_hdriStagingMapped.assign(m_hdriStaging.size(), nullptr);
    m_stagingBytes = 0;

    for(std::size_t slot = 0; slot < m_hdriStaging.size(); ++slot)
    {
        const D3D12_RANGE noRead{0, 0};

        if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(&m_hdriStaging[slot]))) ||
            FAILED(m_hdriStaging[slot]->Map(0, &noRead, reinterpret_cast<void**>(&m_hdriStagingMapped[slot]))))
        {
            return false;
        }

        MemoryRegistry::TrackResource(m_hdriStaging[slot].Get(), MemoryCategory::UploadReadback);
        m_stagingBytes += AllocationBytes(device, m_hdriStaging[slot].Get());
    }

    if(hdriBackgroundWidth <= m_layout.width)
    {
        return true;
    }

    m_background.width = hdriBackgroundWidth;
    m_background.height = hdriBackgroundWidth / 2;
    m_background.cubeSize = hdriBackgroundWidth / 4;
    const bool created =
        m_background.equirect.Initialize(device, m_background.width, m_background.height, 1,
            EnvironmentMap::SourceMipLevels(m_background.width, m_background.height), DXGI_FORMAT_R16G16B16A16_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, ShaderRead) &&
        m_background.equirect.CreateSRV(device, resourceHeap) &&
        m_background.cube.Initialize(device, m_background.cubeSize, m_background.cubeSize, 6,
            BackgroundCubeMipLevels(m_background.width), DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
            ShaderRead) &&
        m_background.cube.CreateCubeSRV(device, resourceHeap) &&
        m_background.mipPass.Initialize(device, shaderLibrary, m_rtvHeap, m_background.equirect) &&
        m_background.cubemapPass.Initialize(device, shaderLibrary, m_rtvHeap, m_background.cube, "SkyEquirectangularToCubemap.hlsl");

    if(!created)
    {
        return false;
    }

    m_backgroundBytes = AllocationBytes(device, m_background.equirect.GetResource()) +
        AllocationBytes(device, m_background.cube.GetResource());
    return true;
}

void SkyAtmosphere::Shutdown()
{
    m_aerialCompositePipeline.Shutdown();
    m_aerialPipeline.Shutdown();
    m_skyViewPipeline.Shutdown();
    m_importanceMarginalPipeline.Shutdown();
    m_importanceRowsPipeline.Shutdown();
    m_environmentPipeline.Shutdown();
    m_multipleScatteringPipeline.Shutdown();
    m_transmittancePipeline.Shutdown();

    for(EnvironmentSet& set : m_sets)
    {
        set.multiscatterPass.Shutdown();
        set.diffusePass.Shutdown();
        set.cubemapPass.Shutdown();
        set.mipPass.Shutdown();
        set.skyView.Shutdown();
        set.environment.Shutdown();
    }

    // S5.
    m_cloudCompositePipeline.Shutdown();
    m_cloudReprojectPipeline.Shutdown();
    m_cloudRevealPipeline.Shutdown();
    m_cloudMotionPipeline.Shutdown();
    m_cloudTracePipeline.Shutdown();
    m_cloudTraceLeanPipeline.Shutdown();
    m_cloudTraceReferencePipeline.Shutdown();
    m_cloudTraceReferenceTried = false;
    m_cloudTraceReferenceReady = false;
    m_cloudShadowPipeline.Shutdown();
    m_cloudEnvironmentPipeline.Shutdown();
    m_cloudAmbientPipeline.Shutdown();
    m_cloudDetailPipeline.Shutdown();
    m_cloudShapePipeline.Shutdown();
    m_cloudCurlPipeline.Shutdown();
    m_cloudWeatherPipeline.Shutdown();
    m_cloudTypeLutPipeline.Shutdown();
    m_cloudLightVolumePipeline.Shutdown();
    m_cloudCamera.trace.Shutdown();
    m_cloudCamera.traceDepth.Shutdown();
    m_cloudCamera.referenceTrace.Shutdown();
    m_cloudCamera.referenceDepth.Shutdown();
    m_cloudCamera.revealed.Shutdown();
    m_cloudCamera.revealedDepth.Shutdown();
    m_cloudCamera.revealCounter.Shutdown();

    for(unsigned int index = 0; index < 2; ++index)
    {
        m_cloudCamera.history[index].Shutdown();
        m_cloudCamera.historyDepth[index].Shutdown();
    }

    m_cloudCamera.width = m_cloudCamera.height = m_cloudCamera.traceWidth = m_cloudCamera.traceHeight = 0;
    m_cloudCamera.valid = false;
    m_cloudCamera.recorded = false;
    m_frameInfo.Shutdown();
    m_frameInfoActive = false;
    m_cloudShadow.Shutdown();
    m_cloudMoonShadow.Shutdown();
    m_cloudShadowFar.Shutdown();
    m_cloudAmbient.Shutdown();
    m_shapeNoise = CloudVolume{};
    m_detailNoise = CloudVolume{};
    m_curlNoise = CloudVolume{};
    m_weatherNoise = CloudVolume{};
    m_cloudTypeLut.Shutdown();
    m_weatherFieldLocal.Shutdown();
    m_weatherFieldRegional.Shutdown();
    m_weatherFieldSlotGeneration = {};
    m_weatherFrame.reset();
    m_lightVolume = CloudLightVolume{};
    m_cloudEnvironmentSlice = 0;
    m_noiseState = 0;

    for(EnvironmentSet& set : m_sets)
    {
        set.cloudEnvironment.Shutdown();
    }

    m_background.cubemapPass.Shutdown();
    m_background.mipPass.Shutdown();
    m_background.cube.Shutdown();
    m_background.equirect.Shutdown();
    m_background.width = 0;
    m_background.height = 0;
    m_background.cubeSize = 0;
    m_background.source.reset();
    m_background.progress = {};
    m_background.recorded.reset();
    m_backgroundBytes = 0;

    for(std::size_t slot = 0; slot < m_hdriStaging.size(); ++slot)
    {
        if(m_hdriStaging[slot] && m_hdriStagingMapped[slot])
        {
            m_hdriStaging[slot]->Unmap(0, nullptr);
        }
    }

    m_hdriStaging.clear();
    m_hdriStagingMapped.clear();
    m_stagingBytes = 0;
    m_stagingRecorded = false;

    // S5B.
    m_irradianceReadback.Reset();
    m_irradianceCopyRecorded = false;
    m_irradianceCopyFence.reset();

    m_aerialVolume.Shutdown();
    m_rowWeights.Shutdown();
    m_multipleScatteringLut.Shutdown();
    m_transmittanceLut.Shutdown();
    m_rtvHeap.Shutdown();

    m_publishedSet = 1;
    m_published = false;
    m_bakeState = BakeState::Idle;
    m_stage = RebuildStage::Environment;
    m_publishedInputs.reset();
    m_pendingInputs.reset();
    m_lutAtmosphere.reset();
    m_pendingLutAtmosphere.reset();
    m_passTiming.reset();
    m_forcedBake = ForcedBake::None;
    m_initialized = false;
}

void SkyAtmosphere::EnableDiagnostics(ID3D12Device* device, std::uint64_t timestampFrequency)
{
    if(!m_initialized || !device)
    {
        return;
    }

    if(const char* forced = std::getenv("ENGINE_DIAG_SKY_FORCE_BAKE"))
    {
        m_forcedBake = std::string_view(forced) == "full" ? ForcedBake::Full : ForcedBake::Sun;
        Log::Warning(std::string("Physical sky diagnostics: a ") + (m_forcedBake == ForcedBake::Full ? "full" : "sun-only") +
            " re-bake every frame (ENGINE_DIAG_SKY_FORCE_BAKE).");
    }

    if(!std::getenv("ENGINE_DIAG_SKY_PASS_TIMING") || timestampFrequency == 0)
    {
        return;
    }

    PassTiming timing;
    D3D12_QUERY_HEAP_DESC queries{};
    queries.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    queries.Count = PassTiming::Slots * PassTiming::Stamps;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = std::uint64_t(PassTiming::Slots) * PassTiming::Stamps * sizeof(std::uint64_t);
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if(FAILED(device->CreateQueryHeap(&queries, IID_PPV_ARGS(&timing.queries))) ||
        FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&timing.readback))))
    {
        Log::Warning("Physical sky diagnostics: pass timing could not be created.");
        return;
    }

    timing.ticksPerMillisecond = double(timestampFrequency) / 1000.0;
    m_passTiming = std::move(timing);

    // S5: the clouds' per-frame passes.
    CloudTiming clouds;
    queries.Count = CloudTiming::Slots * CloudTiming::Stamps;
    buffer.Width = std::uint64_t(CloudTiming::Slots) * CloudTiming::Stamps * sizeof(std::uint64_t);

    if(SUCCEEDED(device->CreateQueryHeap(&queries, IID_PPV_ARGS(&clouds.queries))) &&
        SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            IID_PPV_ARGS(&clouds.readback))))
    {
        clouds.ticksPerMillisecond = double(timestampFrequency) / 1000.0;
        m_cloudTiming = std::move(clouds);
    }
    Log::Info("Physical sky diagnostics: pass timing on (ENGINE_DIAG_SKY_PASS_TIMING).");
}

void SkyAtmosphere::ReadPassTiming(unsigned int slot)
{
    PassTiming& timing = *m_passTiming;

    if(!timing.executed[slot])
    {
        return;
    }

    timing.executed[slot] = false;
    constexpr std::size_t SlotBytes = PassTiming::Stamps * sizeof(std::uint64_t);
    const D3D12_RANGE range{slot * SlotBytes, (slot + 1) * SlotBytes};
    void* mapped = nullptr;

    if(FAILED(timing.readback->Map(0, &range, &mapped)))
    {
        return;
    }

    std::uint64_t stamps[PassTiming::Stamps]{};
    std::memcpy(stamps, static_cast<const std::uint8_t*>(mapped) + range.Begin, SlotBytes);
    const D3D12_RANGE nothingWritten{0, 0};
    timing.readback->Unmap(0, &nothingWritten);

    std::array<double, PassTiming::Passes> passes{};

    for(unsigned int pass = 0; pass < PassTiming::Passes; ++pass)
    {
        passes[pass] = double(stamps[2 * pass + 1] - stamps[2 * pass]) / timing.ticksPerMillisecond;
    }

    timing.samples.push_back(passes);

    if(timing.samples.size() < PassTiming::SamplesPerLog)
    {
        return;
    }

    const auto median = [](std::vector<double> values)
    {
        std::sort(values.begin(), values.end());
        return values[values.size() / 2];
    };
    const auto format = [](double value)
    {
        char text[32];
        std::snprintf(text, sizeof(text), "%.3f", value);
        return std::string(text);
    };
    // Medians per pass, then of each stage's sum (one stage per frame) and of the rebuild's total.
    constexpr const char* Names[PassTiming::Passes] = {"transmittance LUT", "multiple-scattering LUT", "environment",
        "equirect mips", "CDF", "diffuse irradiance", "cube conversion alone (diagnostic)", "GGX cube (conversion + prefilter)",
        "GGX multiscatter"};
    constexpr unsigned int StageEnds[3] = {5, 8, 9};
    std::string text = "Physical sky pass timing (GPU ms, median of " + std::to_string(timing.samples.size()) + " rebuilds):";

    for(unsigned int pass = 0; pass < PassTiming::Passes; ++pass)
    {
        std::vector<double> values;

        for(const auto& sample : timing.samples)
        {
            values.push_back(sample[pass]);
        }

        text += std::string(pass == 0 ? " " : ", ") + Names[pass] + " " + format(median(values));
    }

    std::vector<double> totals;
    std::array<std::vector<double>, 3> stages;

    for(const auto& sample : timing.samples)
    {
        double total = 0.0;
        unsigned int pass = 0;

        for(unsigned int stage = 0; stage < 3; ++stage)
        {
            double sum = 0.0;

            for(; pass < StageEnds[stage]; ++pass)
            {
                sum += sample[pass];
            }

            stages[stage].push_back(sum);
            total += sum;
        }

        totals.push_back(total);
    }

    Log::Info(text + "; per frame: environment stage " + format(median(stages[0])) + ", cubes stage " + format(median(stages[1])) +
        ", multiscatter stage " + format(median(stages[2])) + "; rebuild total " + format(median(totals)));
    timing.samples.clear();
}

bool SkyAtmosphere::SameAtmosphere(const PhysicalSkySettings& left, const PhysicalSkySettings& right)
{
    return left.planetRadiusKm == right.planetRadiusKm && left.atmosphereHeightKm == right.atmosphereHeightKm &&
        left.groundAlbedo == right.groundAlbedo && left.rayleighScattering == right.rayleighScattering &&
        left.rayleighAbsorption == right.rayleighAbsorption && left.rayleighScaleHeightKm == right.rayleighScaleHeightKm &&
        left.mieScattering == right.mieScattering && left.mieAbsorption == right.mieAbsorption &&
        left.mieScaleHeightKm == right.mieScaleHeightKm && left.ozoneAbsorption == right.ozoneAbsorption &&
        left.ozoneMinimumAltitudeKm == right.ozoneMinimumAltitudeKm && left.ozoneLayerWidthKm == right.ozoneLayerWidthKm;
}

double SkyAtmosphere::RadianceChange(const BakeInputs& before, const BakeInputs& after)
{
    if(before.hdri || after.hdri)
    {
        return before.hdri && after.hdri && before.hdri->identity == after.hdri->identity ? 0.0 :
            std::numeric_limits<double>::infinity();
    }

    const auto relative = [](double left, double right)
    {
        const double scale = (std::max)(std::abs(left), std::abs(right));
        return scale > 0.0 ? std::abs(left - right) / scale : 0.0;
    };
    const auto luminance = [](const std::array<float, 3>& channels)
    {
        return ColorSpace::WorkingLuminance(channels.data());
    };
    const PhysicalSkySettings& left = before.settings;
    const PhysicalSkySettings& right = after.settings;

    // S5: adding or removing a cloud layer, or a large change of a layer's coverage or density, is a discontinuity.
    if(left.cloudLayers.size() != right.cloudLayers.size())
    {
        return std::numeric_limits<double>::infinity();
    }

    double clouds = 0.0;

    for(std::size_t index = 0; index < left.cloudLayers.size(); ++index)
    {
        const auto relativeChange = [](double a, double b)
        {
            const double scale = (std::max)(std::abs(a), std::abs(b));
            return scale > 0.0 ? std::abs(a - b) / scale : 0.0;
        };
        clouds = (std::max)({clouds, relativeChange(left.cloudLayers[index].coverage, right.cloudLayers[index].coverage),
            relativeChange(left.cloudLayers[index].density, right.cloudLayers[index].density)});
    }

    const double sunBefore = ColorSpace::WorkingLuminance(before.sunIrradiance);
    const double sunAfter = ColorSpace::WorkingLuminance(after.sunIrradiance);
    return (std::max)({relative(sunBefore, sunAfter), relative(PhysicalSkyLuminanceFactor(left), PhysicalSkyLuminanceFactor(right)),
        relative(luminance(left.rayleighScattering), luminance(right.rayleighScattering)),
        relative(luminance(left.mieScattering), luminance(right.mieScattering)),
        relative(luminance(left.mieAbsorption), luminance(right.mieAbsorption)),
        relative(luminance(left.ozoneAbsorption), luminance(right.ozoneAbsorption)),
        relative(luminance(left.groundAlbedo), luminance(right.groundAlbedo)),
        relative(left.multipleScattering, right.multipleScattering), relative(left.mieAnisotropy, right.mieAnisotropy),
        relative(left.rayleighScaleHeightKm, right.rayleighScaleHeightKm), relative(left.mieScaleHeightKm, right.mieScaleHeightKm),
        relative(double(before.referenceEV100), double(after.referenceEV100)), clouds});
}

bool SkyAtmosphere::CreateAerialComposite(ID3D12Device* device, ShaderLibrary& shaderLibrary)
{
    const Shader* vertexShader = shaderLibrary.Load({"SkyAerialPerspective.hlsl", "VSComposite", ShaderStage::Vertex});
    const Shader* pixelShader = shaderLibrary.Load({"SkyAerialPerspective.hlsl", "PSComposite", ShaderStage::Pixel});

    if(!vertexShader || !pixelShader)
    {
        return false;
    }

    // Straight-alpha "over" blending of (light / (1 - T), 1 - T): scene * T + light. No depth test: the composite reads depth.
    PipelineDescription description;
    description.vertexShader = vertexShader;
    description.pixelShader = pixelShader;
    description.renderTargets.count = 1;
    description.renderTargets.formats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    description.alphaBlend = true;
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    return m_aerialCompositePipeline.Initialize(device, description);
}

bool SkyAtmosphere::GetAirLight(double cameraAltitudeMeters, Vector3& directionToLight, float& extinction) const
{
    if(!m_published || !m_publishedInputs || m_publishedInputs->hdri)
    {
        return false;
    }

    const BakeInputs& inputs = *m_publishedInputs;
    const PhysicalSkySettings& sky = inputs.settings;
    const bool moon = inputs.moonIrradiance.x > 0.0f || inputs.moonIrradiance.y > 0.0f || inputs.moonIrradiance.z > 0.0f;
    directionToLight = DirectionToSun(inputs.sunDirection);

    if(directionToLight.y < -0.05f && moon)
    {
        directionToLight = DirectionToSun(inputs.moonDirection);
    }

    const double altitudeKm = (std::max)(cameraAltitudeMeters, 0.0) / 1000.0;
    const auto mean = [](const std::array<float, 3>& value) { return (double(value[0]) + double(value[1]) + double(value[2])) / 3.0; };
    const SkyAtmosphereModel::Coefficients medium = SkyAtmosphereModel::WorkingCoefficients(sky);
    extinction = float((mean(medium.rayleighScattering) + mean(medium.rayleighAbsorption)) * std::exp(-altitudeKm / double(sky.rayleighScaleHeightKm)) +
        (mean(medium.mieScattering) + mean(medium.mieAbsorption)) * std::exp(-altitudeKm / double(sky.mieScaleHeightKm)));
    return true;
}

bool SkyAtmosphere::RecordAerialPerspective(ID3D12GraphicsCommandList* commandList, DescriptorHeap& resourceHeap,
    UploadBuffer& uploadBuffer, RenderTarget& sceneColor, DepthBuffer& depth, const Matrix4& viewProjection,
    const Vector3& cameraPosition, double cameraAltitudeMeters, const std::function<void(bool)>& betweenParts,
    const Matrix4* compositeViewProjection, std::uint32_t hazeVisibilityIndex)
{
    if(!m_initialized || !m_published || !m_publishedInputs || m_publishedInputs->hdri || !commandList)
    {
        return false;
    }

    // The published sky seen from this frame's camera.
    BakeInputs inputs = *m_publishedInputs;
    inputs.cameraAltitudeMeters = cameraAltitudeMeters;
    SkyAtmosphereConstants constants = MakeConstants(inputs, m_layout);
    const Matrix4 inverseViewProjection = viewProjection.Inverse();
    constants.transmittanceIndex = m_transmittanceLut.GetDescriptorIndex();
    constants.multipleScatteringIndex = m_multipleScatteringLut.GetDescriptorIndex();
    constants.aerialOutputIndex = m_aerialVolume.GetUAVIndex();
    constants.aerialInverseViewProjection = inverseViewProjection;
    constants.aerialCameraPosition[0] = cameraPosition.x;
    constants.aerialCameraPosition[1] = cameraPosition.y;
    constants.aerialCameraPosition[2] = cameraPosition.z;
    const D3D12_GPU_VIRTUAL_ADDRESS volumeConstants =
        uploadBuffer.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    AerialCompositeConstants composite{};
    composite.inverseViewProjection = compositeViewProjection ? compositeViewProjection->Inverse() : inverseViewProjection;
    composite.cameraPosition[0] = cameraPosition.x;
    composite.cameraPosition[1] = cameraPosition.y;
    composite.cameraPosition[2] = cameraPosition.z;
    composite.depthIndex = depth.GetSRVIndex();
    composite.volumeIndex = m_aerialVolume.GetDescriptorIndex();
    composite.slices = AerialSlices;
    composite.tiles = AerialTiles;
    composite.maxDistance = AerialMaxDistanceKm;
    composite.hazeVisibilityIndex = hazeVisibilityIndex;
    const D3D12_GPU_VIRTUAL_ADDRESS compositeConstants =
        uploadBuffer.Allocate(&composite, sizeof(composite), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(volumeConstants == 0 || compositeConstants == 0)
    {
        Log::Error("Failed to allocate the aerial perspective's constants; it is skipped this frame.");
        return false;
    }

    // 1. The volume.
    ID3D12DescriptorHeap* heaps[] = {resourceHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, heaps);
    m_aerialVolume.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_aerialPipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, volumeConstants);
    commandList->Dispatch(GroupCount(AerialTiles, 8), GroupCount(AerialTiles, 8), 1);
    UnorderedAccessBarrier(commandList, m_aerialVolume.GetResource());
    m_aerialVolume.Transition(commandList, ShaderRead);

    if(betweenParts)
    {
        betweenParts(true);
    }

    // 2. The composite into the scene color.
    const D3D12_RESOURCE_STATES depthState = depth.GetState();
    depth.Transition(commandList, ShaderRead);
    sceneColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE colorTarget = sceneColor.GetRTV();
    commandList->OMSetRenderTargets(1, &colorTarget, FALSE, nullptr);
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, float(sceneColor.GetWidth()), float(sceneColor.GetHeight()), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, LONG(sceneColor.GetWidth()), LONG(sceneColor.GetHeight())};
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    m_aerialCompositePipeline.Bind(commandList);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->SetGraphicsRootConstantBufferView(0, compositeConstants);
    commandList->DrawInstanced(3, 1, 0, 0);
    depth.Transition(commandList, depthState);

    if(betweenParts)
    {
        betweenParts(false);
    }

    return true;
}

bool SkyAtmosphere::CreateIrradianceReadback(ID3D12Device* device)
{
    // Both sets' irradiance cubes share one description; the copy holds one set's six faces.
    ID3D12Resource* cube = m_sets[0].environment.GetDiffuseIrradiance().GetResource();

    if(!cube)
    {
        return false;
    }

    const D3D12_RESOURCE_DESC description = cube->GetDesc();
    const unsigned int mips = description.MipLevels;
    std::uint64_t total = 0;
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 6> footprints{};

    for(unsigned int face = 0; face < 6; ++face)
    {
        std::uint64_t bytes = 0;
        device->GetCopyableFootprints(&description, face * mips, 1, total, &footprints[face], nullptr, nullptr, &bytes);
        total = (footprints[face].Offset + bytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
            ~std::uint64_t(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
    }

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = total;
    buffer.Height = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
        IID_PPV_ARGS(&m_irradianceReadback))))
    {
        return false;
    }

    MemoryRegistry::TrackResource(m_irradianceReadback.Get(), MemoryCategory::UploadReadback);
    m_irradianceFootprints = footprints;
    m_irradianceFormat = description.Format;
    return true;
}

void SkyAtmosphere::RecordIrradianceCopy(ID3D12GraphicsCommandList* commandList, EnvironmentSet& set)
{
    if(!m_irradianceReadback)
    {
        return;
    }

    Texture& irradiance = set.environment.GetDiffuseIrradiance();
    const unsigned int mips = irradiance.GetResource()->GetDesc().MipLevels;
    irradiance.Transition(commandList, D3D12_RESOURCE_STATE_COPY_SOURCE);

    for(unsigned int face = 0; face < 6; ++face)
    {
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = m_irradianceReadback.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = m_irradianceFootprints[face];
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = irradiance.GetResource();
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        source.SubresourceIndex = face * mips;
        commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    }

    irradiance.Transition(commandList, ShaderRead);
    m_irradianceCopyRecorded = true;
}

std::optional<double> SkyAtmosphere::TakeIrradianceMean(std::uint64_t completedFence)
{
    if(!m_irradianceCopyFence || completedFence < *m_irradianceCopyFence || !m_irradianceReadback)
    {
        return std::nullopt;
    }

    m_irradianceCopyFence.reset();
    const auto& last = m_irradianceFootprints[5];
    const std::uint64_t end = last.Offset + std::uint64_t(last.Footprint.RowPitch) * last.Footprint.Height;
    const D3D12_RANGE range{0, static_cast<SIZE_T>(end)};
    void* mapped = nullptr;

    if(FAILED(m_irradianceReadback->Map(0, &range, &mapped)))
    {
        return std::nullopt;
    }

    const bool wide = m_irradianceFormat == DXGI_FORMAT_R32G32B32A32_FLOAT;
    double sum = 0.0;
    std::size_t count = 0;

    for(const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint : m_irradianceFootprints)
    {
        for(unsigned int row = 0; row < footprint.Footprint.Height; ++row)
        {
            const std::uint8_t* bytes = static_cast<const std::uint8_t*>(mapped) + footprint.Offset +
                std::uint64_t(row) * footprint.Footprint.RowPitch;

            for(unsigned int column = 0; column < footprint.Footprint.Width; ++column)
            {
                float rgb[3];

                for(unsigned int channel = 0; channel < 3; ++channel)
                {
                    if(wide)
                    {
                        std::memcpy(&rgb[channel], bytes + column * 16 + channel * 4, 4);
                    }
                    else
                    {
                        std::uint16_t half = 0;
                        std::memcpy(&half, bytes + column * 8 + channel * 2, 2);
                        rgb[channel] = DirectX::PackedVector::XMConvertHalfToFloat(half);
                    }
                }

                sum += ColorSpace::WorkingLuminance(rgb);
                ++count;
            }
        }
    }

    const D3D12_RANGE nothingWritten{0, 0};
    m_irradianceReadback->Unmap(0, &nothingWritten);

    if(count == 0 || !std::isfinite(sum))
    {
        return std::nullopt;
    }

    return sum / double(count);
}

void SkyAtmosphere::DropRebuild()
{
    // A dropped cloud or environment stage may or may not have written the LUTs; later stages never write them.
    if(m_stage == RebuildStage::Clouds || m_stage == RebuildStage::Environment)
    {
        m_lutAtmosphere.reset();
    }

    m_bakeState = BakeState::Idle;
    m_stage = RebuildStage::Environment;
    m_cloudEnvironmentSlice = 0;
    m_pendingInputs.reset();
    m_pendingLutAtmosphere.reset();
}

bool SkyAtmosphere::PublishSubmittedBake()
{
    m_stagingRecorded = false;

    if(m_background.recorded)
    {
        // A background slice was recorded without a confirmed submission: the slot's contents are unknown, so its build starts
        // again (readers were not using it).
        m_background.recorded.reset();
        m_background.progress = m_background.source ? BackgroundProgress{BackgroundStep::Upload} : BackgroundProgress{};
    }

    if(m_bakeState == BakeState::Recorded)
    {
        // The frame that recorded a stage never confirmed its submission (it was discarded or failed before execution).
        DropRebuild();
        return false;
    }

    if(m_bakeState != BakeState::Submitted)
    {
        return false;
    }

    // Every stage of the rebuild is on the frame queue ahead of this frame, so readers of the new set see it complete.
    m_publishedSet ^= 1u;
    m_published = true;
    ++m_generation;
    m_publishedInputs = m_pendingInputs;
    m_pendingInputs.reset();
    m_bakeState = BakeState::Idle;
    m_stage = RebuildStage::Environment;
    RestartHdriBackground();
    return true;
}

void SkyAtmosphere::RestartHdriBackground()
{
    if(m_background.width == 0 || !m_publishedInputs || !m_publishedInputs->hdri)
    {
        return;
    }

    const std::shared_ptr<const SkyHdriTexels>& hdri = m_publishedInputs->hdri;

    if(m_background.source && m_background.source->identity == hdri->identity)
    {
        return;
    }

    if(hdri->backgroundWidth != m_background.width || hdri->backgroundHeight != m_background.height ||
        hdri->background.size() != std::size_t(m_background.width) * m_background.height * 4)
    {
        Log::Warning("Physical sky: the HDRI sky has no " + std::to_string(m_background.width) + " background; the sky's " +
            std::to_string(m_layout.width) + " equirect is shown.");
        m_background.source.reset();
        m_background.progress = {};
        return;
    }

    // Readers of the previous contents were earlier frames on this queue, so the slot is rewritten from this frame on.
    m_background.source = hdri;
    m_background.progress = {BackgroundStep::Upload};
}

bool SkyAtmosphere::PublishedHdri() const noexcept
{
    return m_published && m_publishedInputs && m_publishedInputs->hdri;
}

const SkyHdriTexels* SkyAtmosphere::GetPublishedHdri() const noexcept
{
    return PublishedHdri() ? m_publishedInputs->hdri.get() : nullptr;
}

Texture* SkyAtmosphere::GetHdriBackground() noexcept
{
    const SkyHdriTexels* hdri = GetPublishedHdri();
    return hdri && m_background.source && m_background.source->identity == hdri->identity &&
        m_background.progress.step == BackgroundStep::Ready ? &m_background.equirect : nullptr;
}

Texture* SkyAtmosphere::GetHdriReflectionCube() noexcept
{
    return GetHdriBackground() ? &m_background.cube : nullptr;
}

void SkyAtmosphere::RecordHdriBackground(ID3D12GraphicsCommandList* commandList, DescriptorHeap& resourceHeap, unsigned int frameIndex)
{
    // One slice per frame, only in frames without a rebuild stage (each stays within the sky's per-frame budget).
    if(!m_initialized || !commandList || m_background.width == 0 || !m_background.source || m_stagingRecorded ||
        m_bakeState == BakeState::Recorded || m_background.recorded || m_background.progress.step == BackgroundStep::Empty ||
        m_background.progress.step == BackgroundStep::Ready || !PublishedHdri() ||
        m_publishedInputs->hdri->identity != m_background.source->identity)
    {
        return;
    }

    HdriBackground& slot = m_background;
    BackgroundProgress progress = slot.progress;
    ID3D12DescriptorHeap* heaps[] = {resourceHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, heaps);

    switch(progress.step)
    {
    case BackgroundStep::Upload:
    {
        const unsigned int rowsPerSlice = unsigned(m_stagingSlotBytes / (std::size_t(slot.width) * 4 * sizeof(std::uint16_t)));
        const unsigned int rows = (std::min)(rowsPerSlice, slot.height - progress.uploadRow);
        const std::size_t staging = frameIndex % m_hdriStaging.size();
        slot.equirect.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST, 0);
        CopyRowsThroughStaging(commandList, m_hdriStaging[staging].Get(), m_hdriStagingMapped[staging],
            slot.source->background.data(), slot.width, progress.uploadRow, rows, slot.equirect.GetResource());
        m_stagingRecorded = true;
        progress.uploadRow += rows;

        if(progress.uploadRow >= slot.height)
        {
            progress.step = BackgroundStep::Mips;
        }

        break;
    }
    case BackgroundStep::Mips:
        slot.mipPass.Execute(commandList, slot.equirect);
        slot.equirect.Transition(commandList, ShaderRead);
        progress.step = BackgroundStep::Cube;
        break;
    case BackgroundStep::Cube:
    {
        const unsigned int mipLevels = slot.cubemapPass.GetMipLevels();
        double budget = BackgroundCubeMicrosecondsPerFrame;
        // A whole mip's estimated cost (six faces).
        const auto mipCost = [&](unsigned int mip)
        {
            const double size = double((std::max)(1u, slot.cubeSize >> mip));
            return 6.0 * size * size * double(BackgroundCubeSamplesPerTexel(mip, mipLevels)) / SamplesPerMicrosecond;
        };

        while(progress.step == BackgroundStep::Cube && budget > 0.0)
        {
            // Whole mips that fit the remaining budget are drawn together, face draws overlapping (the small mips' draws are
            // latency-bound, so slicing them face by face would serialize them).
            if(progress.cubeFace == 0 && progress.cubeRow == 0)
            {
                unsigned int endMip = progress.cubeMip;
                double cost = 0.0;

                while(endMip < mipLevels && cost + mipCost(endMip) <= budget)
                {
                    cost += mipCost(endMip);
                    ++endMip;
                }

                if(endMip > progress.cubeMip)
                {
                    slot.cubemapPass.RecordMips(commandList, slot.equirect, slot.cube, progress.cubeMip, endMip);
                    budget -= cost;
                    progress.cubeMip = endMip;

                    if(progress.cubeMip == mipLevels)
                    {
                        slot.cube.Transition(commandList, ShaderRead);
                        progress.step = BackgroundStep::Ready;
                    }

                    // The remaining mips are larger than what is left of this frame's budget: they start next frame.
                    break;
                }
            }

            const unsigned int size = (std::max)(1u, slot.cubeSize >> progress.cubeMip);
            const double rowCost = double(size) * double(BackgroundCubeSamplesPerTexel(progress.cubeMip, mipLevels)) /
                SamplesPerMicrosecond;
            const unsigned int affordable = (std::max)(1u, unsigned(budget / rowCost));
            const unsigned int rowEnd = (std::min)(size, progress.cubeRow + affordable);
            slot.cubemapPass.RecordRows(commandList, slot.equirect, slot.cube, progress.cubeMip, progress.cubeFace,
                progress.cubeRow, rowEnd);
            budget -= double(rowEnd - progress.cubeRow) * rowCost;
            progress.cubeRow = rowEnd;

            if(progress.cubeRow < size)
            {
                continue;
            }

            progress.cubeRow = 0;

            if(++progress.cubeFace == 6)
            {
                progress.cubeFace = 0;

                if(++progress.cubeMip == mipLevels)
                {
                    // Complete: every subresource readable by every stage.
                    slot.cube.Transition(commandList, ShaderRead);
                    progress.step = BackgroundStep::Ready;
                }
            }
        }

        break;
    }
    case BackgroundStep::Empty:
    case BackgroundStep::Ready:
        return;
    }

    slot.recorded = progress;
}

bool SkyAtmosphere::NeedsBake(const BakeInputs& inputs) const
{
    if(!m_initialized)
    {
        return false;
    }

    if(m_bakeState == BakeState::Building)
    {
        return true;
    }

    if(m_bakeState != BakeState::Idle)
    {
        return false;
    }

    if(!m_publishedInputs || m_forcedBake != ForcedBake::None || m_updateRequested)
    {
        return true;
    }

    // S4: an HDRI sky rebuilds only when another HDRI, or the physical sky, replaces it (update modes do not apply).
    if(inputs.hdri || m_publishedInputs->hdri)
    {
        return !inputs.hdri || !m_publishedInputs->hdri || inputs.hdri->identity != m_publishedInputs->hdri->identity;
    }

    // S4 (§4.9): HDRP's update modes. On Demand rebuilds only when asked (RequestUpdate); Realtime also rebuilds every update
    // period (0: every frame), On Changed only on changes.
    switch(inputs.settings.updateMode)
    {
    case PhysicalSkyUpdateMode::OnDemand:
        return false;
    case PhysicalSkyUpdateMode::Realtime:
        if(std::chrono::duration<double>(std::chrono::steady_clock::now() - m_lastRebuildStart).count() >=
            double(inputs.settings.updatePeriodSeconds))
        {
            return true;
        }

        break;
    case PhysicalSkyUpdateMode::OnChanged:
        break;
    }

    const BakeInputs& published = *m_publishedInputs;

    if(!(inputs.settings == published.settings) || inputs.referenceEV100 != published.referenceEV100 ||
        inputs.weatherGeneration != published.weatherGeneration)
    {
        return true;
    }

    const Vector3 current = DirectionToSun(inputs.sunDirection);
    const Vector3 baked = DirectionToSun(published.sunDirection);
    const double cosine = double(current.x) * baked.x + double(current.y) * baked.y + double(current.z) * baked.z;
    constexpr double Pi = 3.14159265358979323846;
    const bool sunTurned = cosine < std::cos(SunTurnDegrees * Pi / 180.0);

    if(sunTurned || RelativeChange(inputs.sunIrradiance, published.sunIrradiance) > RelativeIrradianceChange)
    {
        return true;
    }

    // Custom sky: the sun's size (CK6) and its glow (SK-2) are baked into the environment.
    if(inputs.sunAngularRadius != published.sunAngularRadius || inputs.glow.Active() != published.glow.Active() ||
        (inputs.glow.Active() && (inputs.glow.radius != published.glow.radius || inputs.glow.falloff != published.glow.falloff ||
        inputs.glow.textureIndex != published.glow.textureIndex ||
        inputs.glow.textureNormalization != published.glow.textureNormalization ||
        RelativeChange(inputs.glow.radiance, published.glow.radiance) > RelativeIrradianceChange)))
    {
        return true;
    }

    // S5: clouds follow the wind and the camera: a rebuild once either has moved them by CloudRebuildDistanceMeters.
    if(!inputs.settings.cloudLayers.empty())
    {
        double fastest = 0.0;

        for(const CloudLayerSettings& layer : inputs.settings.cloudLayers)
        {
            fastest = (std::max)(fastest, double(layer.windSpeedMetersPerSecond));
        }

        const double drift = fastest * std::abs(inputs.cloudTimeSeconds - published.cloudTimeSeconds);
        const double moved = std::hypot(inputs.cameraWorldX - published.cameraWorldX, inputs.cameraWorldZ - published.cameraWorldZ);

        if(drift > CloudRebuildDistanceMeters || moved > CloudRebuildDistanceMeters)
        {
            return true;
        }
    }

    // S5: the moon, by the sun's thresholds.
    const Vector3 moon = DirectionToSun(inputs.moonDirection);
    const Vector3 bakedMoon = DirectionToSun(published.moonDirection);
    const double moonCosine = double(moon.x) * bakedMoon.x + double(moon.y) * bakedMoon.y + double(moon.z) * bakedMoon.z;

    if(moonCosine < std::cos(SunTurnDegrees * Pi / 180.0) ||
        RelativeChange(inputs.moonIrradiance, published.moonIrradiance) > RelativeIrradianceChange)
    {
        return true;
    }

    return std::abs(inputs.cameraAltitudeMeters - published.cameraAltitudeMeters) > AltitudeChangeMeters;
}

void SkyAtmosphere::StampPass(ID3D12GraphicsCommandList* commandList, TimedPass pass, bool end) const
{
    if(m_passTiming)
    {
        const unsigned int stamp = m_passTiming->currentSlot * PassTiming::Stamps + 2 * static_cast<unsigned int>(pass) +
            (end ? 1u : 0u);
        commandList->EndQuery(m_passTiming->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, stamp);
    }
}

void SkyAtmosphere::RecordEnvironmentStage(ID3D12GraphicsCommandList* commandList, EnvironmentSet& set,
    D3D12_GPU_VIRTUAL_ADDRESS constantsAddress, bool atmosphereChanged)
{
    Texture& radiance = set.environment.GetSourceTexture();

    // [1] and [2], only when the atmosphere changed (the multiple-scattering LUT reads the transmittance LUT). S5: a rebuild with
    // clouds updates them in its cloud stage instead.
    if(atmosphereChanged)
    {
        RecordLuts(commandList, constantsAddress);
    }
    else
    {
        StampPass(commandList, TimedPass::Transmittance, false);
        StampPass(commandList, TimedPass::Transmittance, true);
        StampPass(commandList, TimedPass::MultipleScattering, false);
        StampPass(commandList, TimedPass::MultipleScattering, true);
    }

    // [3] the environment into the inactive set's equirect mip 0.
    StampPass(commandList, TimedPass::Environment, false);
    radiance.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 0);
    m_environmentPipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, constantsAddress);
    commandList->Dispatch(GroupCount(m_layout.width, 8), GroupCount(m_layout.height, 8), 1);
    UnorderedAccessBarrier(commandList, radiance.GetResource());

    // [3b] the sky-view map, the same radiance at the horizon's resolution.
    set.skyView.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_skyViewPipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, constantsAddress);
    commandList->Dispatch(GroupCount(SkyViewWidth, 8), GroupCount(SkyViewHeight, 8), 1);
    UnorderedAccessBarrier(commandList, set.skyView.GetResource());
    set.skyView.Transition(commandList, ShaderRead);
    StampPass(commandList, TimedPass::Environment, true);
    RecordMipsAndCdf(commandList, set, constantsAddress);
}

void SkyAtmosphere::RecordLuts(ID3D12GraphicsCommandList* commandList, D3D12_GPU_VIRTUAL_ADDRESS constantsAddress)
{
    StampPass(commandList, TimedPass::Transmittance, false);
    m_transmittanceLut.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_transmittancePipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, constantsAddress);
    commandList->Dispatch(GroupCount(TransmittanceWidth, 8), GroupCount(TransmittanceHeight, 8), 1);
    UnorderedAccessBarrier(commandList, m_transmittanceLut.GetResource());
    m_transmittanceLut.Transition(commandList, ShaderRead);
    StampPass(commandList, TimedPass::Transmittance, true);
    StampPass(commandList, TimedPass::MultipleScattering, false);
    m_multipleScatteringLut.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_multipleScatteringPipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, constantsAddress);
    commandList->Dispatch(MultipleScatteringSize, MultipleScatteringSize, 1);
    UnorderedAccessBarrier(commandList, m_multipleScatteringLut.GetResource());
    m_multipleScatteringLut.Transition(commandList, ShaderRead);
    StampPass(commandList, TimedPass::MultipleScattering, true);
}

SkyAtmosphere::RebuildStage SkyAtmosphere::FirstStage(const BakeInputs& inputs)
{
    return !inputs.hdri && !inputs.settings.cloudLayers.empty() ? RebuildStage::Clouds : RebuildStage::Environment;
}

void SkyAtmosphere::TransitionVolume(ID3D12GraphicsCommandList* commandList, CloudVolume& volume, D3D12_RESOURCE_STATES state)
{
    if(!volume.resource || volume.state == state)
    {
        return;
    }

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = volume.resource.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = volume.state;
    barrier.Transition.StateAfter = state;
    commandList->ResourceBarrier(1, &barrier);
    volume.state = state;
}

// S5 (§14.3): the rebuild's cloud stage: the LUTs when the atmosphere changed (the clouds are lit through them), the clear sky's
// ambient light, and the set's cloud map for the bake's camera and wind.
void SkyAtmosphere::RecordCloudStage(ID3D12GraphicsCommandList* commandList, EnvironmentSet& set, DescriptorHeap& resourceHeap,
    UploadBuffer& uploadBuffer, D3D12_GPU_VIRTUAL_ADDRESS constantsAddress, const BakeInputs& inputs, bool atmosphereChanged)
{
    (void)resourceHeap;

    if(atmosphereChanged)
    {
        RecordLuts(commandList, constantsAddress);
    }

    SkyCloudConstants clouds = MakeCloudConstants(inputs.settings, inputs.cloudTimeSeconds, inputs.cameraWorldX, inputs.cameraWorldZ,
        CurrentWeatherBinding());
    clouds.shapeNoiseIndex = m_shapeNoise.srv;
    clouds.detailNoiseIndex = m_detailNoise.srv;
    clouds.curlNoiseIndex = m_curlNoise.srv;
    clouds.weatherIndex = m_weatherNoise.srv;
    clouds.typeLutIndex = m_cloudTypeLut.GetDescriptorIndex();
    clouds.ambientIndex = m_cloudAmbient.GetUAVIndex();
    clouds.environmentOutputIndex = set.cloudEnvironment.GetUAVIndex();
    clouds.environmentOutputWidth = CloudEnvironmentWidth;
    clouds.environmentOutputHeight = CloudEnvironmentHeight;
    // K2: the light volume around the camera (the bake's camera is the frame's), and this stage's row band.
    FillLightVolume(clouds, m_lightVolume, CloudLightVolumeExtentKm, CloudLightVolumeSize, CloudLightVolumeSlices);
    const unsigned int bandRows = CloudEnvironmentHeight / CloudEnvironmentSlices;
    clouds.environmentRowStart = m_cloudEnvironmentSlice * bandRows;
    const D3D12_GPU_VIRTUAL_ADDRESS ambientAddress =
        uploadBuffer.Allocate(&clouds, sizeof(clouds), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    clouds.ambientIndex = m_cloudAmbient.GetDescriptorIndex();
    const D3D12_GPU_VIRTUAL_ADDRESS cloudAddress =
        uploadBuffer.Allocate(&clouds, sizeof(clouds), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(ambientAddress == 0 || cloudAddress == 0)
    {
        return;
    }

    // The ambient light (written through its UAV, then read through its SRV), with the first band.
    StampCloudPass(commandList, CloudPass::Stage, false);

    if(m_cloudEnvironmentSlice == 0)
    {
        m_cloudAmbient.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_cloudAmbientPipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, constantsAddress);
        commandList->SetComputeRootConstantBufferView(1, ambientAddress);
        commandList->Dispatch(2, 1, 1);
        UnorderedAccessBarrier(commandList, m_cloudAmbient.GetResource());
        m_cloudAmbient.Transition(commandList, ShaderRead);
    }

    TransitionVolume(commandList, m_shapeNoise, ShaderRead);
    TransitionVolume(commandList, m_detailNoise, ShaderRead);
    set.cloudEnvironment.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_cloudEnvironmentPipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, constantsAddress);
    commandList->SetComputeRootConstantBufferView(1, cloudAddress);
    commandList->Dispatch(GroupCount(CloudEnvironmentWidth, 8), GroupCount(bandRows, 8), 1);
    UnorderedAccessBarrier(commandList, set.cloudEnvironment.GetResource());
    set.cloudEnvironment.Transition(commandList, ShaderRead);
    StampCloudPass(commandList, CloudPass::Stage, true);
}

void SkyAtmosphere::RecordHdriEnvironmentStage(ID3D12GraphicsCommandList* commandList, EnvironmentSet& set,
    D3D12_GPU_VIRTUAL_ADDRESS constantsAddress, const SkyHdriTexels& hdri, unsigned int frameIndex)
{
    // No LUTs, environment kernel or sky-view map: the HDRI's texels replace [3] (the sky-view map is not read for an HDRI set).
    StampPass(commandList, TimedPass::Transmittance, false);
    StampPass(commandList, TimedPass::Transmittance, true);
    StampPass(commandList, TimedPass::MultipleScattering, false);
    StampPass(commandList, TimedPass::MultipleScattering, true);
    StampPass(commandList, TimedPass::Environment, false);
    Texture& radiance = set.environment.GetSourceTexture();
    const std::size_t staging = frameIndex % m_hdriStaging.size();
    radiance.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST, 0);
    CopyRowsThroughStaging(commandList, m_hdriStaging[staging].Get(), m_hdriStagingMapped[staging], hdri.texels.data(),
        m_layout.width, 0, m_layout.height, radiance.GetResource());
    m_stagingRecorded = true;
    StampPass(commandList, TimedPass::Environment, true);
    RecordMipsAndCdf(commandList, set, constantsAddress);
}

void SkyAtmosphere::RecordMipsAndCdf(ID3D12GraphicsCommandList* commandList, EnvironmentSet& set,
    D3D12_GPU_VIRTUAL_ADDRESS constantsAddress)
{
    Texture& radiance = set.environment.GetSourceTexture();

    // [5a] the equirect's mips (EnvironmentMipPass reads mip 0 as a pixel shader resource), so the CDF build and the cubes read a
    // texture whose every subresource is readable.
    StampPass(commandList, TimedPass::EquirectMips, false);
    set.mipPass.Execute(commandList, radiance);
    radiance.Transition(commandList, ShaderRead);
    StampPass(commandList, TimedPass::EquirectMips, true);

    // [4] the importance CDFs of mip 0: one group per row, then the marginal from the row totals.
    StampPass(commandList, TimedPass::Cdf, false);
    ID3D12Resource* conditional = set.environment.GetImportanceConditionalCDF().GetResource();
    ID3D12Resource* marginal = set.environment.GetImportanceMarginalCDF().GetResource();
    ID3D12Resource* rowWeights = m_rowWeights.GetResource();
    TransitionBuffers(commandList, {conditional, marginal, rowWeights}, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_importanceRowsPipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, constantsAddress);
    commandList->Dispatch(m_layout.height, 1, 1);
    UnorderedAccessBarrier(commandList, rowWeights);
    m_importanceMarginalPipeline.Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, constantsAddress);
    commandList->Dispatch(1, 1, 1);
    UnorderedAccessBarrier(commandList, conditional);
    UnorderedAccessBarrier(commandList, marginal);
    TransitionBuffers(commandList, {conditional, marginal, rowWeights}, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_COMMON);
    StampPass(commandList, TimedPass::Cdf, true);
}

void SkyAtmosphere::RecordCubesStage(ID3D12GraphicsCommandList* commandList, EnvironmentSet& set)
{
    // [5b] in PreprocessEnvironment's order. Each pass leaves its cube a pixel shader resource; readers transition what they
    // need.
    Texture& radiance = set.environment.GetSourceTexture();
    StampPass(commandList, TimedPass::Irradiance, false);
    set.diffusePass.Execute(commandList, radiance, set.environment.GetDiffuseIrradiance());
    StampPass(commandList, TimedPass::Irradiance, true);
    StampPass(commandList, TimedPass::CubeConversion, false);

    if(m_passTiming)
    {
        // Mip 0 alone (the equirect resampled to the cube), drawn again by Execute below with the same result. Execute is timed
        // whole: drawing the prefiltered mips face by face puts a barrier after every draw and serializes them.
        for(unsigned int face = 0; face < 6; ++face)
        {
            set.cubemapPass.RecordRows(commandList, radiance, set.environment.GetCubemap(), 0, face, 0, set.cubemapPass.GetSize());
        }
    }

    StampPass(commandList, TimedPass::CubeConversion, true);
    StampPass(commandList, TimedPass::GgxCube, false);
    set.cubemapPass.Execute(commandList, radiance, set.environment.GetCubemap());
    StampPass(commandList, TimedPass::GgxCube, true);
}

void SkyAtmosphere::RecordMultiscatterStage(ID3D12GraphicsCommandList* commandList, EnvironmentSet& set, Texture& brdfIntegrationLUT)
{
    StampPass(commandList, TimedPass::Multiscatter, false);
    brdfIntegrationLUT.Transition(commandList, ShaderRead);
    set.multiscatterPass.Execute(commandList, set.environment.GetSourceTexture(), brdfIntegrationLUT,
        set.environment.GetGGXMultiscatterIrradiance());
    StampPass(commandList, TimedPass::Multiscatter, true);
}

bool SkyAtmosphere::RecordBake(ID3D12GraphicsCommandList* commandList, DescriptorHeap& resourceHeap, UploadBuffer& uploadBuffer,
    Texture& brdfIntegrationLUT, const BakeInputs& inputs, unsigned int frameIndex)
{
    if(inputs.hdri && (inputs.hdri->width != m_layout.width || inputs.hdri->height != m_layout.height ||
        inputs.hdri->texels.size() != std::size_t(m_layout.width) * m_layout.height * 4))
    {
        Log::Error("Physical sky: an HDRI sky's texels do not match the sky's equirect; it is not baked.");
        return false;
    }

    if(!m_initialized || !commandList || (m_bakeState != BakeState::Idle && m_bakeState != BakeState::Building))
    {
        return false;
    }

    // A new rebuild takes this frame's inputs and, with pass timing on, the next timing slot (read first: it holds the rebuild
    // from Slots rebuilds ago).
    if(m_bakeState == BakeState::Idle)
    {
        m_pendingInputs = inputs;
        m_stage = FirstStage(inputs);
        m_cloudEnvironmentSlice = 0;
        m_updateRequested = false;
        m_lastRebuildStart = std::chrono::steady_clock::now();

        if(m_passTiming)
        {
            m_passTiming->currentSlot = m_passTiming->nextSlot;
            m_passTiming->nextSlot = (m_passTiming->currentSlot + 1) % PassTiming::Slots;
            ReadPassTiming(m_passTiming->currentSlot);
        }
    }

    const BakeInputs& rebuild = *m_pendingInputs;
    EnvironmentSet& set = m_sets[m_publishedSet ^ 1u];
    EnvironmentMap& environment = set.environment;
    Texture& radiance = environment.GetSourceTexture();
    SkyAtmosphereConstants constants = MakeConstants(rebuild, m_layout);
    constants.cloudDiskCosine = m_cloudDiskCosine;
    constants.transmittanceIndex = m_transmittanceLut.GetDescriptorIndex();
    constants.transmittanceOutputIndex = m_transmittanceLut.GetUAVIndex();
    constants.multipleScatteringIndex = m_multipleScatteringLut.GetDescriptorIndex();
    constants.multipleScatteringOutputIndex = m_multipleScatteringLut.GetUAVIndex();
    constants.environmentIndex = radiance.GetDescriptorIndex();
    constants.environmentOutputIndex = radiance.GetUAVIndex();
    constants.conditionalCdfIndex = environment.GetImportanceConditionalCDF().GetUAVDescriptorIndex();
    constants.marginalCdfIndex = environment.GetImportanceMarginalCDF().GetUAVDescriptorIndex();
    constants.rowWeightsIndex = m_rowWeights.GetUAVDescriptorIndex();
    constants.skyViewOutputIndex = set.skyView.GetUAVIndex();

    // S5: the set's cloud map, composited by CSEnvironment (a rebuild with clouds wrote it in its first stage).
    if(FirstStage(rebuild) == RebuildStage::Clouds)
    {
        constants.cloudEnvironmentIndex = set.cloudEnvironment.GetDescriptorIndex();
        constants.cloudEnvironmentWidth = CloudEnvironmentWidth;
        constants.cloudEnvironmentHeight = CloudEnvironmentHeight;
    }

    const D3D12_GPU_VIRTUAL_ADDRESS constantsAddress =
        uploadBuffer.Allocate(&constants, sizeof(constants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(constantsAddress == 0)
    {
        Log::Error("Failed to allocate the physical sky's constants; the sky rebuilds on a later frame.");
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = {resourceHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, heaps);
    // The stamps this stage writes, resolved by this stage's recording.
    unsigned int firstPass = 0;
    unsigned int endPass = 0;

    const bool lutsChanged = m_forcedBake == ForcedBake::Full || !m_lutAtmosphere || !SameAtmosphere(*m_lutAtmosphere, rebuild.settings);

    switch(m_stage)
    {
    case RebuildStage::Clouds:
        RecordCloudStage(commandList, set, resourceHeap, uploadBuffer, constantsAddress, rebuild, !rebuild.hdri && lutsChanged);
        m_pendingLutAtmosphere = !rebuild.hdri && lutsChanged ? std::optional<PhysicalSkySettings>(rebuild.settings) : m_lutAtmosphere;
        break;
    case RebuildStage::Environment:
    {
        if(rebuild.hdri)
        {
            // The LUTs keep the atmosphere they hold.
            RecordHdriEnvironmentStage(commandList, set, constantsAddress, *rebuild.hdri, frameIndex);
            m_pendingLutAtmosphere = m_lutAtmosphere;
            firstPass = static_cast<unsigned int>(TimedPass::Transmittance);
            endPass = static_cast<unsigned int>(TimedPass::Irradiance);
            break;
        }

        // A rebuild with clouds updated the LUTs in its cloud stage.
        const bool atmosphereChanged = FirstStage(rebuild) == RebuildStage::Environment && lutsChanged;
        RecordEnvironmentStage(commandList, set, constantsAddress, atmosphereChanged);
        m_pendingLutAtmosphere = atmosphereChanged ? std::optional<PhysicalSkySettings>(rebuild.settings) : m_lutAtmosphere;
        firstPass = static_cast<unsigned int>(TimedPass::Transmittance);
        endPass = static_cast<unsigned int>(TimedPass::Irradiance);
        break;
    }
    case RebuildStage::Cubes:
        RecordCubesStage(commandList, set);
        firstPass = static_cast<unsigned int>(TimedPass::Irradiance);
        endPass = static_cast<unsigned int>(TimedPass::Multiscatter);
        break;
    case RebuildStage::Multiscatter:
        RecordMultiscatterStage(commandList, set, brdfIntegrationLUT);
        RecordIrradianceCopy(commandList, set);
        firstPass = static_cast<unsigned int>(TimedPass::Multiscatter);
        endPass = static_cast<unsigned int>(TimedPass::Count);
        break;
    }

    if(m_passTiming && endPass > firstPass)
    {
        const unsigned int first = m_passTiming->currentSlot * PassTiming::Stamps + 2 * firstPass;
        commandList->ResolveQueryData(m_passTiming->queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, 2 * (endPass - firstPass),
            m_passTiming->readback.Get(), std::uint64_t(first) * sizeof(std::uint64_t));
    }

    m_bakeState = BakeState::Recorded;
    return true;
}

void SkyAtmosphere::CommitSubmission(bool executed, std::uint64_t fenceValue)
{
    m_stagingRecorded = false;

    // S5B: the irradiance copy of this frame's last stage; a lost submission drops it with its rebuild.
    if(m_irradianceCopyRecorded)
    {
        m_irradianceCopyRecorded = false;
        m_irradianceCopyFence = executed && fenceValue != 0 ? std::optional<std::uint64_t>(fenceValue) : std::nullopt;
    }

    // S4: the background slice this frame recorded. Lost: the slot's contents are unknown and its build starts again.
    if(m_background.recorded)
    {
        if(executed)
        {
            const bool completes = m_background.recorded->step == BackgroundStep::Ready;
            m_background.progress = *m_background.recorded;

            if(completes)
            {
                ++m_backgroundGeneration;
                Log::Info("Physical sky: the " + std::to_string(m_background.width) + " HDRI background is complete.");
            }
        }
        else
        {
            m_background.progress = {BackgroundStep::Upload};
        }

        m_background.recorded.reset();
    }

    // S5: the clouds' timing slot of this frame, the noise volumes and the camera clouds recorded in it.
    if(m_cloudTiming)
    {
        m_cloudTiming->executed[unsigned(m_cloudTiming->frame % CloudTiming::Slots)] = executed;
    }

    if(m_noiseState == 1)
    {
        m_noiseState = executed ? 2u : 0u;
    }

    if(m_cloudCamera.recorded)
    {
        m_cloudCamera.recorded = false;
        m_cloudCamera.valid = executed;
    }

    if(m_bakeState != BakeState::Recorded)
    {
        return;
    }

    if(!executed)
    {
        // The commands may or may not have run: the set is unknown, and so are the LUTs if this stage wrote them. The rebuild
        // starts again from stage 1 on this queue.
        DropRebuild();
        return;
    }

    switch(m_stage)
    {
    case RebuildStage::Clouds:
        m_lutAtmosphere = m_pendingLutAtmosphere;
        m_pendingLutAtmosphere.reset();
        // K2: the cloud map's row bands, one per rebuild frame, then the environment.
        m_cloudEnvironmentSlice = (m_cloudEnvironmentSlice + 1) % CloudEnvironmentSlices;
        m_stage = m_cloudEnvironmentSlice == 0 ? RebuildStage::Environment : RebuildStage::Clouds;
        m_bakeState = BakeState::Building;
        break;
    case RebuildStage::Environment:
        m_lutAtmosphere = m_pendingLutAtmosphere;
        m_pendingLutAtmosphere.reset();
        m_stage = RebuildStage::Cubes;
        m_bakeState = BakeState::Building;
        break;
    case RebuildStage::Cubes:
        m_stage = RebuildStage::Multiscatter;
        m_bakeState = BakeState::Building;
        break;
    case RebuildStage::Multiscatter:
        m_bakeState = BakeState::Submitted;

        if(m_passTiming)
        {
            m_passTiming->executed[m_passTiming->currentSlot] = true;
        }

        break;
    }
}

namespace
{
    // Open speed (2026-12-17): a cloud kernel's pipeline description. The shader is loaded here, on the calling thread (the
    // ShaderLibrary is not free-threaded); the pipeline is created through the persistent PSO cache (PipelineStateCache, keyed on
    // DXIL, root signature, adapter and driver), so a rebuilt executable with unchanged cloud shaders skips the driver's compile
    // (CSCloudTrace ~20 s, CSCloudTraceRevealed ~15 s cold), which the driver's own per-executable cache does not.
    bool DescribeCloudPipeline(ShaderLibrary& shaderLibrary, const char* entryPoint, ComputePipelineDescription& description)
    {
        ShaderDescription shaderDescription{};
        shaderDescription.path = "SkyAtmosphere.hlsl";
        shaderDescription.entryPoint = entryPoint;
        shaderDescription.stage = ShaderStage::Compute;
        Shader* shader = shaderLibrary.Load(shaderDescription);

        if(!shader)
        {
            return false;
        }

        description = {};
        description.computeShader = shader;
        description.persistentCache = true;

        for(unsigned int registerIndex = 0; registerIndex < 2; ++registerIndex)
        {
            RootParameterDescription constants{};
            constants.type = RootParameterType::ConstantBuffer;
            constants.shaderRegister = registerIndex;
            constants.visibility = D3D12_SHADER_VISIBILITY_ALL;
            description.rootParameters.push_back(constants);
        }

        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        description.staticSamplers.push_back(sampler);
        // s1: the noise volumes tile.
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sampler.ShaderRegister = 1;
        description.staticSamplers.push_back(sampler);
        return true;
    }
}

bool SkyAtmosphere::CreateCloudPipeline(ID3D12Device* device, ShaderLibrary& shaderLibrary, const char* entryPoint,
    ComputePipeline& pipeline)
{
    ComputePipelineDescription description{};
    return DescribeCloudPipeline(shaderLibrary, entryPoint, description) && pipeline.Initialize(device, description);
}

bool SkyAtmosphere::CreateCloudResources(ID3D12Device* device, ShaderLibrary& shaderLibrary, DescriptorHeap& resourceHeap)
{
    m_device = device;
    m_cloudShaderLibrary = &shaderLibrary;

    // Cloud rebuild K1: every noise has its full mip chain, each mip generated directly (CSCloud*Noise average the texel's footprint),
    // with a UAV per mip.
    const auto createVolume = [&](CloudVolume& volume, unsigned int size, bool volume3D, DXGI_FORMAT format)
    {
        unsigned int mips = 1;

        while((size >> mips) > 0)
        {
            ++mips;
        }

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = volume3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        description.Width = size;
        description.Height = size;
        description.DepthOrArraySize = static_cast<UINT16>(volume3D ? size : 1);
        description.MipLevels = static_cast<UINT16>(mips);
        description.Format = format;
        description.SampleDesc.Count = 1;
        description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        if(FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(&volume.resource))))
        {
            return false;
        }

        MemoryRegistry::TrackResource(volume.resource, MemoryCategory::MeshesTextures);
        MemoryBudget::CountCommitted(volume.resource.Get(), MemoryBudget::Category::Textures);
        volume.size = size;
        volume.volume3D = volume3D;
        volume.format = format;
        volume.state = D3D12_RESOURCE_STATE_COMMON;
        volume.srv = resourceHeap.Allocate();

        if(volume.srv == UINT_MAX)
        {
            return false;
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC view{};
        view.Format = format;
        view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

        if(volume3D)
        {
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            view.Texture3D.MipLevels = mips;
        }
        else
        {
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipLevels = mips;
        }

        device->CreateShaderResourceView(volume.resource.Get(), &view, resourceHeap.GetCPUHandle(volume.srv));
        volume.mipUavs.clear();

        for(unsigned int mip = 0; mip < mips; ++mip)
        {
            const unsigned int uav = resourceHeap.Allocate();

            if(uav == UINT_MAX)
            {
                return false;
            }

            D3D12_UNORDERED_ACCESS_VIEW_DESC access{};
            access.Format = format;

            if(volume3D)
            {
                access.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
                access.Texture3D.MipSlice = mip;
                access.Texture3D.WSize = (std::max)(size >> mip, 1u);
            }
            else
            {
                access.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                access.Texture2D.MipSlice = mip;
            }

            device->CreateUnorderedAccessView(volume.resource.Get(), nullptr, &access, resourceHeap.GetCPUHandle(uav));
            volume.mipUavs.push_back(uav);
        }

        volume.uav = volume.mipUavs.front();
        return true;
    };

    // Reference look (2026-12-13) moved these to 16 bits per channel (the erosion remap and the crisp edge magnified 8-bit steps
    // into contour bands then); the 2026-12-17 close-ups showed none at 8 bits with today's shaping.
    // Optimization pass (2026-12-17, Josh 17:32Z "8-bit on"): the shape and detail volumes at 8 bits per channel (trace 2-8% faster
    // at Ultra; backlit close-up: ~1 in 10,000 cloud pixels up to 8 of 255 levels off, not visible). ENGINE_CLOUDS_NOISE16=1 keeps
    // them at 16 bits (the 2026-12-13 Reference-look precision); ENGINE_DIAG_CLOUDS_NOISE8=0/1/2 picks 16 / detail 8 / both 8.
    static const int noise8 = []
    {
        if(const char* value = std::getenv("ENGINE_DIAG_CLOUDS_NOISE8"); value && *value)
        {
            return std::atoi(value);
        }

        const char* sixteen = std::getenv("ENGINE_CLOUDS_NOISE16");
        return sixteen && *sixteen == '1' ? 0 : 2;
    }();
    bool created = createVolume(m_shapeNoise, CloudShapeNoiseSize, true, noise8 >= 2 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_UNORM) &&
        createVolume(m_detailNoise, CloudDetailNoiseSize, true, noise8 >= 1 ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R16G16B16A16_UNORM) &&
        createVolume(m_curlNoise, CloudCurlNoiseSize, false, DXGI_FORMAT_R16G16_FLOAT) &&
        createVolume(m_weatherNoise, CloudWeatherSize, false, DXGI_FORMAT_R8G8B8A8_UNORM) &&
        m_cloudTypeLut.Initialize(device, CloudTypeLutWidth, CloudTypeLutHeight, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, ShaderRead) &&
        m_cloudTypeLut.CreateSRV(device, resourceHeap) && m_cloudTypeLut.CreateUAV(device, resourceHeap) &&
        m_cloudAmbient.Initialize(device, 2, 1, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            ShaderRead) &&
        m_cloudAmbient.CreateSRV(device, resourceHeap) && m_cloudAmbient.CreateUAV(device, resourceHeap) &&
        m_cloudShadow.Initialize(device, CloudShadowSize, CloudShadowSize, 1, 1, DXGI_FORMAT_R16_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, ShaderRead) &&
        m_cloudShadow.CreateSRV(device, resourceHeap) && m_cloudShadow.CreateUAV(device, resourceHeap) &&
        m_cloudMoonShadow.Initialize(device, CloudShadowSize, CloudShadowSize, 1, 1, DXGI_FORMAT_R16_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, ShaderRead) &&
        m_cloudMoonShadow.CreateSRV(device, resourceHeap) && m_cloudMoonShadow.CreateUAV(device, resourceHeap) &&
        m_cloudShadowFar.Initialize(device, CloudShadowFarSize, CloudShadowFarSize, 1, 1, DXGI_FORMAT_R16_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, ShaderRead) &&
        m_cloudShadowFar.CreateSRV(device, resourceHeap) && m_cloudShadowFar.CreateUAV(device, resourceHeap) &&
        // Atmosphere S-20: the Weather Field atlases (two states of every layer's two parts), written by copies only.
        m_weatherFieldLocal.Initialize(device, WeatherFieldLocalSize, WeatherFieldLocalSize * WeatherFieldSlicesPerAtlas, 1, 1,
            DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, ShaderRead) &&
        m_weatherFieldLocal.CreateSRV(device, resourceHeap) &&
        m_weatherFieldRegional.Initialize(device, WeatherFieldRegionalSize, WeatherFieldRegionalSize * WeatherFieldSlicesPerAtlas, 1, 1,
            DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, ShaderRead) &&
        m_weatherFieldRegional.CreateSRV(device, resourceHeap) &&
        m_frameInfo.InitializeStorage(device, sizeof(SkyFrameInfoData), 1, resourceHeap);

    // K2: the light volume (R16G16F: optical depth toward the sun, straight up).
    if(created)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC description{};
        description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        description.Width = CloudLightVolumeSize;
        description.Height = CloudLightVolumeSize;
        description.DepthOrArraySize = static_cast<UINT16>(CloudLightVolumeSlices);
        description.MipLevels = 1;
        description.Format = DXGI_FORMAT_R16G16_FLOAT;
        description.SampleDesc.Count = 1;
        description.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        created = SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&m_lightVolume.resource)));

        if(created)
        {
            MemoryRegistry::TrackResource(m_lightVolume.resource, MemoryCategory::MeshesTextures);
            MemoryBudget::CountCommitted(m_lightVolume.resource.Get(), MemoryBudget::Category::RenderTargets);
            m_lightVolume.state = D3D12_RESOURCE_STATE_COMMON;
            m_lightVolume.srv = resourceHeap.Allocate();
            m_lightVolume.uav = resourceHeap.Allocate();
            created = m_lightVolume.srv != UINT_MAX && m_lightVolume.uav != UINT_MAX;
        }

        if(created)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = DXGI_FORMAT_R16G16_FLOAT;
            view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            view.Texture3D.MipLevels = 1;
            device->CreateShaderResourceView(m_lightVolume.resource.Get(), &view, resourceHeap.GetCPUHandle(m_lightVolume.srv));
            D3D12_UNORDERED_ACCESS_VIEW_DESC access{};
            access.Format = DXGI_FORMAT_R16G16_FLOAT;
            access.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            access.Texture3D.WSize = CloudLightVolumeSlices;
            device->CreateUnorderedAccessView(m_lightVolume.resource.Get(), nullptr, &access,
                resourceHeap.GetCPUHandle(m_lightVolume.uav));
        }
    }

    for(EnvironmentSet& set : m_sets)
    {
        created = created && set.cloudEnvironment.Initialize(device, CloudEnvironmentWidth, CloudEnvironmentHeight, 1, 1,
            DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, ShaderRead) &&
            set.cloudEnvironment.CreateSRV(device, resourceHeap) && set.cloudEnvironment.CreateUAV(device, resourceHeap);
    }

    // The slowest first (the warm-up's threads take the entries in order).
    static constexpr const char* CloudEntryPoints[] = {"CSCloudTrace", "CSCloudTraceLean", "CSCloudTraceRevealed", "CSCloudEnvironment",
        "CSCloudLightVolume", "CSCloudShadow", "CSCloudShapeNoise", "CSCloudDetailNoise", "CSCloudCurlNoise", "CSCloudWeather",
        "CSCloudTypeLut", "CSCloudAmbient", "CSCloudReproject", "CSCloudMotion"};

    if(created)
    {
        WarmCloudShaderCache(shaderLibrary, CloudEntryPoints);
    }

    // Open speed (2026-12-17): the same pipelines, created in parallel. Their descriptions (shader loads: cache hits after the
    // warm-up) are made here on this thread; the driver compiles (D3D12 devices and PipelineStateCache are free-threaded) run on
    // worker threads, the slowest first, so a cold start costs about the slowest kernel (CSCloudTrace) instead of the sum.
    // ENGINE_CLOUDS_SERIAL_COMPILE=1 creates them one after another on this thread, as before.
    struct CloudPipelineJob
    {
        const char* entryPoint;
        ComputePipeline* pipeline;
        ComputePipelineDescription description;
        bool created = false;
    };

    CloudPipelineJob cloudPipelines[] = {{"CSCloudTrace", &m_cloudTracePipeline, {}}, {"CSCloudTraceRevealed", &m_cloudRevealPipeline, {}},
        {"CSCloudTraceLean", &m_cloudTraceLeanPipeline, {}}, {"CSCloudEnvironment", &m_cloudEnvironmentPipeline, {}},
        {"CSCloudLightVolume", &m_cloudLightVolumePipeline, {}}, {"CSCloudShadow", &m_cloudShadowPipeline, {}},
        {"CSCloudShapeNoise", &m_cloudShapePipeline, {}}, {"CSCloudDetailNoise", &m_cloudDetailPipeline, {}},
        {"CSCloudCurlNoise", &m_cloudCurlPipeline, {}}, {"CSCloudWeather", &m_cloudWeatherPipeline, {}},
        {"CSCloudTypeLut", &m_cloudTypeLutPipeline, {}}, {"CSCloudAmbient", &m_cloudAmbientPipeline, {}},
        {"CSCloudReproject", &m_cloudReprojectPipeline, {}}, {"CSCloudMotion", &m_cloudMotionPipeline, {}}};

    for(CloudPipelineJob& job : cloudPipelines)
    {
        created = created && DescribeCloudPipeline(shaderLibrary, job.entryPoint, job.description);
    }

    if(created)
    {
        std::atomic<std::size_t> nextPipeline{0};
        const auto createPipelines = [&]()
        {
            for(std::size_t index = nextPipeline++; index < std::size(cloudPipelines); index = nextPipeline++)
            {
                CloudPipelineJob& job = cloudPipelines[index];
                try
                {
                    job.created = job.pipeline->Initialize(device, job.description);
                }
                catch(...)
                {
                    job.created = false;
                }
            }
        };

        const unsigned int threadCount = std::getenv("ENGINE_CLOUDS_SERIAL_COMPILE") != nullptr ? 1u :
            static_cast<unsigned int>((std::min<std::size_t>)(std::size(cloudPipelines),
                std::clamp((std::max)(std::thread::hardware_concurrency(), 1u) / 2u, 1u, 8u)));
        std::vector<std::thread> pipelineThreads;

        for(unsigned int thread = 1; thread < threadCount; ++thread)
        {
            pipelineThreads.emplace_back(createPipelines);
        }

        createPipelines();

        for(std::thread& thread : pipelineThreads)
        {
            thread.join();
        }

        for(const CloudPipelineJob& job : cloudPipelines)
        {
            created = created && job.created;
        }
    }

    if(!created)
    {
        return false;
    }

    const Shader* vertexShader = shaderLibrary.Load({"SkyCloudComposite.hlsl", "VSComposite", ShaderStage::Vertex});
    const Shader* pixelShader = shaderLibrary.Load({"SkyCloudComposite.hlsl", "PSComposite", ShaderStage::Pixel});

    if(!vertexShader || !pixelShader)
    {
        return false;
    }

    // scene * T + light, with T itself as the destination factor (sun behind clouds, 2026-11-25: a small T keeps its value).
    PipelineDescription description;
    description.vertexShader = vertexShader;
    description.pixelShader = pixelShader;
    description.renderTargets.count = 1;
    description.renderTargets.formats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    description.transmittanceBlend = true;
    description.rootParameters.push_back({RootParameterType::ConstantBuffer, 0, 0, D3D12_SHADER_VISIBILITY_ALL});
    return m_cloudCompositePipeline.Initialize(device, description);
}

bool SkyAtmosphere::ResizeClouds(ID3D12Device* device, DescriptorHeap& resourceHeap, unsigned int outputWidth,
    unsigned int outputHeight)
{
    CloudCamera& camera = m_cloudCamera;
    const double resolution = DesiredCloudResolution();
    const unsigned int width = (std::max)(unsigned(std::ceil(double(outputWidth) * resolution)), 1u);
    const unsigned int height = (std::max)(unsigned(std::ceil(double(outputHeight) * resolution)), 1u);

    if(camera.width == width && camera.height == height && camera.outputWidth == outputWidth && camera.outputHeight == outputHeight)
    {
        return true;
    }

    camera.outputWidth = outputWidth;
    camera.outputHeight = outputHeight;
    camera.resolution = resolution;
    camera.referenceTrace.Shutdown();
    camera.referenceDepth.Shutdown();
    camera.trace.Shutdown();
    camera.traceDepth.Shutdown();
    camera.revealed.Shutdown();
    camera.revealedDepth.Shutdown();
    camera.revealCounter.Shutdown();

    for(unsigned int index = 0; index < 2; ++index)
    {
        camera.history[index].Shutdown();
        camera.historyDepth[index].Shutdown();
    }

    camera.width = camera.height = camera.traceWidth = camera.traceHeight = 0;
    camera.valid = false;

    if(!m_initialized || !device || width == 0 || height == 0)
    {
        return true;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);
    // K3: room for the 2x2 blocks of High and Ultra (Low and Medium use the top-left quarter).
    // Diagnostics: ENGINE_DIAG_CLOUDS_FULL_TRACE=1 traces every cloud pixel every frame (the reference for the reconstruction).
    static const bool fullTrace = std::getenv("ENGINE_DIAG_CLOUDS_FULL_TRACE") != nullptr;
    const unsigned int traceWidth = fullTrace ? width : (width + 1) / 2;
    const unsigned int traceHeight = fullTrace ? height : (height + 1) / 2;
    const auto target = [&](Texture& texture, unsigned int w, unsigned int h, DXGI_FORMAT format)
    {
        return texture.Initialize(device, w, h, 1, 1, format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, ShaderRead) &&
            texture.CreateSRV(device, resourceHeap) && texture.CreateUAV(device, resourceHeap);
    };
    bool created = target(camera.trace, traceWidth, traceHeight, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        target(camera.traceDepth, traceWidth, traceHeight, DXGI_FORMAT_R32_FLOAT) &&
        target(camera.revealed, width, height, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
        target(camera.revealedDepth, width, height, DXGI_FORMAT_R32_FLOAT) &&
        target(camera.revealCounter, 1, 1, DXGI_FORMAT_R32_UINT);

    for(unsigned int index = 0; index < 2; ++index)
    {
        created = created && target(camera.history[index], width, height, DXGI_FORMAT_R16G16B16A16_FLOAT) &&
            target(camera.historyDepth[index], width, height, DXGI_FORMAT_R32G32_FLOAT);
    }

    if(!created)
    {
        Log::Error("Physical sky: the camera cloud targets could not be created; clouds are not drawn on camera rays.");
        return false;
    }

    camera.width = width;
    camera.height = height;
    camera.traceWidth = traceWidth;
    camera.traceHeight = traceHeight;
    return true;
}

bool SkyAtmosphere::PublishedHasClouds() const noexcept
{
    return m_published && m_publishedInputs && !m_publishedInputs->hdri && !m_publishedInputs->settings.cloudLayers.empty();
}

double SkyAtmosphere::DesiredCloudResolution() const noexcept
{
    // Diagnostics: ENGINE_DIAG_CLOUDS_RES=<fraction of the output> sizes the camera clouds' image for every tier.
    static const double forced = []
    {
        const char* value = std::getenv("ENGINE_DIAG_CLOUDS_RES");
        return value ? std::clamp(std::atof(value), 0.25, 1.0) : 0.0;
    }();

    if(forced > 0.0)
    {
        return forced;
    }

    // Clouds pass 2: Low traces a 0.375 image (44% fewer pixels; CloudTest_Ground trace 1.58 -> 1.16 ms at a 2852x1078 output),
    // softer; Low and Medium otherwise cost about the same.
    const CloudQuality quality = m_publishedInputs ? EffectiveCloudQuality(m_publishedInputs->settings.cloudQuality) : CloudQuality::Medium;
    return quality == CloudQuality::Low ? 0.375 : 0.5;
}

bool SkyAtmosphere::CloudResolutionStale() const noexcept
{
    return m_cloudCamera.outputWidth != 0 && m_cloudCamera.resolution != DesiredCloudResolution();
}

void SkyAtmosphere::StampCloudPass(ID3D12GraphicsCommandList* commandList, CloudPass pass, bool end)
{
    if(!m_cloudTiming)
    {
        return;
    }

    CloudTiming& timing = *m_cloudTiming;
    const unsigned int slot = unsigned(timing.frame % CloudTiming::Slots);
    const unsigned int first = slot * CloudTiming::Stamps + 2 * static_cast<unsigned int>(pass);
    commandList->EndQuery(timing.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first + (end ? 1u : 0u));

    if(end)
    {
        commandList->ResolveQueryData(timing.queries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, 2, timing.readback.Get(),
            std::uint64_t(first) * sizeof(std::uint64_t));
        timing.recorded[slot] |= 1u << static_cast<unsigned int>(pass);
    }
}

SkyAtmosphere::WeatherBinding SkyAtmosphere::CurrentWeatherBinding() const
{
    WeatherBinding binding;
    binding.frame = m_weatherFrame.get();
    binding.ready = m_weatherFieldReady;
    binding.localIndex = m_weatherFieldLocal.GetDescriptorIndex();
    binding.regionalIndex = m_weatherFieldRegional.GetDescriptorIndex();
    binding.olderSlot = m_weatherOlderSlot;
    binding.newerSlot = m_weatherNewerSlot;
    return binding;
}

// The atlases hold two states, one per slot (a slot is WeatherFieldSlicesPerAtlas / 2 slices of the grid's size stacked vertically). A
// frame state whose generation no slot holds is copied into the slot the frame's other state does not use. The copies are recorded on
// the frame queue before this frame's passes, after every earlier frame's reads of the slot, so no reader sees a half-written state.
void SkyAtmosphere::UploadWeatherField(ID3D12GraphicsCommandList* commandList, UploadBuffer& uploadBuffer)
{
    m_weatherFieldReady = false;
    const Weather::RenderFrame* frame = m_weatherFrame.get();
    const bool field = frame && frame->fieldActive && frame->older && frame->newer;

    // Clouds pass 2 (Josh 18:26Z): a new pair uploads both of its states (the older one repacked) in one frame, ~3.2 MiB: the
    // frame slots keep that much overflow while the field is on instead of growing a page for it and dropping it again.
    constexpr std::size_t StateBytes = (std::size_t(WeatherFieldLocalSize) * WeatherFieldLocalSize +
        std::size_t(WeatherFieldRegionalSize) * WeatherFieldRegionalSize) * Weather::GpuState::Slices * 4 * sizeof(std::uint16_t);
    uploadBuffer.SetOverflowFloor(field ? 2 * StateBytes + 2 * D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT : 0);

    if(!field)
    {
        return;
    }

    const auto slotHolding = [&](std::uint64_t generation) -> int
    {
        for(int slot = 0; slot < 2; ++slot)
        {
            if(m_weatherFieldSlotGeneration[std::size_t(slot)] == generation && generation != 0)
            {
                return slot;
            }
        }

        return -1;
    };

    const auto copyGrid = [&](Texture& atlas, const Weather::GpuGrid& grid, unsigned int size, unsigned int slot)
    {
        if(grid.width == 0)
        {
            return true;
        }

        if(grid.width != size || grid.height != size)
        {
            return false;
        }

        const unsigned int rows = size * Weather::GpuState::Slices;
        const std::size_t rowPitch = std::size_t(size) * 4 * sizeof(std::uint16_t);
        UploadLocation location;
        const D3D12_GPU_VIRTUAL_ADDRESS address = uploadBuffer.Allocate(grid.texels.data(), grid.texels.size() * sizeof(std::uint16_t),
            D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, location);

        if(address == 0 || location.resource == nullptr)
        {
            return false;
        }

        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = location.resource;
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint.Offset = location.offset;
        source.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        source.PlacedFootprint.Footprint.Width = size;
        source.PlacedFootprint.Footprint.Height = rows;
        source.PlacedFootprint.Footprint.Depth = 1;
        source.PlacedFootprint.Footprint.RowPitch = UINT(rowPitch);
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = atlas.GetResource();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        destination.SubresourceIndex = 0;
        atlas.Transition(commandList, D3D12_RESOURCE_STATE_COPY_DEST);
        commandList->CopyTextureRegion(&destination, 0, slot * rows, 0, &source, nullptr);
        atlas.Transition(commandList, ShaderRead);
        return true;
    };

    const std::array<std::pair<const Weather::GpuState*, std::uint64_t>, 2> states{{{frame->older.get(), frame->olderGeneration},
        {frame->newer.get(), frame->newerGeneration}}};
    std::array<int, 2> slots{slotHolding(states[0].second), slotHolding(states[1].second)};

    for(std::size_t index = 0; index < states.size(); ++index)
    {
        // Both states may be one (the first state of a session): it is uploaded once.
        slots[index] = slotHolding(states[index].second);

        if(slots[index] >= 0)
        {
            continue;
        }

        // The slot the other state does not occupy.
        const int other = slots[1 - index];
        const unsigned int slot = other == 0 ? 1u : 0u;
        const Weather::GpuState& state = *states[index].first;
        // The slot is unusable until both of its grids are written.
        m_weatherFieldSlotGeneration[slot] = 0;

        if(!copyGrid(m_weatherFieldLocal, state.local, WeatherFieldLocalSize, slot) ||
            !copyGrid(m_weatherFieldRegional, state.regional, WeatherFieldRegionalSize, slot))
        {
            return;
        }

        m_weatherFieldSlotGeneration[slot] = states[index].second;
        slots[index] = int(slot);
    }

    m_weatherOlderSlot = unsigned(slots[0]);
    m_weatherNewerSlot = unsigned(slots[1]);
    m_weatherFieldReady = true;
}

void SkyAtmosphere::RecordFrame(ID3D12GraphicsCommandList* commandList, DescriptorHeap& resourceHeap, UploadBuffer& uploadBuffer,
    const FrameParameters& frame)
{
    m_frameInfoActive = false;

    if(!m_initialized || !commandList)
    {
        return;
    }

    // Sun behind clouds (2026-11-25): the cone in which the clouds' march carries on past its early-out (SkyMarchClouds), so a disk
    // behind a cloud gets the cloud's true transmittance: the larger of the sun's and the moon's disks plus 2 degrees (the cloud
    // map's texel is about 1.4 degrees; a camera-cloud block is a fraction of a degree).
    {
        constexpr double Pi = 3.14159265358979323846;
        const double radius = (std::max)(double(frame.sunAngularRadius), double(frame.moonAngularRadius)) + 2.0 * Pi / 180.0;
        m_cloudDiskCosine = float(std::cos((std::min)(radius, Pi)));
    }

    // Atmosphere S-20: the Weather Field's new states, before any pass reads the field.
    UploadWeatherField(commandList, uploadBuffer);

    // S5 timing: a new frame's slot; first read what the frame Slots frames ago measured (its submission has completed).
    if(m_cloudTiming)
    {
        CloudTiming& timing = *m_cloudTiming;
        ++timing.frame;
        const unsigned int slot = unsigned(timing.frame % CloudTiming::Slots);

        if(timing.executed[slot] && timing.recorded[slot] != 0u)
        {
            constexpr std::size_t SlotBytes = CloudTiming::Stamps * sizeof(std::uint64_t);
            const D3D12_RANGE range{slot * SlotBytes, (slot + 1) * SlotBytes};
            void* mapped = nullptr;

            if(SUCCEEDED(timing.readback->Map(0, &range, &mapped)))
            {
                std::uint64_t stamps[CloudTiming::Stamps]{};
                std::memcpy(stamps, static_cast<const std::uint8_t*>(mapped) + range.Begin, SlotBytes);
                const D3D12_RANGE nothingWritten{0, 0};
                timing.readback->Unmap(0, &nothingWritten);

                for(unsigned int pass = 0; pass < CloudTiming::Passes; ++pass)
                {
                    if(timing.recorded[slot] & (1u << pass))
                    {
                        timing.samples[pass].push_back(double(stamps[2 * pass + 1] - stamps[2 * pass]) / timing.ticksPerMillisecond);
                    }
                }
            }
        }

        timing.recorded[slot] = 0u;
        timing.executed[slot] = false;
    }

    ID3D12DescriptorHeap* heaps[] = {resourceHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, heaps);

    // The noise volumes, the curl field, the weather map and the type LUT, once (cloud rebuild K1: every mip, each generated
    // directly, so no mip waits for another).
    if(m_noiseState == 0)
    {
        const SkyAtmosphereConstants atmosphere{};
        const D3D12_GPU_VIRTUAL_ADDRESS atmosphereAddress =
            uploadBuffer.Allocate(&atmosphere, sizeof(atmosphere), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
        struct NoiseDispatch
        {
            ComputePipeline* pipeline;
            unsigned int output;
            unsigned int size;
            unsigned int mip;
            unsigned int baseSize;
            bool volume3D;
            D3D12_GPU_VIRTUAL_ADDRESS address;
        };
        std::vector<NoiseDispatch> dispatches;
        bool allocated = atmosphereAddress != 0;

        const auto addNoise = [&](ComputePipeline& pipeline, const CloudVolume& volume)
        {
            for(unsigned int mip = 0; mip < volume.mipUavs.size(); ++mip)
            {
                dispatches.push_back({&pipeline, volume.mipUavs[mip], (std::max)(volume.size >> mip, 1u), mip, volume.size,
                    volume.volume3D, 0});
            }
        };

        addNoise(m_cloudShapePipeline, m_shapeNoise);
        addNoise(m_cloudDetailPipeline, m_detailNoise);
        addNoise(m_cloudCurlPipeline, m_curlNoise);
        addNoise(m_cloudWeatherPipeline, m_weatherNoise);
        dispatches.push_back({&m_cloudTypeLutPipeline, m_cloudTypeLut.GetUAVIndex(), CloudTypeLutWidth, 0, CloudTypeLutWidth, false,
            0});

        for(NoiseDispatch& dispatch : dispatches)
        {
            SkyCloudConstants noise{};
            noise.noiseOutputIndex = dispatch.output;
            noise.noiseSize = dispatch.size;
            noise.noiseMip = dispatch.mip;
            noise.noiseBaseSize = dispatch.baseSize;
            dispatch.address = uploadBuffer.Allocate(&noise, sizeof(noise), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
            allocated = allocated && dispatch.address != 0;
        }

        if(allocated)
        {
            TransitionVolume(commandList, m_shapeNoise, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            TransitionVolume(commandList, m_detailNoise, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            TransitionVolume(commandList, m_curlNoise, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            TransitionVolume(commandList, m_weatherNoise, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            m_cloudTypeLut.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const ComputePipeline* bound = nullptr;

            for(const NoiseDispatch& dispatch : dispatches)
            {
                if(bound != dispatch.pipeline)
                {
                    dispatch.pipeline->Bind(commandList);
                    commandList->SetComputeRootConstantBufferView(0, atmosphereAddress);
                    bound = dispatch.pipeline;
                }

                commandList->SetComputeRootConstantBufferView(1, dispatch.address);

                if(dispatch.pipeline == &m_cloudTypeLutPipeline)
                {
                    commandList->Dispatch(GroupCount(CloudTypeLutWidth, 8), GroupCount(CloudTypeLutHeight, 8), 1);
                }
                else if(dispatch.volume3D)
                {
                    commandList->Dispatch(GroupCount(dispatch.size, 4), GroupCount(dispatch.size, 4), GroupCount(dispatch.size, 4));
                }
                else
                {
                    commandList->Dispatch(GroupCount(dispatch.size, 8), GroupCount(dispatch.size, 8), 1);
                }
            }

            UnorderedAccessBarrier(commandList, nullptr);
            TransitionVolume(commandList, m_shapeNoise, ShaderRead);
            TransitionVolume(commandList, m_detailNoise, ShaderRead);
            TransitionVolume(commandList, m_curlNoise, ShaderRead);
            TransitionVolume(commandList, m_weatherNoise, ShaderRead);
            m_cloudTypeLut.Transition(commandList, ShaderRead);
            m_noiseState = 1;
        }
    }

    if(!frame.active || !m_published || !m_publishedInputs || m_publishedInputs->hdri)
    {
        return;
    }

    const BakeInputs& published = *m_publishedInputs;
    const PhysicalSkySettings& sky = published.settings;
    BakeInputs current = published;
    current.cameraAltitudeMeters = frame.cameraAltitudeMeters;
    SkyAtmosphereConstants atmosphere = MakeConstants(current, m_layout);
    atmosphere.transmittanceIndex = m_transmittanceLut.GetDescriptorIndex();
    atmosphere.multipleScatteringIndex = m_multipleScatteringLut.GetDescriptorIndex();
    const bool clouds = PublishedHasClouds();
    bool shadows = false;
    const Vector3 toSun = DirectionToSun(published.sunDirection);
    const Vector3 toMoon = DirectionToSun(published.moonDirection);
    const bool moon = published.moonIrradiance.x > 0.0f || published.moonIrradiance.y > 0.0f || published.moonIrradiance.z > 0.0f;
    // S5B: the moon's shadow map is drawn while the moon lights the frame from above the kernel's horizon limit.
    bool moonShadows = false;

    for(const CloudLayerSettings& layer : sky.cloudLayers)
    {
        shadows = shadows || layer.castShadows;
    }

    // The cloud shadow plane: texel-snapped around the camera, at the lowest shadowing layer's middle.
    const double texel = double(CloudShadowExtentMeters) / double(CloudShadowSize);
    const double originX = std::round(double(frame.cameraPosition.x) / texel) * texel;
    const double originZ = std::round(double(frame.cameraPosition.z) / texel) * texel;
    float referenceY = sky.seaLevelMeters;
    bool referenceSet = false;
    // Clouds pass 2: the shadow-casting layers' span (SkyFrame.hlsli's column share).
    double shadowBottomY = 0.0;
    double shadowTopY = 0.0;

    for(const CloudLayerSettings& layer : sky.cloudLayers)
    {
        if(layer.castShadows)
        {
            const double bottomY = double(sky.seaLevelMeters) + double(layer.altitudeKm) * 1000.0;
            const double topY = bottomY + (std::max)(double(layer.thicknessKm), 0.05) * 1000.0;

            if(!referenceSet)
            {
                referenceY = float(double(sky.seaLevelMeters) + (double(layer.altitudeKm) + 0.5 * double(layer.thicknessKm)) * 1000.0);
                referenceSet = true;
                shadowBottomY = bottomY;
                shadowTopY = topY;
            }

            shadowBottomY = (std::min)(shadowBottomY, bottomY);
            shadowTopY = (std::max)(shadowTopY, topY);
        }
    }

    // Cloud rebuild K2: the light volume, a slice range per frame (the whole volume when the sun, the layers or its centre change).
    StampCloudPass(commandList, CloudPass::Volume, false);

    if(clouds && m_noiseState != 0 && m_lightVolume.resource)
    {
        float bottom = 1.0e9f;
        float top = -1.0e9f;

        for(const CloudLayerSettings& layer : sky.cloudLayers)
        {
            if(layer.kind == CloudLayerKind::Volumetric)
            {
                bottom = (std::min)(bottom, layer.altitudeKm);
                top = (std::max)(top, layer.altitudeKm + layer.thicknessKm);
            }
        }

        CloudLightVolume& volume = m_lightVolume;

        if(top > bottom)
        {
            const double texelKm = CloudLightVolumeExtentKm / double(CloudLightVolumeSize);
            const double cameraXKm = double(frame.cameraPosition.x) / 1000.0;
            const double cameraZKm = double(frame.cameraPosition.z) / 1000.0;
            const double half = 0.5 * CloudLightVolumeExtentKm;
            const bool recentre = !volume.valid || std::abs(cameraXKm - (volume.originXKm + half)) > CloudLightVolumeRecentreKm ||
                std::abs(cameraZKm - (volume.originZKm + half)) > CloudLightVolumeRecentreKm;
            const float sunCosine = volume.sunDirection.x * toSun.x + volume.sunDirection.y * toSun.y +
                volume.sunDirection.z * toSun.z;
            // 2 degrees: a slowly moving sun is followed by the per-frame slices.
            const bool full = recentre || volume.layers != sky.cloudLayers || volume.bottomKm != bottom || volume.topKm != top ||
                sunCosine < 0.99939f;

            if(full)
            {
                volume.originXKm = std::round((cameraXKm - half) / texelKm) * texelKm;
                volume.originZKm = std::round((cameraZKm - half) / texelKm) * texelKm;
                volume.bottomKm = bottom;
                volume.topKm = top;
                volume.layers = sky.cloudLayers;
                volume.sunDirection = toSun;
                volume.cursor = 0;
            }

            // K3 Reference: the whole volume every frame (it only draws the ground shadows there).
            const bool whole = full || EffectiveCloudQuality(sky.cloudQuality) == CloudQuality::Reference;
            const unsigned int sliceStart = whole ? 0u : volume.cursor;
            const unsigned int sliceCount = whole ? CloudLightVolumeSlices : CloudLightVolumeSlicesPerFrame;
            SkyCloudConstants volumeConstants = MakeCloudConstants(sky, frame.timeSeconds, 0.0, 0.0, CurrentWeatherBinding());
            volumeConstants.shapeNoiseIndex = m_shapeNoise.srv;
            volumeConstants.detailNoiseIndex = m_detailNoise.srv;
            volumeConstants.curlNoiseIndex = m_curlNoise.srv;
            volumeConstants.weatherIndex = m_weatherNoise.srv;
            volumeConstants.typeLutIndex = m_cloudTypeLut.GetDescriptorIndex();
            // The volume is built for the sun it records (the camera passes' constants carry the current sun).
            FillLightVolume(volumeConstants, volume, CloudLightVolumeExtentKm, CloudLightVolumeSize, CloudLightVolumeSlices);
            volumeConstants.lightVolumeSliceStart = sliceStart;
            SkyAtmosphereConstants volumeAtmosphere = atmosphere;
            volumeAtmosphere.directionToSun[0] = volume.sunDirection.x;
            volumeAtmosphere.directionToSun[1] = volume.sunDirection.y;
            volumeAtmosphere.directionToSun[2] = volume.sunDirection.z;
            const D3D12_GPU_VIRTUAL_ADDRESS volumeAtmosphereAddress =
                uploadBuffer.Allocate(&volumeAtmosphere, sizeof(volumeAtmosphere), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
            const D3D12_GPU_VIRTUAL_ADDRESS volumeAddress =
                uploadBuffer.Allocate(&volumeConstants, sizeof(volumeConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

            if(volumeAtmosphereAddress != 0 && volumeAddress != 0)
            {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = volume.resource.Get();
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = volume.state;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

                if(volume.state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                {
                    commandList->ResourceBarrier(1, &barrier);
                }

                m_cloudLightVolumePipeline.Bind(commandList);
                commandList->SetComputeRootConstantBufferView(0, volumeAtmosphereAddress);
                commandList->SetComputeRootConstantBufferView(1, volumeAddress);
                commandList->Dispatch(GroupCount(CloudLightVolumeSize, 8), GroupCount(CloudLightVolumeSize, 8), sliceCount);
                UnorderedAccessBarrier(commandList, volume.resource.Get());
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                barrier.Transition.StateAfter = ShaderRead;
                commandList->ResourceBarrier(1, &barrier);
                volume.state = ShaderRead;
                volume.cursor = (sliceStart + sliceCount) % CloudLightVolumeSlices;
                volume.framesSinceWhole = whole ? 0u : (std::min)(volume.framesSinceWhole + 1u, 0xFFFFu);
                volume.valid = true;
            }
            else
            {
                volume.valid = false;
            }
        }
        else
        {
            // Only 2D layers: they light themselves from their own depth.
            volume.valid = false;
        }
    }

    StampCloudPass(commandList, CloudPass::Volume, true);
    StampCloudPass(commandList, CloudPass::Shadow, false);
    bool shadowStampOpen = true;

    if(clouds && shadows && m_noiseState != 0)
    {
        SkyCloudConstants cloudConstants = MakeCloudConstants(sky, frame.timeSeconds, frame.cameraPosition.x, frame.cameraPosition.z,
            CurrentWeatherBinding());
        FillLightVolume(cloudConstants, m_lightVolume, CloudLightVolumeExtentKm, CloudLightVolumeSize, CloudLightVolumeSlices);
        // The ground shadows read the volume only when every layer casts shadows (it holds every layer).
        cloudConstants.lightVolumeValid = cloudConstants.lightVolumeValid != 0u &&
            std::all_of(sky.cloudLayers.begin(), sky.cloudLayers.end(), [](const CloudLayerSettings& layer) { return layer.castShadows; }) ?
            1u : 0u;
        cloudConstants.shapeNoiseIndex = m_shapeNoise.srv;
        cloudConstants.detailNoiseIndex = m_detailNoise.srv;
        cloudConstants.curlNoiseIndex = m_curlNoise.srv;
        cloudConstants.weatherIndex = m_weatherNoise.srv;
        cloudConstants.typeLutIndex = m_cloudTypeLut.GetDescriptorIndex();
        cloudConstants.ambientIndex = m_cloudAmbient.GetDescriptorIndex();
        // The shadow kernel works in the clouds' world coordinates around the origin of the world (the camera offset is zero).
        cloudConstants.cameraWorldKm[0] = 0.0f;
        cloudConstants.cameraWorldKm[1] = 0.0f;
        cloudConstants.shadowOrigin[0] = float(originX);
        cloudConstants.shadowOrigin[1] = float(originZ);
        cloudConstants.shadowExtent = CloudShadowExtentMeters;
        cloudConstants.shadowReferenceY = referenceY;
        cloudConstants.shadowOutputIndex = m_cloudShadow.GetUAVIndex();
        cloudConstants.shadowSize = CloudShadowSize;
        const D3D12_GPU_VIRTUAL_ADDRESS atmosphereAddress =
            uploadBuffer.Allocate(&atmosphere, sizeof(atmosphere), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
        const D3D12_GPU_VIRTUAL_ADDRESS cloudAddress =
            uploadBuffer.Allocate(&cloudConstants, sizeof(cloudConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        if(atmosphereAddress != 0 && cloudAddress != 0)
        {
            m_cloudShadow.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            m_cloudShadowPipeline.Bind(commandList);
            commandList->SetComputeRootConstantBufferView(0, atmosphereAddress);
            commandList->SetComputeRootConstantBufferView(1, cloudAddress);
            commandList->Dispatch(GroupCount(CloudShadowSize, 8), GroupCount(CloudShadowSize, 8), 1);
            UnorderedAccessBarrier(commandList, m_cloudShadow.GetResource());
            m_cloudShadow.Transition(commandList, ShaderRead);

            // Clouds pass 2: the far plane, same kernel and centre (the near plane's texel snap: its 1.25 km texels slide smoothly),
            // every CloudShadowFarInterval frames (km-scale shadows move slowly).
            static const bool noFarShadow = std::getenv("ENGINE_DIAG_CLOUDS_NO_FAR_SHADOW") != nullptr;

            if(!noFarShadow && (m_cloudShadowFarAge == 0u || ++m_cloudShadowFarAge > CloudShadowFarInterval))
            {
                SkyCloudConstants farCloud = cloudConstants;
                farCloud.shadowExtent = CloudShadowFarExtentMeters;
                farCloud.shadowOutputIndex = m_cloudShadowFar.GetUAVIndex();
                farCloud.shadowSize = CloudShadowFarSize;
                const D3D12_GPU_VIRTUAL_ADDRESS farAddress =
                    uploadBuffer.Allocate(&farCloud, sizeof(farCloud), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

                if(farAddress != 0)
                {
                    m_cloudShadowFar.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    commandList->SetComputeRootConstantBufferView(1, farAddress);
                    commandList->Dispatch(GroupCount(CloudShadowFarSize, 8), GroupCount(CloudShadowFarSize, 8), 1);
                    UnorderedAccessBarrier(commandList, m_cloudShadowFar.GetResource());
                    m_cloudShadowFar.Transition(commandList, ShaderRead);
                    m_cloudShadowFarAge = 1u;
                }
            }

            // S5B: the moon's map. The kernel marches along the atmosphere constants' directionToSun, so its copy carries the moon's
            // direction; same plane, layers and noise.
            if(moon && toMoon.y > 0.02f)
            {
                SkyAtmosphereConstants moonAtmosphere = atmosphere;
                moonAtmosphere.directionToSun[0] = toMoon.x;
                moonAtmosphere.directionToSun[1] = toMoon.y;
                moonAtmosphere.directionToSun[2] = toMoon.z;
                SkyCloudConstants moonCloud = cloudConstants;
                moonCloud.shadowOutputIndex = m_cloudMoonShadow.GetUAVIndex();
                // The light volume is the sun's.
                moonCloud.lightVolumeValid = 0u;
                const D3D12_GPU_VIRTUAL_ADDRESS moonAtmosphereAddress =
                    uploadBuffer.Allocate(&moonAtmosphere, sizeof(moonAtmosphere), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
                const D3D12_GPU_VIRTUAL_ADDRESS moonCloudAddress =
                    uploadBuffer.Allocate(&moonCloud, sizeof(moonCloud), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

                if(moonAtmosphereAddress != 0 && moonCloudAddress != 0)
                {
                    m_cloudMoonShadow.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    commandList->SetComputeRootConstantBufferView(0, moonAtmosphereAddress);
                    commandList->SetComputeRootConstantBufferView(1, moonCloudAddress);
                    commandList->Dispatch(GroupCount(CloudShadowSize, 8), GroupCount(CloudShadowSize, 8), 1);
                    UnorderedAccessBarrier(commandList, m_cloudMoonShadow.GetResource());
                    m_cloudMoonShadow.Transition(commandList, ShaderRead);
                    moonShadows = true;
                }
            }

            StampCloudPass(commandList, CloudPass::Shadow, true);
            shadowStampOpen = false;
        }
        else
        {
            shadows = false;
        }
    }

    if(shadowStampOpen)
    {
        StampCloudPass(commandList, CloudPass::Shadow, true);
    }

    // The frame information (SkyFrame.hlsli).
    SkyFrameInfoData info{};
    info.flags = (sky.nightSkyIntensity > 0.0f && m_starsForTesting ? 1u : 0u) | (moon && frame.moonAngularRadius > 0.0f ? 2u : 0u) |
        (clouds && shadows ? 4u : 0u) | (clouds ? 8u : 0u) | (clouds && shadows && moonShadows ? 16u : 0u) |
        (clouds && shadows && m_cloudShadowFarAge != 0u ? 32u : 0u) | (frame.sunStyle.styled ? 64u : 0u) |
        (moon && frame.moonStyle.styled ? 128u : 0u) | (frame.glow.active ? 256u : 0u) | (DiskGroundOcclusion() ? 512u : 0u);
    // Custom sky SK-1: the disks' look; SK-2: the glow.
    const auto packStyle = [](const FrameParameters::DiskStyle& style, SkyFrameInfoData::DiskStyle& packed)
    {
        packed.textureIndex = style.textureIndex;
        packed.cells = style.cells;
        packed.limbDarkening = style.limbDarkening;
        packed.normalization = float(style.normalization);
        packed.peak = float(style.peak);
        packed.rotationCos = float(std::cos(style.rotation));
        packed.rotationSin = float(std::sin(style.rotation));
        packed.padding = 0u;
    };
    packStyle(frame.sunStyle, info.sunStyle);
    packStyle(frame.moonStyle, info.moonStyle);
    info.glowRadiance[0] = frame.glow.radiance.x;
    info.glowRadiance[1] = frame.glow.radiance.y;
    info.glowRadiance[2] = frame.glow.radiance.z;
    info.glowRadius = frame.glow.radius;
    info.glowFalloff = frame.glow.falloff;
    info.glowTextureIndex = frame.glow.textureIndex;
    info.glowTextureNormalization = frame.glow.textureNormalization;
    info.sunAngularRadius = frame.sunAngularRadius;
    // Clouds pass 2: the far plane (same centre as the near one): its index and 1 / extent in the padding.
    info.padding[0] = m_cloudShadowFar.GetDescriptorIndex();
    const float farInvExtent = 1.0f / CloudShadowFarExtentMeters;
    std::memcpy(&info.padding[1], &farInvExtent, sizeof(float));
    info.moonCloudShadowIndex = m_cloudMoonShadow.GetDescriptorIndex();
    info.transmittanceIndex = m_transmittanceLut.GetDescriptorIndex();
    info.transmittanceWidth = TransmittanceWidth;
    info.transmittanceHeight = TransmittanceHeight;
    info.bottomRadius = atmosphere.bottomRadius;
    info.topRadius = atmosphere.topRadius;
    info.cameraAltitude = atmosphere.cameraAltitude;
    info.starRadiance = float(frame.renderScale * double(sky.nightSkyIntensity) * PhysicalSkyLuminanceFactor(sky));
    info.planetRotation = atmosphere.planetRotation;
    info.starDiskRadius = StarDiskRadius;
    info.cloudShadowIndex = m_cloudShadow.GetDescriptorIndex();
    info.cloudEnvironmentIndex = m_sets[m_publishedSet].cloudEnvironment.GetDescriptorIndex();
    info.cloudShadowOrigin[0] = float(originX);
    info.cloudShadowOrigin[1] = float(originZ);
    info.cloudShadowInvExtent = 1.0f / CloudShadowExtentMeters;
    info.cloudShadowReferenceY = referenceY;
    info.cloudShadowBottomY = float(shadowBottomY);
    info.cloudShadowTopY = float(shadowTopY);
    info.directionToSun[0] = toSun.x;
    info.directionToSun[1] = toSun.y;
    info.directionToSun[2] = toSun.z;
    info.cloudShadowSize = CloudShadowSize;
    info.directionToMoon[0] = toMoon.x;
    info.directionToMoon[1] = toMoon.y;
    info.directionToMoon[2] = toMoon.z;
    info.moonCosRadius = std::cos(frame.moonAngularRadius);
    // The moon's disk: its light at the camera spread over the disk, clamped as the sun's disk is.
    const double sinSquared = std::sin(double(frame.moonAngularRadius)) * std::sin(double(frame.moonAngularRadius));
    const double diskScale = sinSquared > 0.0 ? 1.0 / (3.14159265358979323846 * sinSquared) : 0.0;
    // SK-1: a styled moon's brightest point is peak times its mean.
    const double diskLuminance = Photometry::Luminance(frame.moonGroundIrradiance) * diskScale *
        (frame.moonStyle.styled ? (std::max)(frame.moonStyle.peak, 1.0e-6) : 1.0);
    const double clamp = diskLuminance > 60000.0 ? 60000.0 / diskLuminance : 1.0;
    info.moonDiskRadiance[0] = float(double(frame.moonGroundIrradiance.x) * diskScale * clamp);
    info.moonDiskRadiance[1] = float(double(frame.moonGroundIrradiance.y) * diskScale * clamp);
    info.moonDiskRadiance[2] = float(double(frame.moonGroundIrradiance.z) * diskScale * clamp);
    info.cloudEnvironmentWidth = CloudEnvironmentWidth;
    info.cloudEnvironmentHeight = CloudEnvironmentHeight;
    UploadLocation location;

    if(uploadBuffer.Allocate(&info, sizeof(info), 16, location) == 0 || !location.resource)
    {
        return;
    }

    // COMMON between frames (a buffer decays at the end of the submission): the copy promotes it; readers need an explicit
    // transition from the copy.
    commandList->CopyBufferRegion(m_frameInfo.GetResource(), 0, location.resource, location.offset, sizeof(info));
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = m_frameInfo.GetResource();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = ShaderRead;
    commandList->ResourceBarrier(1, &barrier);
    m_frameInfoActive = true;
}

bool SkyAtmosphere::GetCameraCloudImage(unsigned int& colorIndex, unsigned int& depthIndex) const
{
    const CloudCamera& camera = m_cloudCamera;

    if(!m_initialized || !camera.valid || !PublishedHasClouds())
    {
        return false;
    }

    // Reference composites its own trace and leaves block size 0 (RecordClouds).
    const bool reference = camera.previousBlockSize == 0;
    const Texture& color = reference ? camera.referenceTrace : camera.history[camera.current];
    const Texture& depth = reference ? camera.referenceDepth : camera.historyDepth[camera.current];

    if(!color.GetResource() || !depth.GetResource())
    {
        return false;
    }

    colorIndex = color.GetDescriptorIndex();
    depthIndex = depth.GetDescriptorIndex();
    return true;
}

bool SkyAtmosphere::RecordClouds(ID3D12GraphicsCommandList* commandList, DescriptorHeap& resourceHeap, UploadBuffer& uploadBuffer,
    RenderTarget& sceneColor, DepthBuffer& depth, const Matrix4& viewProjection, const Vector3& cameraPosition,
    double cameraAltitudeMeters, double timeSeconds, const std::function<void(bool)>& betweenParts,
    const Matrix4* compositeViewProjection, Texture* motionVectors)
{
    CloudCamera& camera = m_cloudCamera;

    if(!m_initialized || !commandList || !PublishedHasClouds() || camera.width == 0 || m_noiseState == 0)
    {
        return false;
    }

    const BakeInputs& published = *m_publishedInputs;
    BakeInputs current = published;
    current.cameraAltitudeMeters = cameraAltitudeMeters;
    SkyAtmosphereConstants atmosphere = MakeConstants(current, m_layout);
    atmosphere.cloudDiskCosine = m_cloudDiskCosine;
    atmosphere.transmittanceIndex = m_transmittanceLut.GetDescriptorIndex();
    atmosphere.multipleScatteringIndex = m_multipleScatteringLut.GetDescriptorIndex();
    const Matrix4 inverseViewProjection = viewProjection.Inverse();
    const unsigned int previous = camera.current;
    const unsigned int next = previous ^ 1u;
    SkyCloudConstants clouds = MakeCloudConstants(published.settings, timeSeconds, cameraPosition.x, cameraPosition.z,
        CurrentWeatherBinding());
    clouds.shapeNoiseIndex = m_shapeNoise.srv;
    clouds.detailNoiseIndex = m_detailNoise.srv;
    clouds.curlNoiseIndex = m_curlNoise.srv;
    clouds.weatherIndex = m_weatherNoise.srv;
    clouds.typeLutIndex = m_cloudTypeLut.GetDescriptorIndex();
    clouds.ambientIndex = m_cloudAmbient.GetDescriptorIndex();
    // K3: the quality tier; a block size change starts the history again (its traced pixels follow another order).
    const CloudQualityTier& tier = CloudQualityTiers[static_cast<std::size_t>(EffectiveCloudQuality(published.settings.cloudQuality))];
    static const bool fullTrace = std::getenv("ENGINE_DIAG_CLOUDS_FULL_TRACE") != nullptr;
    // K3 Reference: every output pixel traced each frame into its own full-resolution target, composited directly (no history).
    const bool reference = EffectiveCloudQuality(published.settings.cloudQuality) == CloudQuality::Reference;

    if(reference && (camera.referenceTrace.GetResource() == nullptr || camera.referenceDepth.GetResource() == nullptr))
    {
        Microsoft::WRL::ComPtr<ID3D12Device> device;

        if(FAILED(commandList->GetDevice(IID_PPV_ARGS(&device))))
        {
            return false;
        }

        const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);
        const auto target = [&](Texture& texture, DXGI_FORMAT format)
        {
            return texture.Initialize(device.Get(), camera.outputWidth, camera.outputHeight, 1, 1, format,
                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, ShaderRead) &&
                texture.CreateSRV(device.Get(), resourceHeap) && texture.CreateUAV(device.Get(), resourceHeap);
        };

        if(!target(camera.referenceTrace, DXGI_FORMAT_R16G16B16A16_FLOAT) || !target(camera.referenceDepth, DXGI_FORMAT_R32_FLOAT))
        {
            camera.referenceTrace.Shutdown();
            camera.referenceDepth.Shutdown();
            Log::Error("Physical sky: the Reference cloud targets could not be created; clouds are skipped.");
            return false;
        }
    }

    // Blur test 3 (Josh 22:37Z): ENGINE_DIAG_CLOUDS_BLOCK8=1 traces 8x8 blocks where the tier uses 4x4 (pair it with
    // ENGINE_DIAG_CLOUDS_RES=1: a full-resolution image at Medium's ray count).
    static const bool diagBlock8 = [] { const char* value = std::getenv("ENGINE_DIAG_CLOUDS_BLOCK8"); return value && *value == '1'; }();
    const unsigned int blockSize = fullTrace || reference ? 1u : (diagBlock8 && tier.blockSize == 4u ? 8u : tier.blockSize);
    const bool blockChanged = camera.previousBlockSize != blockSize || camera.previousLayers != published.settings.cloudLayers;

    // Clouds pass 2 diagnostics: each history restart (the first 16, then every 64th), so a live weather scene that republishes
    // its layers every few frames shows up (each restart leaves the raw 4x4 sparse trace on screen: the screen-door look).
    if(camera.valid && blockChanged)
    {
        static std::uint64_t restarts = 0;
        ++restarts;

        if(restarts <= 16 || restarts % 64 == 0)
        {
            Log::Info("SKYCLOUD|history restart|count=" + std::to_string(restarts) + "|block=" +
                std::to_string(camera.previousBlockSize != blockSize ? 1 : 0) + "|layers=" +
                std::to_string(camera.previousLayers != published.settings.cloudLayers ? 1 : 0));
        }
    }
    clouds.frame = camera.frame;
    clouds.historyValid = camera.valid && !blockChanged ? 1u : 0u;
    clouds.blockSize = blockSize;
    // Diagnostics (Medium parity 2026-12-17): ENGINE_DIAG_CLOUDS_MAX_STEPS / ENGINE_DIAG_CLOUDS_STEP_SCALE override the tier's.
    static const unsigned int diagMaxSteps = [] { const char* value = std::getenv("ENGINE_DIAG_CLOUDS_MAX_STEPS"); return value ? unsigned(std::atoi(value)) : 0u; }();
    static const float diagStepScale = [] { const char* value = std::getenv("ENGINE_DIAG_CLOUDS_STEP_SCALE"); return value ? float(std::atof(value)) : 0.0f; }();
    clouds.maxSteps = diagMaxSteps > 0u ? diagMaxSteps : tier.maxSteps;
    clouds.stepScale = diagStepScale > 0.0f ? diagStepScale : tier.stepScale;
    clouds.qualityTier = static_cast<std::uint32_t>(EffectiveCloudQuality(published.settings.cloudQuality));
    clouds.timeDelta = camera.valid ? float((std::max)(timeSeconds - camera.previousTimeSeconds, 0.0)) : 0.0f;
    // The jitter moves only with the camera within 250 m of a volumetric layer (near clouds; farther, one still pattern).
    {
        const double altitudeKm = cameraAltitudeMeters / 1000.0;
        bool nearLayer = false;

        for(const CloudLayerSettings& layer : published.settings.cloudLayers)
        {
            nearLayer = nearLayer || (layer.kind == CloudLayerKind::Volumetric && altitudeKm > double(layer.altitudeKm) - 0.25 &&
                altitudeKm < double(layer.altitudeKm) + double(layer.thicknessKm) + 0.25);
        }

        clouds.animatedJitter = nearLayer ? 1u : 0u;
    }
    // Camera-relative matrices (the camera at the origin): the trace's directions and the history's reprojection keep their
    // precision far from the world origin (the Sparse fix, 2026-11-25).
    const Matrix4 relativeViewProjection = viewProjection * Matrix4::Translation(cameraPosition);
    clouds.inverseViewProjection = relativeViewProjection.Inverse();
    clouds.previousViewProjection = camera.previousRelativeViewProjection;

    clouds.cameraMove[0] = float(double(cameraPosition.x) - double(camera.previousCameraPosition.x));
    clouds.cameraMove[1] = float(double(cameraPosition.y) - double(camera.previousCameraPosition.y));
    clouds.cameraMove[2] = float(double(cameraPosition.z) - double(camera.previousCameraPosition.z));
    // A reference-exposure change rescales the history instead of resetting it.
    clouds.historyScale = camera.valid ? float(std::exp2(double(camera.previousReferenceEV100) - double(published.referenceEV100))) :
        1.0f;
    const unsigned int cloudWidth = reference ? camera.outputWidth : camera.width;
    const unsigned int cloudHeight = reference ? camera.outputHeight : camera.height;
    const unsigned int traceWidth = reference ? cloudWidth : camera.traceWidth;
    const unsigned int traceHeight = reference ? cloudHeight : camera.traceHeight;
    clouds.traceWidth = (cloudWidth + blockSize - 1) / blockSize;
    clouds.traceHeight = (cloudHeight + blockSize - 1) / blockSize;
    // K3: rays only where the sky can show (the scene depth limits each block's march).
    clouds.sceneDepthIndex = depth.GetSRVIndex();
    clouds.sceneWidth = sceneColor.GetWidth();
    clouds.sceneHeight = sceneColor.GetHeight();
    clouds.depthInverseViewProjection = ((compositeViewProjection ? *compositeViewProjection : viewProjection) *
        Matrix4::Translation(cameraPosition)).Inverse();
    clouds.width = cloudWidth;
    clouds.height = cloudHeight;
    clouds.traceOutputIndex = reference ? camera.referenceTrace.GetUAVIndex() : camera.trace.GetUAVIndex();
    clouds.traceDepthOutputIndex = reference ? camera.referenceDepth.GetUAVIndex() : camera.traceDepth.GetUAVIndex();
    clouds.historyIndex = camera.history[previous].GetDescriptorIndex();
    clouds.historyDepthIndex = camera.historyDepth[previous].GetDescriptorIndex();
    clouds.outputIndex = camera.history[next].GetUAVIndex();
    clouds.depthOutputIndex = camera.historyDepth[next].GetUAVIndex();
    clouds.traceIndex = camera.trace.GetDescriptorIndex();
    clouds.traceDepthIndex = camera.traceDepth.GetDescriptorIndex();
    // K3b: the revealed pixels: at most the Ultra tier's extra rays over Medium's (3/16 of the pixels) a frame.
    clouds.revealedOutputIndex = camera.revealed.GetUAVIndex();
    clouds.revealedDepthOutputIndex = camera.revealedDepth.GetUAVIndex();
    clouds.revealedIndex = camera.revealed.GetDescriptorIndex();
    clouds.revealedDepthIndex = camera.revealedDepth.GetDescriptorIndex();
    clouds.revealCounterIndex = camera.revealCounter.GetUAVIndex();
    clouds.revealCap = camera.width * camera.height * 3u / 16u;
    FillLightVolume(clouds, m_lightVolume, CloudLightVolumeExtentKm, CloudLightVolumeSize, CloudLightVolumeSlices);
    // Clouds pass 2: the camera passes read each slice moved downwind by its age (bit 31: advect; bits 0-7 the next slice to
    // refresh, 8-23 the frames since the whole volume was rebuilt). Read as it was built, a slice's light stood still for 32
    // frames while the clouds drifted, then snapped: the clouds' shading moved in steps.
    clouds.lightVolumeSliceStart = 0x80000000u | (m_lightVolume.cursor & 0xFFu) | ((m_lightVolume.framesSinceWhole & 0xFFFFu) << 8u);

    CloudCompositeConstants composite{};
    composite.inverseViewProjection = compositeViewProjection ? compositeViewProjection->Inverse() : inverseViewProjection;
    composite.cameraPosition[0] = cameraPosition.x;
    composite.cameraPosition[1] = cameraPosition.y;
    composite.cameraPosition[2] = cameraPosition.z;
    composite.depthIndex = depth.GetSRVIndex();
    composite.cloudIndex = reference ? camera.referenceTrace.GetDescriptorIndex() : camera.history[next].GetDescriptorIndex();
    composite.cloudDepthIndex = reference ? camera.referenceDepth.GetDescriptorIndex() : camera.historyDepth[next].GetDescriptorIndex();

    // Clouds pass 2: the render camera's jitter as a uv offset into the cloud image (a projection jitter moves every pixel alike):
    // the unjittered screen centre's point, seen through the jittered camera.
    if(compositeViewProjection)
    {
        const Matrix4 inverseRelative = relativeViewProjection.Inverse();
        const Matrix4 jitteredRelative = (*compositeViewProjection) * Matrix4::Translation(cameraPosition);
        const auto transform = [](const Matrix4& matrix, const float (&vector)[4], float (&result)[4])
        {
            for(int row = 0; row < 4; ++row)
            {
                result[row] = matrix.m[row][0] * vector[0] + matrix.m[row][1] * vector[1] + matrix.m[row][2] * vector[2] +
                    matrix.m[row][3] * vector[3];
            }
        };
        const float centre[4] = {0.0f, 0.0f, 0.5f, 1.0f};
        float point[4];
        transform(inverseRelative, centre, point);
        float jittered[4];
        transform(jitteredRelative, point, jittered);

        if(std::abs(jittered[3]) > 1.0e-12f && std::isfinite(jittered[0]) && std::isfinite(jittered[1]))
        {
            // The pixel at the jittered camera's ndc n shows the unjittered ndc n - (jittered centre); uv has y down.
            // Clouds pass 2 (Josh 14:47Z/15:00Z, "the entire screen bouncing up and down" above the clouds after turning): off by
            // default. Applied, Ray Reconstruction displaced a whole-screen deck by the mean jitter of the few frames its history held
            // after a camera move, a damped up-and-down of 0.3-0.5 px (CumulusField pitch-then-stop: jumps of -0.50, +0.41, -0.36 px
            // over 15 frames; at 0.5x 0.13 px, at 0 under 0.05 px; without RR none at any scale). The cost at 0: a faint 32-frame
            // bump in the wind drift (per-frame change 0.15-0.19 against 0.09). Diagnostics: ENGINE_DIAG_CLOUDS_UV_OFFSET_SCALE=<s>
            // applies the jitter offset scaled by s (1: the pass-2 offset).
            static const float offsetScale = [] { const char* v = std::getenv("ENGINE_DIAG_CLOUDS_UV_OFFSET_SCALE"); return v && *v ? float(std::atof(v)) : 0.0f; }();
            composite.cloudUvOffset[0] = -0.5f * jittered[0] / jittered[3] * offsetScale;
            composite.cloudUvOffset[1] = 0.5f * jittered[1] / jittered[3] * offsetScale;
        }
    }

    const D3D12_GPU_VIRTUAL_ADDRESS atmosphereAddress =
        uploadBuffer.Allocate(&atmosphere, sizeof(atmosphere), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const D3D12_GPU_VIRTUAL_ADDRESS cloudAddress =
        uploadBuffer.Allocate(&clouds, sizeof(clouds), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const D3D12_GPU_VIRTUAL_ADDRESS compositeAddress =
        uploadBuffer.Allocate(&composite, sizeof(composite), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    if(atmosphereAddress == 0 || cloudAddress == 0 || compositeAddress == 0)
    {
        Log::Error("Failed to allocate the clouds' constants; they are skipped this frame.");
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = {resourceHeap.GetHeap()};
    commandList->SetDescriptorHeaps(1, heaps);
    TransitionVolume(commandList, m_shapeNoise, ShaderRead);
    TransitionVolume(commandList, m_detailNoise, ShaderRead);

    // 1. Trace one pixel of each block (K3: reading the scene depth).
    const D3D12_RESOURCE_STATES depthState = depth.GetState();
    depth.Transition(commandList, ShaderRead);
    StampCloudPass(commandList, CloudPass::Trace, false);
    Texture& traceTarget = reference ? camera.referenceTrace : camera.trace;
    Texture& traceDepthTarget = reference ? camera.referenceDepth : camera.traceDepth;
    traceTarget.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    traceDepthTarget.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    camera.revealCounter.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // Lossless candidate L1 (2026-12-17): the lean trace (the overlapping-layer merge and the storm-cell code compiled out) wherever
    // neither can run: no two volumetric shells overlap or touch (merged spans need overlapping shells) and no layer draws Cb towers
    // (the shader's own test). Identical output; ENGINE_CLOUDS_LEAN=0 always takes the full kernel.
    static const bool leanAllowed = [] { const char* value = std::getenv("ENGINE_CLOUDS_LEAN"); return !(value && *value == '0'); }();
    bool lean = leanAllowed && !reference;

    for(std::uint32_t index = 0; lean && index < clouds.layerCount; ++index)
    {
        const SkyCloudLayerConstants& layer = clouds.layers[index];

        if(layer.kind == 0u)
        {
            continue;
        }

        const bool usesField = clouds.fieldActive != 0u && layer.fieldLayer != NoFieldLayer;

        if((clouds.experimentFlags & 1u) != 0u && static_cast<std::uint32_t>(layer.typeRow * 16.0f) == 3u && !usesField)
        {
            lean = false;
        }

        for(std::uint32_t other = index + 1; lean && other < clouds.layerCount; ++other)
        {
            const SkyCloudLayerConstants& second = clouds.layers[other];

            if(second.kind != 0u && (clouds.experimentFlags & 16u) != 0u && second.bottomRadius <= layer.topRadius &&
                layer.bottomRadius <= second.topRadius)
            {
                lean = false;
            }
        }
    }

    {
        static int lastLean = -1;

        if(lastLean != (lean ? 1 : 0))
        {
            lastLean = lean ? 1 : 0;
            Log::Info(std::string("SKYCLOUD|trace kernel|lean=") + (lean ? "1" : "0"));
        }
    }

    // Reference binds its own trace (the light's Reference columns; see m_cloudTraceReferencePipeline), compiled here once. Should
    // it fail, Reference traces with the full kernel (light from the light volume) and says so.
    if(reference && !m_cloudTraceReferenceTried)
    {
        m_cloudTraceReferenceTried = true;
        m_cloudTraceReferenceReady = m_cloudShaderLibrary != nullptr &&
            CreateCloudPipeline(m_device, *m_cloudShaderLibrary, "CSCloudTraceReference", m_cloudTraceReferencePipeline);
        Log::Info(std::string("SKYCLOUD|reference trace kernel|") + (m_cloudTraceReferenceReady ? "created" : "FAILED (light volume used)"));
    }

    (reference && m_cloudTraceReferenceReady ? m_cloudTraceReferencePipeline :
        (lean ? m_cloudTraceLeanPipeline : m_cloudTracePipeline)).Bind(commandList);
    commandList->SetComputeRootConstantBufferView(0, atmosphereAddress);
    commandList->SetComputeRootConstantBufferView(1, cloudAddress);
    // Optimization pass (2026-12-17): CSCloudTrace's tiles: 16x4 at Ultra's 2x2 blocks (rays of one warp closer to one elevation),
    // 8x8 otherwise (the shader picks the same shape from the block size).
    const unsigned int traceTileWidth = blockSize == 2u ? 16u : 8u;
    commandList->Dispatch(GroupCount(traceWidth, traceTileWidth), GroupCount(traceHeight, 64u / traceTileWidth), 1);
    UnorderedAccessBarrier(commandList, traceTarget.GetResource());
    UnorderedAccessBarrier(commandList, traceDepthTarget.GetResource());
    UnorderedAccessBarrier(commandList, camera.revealCounter.GetResource());

    if(reference)
    {
        traceTarget.Transition(commandList, ShaderRead);
        traceDepthTarget.Transition(commandList, ShaderRead);
        StampCloudPass(commandList, CloudPass::Trace, true);
        StampCloudPass(commandList, CloudPass::Reproject, false);
        StampCloudPass(commandList, CloudPass::Reproject, true);
    }
    else
    {
        // K3b: the pixels without a usable history, traced in full (timed with the trace; it reads the previous history).
        camera.history[previous].Transition(commandList, ShaderRead);
        camera.historyDepth[previous].Transition(commandList, ShaderRead);
        camera.revealed.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        camera.revealedDepth.Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_cloudRevealPipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, atmosphereAddress);
        commandList->SetComputeRootConstantBufferView(1, cloudAddress);
        commandList->Dispatch(GroupCount(camera.width, 8), GroupCount(camera.height, 8), 1);
        UnorderedAccessBarrier(commandList, camera.revealed.GetResource());
        UnorderedAccessBarrier(commandList, camera.revealedDepth.GetResource());
        camera.revealed.Transition(commandList, ShaderRead);
        camera.revealedDepth.Transition(commandList, ShaderRead);
        camera.trace.Transition(commandList, ShaderRead);
        camera.traceDepth.Transition(commandList, ShaderRead);
        StampCloudPass(commandList, CloudPass::Trace, true);

        // 2. Reproject into the other history.
        StampCloudPass(commandList, CloudPass::Reproject, false);
        camera.history[previous].Transition(commandList, ShaderRead);
        camera.historyDepth[previous].Transition(commandList, ShaderRead);
        camera.history[next].Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        camera.historyDepth[next].Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        m_cloudReprojectPipeline.Bind(commandList);
        commandList->SetComputeRootConstantBufferView(0, atmosphereAddress);
        commandList->SetComputeRootConstantBufferView(1, cloudAddress);
        commandList->Dispatch(GroupCount(camera.width, 8), GroupCount(camera.height, 8), 1);
        UnorderedAccessBarrier(commandList, camera.history[next].GetResource());
        UnorderedAccessBarrier(commandList, camera.historyDepth[next].GetResource());
        camera.history[next].Transition(commandList, ShaderRead);
        camera.historyDepth[next].Transition(commandList, ShaderRead);
        StampCloudPass(commandList, CloudPass::Reproject, true);
    }

    depth.Transition(commandList, depthState);

    if(betweenParts)
    {
        betweenParts(true);
    }

    // 3. The composite into the scene color.
    StampCloudPass(commandList, CloudPass::Composite, false);
    depth.Transition(commandList, ShaderRead);
    sceneColor.Transition(commandList, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE colorTarget = sceneColor.GetRTV();
    commandList->OMSetRenderTargets(1, &colorTarget, FALSE, nullptr);
    const D3D12_VIEWPORT viewport{0.0f, 0.0f, float(sceneColor.GetWidth()), float(sceneColor.GetHeight()), 0.0f, 1.0f};
    const D3D12_RECT scissor{0, 0, LONG(sceneColor.GetWidth()), LONG(sceneColor.GetHeight())};
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    m_cloudCompositePipeline.Bind(commandList);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->SetGraphicsRootConstantBufferView(0, compositeAddress);
    commandList->DrawInstanced(3, 1, 0, 0);

    // Clouds pass 2: the clouds' wind in the motion vectors DLSS reconstructs this frame with (CSCloudMotion).
    static const bool noCloudMotion = std::getenv("ENGINE_DIAG_CLOUDS_NO_MOTION") != nullptr;

    if(!noCloudMotion && motionVectors && motionVectors->GetResource() && motionVectors->GetResource()->GetDesc().Width == depth.GetWidth() &&
        motionVectors->GetResource()->GetDesc().Height == depth.GetHeight())
    {
        SkyCloudConstants motionConstants = clouds;
        motionConstants.historyIndex = composite.cloudIndex;
        motionConstants.historyDepthIndex = composite.cloudDepthIndex;
        motionConstants.motionOutputIndex = motionVectors->GetUAVIndex();
        motionConstants.sceneWidth = depth.GetWidth();
        motionConstants.sceneHeight = depth.GetHeight();
        const D3D12_GPU_VIRTUAL_ADDRESS motionAddress =
            uploadBuffer.Allocate(&motionConstants, sizeof(motionConstants), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        if(motionAddress != 0)
        {
            const D3D12_RESOURCE_STATES motionState = motionVectors->GetSubresourceState(0);
            motionVectors->Transition(commandList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            m_cloudMotionPipeline.Bind(commandList);
            commandList->SetComputeRootConstantBufferView(0, atmosphereAddress);
            commandList->SetComputeRootConstantBufferView(1, motionAddress);
            commandList->Dispatch(GroupCount(depth.GetWidth(), 8), GroupCount(depth.GetHeight(), 8), 1);
            UnorderedAccessBarrier(commandList, motionVectors->GetResource());
            motionVectors->Transition(commandList, motionState);
        }
    }

    depth.Transition(commandList, depthState);
    StampCloudPass(commandList, CloudPass::Composite, true);

    if(betweenParts)
    {
        betweenParts(false);
    }

    // Reference keeps no history: the next frame of another tier starts it again (block size 0 never matches).
    camera.current = reference ? camera.current : next;
    camera.previousRelativeViewProjection = relativeViewProjection;
    camera.previousCameraPosition = cameraPosition;
    camera.previousReferenceEV100 = published.referenceEV100;
    camera.previousTimeSeconds = timeSeconds;
    camera.previousBlockSize = reference ? 0u : blockSize;
    camera.previousLayers = published.settings.cloudLayers;
    // The block order repeats every 16 frames; the jitter moves by the golden ratio with every trace of a pixel (frame / block
    // area), so the count runs on (a multiple of 16). Wrapped at 16 it held every Low/Medium pixel's jitter still (frame / 16 = 0)
    // and gave High/Ultra four: a still view kept the interleaved gradient noise's pattern, a weave over crisp lit tops.
    camera.frame = (camera.frame + 1u) % 65536u;
    camera.recorded = true;
    return true;
}
