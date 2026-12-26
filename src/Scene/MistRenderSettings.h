#pragma once

// AIR.4F F4.4.1: the scene's mist appearance, authored in the Air window and stored in the scene (SceneDocument::mistRendering). The
// Engine builds each frame's AirMistRenderRequest from it; the mist simulation, Mist Emitters, the Editor's view choices (Show mist,
// quality preset) and the renderer's implementation switches are not part of it. A scene without the block uses these defaults,
// which are the values every scene had before the block existed. See Documentation/Air/AirArchitecture.md, AIR.4F F4.4.1.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

// AIR humidity H1: how the mist's small-scale detail is made. Worley: the flow-advected Worley multiply (with the optional curl warp and
// wisps), every scene's detail before H1. Billows: cloud-style erosion of the mist's thin edges by the sky's billowy detail noise,
// stronger where the air turns (EditorMist.hlsl, AirMistBillowFactor); cores keep their density.
enum class MistDetailMode : std::uint8_t
{
    Worley = 0,
    Billows = 1,
};

struct MistRenderSettings
{
    // Extinction multiplier (EditorMistPass::ExtinctionPerDensity per unit of mist density at 1).
    static constexpr float MaximumOpacity = 4.0f;
    // F4.1 Worley detail.
    static constexpr float MinimumDetailScale = 0.5f;
    static constexpr float MaximumDetailScale = 32.0f;
    // F4.4 curl warp.
    static constexpr float MaximumCurlStrength = 2.0f;
    static constexpr float MinimumCurlScale = 1.0f;
    static constexpr float MaximumCurlScale = 32.0f;
    // F4.4.2 wisps.
    static constexpr float MinimumWispScale = 2.0f;
    static constexpr float MaximumWispScale = 32.0f;
    // F4.3 lighting: the Henyey-Greenstein anisotropy's magnitude.
    static constexpr float MaximumAnisotropy = 0.9f;
    static constexpr float MaximumNearDistance = 1000.0f;
    static constexpr float MinimumNearTransition = 0.1f;
    static constexpr float MaximumNearTransition = 1000.0f;
    // AIR humidity H0: the ambient multiplier's range.
    static constexpr float MaximumAmbientScale = 4.0f;
    // AIR humidity H1: the billow noise tile's range in metres.
    static constexpr float MinimumBillowScale = 0.5f;
    static constexpr float MaximumBillowScale = 16.0f;
    // AIR humidity H2: the liquid water's droplet radius range in micrometres.
    static constexpr float MinimumDropletSize = 1.0f;
    static constexpr float MaximumDropletSize = 100.0f;

    float opacity = 1.0f;

    bool detail = true;
    float detailStrength = 0.5f;
    float detailScale = 4.0f;
    // AIR humidity H1: the detail's kind. A new MistRenderSettings (a new scene's mist) is Billows; a saved block without the key loads as
    // Worley, so existing scenes keep their look (SceneSerializer, CookedScene). billowStrength is the erosion where the air turns
    // fastest, billowStill the erosion in still air (both 0 to 1), billowScale the billow tile in metres.
    MistDetailMode detailMode = MistDetailMode::Billows;
    float billowStrength = 1.0f;
    float billowStill = 0.15f;
    float billowScale = 0.75f;
    // AIR humidity H2: the effective radius (micrometres) of the AIR field's liquid water droplets. The water draws as white mist of
    // extinction 3 LWC / (rho_w r_eff) (EditorMistPass, AirMistRender.hlsli).
    float dropletSize = 10.0f;

    bool curl = false;
    float curlStrength = 0.4f;
    float curlScale = 6.0f;
    float curlFlow = 1.0f;

    bool wisps = false;
    float wispStrength = 0.6f;
    float wispScale = 8.0f;

    // F4.4.2e density-dependent detail: finer, sharper wisps in thin mist and softer, broader detail in dense mist (0 to 1). Off by
    // default until its appearance is validated.
    bool densityDetail = false;
    float densityDetailStrength = 1.0f;

    bool lighting = true;
    bool sunShadows = true;
    float scattering = 1.0f;
    float anisotropy = 0.3f;
    float ambient = 0.0f;
    // AIR.4F.2d.2: the scattering color multiplying the mist's albedo (0 to 1 per channel; white is no change), and the
    // multiple-scattering strength (0 to 1; 0 is single scattering as before).
    std::array<float, 3> scatteringTint{1.0f, 1.0f, 1.0f};
    float multipleScattering = 0.0f;
    // AIR humidity H0 (Renderer/Passes/MistLightingModel.h): ambientScale multiplies the mean light that arrives at the mist (the haze
    // light cache's: sky and bounced light, indoors and out; 1 is physical), and multipleScatteringOctaves is the strength of the mist's
    // three scattering octaves (0 to 1; 0 is single scattering). They replace `ambient` and `multipleScattering`, which keep their earlier
    // meaning and are used only with ENGINE_MIST_AMBIENT_LEGACY=1 and ENGINE_MIST_MULTISCATTER=0 respectively.
    float ambientScale = 1.0f;
    float multipleScatteringOctaves = 1.0f;
    // AIR.4F.2d.3e: the indirect scattering strength (0 to 1; 0 is none, as before): the share of the sunlight that sunlit mist nearby
    // scatters toward shadowed mist which that mist receives. 1 is the full single-bounce estimate; it lights only shadowed mist.
    float indirectScattering = 0.0f;
    // AIR.4F.2d.3b: the AIR mist's near clearance: clear up to nearDistance metres from the camera, full strength nearTransition metres
    // beyond (a smoothstep in its extinction; 0: off). Independent of the environmental haze's clearance.
    float nearDistance = 0.0f;
    float nearTransition = 5.0f;

    bool operator==(const MistRenderSettings&) const = default;
};

// Every value finite and inside its control's range; a non-finite value takes its default.
inline MistRenderSettings SanitizeMistRenderSettings(MistRenderSettings settings) noexcept
{
    const MistRenderSettings defaults;
    const auto bound = [](float& value, float fallback, float minimum, float maximum)
    {
        value = std::isfinite(value) ? std::clamp(value, minimum, maximum) : fallback;
    };
    bound(settings.opacity, defaults.opacity, 0.0f, MistRenderSettings::MaximumOpacity);
    bound(settings.detailStrength, defaults.detailStrength, 0.0f, 1.0f);
    bound(settings.detailScale, defaults.detailScale, MistRenderSettings::MinimumDetailScale, MistRenderSettings::MaximumDetailScale);
    bound(settings.billowStrength, defaults.billowStrength, 0.0f, 1.0f);
    bound(settings.billowStill, defaults.billowStill, 0.0f, 1.0f);
    bound(settings.billowScale, defaults.billowScale, MistRenderSettings::MinimumBillowScale, MistRenderSettings::MaximumBillowScale);
    bound(settings.dropletSize, defaults.dropletSize, MistRenderSettings::MinimumDropletSize, MistRenderSettings::MaximumDropletSize);

    if(settings.detailMode != MistDetailMode::Worley && settings.detailMode != MistDetailMode::Billows)
    {
        settings.detailMode = MistDetailMode::Worley;
    }
    bound(settings.curlStrength, defaults.curlStrength, 0.0f, MistRenderSettings::MaximumCurlStrength);
    bound(settings.curlScale, defaults.curlScale, MistRenderSettings::MinimumCurlScale, MistRenderSettings::MaximumCurlScale);
    bound(settings.curlFlow, defaults.curlFlow, 0.0f, 1.0f);
    bound(settings.wispStrength, defaults.wispStrength, 0.0f, 1.0f);
    bound(settings.wispScale, defaults.wispScale, MistRenderSettings::MinimumWispScale, MistRenderSettings::MaximumWispScale);
    bound(settings.densityDetailStrength, defaults.densityDetailStrength, 0.0f, 1.0f);
    bound(settings.scattering, defaults.scattering, 0.0f, 1.0f);
    bound(settings.anisotropy, defaults.anisotropy, -MistRenderSettings::MaximumAnisotropy, MistRenderSettings::MaximumAnisotropy);
    bound(settings.ambient, defaults.ambient, 0.0f, 1.0f);

    for(float& channel : settings.scatteringTint)
    {
        bound(channel, 1.0f, 0.0f, 1.0f);
    }

    bound(settings.multipleScattering, defaults.multipleScattering, 0.0f, 1.0f);
    bound(settings.ambientScale, defaults.ambientScale, 0.0f, MistRenderSettings::MaximumAmbientScale);
    bound(settings.multipleScatteringOctaves, defaults.multipleScatteringOctaves, 0.0f, 1.0f);
    bound(settings.indirectScattering, defaults.indirectScattering, 0.0f, 1.0f);
    bound(settings.nearDistance, defaults.nearDistance, 0.0f, MistRenderSettings::MaximumNearDistance);
    bound(settings.nearTransition, defaults.nearTransition, MistRenderSettings::MinimumNearTransition, MistRenderSettings::MaximumNearTransition);
    return settings;
}

// Whether the settings are already sanitized (an edit is accepted only then).
inline bool ValidateMistRenderSettings(const MistRenderSettings& settings) noexcept
{
    return SanitizeMistRenderSettings(settings) == settings;
}
