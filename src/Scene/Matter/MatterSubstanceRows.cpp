// Matter MP3b: a substance's GPU row (MatterSubstanceRows.h), moved out of SceneMatterCapture.cpp for the Substance preview.
#include "Scene/Matter/MatterSubstanceRows.h"

#include "Renderer/ColorSpace.h"
#include "Renderer/Matter/MatterReference.h"
#include "assets/SubstanceAsset.h"

#include <algorithm>

MatterSubstanceGpu MatterSubstanceRow(const SubstanceData& data)
{
    MatterSubstanceGpu gpu;
    gpu.density = data.density;
    gpu.dragFactor = data.dragFactor;
    gpu.restitution = data.restitution;
    gpu.friction = data.friction;
    gpu.response = static_cast<std::uint32_t>(data.response);
    gpu.features = data.features;
    gpu.blend = static_cast<std::uint32_t>(data.appearance.blend);
    gpu.spriteShape = static_cast<std::uint32_t>(data.appearance.spriteShape);
    gpu.lifetime = data.lifetime;
    gpu.importanceWeight = data.importanceWeight;
    gpu.drawScale = data.appearance.drawScale;
    gpu.colorVariance = data.appearance.colorVariance;
    gpu.liftThreshold = data.liftThreshold;
    // MP1: the motion, thermal, phase-change and combustion constants.
    gpu.shape = static_cast<std::uint32_t>(data.shape);
    gpu.specificHeat = data.specificHeat;
    gpu.emissivity = data.emissivity;
    gpu.meltingPoint = data.meltingPoint;
    gpu.boilingPoint = data.boilingPoint;
    // MP2: the look. Streaks, the phase function (MatterReference::Phase: droplets scatter forward, Henyey-Greenstein g 0.85; fine
    // dust, soot and ash that a light breeze lifts (2 m/s or less) or that are not round scatter evenly; anything else is a matte
    // ball), droplet lenses; the sprite atlas once its
    // texture is resident (CaptureMatter polls it).
    gpu.streak = static_cast<std::uint32_t>(data.appearance.streak);
    gpu.lens = data.appearance.lens ? 1u : 0u;
    gpu.readability = std::clamp(data.appearance.readability, 0.0f, 1.0f);
    gpu.backgroundContrast = std::clamp(data.appearance.backgroundContrast, 0.0f, 1.0f);
    gpu.glowGain = std::clamp(data.appearance.glowGain, 0.0f, SubstanceAppearance::MaximumGlowGain);
    gpu.atlasColumns = (std::max)(data.appearance.atlasColumns, 1u);
    gpu.atlasRows = (std::max)(data.appearance.atlasRows, 1u);
    gpu.latentHeatFusion = data.latentHeatFusion;
    gpu.latentHeatVaporization = data.latentHeatVaporization;
    gpu.ignitionTemperature = data.ignitionTemperature;
    gpu.burnRate = data.burnRate;
    // A droplet: a phase-changing substance that freezes, or a round one that boils and does not melt (water, not ice or snow).
    const bool phaseChange = (data.features & SubstanceFeature::PhaseChange) != 0;
    gpu.liquid = phaseChange && (!data.frozenSubstance.empty() ||
        (data.meltedSubstance.empty() && data.shape == SubstanceShape::Sphere && data.latentHeatVaporization > 0.0f)) ? 1u : 0u;

    if(gpu.liquid != 0u)
    {
        gpu.phase = MatterPhase::HenyeyGreenstein;
        gpu.phaseG = 0.85f;
    }
    else if(data.liftThreshold > 0.0f && (data.liftThreshold <= 2.0f || data.shape != SubstanceShape::Sphere))
    {
        gpu.phase = MatterPhase::Isotropic;
    }
    else
    {
        gpu.phase = MatterPhase::DiffuseSphere;
    }

    // Working color space: the authored albedo (linear Rec.709, or another input mode) in the renderer's space.
    float albedo[3] = {data.albedo[0], data.albedo[1], data.albedo[2]};

    if(const ColorInput input = ColorSpace::WithTestPurity(data.albedoInput); !input.IsDefault())
    {
        ColorSpace::WorkingFromAuthored(albedo, input);
    }
    else
    {
        ColorSpace::WorkingFromAsset(albedo);
    }

    for(int channel = 0; channel < 3; ++channel)
    {
        gpu.albedo[channel] = std::clamp(albedo[channel], 0.0f, 1.0f);
    }

    // MP3a (MD21): aerosol folding: a diameter threshold (radius on the GPU) and the fold target's density and color (working space).
    float foldColor[3] = {data.foldMistColor[0], data.foldMistColor[1], data.foldMistColor[2]};

    if(const ColorInput input = ColorSpace::WithTestPurity(data.foldMistInput); !input.IsDefault())
    {
        ColorSpace::WorkingFromAuthored(foldColor, input);
    }
    else
    {
        ColorSpace::WorkingFromAsset(foldColor);
    }

    for(int channel = 0; channel < 3; ++channel)
    {
        gpu.foldColor[channel] = std::clamp(foldColor[channel], 0.0f, 1.0f);
    }

    const bool aerosol = data.aerosolRadius > 0.0f && data.foldDensityPerKg > 0.0f;
    gpu.aerosolRadius = aerosol ? data.aerosolRadius : 0.0f;
    gpu.foldDensityPerKg = data.foldDensityPerKg;
    // MP4 (design §9): the deposit, for substances with the Surface feature (the mark's template comes from Engine, per frame).
    const bool surface = (data.features & SubstanceFeature::Surface) != 0;
    gpu.depositChannel = surface ? static_cast<std::uint32_t>(data.depositChannel) : 0u;
    gpu.depositPerKg = surface ? data.depositPerKg : 0.0f;
    gpu.markSize = data.markSize;
    return gpu;
}
