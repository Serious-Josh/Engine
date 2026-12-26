#include "Scene/LevelEnvironment.h"

#include <algorithm>
#include <cmath>

namespace LevelStreaming
{
namespace
{
float Volume(const Level& level)
{
    float volume = 0.0f;

    for(const LevelBounds& box : level.settings.bounds)
    {
        const Vector3 size = box.maximum - box.minimum;
        volume += size.x * size.y * size.z;
    }

    return volume;
}

std::array<float, 3> Lerp(const std::array<float, 3>& from, const std::array<float, 3>& to, float weight)
{
    return {std::lerp(from[0], to[0], weight), std::lerp(from[1], to[1], weight), std::lerp(from[2], to[2], weight)};
}

// An effect that is off has no strength, so it fades in and out instead of switching.
void BlendEffect(bool& enabled, float& strength, bool fromEnabled, float from, bool toEnabled, float to, float weight)
{
    enabled = fromEnabled || toEnabled;
    strength = std::lerp(fromEnabled ? from : 0.0f, toEnabled ? to : 0.0f, weight);
}
}

std::optional<std::size_t> EnvironmentChooser::Update(std::span<const EnvironmentViewer> viewers, const Controller& controller,
    const std::function<bool(std::size_t)>& eligible)
{
    const auto viewer = std::ranges::max_element(viewers, {}, &EnvironmentViewer::priority);
    std::optional<std::size_t> best;

    if(viewer != viewers.end())
    {
        const std::span<const Level> levels = controller.Levels();

        for(const std::size_t index : controller.Watched())
        {
            const float reach = index == m_level ? LeaveMargin : 0.0f;

            if(!eligible(index) || controller.DistanceTo(index, viewer->position) > reach)
            {
                continue;
            }

            const int priority = levels[index].settings.priority;

            if(!best || priority > levels[*best].settings.priority ||
                (priority == levels[*best].settings.priority && Volume(levels[index]) < Volume(levels[*best])))
            {
                best = index;
            }
        }
    }

    m_level = best;
    return best;
}

EnvironmentalHazeSettings BlendHaze(const EnvironmentalHazeSettings& from, const EnvironmentalHazeSettings& to, float weight)
{
    if(weight >= 1.0f || from == to)
    {
        return to;
    }

    if(weight <= 0.0f || (!from.enabled && !to.enabled))
    {
        return from;
    }

    // Density blends, not distance: haze that is off has none and takes the other's look.
    const EnvironmentalHazeSettings& start = from.enabled ? from : to;
    const EnvironmentalHazeSettings& end = to.enabled ? to : from;
    const float extinction = std::lerp(from.enabled ? 1.0f / from.attenuationDistance : 0.0f,
        to.enabled ? 1.0f / to.attenuationDistance : 0.0f, weight);
    EnvironmentalHazeSettings result = end;
    result.enabled = extinction * EnvironmentalHazeSettings::MaximumAttenuationDistance >= 1.0f;
    result.attenuationDistance = result.enabled ? (std::max)(1.0f / extinction, EnvironmentalHazeSettings::MinimumAttenuationDistance) :
        EnvironmentalHazeSettings::MaximumAttenuationDistance;
    result.color = Lerp(start.color, end.color, weight);
    result.nearDistance = std::lerp(start.nearDistance, end.nearDistance, weight);
    result.nearTransition = std::lerp(start.nearTransition, end.nearTransition, weight);
    result.ambient = std::lerp(start.ambient, end.ambient, weight);
    result.heightBounds = start.heightBounds || end.heightBounds;

    if(result.heightBounds)
    {
        // Haze without a height limit is a layer so deep that nothing is outside it.
        constexpr float Deep = EnvironmentalHazeSettings::MaximumHeight;
        result.baseHeight = std::lerp(start.heightBounds ? start.baseHeight : -Deep, end.heightBounds ? end.baseHeight : -Deep, weight);
        result.maxHeight = std::lerp(start.heightBounds ? start.maxHeight : Deep, end.heightBounds ? end.maxHeight : Deep, weight);
        result.heightTransition = std::lerp(start.heightBounds ? start.heightTransition : end.heightTransition,
            end.heightBounds ? end.heightTransition : start.heightTransition, weight);
    }

    return result;
}

MistRenderSettings BlendMist(const MistRenderSettings& from, const MistRenderSettings& to, float weight)
{
    if(weight >= 1.0f || from == to)
    {
        return to;
    }

    if(weight <= 0.0f)
    {
        return from;
    }

    const auto blend = [&](float MistRenderSettings::* field)
    {
        return std::lerp(from.*field, to.*field, weight);
    };
    // What cannot blend (lighting, sun shadows) changes halfway.
    MistRenderSettings result = weight < 0.5f ? from : to;

    for(float MistRenderSettings::* field : {&MistRenderSettings::opacity, &MistRenderSettings::detailScale, &MistRenderSettings::curlScale,
        &MistRenderSettings::curlFlow, &MistRenderSettings::wispScale, &MistRenderSettings::scattering, &MistRenderSettings::anisotropy,
        &MistRenderSettings::ambient, &MistRenderSettings::multipleScattering, &MistRenderSettings::indirectScattering,
        &MistRenderSettings::ambientScale, &MistRenderSettings::multipleScatteringOctaves,
        &MistRenderSettings::billowStrength, &MistRenderSettings::billowStill, &MistRenderSettings::billowScale,
        &MistRenderSettings::dropletSize,
        &MistRenderSettings::nearDistance, &MistRenderSettings::nearTransition})
    {
        result.*field = blend(field);
    }

    result.scatteringTint = Lerp(from.scatteringTint, to.scatteringTint, weight);
    BlendEffect(result.detail, result.detailStrength, from.detail, from.detailStrength, to.detail, to.detailStrength, weight);
    BlendEffect(result.curl, result.curlStrength, from.curl, from.curlStrength, to.curl, to.curlStrength, weight);
    BlendEffect(result.wisps, result.wispStrength, from.wisps, from.wispStrength, to.wisps, to.wispStrength, weight);
    BlendEffect(result.densityDetail, result.densityDetailStrength, from.densityDetail, from.densityDetailStrength, to.densityDetail,
        to.densityDetailStrength, weight);
    return result;
}

CameraExposure BlendExposure(const CameraExposure& from, const CameraExposure& to, float weight, float startEV100)
{
    if(weight >= 1.0f || from == to)
    {
        return to;
    }

    CameraExposure result = to;

    if(to.mode == ExposureMode::Manual)
    {
        const double manual = Photometry::ManualEV100(to);
        const double wanted = std::lerp(double(startEV100), manual - double(to.compensation), double(weight));
        result.compensation = std::clamp(float(manual - wanted), -CameraExposure::MaximumCompensation, CameraExposure::MaximumCompensation);
        return result;
    }

    if(from.mode == ExposureMode::Auto)
    {
        for(float CameraExposure::* field : {&CameraExposure::compensation, &CameraExposure::meteringMinEV100,
            &CameraExposure::meteringMaxEV100, &CameraExposure::lowPercentile, &CameraExposure::highPercentile})
        {
            result.*field = std::lerp(from.*field, to.*field, weight);
        }
    }

    return result;
}

const EnvironmentValues& EnvironmentBlend::Advance(std::optional<std::size_t> level, const EnvironmentValues& target, float seconds,
    float deltaSeconds, float effectiveEV100)
{
    if(!m_started || level != m_level)
    {
        m_from = m_shown;
        m_startEV100 = effectiveEV100;
        m_seconds = m_started && std::isfinite(effectiveEV100) ? (std::max)(seconds, 0.0f) : 0.0f;
        m_elapsed = 0.0f;
        m_level = level;
        m_started = true;
    }

    m_elapsed += (std::max)(deltaSeconds, 0.0f);

    if(!Blending())
    {
        m_shown = target;
        return m_shown;
    }

    const float linear = m_elapsed / m_seconds;
    const float weight = linear * linear * (3.0f - 2.0f * linear);
    m_shown.haze = BlendHaze(m_from.haze, target.haze, weight);
    m_shown.mist = BlendMist(m_from.mist, target.mist, weight);
    m_shown.exposure = BlendExposure(m_from.exposure, target.exposure, weight, m_startEV100);
    return m_shown;
}
}
