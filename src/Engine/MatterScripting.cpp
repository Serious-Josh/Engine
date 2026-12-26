#include "Engine/MatterScripting.h"

#include "Core/Log.h"
#include "Engine/Engine.h"
#include "Renderer/Matter/MatterReference.h"
#include "Renderer/Renderer.h"
#include "Scene/Matter/MatterComponents.h"
#include "Scene/Matter/MatterSubstanceRows.h"
#include "assets/SubstanceAsset.h"

#include <algorithm>
#include <cmath>

namespace
{
    // Requests a frame takes at most (the rest wait), the frames a burst's emitter is kept (a volume at a reduced tier steps every
    // few frames: the burst fires on its next step), and the frames a substance burst waits for its substance to load.
    constexpr std::size_t MaximumRequests = 64;
    constexpr std::uint32_t BurstFrames = 8;
    constexpr std::uint32_t SubstanceWaitFrames = 120;
    constexpr std::uint32_t MaximumBurstCount = 16384;
}

bool MatterScriptService::SpawnBurst(const Scripting::MatterBurstRequest& request)
{
    if(!MatterSystem::EnabledByEnvironment() || request.count == 0 || bursts.size() >= 4 * MaximumRequests ||
        (request.substance.empty() == request.emitterKey.empty()) || !std::isfinite(request.position[0]) ||
        !std::isfinite(request.position[1]) || !std::isfinite(request.position[2]))
    {
        return false;
    }

    Scripting::MatterBurstRequest kept = request;
    kept.count = (std::min)(kept.count, MaximumBurstCount);
    kept.speed = std::clamp(std::isfinite(kept.speed) ? kept.speed : 1.0f, 0.0f, 100.0f);
    kept.spreadDegrees = std::clamp(std::isfinite(kept.spreadDegrees) ? kept.spreadDegrees : 180.0f, 0.0f, 180.0f);
    bursts.push_back(std::move(kept));
    return true;
}

bool MatterScriptService::SetEmitterRate(const std::string& objectKey, float rate)
{
    if(!MatterSystem::EnabledByEnvironment() || !std::isfinite(rate) || rate < 0.0f)
    {
        return false;
    }

    rates[objectKey] = (std::min)(rate, 1.0e6f);
    return true;
}

bool MatterScriptService::SetVolumeEnabled(const std::string& objectKey, bool enabled)
{
    if(!MatterSystem::EnabledByEnvironment())
    {
        return false;
    }

    volumes[objectKey] = enabled;
    return true;
}

std::uint32_t MatterScriptService::EmitFromImpact(const float (&position)[3], float speed, float area)
{
    const MatterReference::ImpactSprayPlan plan = MatterReference::ImpactSpray(speed, area);

    if(!MatterSystem::EnabledByEnvironment() || plan.parcels == 0 || impacts.size() >= MaximumRequests ||
        !std::isfinite(position[0]) || !std::isfinite(position[1]) || !std::isfinite(position[2]))
    {
        return 0;
    }

    impacts.push_back({{position[0], position[1], position[2]}, speed, area});
    return plan.parcels;
}

std::uint32_t MatterScriptService::GetVolumeCount(const std::string& objectKey) const
{
    const std::uint64_t key = MatterObjectKey(objectKey);
    const MatterStatistics& statistics = m_renderer.GetMatterStatistics();
    const auto found = std::find_if(statistics.volumes.begin(), statistics.volumes.end(),
        [key](const MatterVolumeStatistics& volume) { return volume.key == key; });
    return found != statistics.volumes.end() ? found->live : 0u;
}

void MatterScriptService::Clear()
{
    bursts.clear();
    impacts.clear();
    rates.clear();
    volumes.clear();
}

void Engine::ApplyMatterScripts(FileBackedDemoScene* scene, MatterFrameInput& frame, std::size_t sceneRows)
{
    MatterScriptService& service = m_matterScripts;
    const std::uint64_t identity = scene ? scene->GetRuntimeIdentity() : 0;

    // Overrides last for the game session in the scene they were made in.
    if(!m_gameRuntime.IsActive() || identity != m_matterScriptScene)
    {
        service.Clear();
        m_matterBursts.clear();
        m_matterScriptScene = identity;
    }

    if(!scene || !scene->m_runtime)
    {
        return;
    }

    const FileSceneRuntime& runtime = *scene->m_runtime;

    // Volumes switched off (their emitters with them), then emitter rates.
    if(!service.volumes.empty())
    {
        std::vector<std::uint64_t> off;

        for(const auto& [objectKey, enabled] : service.volumes)
        {
            if(!enabled)
            {
                off.push_back(MatterObjectKey(objectKey));
            }
        }

        const auto isOff = [&](std::uint64_t key) { return std::find(off.begin(), off.end(), key) != off.end(); };
        std::erase_if(frame.volumes, [&](const MatterVolumeInput& volume) { return isOff(volume.key); });
        std::erase_if(frame.emitters, [&](const MatterEmitterInput& emitter) { return isOff(emitter.volumeKey); });
    }

    for(const auto& [objectKey, rate] : service.rates)
    {
        const std::uint64_t key = MatterObjectKey(objectKey);

        for(MatterEmitterInput& emitter : frame.emitters)
        {
            if(emitter.key == key)
            {
                emitter.rate = rate;
            }
        }
    }

    // The smallest running, non-weather volume containing a place (0: none).
    const auto volumeAt = [&](const float (&position)[3]) -> std::uint64_t
    {
        std::uint64_t best = 0;
        float smallest = 0.0f;

        for(const MatterVolumeInput& volume : frame.volumes)
        {
            if(volume.weather || volume.frozen)
            {
                continue;
            }

            const Matrix4 inverse = volume.world.Inverse();
            bool inside = true;

            for(int axis = 0; axis < 3 && inside; ++axis)
            {
                const float local = inverse.m[axis][0] * position[0] + inverse.m[axis][1] * position[1] + inverse.m[axis][2] * position[2] +
                    inverse.m[axis][3];
                inside = std::abs(local) <= 0.5f;
            }

            const float size = std::abs(volume.world.m[0][0] * volume.world.m[1][1] * volume.world.m[2][2]);

            if(inside && (best == 0 || size < smallest))
            {
                best = volume.key;
                smallest = size;
            }
        }

        return best;
    };

    const auto newBurst = [&](std::uint64_t volumeKey, const float (&position)[3]) -> MatterEmitterInput&
    {
        ActiveMatterBurst& burst = m_matterBursts.emplace_back();
        burst.framesLeft = BurstFrames;
        burst.emitter.key = 0xB0857000'00000000ull ^ (++m_matterBurstSerial * 0x9E3779B97F4A7C15ull);
        burst.emitter.volumeKey = volumeKey;
        burst.emitter.pose = Matrix4::Translation(Vector3{position[0], position[1], position[2]});
        burst.emitter.shape = 0;
        burst.emitter.rate = 0.0f;
        burst.emitter.burstInterval = 0.0f;
        burst.emitter.rateCap = 1.0e6f;
        return burst.emitter;
    };

    // Bursts: a substance's (once a capture loaded it) or as an emitter emits.
    std::size_t taken = 0;

    for(auto request = service.bursts.begin(); request != service.bursts.end() && taken < MaximumRequests;)
    {
        const std::uint64_t volumeKey = volumeAt(request->position);
        bool done = true;

        if(volumeKey == 0)
        {
            Log::Info("Matter script: a burst outside every running volume is dropped.");
        }
        else if(!request->emitterKey.empty())
        {
            const std::uint64_t key = MatterObjectKey(request->emitterKey);
            const auto source = std::find_if(frame.emitters.begin(), frame.emitters.end(),
                [key](const MatterEmitterInput& emitter) { return emitter.key == key; });

            if(source != frame.emitters.end())
            {
                const MatterEmitterInput copy = *source;
                MatterEmitterInput& emitter = newBurst(volumeKey, request->position);
                const Matrix4 pose = emitter.pose;
                const std::uint64_t burstKey = emitter.key;
                emitter = copy;
                emitter.key = burstKey;
                emitter.volumeKey = volumeKey;
                emitter.pose = copy.pose;
                emitter.pose.m[0][3] = pose.m[0][3];
                emitter.pose.m[1][3] = pose.m[1][3];
                emitter.pose.m[2][3] = pose.m[2][3];
                emitter.rate = 0.0f;
                emitter.burstCount = request->count;
                emitter.burstInterval = 0.0f;
                emitter.capacity = (std::max)(request->count, 64u);
                emitter.liftFromSurfaces = false;
            }
            else
            {
                Log::Info("Matter script: the burst's emitter is not running; the burst is dropped.");
            }
        }
        else if(const std::optional<std::uint32_t> row = runtime.MatterSubstanceRowOf(request->substance))
        {
            MatterEmitterInput& emitter = newBurst(volumeKey, request->position);
            emitter.substance = *row;
            emitter.burstCount = request->count;
            emitter.capacity = (std::max)(request->count, 64u);
            emitter.speedMinimum = 0.5f * request->speed;
            emitter.speedMaximum = request->speed;
            emitter.spreadDegrees = request->spreadDegrees;
            emitter.temperatureMinimum = frame.ambientTemperature;
            emitter.temperatureMaximum = frame.ambientTemperature;
        }
        else
        {
            // Not loaded yet: the next capture loads it; past the wait it is dropped.
            runtime.RequestMatterSubstance(request->substance);
            done = ++m_matterBurstWaits[request->substance] > SubstanceWaitFrames;

            if(done)
            {
                Log::Warning("Matter script: substance " + request->substance + " cannot be used; the burst is dropped.");
            }
        }

        ++taken;
        request = done ? service.bursts.erase(request) : request + 1;
    }

    if(service.bursts.empty())
    {
        m_matterBurstWaits.clear();
    }

    // The water system's impact spray: water drops (Engine's own Spray row, placed while a spray burst lives) thrown up and out from
    // the impact.
    std::optional<std::uint32_t> sprayRow;
    const bool sprayWanted = !service.impacts.empty() ||
        std::any_of(m_matterBursts.begin(), m_matterBursts.end(), [](const ActiveMatterBurst& burst) { return burst.spray; });

    if(sprayWanted)
    {
        if(std::optional<SubstanceData> water = Substances::Preset("Water"))
        {
            water->lifetime = 4.0f;
            water->productSubstance.clear();
            water->features &= ~(SubstanceFeature::PhaseChange | SubstanceFeature::Thermal | SubstanceFeature::Coupling);

            if(EngineSubstanceRows::Place(frame.substances, EngineSubstanceRows::Spray, MatterSubstanceRow(*water), sceneRows))
            {
                sprayRow = EngineSubstanceRows::Spray;
            }
        }
    }

    for(const MatterScriptService::Impact& impact : service.impacts)
    {
        const std::uint64_t volumeKey = volumeAt(impact.position);
        const MatterReference::ImpactSprayPlan plan = MatterReference::ImpactSpray(impact.speed, impact.area);

        if(!sprayRow || volumeKey == 0 || plan.parcels == 0)
        {
            continue;
        }

        MatterEmitterInput& emitter = newBurst(volumeKey, impact.position);
        m_matterBursts.back().spray = true;
        emitter.burstCount = plan.parcels;
        emitter.capacity = (std::max)(plan.parcels, 64u);
        emitter.speedMinimum = plan.speedMinimum;
        emitter.speedMaximum = plan.speedMaximum;
        emitter.spreadDegrees = 60.0f;
        emitter.radiusMinimum = plan.radiusMinimum;
        emitter.radiusMaximum = plan.radiusMaximum;
        emitter.temperatureMinimum = frame.ambientTemperature;
        emitter.temperatureMaximum = frame.ambientTemperature;
    }

    service.impacts.clear();

    // The bursts' emitters, kept a few frames (their burst fires once, on the volume's next step), whose volume still runs.
    for(auto burst = m_matterBursts.begin(); burst != m_matterBursts.end();)
    {
        const bool running = std::any_of(frame.volumes.begin(), frame.volumes.end(),
            [&](const MatterVolumeInput& volume) { return volume.key == burst->emitter.volumeKey; });

        if(burst->framesLeft == 0 || !running || (burst->spray && !sprayRow))
        {
            burst = m_matterBursts.erase(burst);
            continue;
        }

        --burst->framesLeft;

        if(burst->spray)
        {
            burst->emitter.substance = *sprayRow;
        }

        frame.emitters.push_back(burst->emitter);
        ++burst;
    }
}
