#include "Scene/LevelProxyPresenter.h"

#include "Core/Log.h"
#include "Ecs/Registry.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/FileSceneRuntime.h"
#include "Scene/LevelStreaming.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <exception>
#include <limits>
#include <map>
#include <string>

namespace
{
// Levels looked at per frame, so a World of thousands costs the same as one of hundreds.
constexpr std::size_t LevelsPerFrame = 256;
// A stand-in is made before it is needed and kept a while after, as shares of the distance it shows at.
constexpr float MakeWithin = 1.1f;
constexpr float ReleaseBeyond = 1.25f;
// So one at the edge does not flicker.
constexpr float HideBeyond = 1.02f;
// Main-thread time a frame may spend making them.
constexpr std::chrono::microseconds MakeBudget{500};

float NearestViewer(const LevelStreaming::Controller& levels, std::size_t level, std::span<const PlacementTranslation> viewers)
{
    float nearest = std::numeric_limits<float>::infinity();

    for(const PlacementTranslation& viewer : viewers)
    {
        nearest = (std::min)(nearest, levels.DistanceTo(level, viewer));
    }

    return nearest;
}
}

void LevelProxyPresenter::Forget() noexcept
{
    m_standIns.clear();
    m_wanted.clear();
    m_runtimeIdentity = 0;
    m_cursor = 0;
    m_statistics = {};
}

std::optional<std::size_t> LevelProxyPresenter::LevelOfSlot(std::size_t slot) const noexcept
{
    for(const auto& [level, standIn] : m_standIns)
    {
        if(standIn.slot == slot)
        {
            return level;
        }
    }

    return std::nullopt;
}

void LevelProxyPresenter::Release(FileSceneRuntime& runtime, Renderer& renderer, const StandIn& standIn) noexcept
{
    runtime.ReleaseRuntimeSlot(standIn.slot, FileSceneRuntime::LastSubmissionFence(renderer), &renderer);
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(shadow && shadow->Generation() == m_shadowGeneration && shadow->IsRuntimeEntity(standIn.entity))
    {
        shadow->DestroyRuntimeEntity(standIn.entity);
    }
}

bool LevelProxyPresenter::Make(FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, Renderer& renderer,
    const LevelStreaming::Controller& levels, std::size_t level, const Frame& frame)
{
    std::string error;

    if(runtime.RuntimeSlotCapacity(renderer) <= frame.slotsToLeave &&
        // Room for everything wanted at once: each growth rebuilds the scene's slot tables.
        (!frame.mayGrow || !runtime.ReserveRuntimeSlots(renderer, frame.slotsToLeave + (std::max<std::size_t>)(m_wanted.size(), 1), error)))
    {
        return false;
    }

    const LevelStreaming::Level& source = levels.Levels()[level];
    SceneEcsShadow& shadow = *runtime.GetEcsShadow();
    StandIn standIn;
    standIn.asset = source.settings.proxy;
    standIn.position = source.position.ToFloat();
    standIn.rotation = source.rotation;
    standIn.withinReach = true;

    try
    {
        standIn.entity = shadow.CreateRuntimeEntity(0, "stand-in-" + source.id, "Stand-in");
        SceneEcs::MeshRenderer mesh;
        mesh.meshReference = standIn.asset.mesh;
        mesh.materialReference = standIn.asset.material;
        shadow.MutableRegistry().Add(standIn.entity, std::move(mesh));
    }
    catch(const std::exception& exception)
    {
        Log::Warning("The stand-in of Local Level " + source.id + " could not be made: " + exception.what());

        if(standIn.entity != Ecs::NullEntity)
        {
            shadow.DestroyRuntimeEntity(standIn.entity);
        }

        return false;
    }

    Transform transform;
    transform.position = standIn.position;
    transform.rotation = standIn.rotation;
    const std::optional<RenderObjectID> slot = runtime.TakeRuntimeSlot(standIn.entity, transform);

    if(!slot)
    {
        shadow.DestroyRuntimeEntity(standIn.entity);
        return false;
    }

    standIn.slot = *slot;
    // Hidden until Advance decides; a reused slot may have been hidden or not.
    runtime.GetScene().SetSlotsRendered(std::array{*slot}, false);
    const bool presented = catalog.FindPublishedMaterial(standIn.asset.material, renderer) ?
        runtime.PresentRuntimeSlotPending(*slot, catalog, error) : runtime.AwaitRuntimeSlotBinding(*slot, error);

    if(!presented)
    {
        Log::Warning("The stand-in of Local Level " + source.id + " cannot be drawn: " + error);
    }

    if(std::getenv("ENGINE_PROXY_TRACE")) { Log::Info("PROXYTRACE|made|" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) + "|" + source.id + "|presented=" + std::to_string(presented)); }

    // Kept even then, so it is not tried again every frame.
    m_standIns.emplace(level, std::move(standIn));
    return true;
}

void LevelProxyPresenter::Advance(FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, Renderer& renderer,
    const LevelStreaming::Controller& levels, const Frame& frame)
{
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!shadow)
    {
        Forget();
        return;
    }

    if(m_runtimeIdentity != runtime.GetRuntimeIdentity())
    {
        Forget();
        m_runtimeIdentity = runtime.GetRuntimeIdentity();
        m_shadowGeneration = shadow->Generation();
    }
    else if(m_shadowGeneration != shadow->Generation())
    {
        // The registry was rebuilt without the entities; the slots are still there.
        for(const auto& [level, standIn] : m_standIns)
        {
            runtime.ReleaseRuntimeSlot(standIn.slot, FileSceneRuntime::LastSubmissionFence(renderer), &renderer);
        }

        m_standIns.clear();
        m_wanted.clear();
        m_shadowGeneration = shadow->Generation();
    }

    const std::size_t count = levels.Levels().size();

    for(std::size_t step = 0; frame.enabled && step < (std::min)(LevelsPerFrame, count); ++step)
    {
        m_cursor = (m_cursor + 1) % count;
        const LevelStreamingSettings& settings = levels.Levels()[m_cursor].settings;
        const auto held = m_standIns.find(m_cursor);

        if(held == m_standIns.end() && (!settings.proxy || settings.proxyDistance <= 0.0f))
        {
            continue;
        }

        const float distance = NearestViewer(levels, m_cursor, frame.viewers);

        if(held != m_standIns.end())
        {
            held->second.withinReach = distance <= settings.proxyDistance * (held->second.withinReach ? HideBeyond : 1.0f);

            if(distance > settings.proxyDistance * ReleaseBeyond && frame.mayRestructure)
            {
                Release(runtime, renderer, held->second);
                m_standIns.erase(held);
            }
        }
        else if(distance <= settings.proxyDistance * MakeWithin && std::ranges::find(m_wanted, m_cursor) == m_wanted.end())
        {
            m_wanted.push_back(m_cursor);
        }
    }

    // Baked again, moved, or gone from the World. One whose level is shown waits: the level may still be moving.
    const auto current = [&](std::size_t level, const StandIn& standIn)
    {
        if(level >= count)
        {
            return false;
        }

        const LevelStreaming::Level& source = levels.Levels()[level];
        const Vector3 position = source.position.ToFloat();
        const bool moved = position.x != standIn.position.x || position.y != standIn.position.y || position.z != standIn.position.z ||
            source.rotation.x != standIn.rotation.x || source.rotation.y != standIn.rotation.y || source.rotation.z != standIn.rotation.z;
        const SceneLevels::LevelRow* row = runtime.GetLevelTable().Find(level + 1);
        return standIn.asset == source.settings.proxy && (!moved || (row && row->revealed));
    };

    for(auto held = m_standIns.begin(); frame.mayRestructure && held != m_standIns.end();)
    {
        if(current(held->first, held->second))
        {
            ++held;
            continue;
        }

        Release(runtime, renderer, held->second);
        held = m_standIns.erase(held);
    }

    // Their materials join the material table together, as a level's do; a spawned object's would go one at a time.
    bool admitted = true;

    if(frame.enabled && frame.mayRestructure && !m_wanted.empty())
    {
        std::map<std::string, std::uint32_t> materials;

        for(const std::size_t level : m_wanted)
        {
            if(level < count && levels.Levels()[level].settings.proxy)
            {
                materials.emplace(levels.Levels()[level].settings.proxy.material, 1);
            }
        }

        std::string error;
        // A failure is left to each stand-in's own admission, which reports it.
        admitted = catalog.AdmitLevelMaterials(renderer, materials, std::chrono::nanoseconds(MakeBudget).count(), error) !=
            FileSceneAssetCatalog::MaterialAdmissionStep::Wait;
    }

    // The nearest first, as many as the frame's share allows and at least one.
    if(frame.enabled && frame.mayRestructure && admitted && !m_wanted.empty())
    {
        const auto nearer = [&](std::size_t left, std::size_t right)
        {
            return left < count && (right >= count || NearestViewer(levels, left, frame.viewers) < NearestViewer(levels, right, frame.viewers));
        };
        const auto started = std::chrono::steady_clock::now();

        while(!m_wanted.empty())
        {
            const auto next = std::min_element(m_wanted.begin(), m_wanted.end(), nearer);
            const std::size_t level = *next;

            if(level < count && levels.Levels()[level].settings.proxy && !m_standIns.contains(level) &&
                !Make(runtime, catalog, renderer, levels, level, frame))
            {
                break;
            }

            m_wanted.erase(next);

            if(std::chrono::steady_clock::now() - started >= MakeBudget)
            {
                break;
            }
        }
    }

    m_statistics = {m_standIns.size(), 0};

    for(auto& [level, standIn] : m_standIns)
    {
        if(level >= count)
        {
            continue;
        }

        const SceneLevels::LevelRow* row = runtime.GetLevelTable().Find(level + 1);
        standIn.textured = standIn.textured || catalog.AreMaterialTexturesReady(standIn.asset.material);

        if(static const bool trace = std::getenv("ENGINE_PROXY_TRACE") != nullptr; trace && !standIn.traced && standIn.textured &&
            runtime.GetScene().GetSlots()[standIn.slot].GetMesh())
        {
            standIn.traced = true;
            Log::Info("PROXYTRACE|ready|" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()) + "|" + levels.Levels()[level].id);
        }

        const bool rendered = frame.enabled && standIn.textured && standIn.withinReach && row && row->eyeVisible && !row->revealed;

        if(rendered != standIn.rendered)
        {
            runtime.GetScene().SetSlotsRendered(std::array{static_cast<RenderObjectID>(standIn.slot)}, rendered);
            standIn.rendered = rendered;
        }

        m_statistics.shown += rendered ? 1 : 0;
    }
}
