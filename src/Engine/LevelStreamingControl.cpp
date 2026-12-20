// Runs the open World's level streaming: feeds LevelStreaming::Controller the sources and the levels' states, and carries its
// decisions out through the level loads and unloads of EditorMembership.cpp.
#include "Engine/Engine.h"

#include "Core/Log.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Project/ProjectPaths.h"
#include "Project/ProjectWorkspace.h"
#include "Renderer/MemoryBudget.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <unordered_set>

namespace
{
constexpr const char* EditorOwner = "Editor";
constexpr const char* EditorCamera = "Editor camera";
// Placements, streaming settings and unsaved edits reach the controller this often.
// How many levels are compared with the scene per frame.
constexpr std::size_t RefreshedPerFrame = 8;
}

ProjectCompositeWorld::LevelChoice Engine::EditorLevelChoice() const
{
    // Measurements: every World opens around the camera.
    static const bool always = std::getenv("ENGINE_LEVELS_AROUND_CAMERA") != nullptr;
    const ProjectWorkspace::EveryWorldLevels saved = m_projectWorkspace ? m_projectWorkspace->GetEveryWorldLevels() :
        ProjectWorkspace::EveryWorldLevels{};
    return [unloaded = std::unordered_set<std::string>(saved.unloaded.begin(), saved.unloaded.end()),
        around = std::unordered_set<std::string>(saved.aroundCamera.begin(), saved.aroundCamera.end())](
        const std::string& worldID, const SceneMembership& member, bool aroundCamera)
    {
        // Without bounds nothing says where a level is, so it loads once to find out.
        return aroundCamera || always || around.contains(worldID) ? member.streaming.bounds.empty() : !unloaded.contains(member.level);
    };
}

void Engine::RecordEditorLevelSet(const CompositeWorld& world)
{
    if(!m_projectWorkspace)
    {
        return;
    }

    ProjectWorkspace::WorldLevels levels;
    levels.aroundCamera = m_streamAroundCamera;

    for(std::size_t index = 0; index < world.levels.size(); ++index)
    {
        if(index >= m_keptLevels.size() || !m_keptLevels[index])
        {
            levels.unloaded.push_back(world.levels[index].id);
        }
    }

    m_projectWorkspace->SetWorldLevels(world.worldID, levels);
    SaveProjectWorkspace();
}

std::string Engine::FindLevelByName(std::string_view name) const
{
    const auto* owner = dynamic_cast<const FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const CompositeWorld* world = owner ? owner->GetCompositeWorld() : nullptr;
    std::string found;

    for(std::size_t index = 0; world && index < world->levels.size(); ++index)
    {
        if(world->levels[index].name == name)
        {
            if(!found.empty())
            {
                return {};
            }

            found = world->levels[index].id;
        }
    }

    return found;
}

bool Engine::IsLoadingScreenShown() const
{
    return !m_levelScripts.Blocking().Complete();
}

void Engine::DeliverLevelEvents(FileBackedDemoScene& owner, std::size_t first)
{
    const CompositeWorld* world = owner.GetCompositeWorld();

    if(!m_gameRuntime.IsActive() || !owner.m_runtime || !world)
    {
        return;
    }

    const auto deliver = [&](std::string_view levelID, Scripting::LevelEventName event)
    {
        if(const auto level = m_levelStreaming.FindLevel(levelID); level && *level < world->levels.size())
        {
            m_gameRuntime.DeliverLevelEvent(*owner.m_runtime, event, world->levels[*level].name);
        }
    };

    for(std::size_t index = first; index < m_deliveredLevelEvents.size(); ++index)
    {
        const LevelEvent& event = m_deliveredLevelEvents[index];

        switch(event.type)
        {
        case LevelEventType::Loading:
            deliver(event.levelID, Scripting::LevelEventName::Loading);
            break;
        case LevelEventType::Revealed:
            deliver(event.levelID, Scripting::LevelEventName::Loaded);
            break;
        case LevelEventType::Activated:
            deliver(event.levelID, Scripting::LevelEventName::Activated);
            break;
        case LevelEventType::Deactivating:
            deliver(event.levelID, Scripting::LevelEventName::Deactivating);
            break;
        case LevelEventType::Unloading:
            deliver(event.levelID, Scripting::LevelEventName::Unloading);
            break;
        case LevelEventType::Unloaded:
            deliver(event.levelID, Scripting::LevelEventName::Unloaded);
            break;
        case LevelEventType::Failed:
            deliver(event.levelID, Scripting::LevelEventName::Failed);
            break;
        // Inside the Engine only: in the World but not visible yet, and the first part of an unload.
        case LevelEventType::Committed:
        case LevelEventType::Hidden:
            break;
        }
    }

    for(const std::size_t level : m_levelStreaming.Stalls())
    {
        deliver(m_levelStreaming.Levels()[level].id, Scripting::LevelEventName::Stalled);
    }
}

void Engine::KeepLevelLoaded(std::size_t levelIndex, bool keep)
{
    if(levelIndex < m_keptLevels.size())
    {
        m_keptLevels[levelIndex] = keep;
        m_levelStreaming.SetClaim(levelIndex, SceneLevels::ClaimKind::Editor,
            keep ? SceneLevels::LevelState::Active : SceneLevels::LevelState::Unloaded, EditorOwner);
    }
}

SceneLevels::LevelState Engine::StreamedLevelState(const FileBackedDemoScene& owner, std::size_t levelIndex) const
{
    using SceneLevels::LevelState;

    if(m_requestedLevels.contains(levelIndex))
    {
        return LevelState::Loading;
    }

    if(std::ranges::find(m_pendingLevelUnloads, levelIndex) != m_pendingLevelUnloads.end())
    {
        return LevelState::Unloading;
    }

    const SceneLevels::LevelRow* row = owner.m_runtime->GetLevelTable().Find(levelIndex + 1);
    return row ? row->state : LevelState::Unloaded;
}

LevelStreaming::Level Engine::DescribeStreamedLevel(FileBackedDemoScene& owner, std::size_t levelIndex) const
{
    const CompositeWorld& world = *owner.GetCompositeWorld();

    if(world.loaded[levelIndex] && world.levels[levelIndex].streaming.bounds.empty())
    {
        owner.RefreshAutomaticBounds(levelIndex);
    }

    const CompositeWorld::Level& level = world.levels[levelIndex];
    const ScenePlacement placement = world.loaded[levelIndex] ?
        owner.m_runtime->GetLevelPlacement(levelIndex + 1).value_or(level.placement) : level.placement;
    LevelStreaming::Level described{level.id, placement.position, placement.rotation, level.streaming,
        levelIndex >= m_levelsByDistance.size() || m_levelsByDistance[levelIndex]};
    // With the camera as the source a level without bounds stays loaded; with a hand-picked set only the set decides.
    LevelStreamingSettings& settings = described.settings;
    const bool streams = m_streamAroundCamera || m_worldPlay;
    settings.alwaysLoaded = streams && (settings.alwaysLoaded || settings.bounds.empty());
    settings.alwaysActive = streams && (settings.alwaysActive || (m_worldPlay && settings.bounds.empty()));
    return described;
}

void Engine::RefreshStreamedLevel(FileBackedDemoScene& owner, std::size_t levelIndex)
{
    const CompositeWorld& world = *owner.GetCompositeWorld();
    m_levelStreaming.SetState(levelIndex, StreamedLevelState(owner, levelIndex), m_levelStreamingSeconds);

    // An unloaded level's placement and settings change only through a request, which takes every level over again. One on its way
    // out was compared when its unload began.
    const SceneLevels::LevelRow* row = owner.m_runtime->GetLevelTable().Find(levelIndex + 1);

    if(!world.loaded[levelIndex] || !row || row->state == SceneLevels::LevelState::Unloading)
    {
        m_levelStreaming.SetClaim(levelIndex, SceneLevels::ClaimKind::DirtyPin, SceneLevels::LevelState::Unloaded, "Unsaved edits");
        return;
    }

    LevelStreaming::Level described = DescribeStreamedLevel(owner, levelIndex);

    if(described != m_levelStreaming.Levels()[levelIndex])
    {
        m_levelStreaming.UpdateLevel(levelIndex, std::move(described));
    }

    // A level with unsaved edits stays.
    const bool pinned = !m_discardedLevels.contains(levelIndex) && owner.HasUnsavedLevelEdits(levelIndex);
    m_levelStreaming.SetClaim(levelIndex, SceneLevels::ClaimKind::DirtyPin,
        !pinned ? SceneLevels::LevelState::Unloaded : m_worldPlay ? SceneLevels::LevelState::Revealed : SceneLevels::LevelState::Active,
        "Unsaved edits");
}

void Engine::RefreshCrossingLists(FileBackedDemoScene& owner,
    const std::vector<StreamingInstance<const StreamingCrossingComponent*>>& crossings, bool all)
{
    if(!all && crossings.size() == m_crossingLists.size())
    {
        if(crossings.empty())
        {
            return;
        }

        m_crossingListCursor = (m_crossingListCursor + 1) % crossings.size();
        const CrossingLists& known = m_crossingLists[m_crossingListCursor];
        const StreamingInstance<const StreamingCrossingComponent*>& current = crossings[m_crossingListCursor];

        if(known.objectID == current.objectID && known.load == current.component->load && known.unload == current.component->unload)
        {
            return;
        }
    }

    std::unordered_set<std::string> named;
    m_crossingLists.clear();

    for(const StreamingInstance<const StreamingCrossingComponent*>& crossing : crossings)
    {
        m_crossingLists.push_back({crossing.objectID, crossing.component->load, crossing.component->unload});
        named.insert(crossing.component->load.begin(), crossing.component->load.end());
        named.insert(crossing.component->unload.begin(), crossing.component->unload.end());
    }

    m_levelsByDistance = LevelsStreamingByDistance(*owner.GetCompositeWorld(), std::move(named));

    for(std::size_t index = 0; index < m_levelStreaming.Levels().size() && index < m_levelsByDistance.size(); ++index)
    {
        if(m_levelStreaming.Levels()[index].byDistance != m_levelsByDistance[index])
        {
            LevelStreaming::Level level = m_levelStreaming.Levels()[index];
            level.byDistance = m_levelsByDistance[index];
            m_levelStreaming.UpdateLevel(index, std::move(level));
        }
    }
}

void Engine::RefreshStreamedLevels(FileBackedDemoScene& owner)
{
    std::vector<StreamingInstance<const StreamingCrossingComponent*>> crossings;
    owner.m_runtime->CaptureStreamingCrossings(crossings);
    RefreshCrossingLists(owner, crossings, true);
    const std::size_t count = owner.GetCompositeWorld()->levels.size();
    std::vector<LevelStreaming::Level> levels;
    levels.reserve(count);

    for(std::size_t index = 0; index < count; ++index)
    {
        levels.push_back(DescribeStreamedLevel(owner, index));
    }

    m_anyOwnEnvironment = std::ranges::any_of(levels, [](const LevelStreaming::Level& level)
    {
        return level.settings.HasOwnEnvironment();
    });
    m_anyOwnSky = std::ranges::any_of(levels, [](const LevelStreaming::Level& level) { return level.settings.ownSky; });
    m_levelStreaming.SetLevels(std::move(levels));

    for(std::size_t index = 0; index < count; ++index)
    {
        RefreshStreamedLevel(owner, index);
    }
}

void Engine::ProcessLevelStreamingRequests(FileBackedDemoScene& owner)
{
    using Kind = LevelStreamingRequest::Kind;
    const CompositeWorld& world = *owner.GetCompositeWorld();

    for(const LevelStreamingRequest& request : m_editor.TakeLevelStreamingRequests())
    {
        if(request.kind != Kind::StreamAroundCamera && request.kind != Kind::World && request.level >= world.levels.size())
        {
            continue;
        }

        std::string error;

        switch(request.kind)
        {
        case Kind::StreamAroundCamera:
            m_streamAroundCamera = request.enabled;
            m_levelCrossings.Reset(m_levelStreaming);

            // On: the camera decides from here. Off: what is loaded now stays.
            for(std::size_t index = 0; index < world.levels.size(); ++index)
            {
                KeepLevelLoaded(index, !request.enabled && world.loaded[index]);
            }

            break;
        case Kind::Load:
            KeepLevelLoaded(request.level, true);
            break;
        case Kind::SaveAndUnload:
            if(SaveCompositeWorld(owner, request.level + 1) != SceneSaveResult::Saved)
            {
                break;
            }

            KeepLevelLoaded(request.level, false);
            break;
        case Kind::DiscardAndUnload:
            m_discardedLevels.insert(request.level);
            KeepLevelLoaded(request.level, false);
            break;
        case Kind::Unload:
            KeepLevelLoaded(request.level, false);
            break;
        case Kind::Eye:
        {
            const SceneLevels::LevelRow* row = owner.m_runtime->GetLevelTable().Find(request.level + 1);

            if(row)
            {
                owner.m_runtime->SetLevelDisplay(request.level + 1, row->revealed, request.enabled);
            }

            break;
        }
        case Kind::Settings:
            if(!owner.SetLevelStreamingSettings(request.level, request.settings, error))
            {
                m_editor.ReportLifecycleMessage(error);
            }

            break;
        case Kind::World:
            if(!owner.SetWorldStreamingSettings(request.world, error))
            {
                m_editor.ReportLifecycleMessage(error);
            }

            break;
        case Kind::CheckBakes:
            StartWorldBake(owner, WorldBakes::Mode::Check);
            continue;
        case Kind::BakeOutdated:
            StartWorldBake(owner, WorldBakes::Mode::BakeOutdated);
            continue;
        case Kind::BakeAll:
            StartWorldBake(owner, WorldBakes::Mode::BakeAll);
            continue;
        case Kind::BakeLevel:
            StartWorldBake(owner, WorldBakes::Mode::BakeAll, request.level);
            continue;
        case Kind::CancelBake:
            if(m_worldBake)
            {
                m_worldBake->Cancel();
            }

            continue;
        }

        m_levelStreamingRefresh = true;

        if(request.kind != Kind::Eye && request.kind != Kind::Settings && request.kind != Kind::World)
        {
            RecordEditorLevelSet(world);
        }
    }
}

void Engine::CancelRequestedLevelLoad(std::size_t levelIndex)
{
    const auto requested = m_requestedLevels.find(levelIndex);

    if(requested != m_requestedLevels.end())
    {
        m_levelLoader->Cancel(requested->second);
        std::erase_if(m_stagedLevels, [&](const StagedLevel& staged) { return staged.sequence == requested->second; });
        m_requestedLevels.erase(requested);
        return;
    }

    std::string error;

    if(m_committingManifest && m_committingManifest->first == levelIndex)
    {
        m_committingManifest.reset();

        if(!CancelLevelCommit(error))
        {
            Log::Warning("A Local Level's load could not be canceled: " + error);
        }
    }
}

void Engine::AdvanceLevelStreaming(float deltaTime)
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    const CompositeWorld* world = owner && owner->m_runtime ? owner->GetCompositeWorld() : nullptr;
    AdvanceWorldBake(owner);
    m_levelViewers.clear();

    if(!world || (owner->IsArchiveActivation() && !owner->m_assets.IsArchiveStreaming()))
    {
        m_levelStreamingRuntime = 0;
        m_worldPlay = false;
        m_editor.SetLevelStreamingView(nullptr);
        return;
    }

    // A newly opened World: what it opened with stays, or follows the camera.
    if(m_levelStreamingRuntime != owner->GetRuntimeIdentity())
    {
        m_levelStreamingRuntime = owner->GetRuntimeIdentity();
        m_worldPlay = false;
        m_levelScripts.Reset();
        m_levelStreaming = {};
        m_levelCrossings = {};
        m_environmentChooser = {};
        m_environmentBlend = {};
        m_environmentLevel.reset();
        m_levelStreamingSeconds = 0.0;
        m_levelStreamingRefresh = true;
        m_levelStreamingCursor = 0;
        m_discardedLevels.clear();
        m_levelUnloadRefusals.clear();
        m_requestedLevels.clear();
        m_keptLevels.assign(world->levels.size(), false);
        m_levelBakes.assign(world->levels.size(), {});
        m_streamAroundCamera = m_openedAroundCamera == world->worldID ||
            (m_projectWorkspace && m_projectWorkspace->GetWorldLevels(world->worldID).aroundCamera);
        RefreshStreamedLevels(*owner);

        for(std::size_t index = 0; index < world->levels.size(); ++index)
        {
            KeepLevelLoaded(index, !m_streamAroundCamera && world->loaded[index]);
        }
    }

    m_levelStreamingSeconds += deltaTime;

    if(m_worldPlay)
    {
        // Once stopped, AdvanceLevelLoads puts the Editor's levels back.
        if(m_gameRuntime.IsActive())
        {
            for(std::size_t count = 0; count < (std::min)(RefreshedPerFrame, world->levels.size()); ++count)
            {
                m_levelStreamingCursor = (m_levelStreamingCursor + 1) % world->levels.size();
                RefreshStreamedLevel(*owner, m_levelStreamingCursor);
            }

            ApplyLevelStreamingDecisions(*owner, deltaTime);
            FreezeBodiesOverInactiveLevels(*owner);

            if(m_levelScripts.Blocking().Complete())
            {
                m_levelScripts.ReleaseStart();
            }
        }
    }

    const bool playing = IsEditorGameOwningSimulation() || m_gameRuntime.IsActive();

    if(!playing && !m_demoSceneManager.HasPendingSceneChange() && !m_prePlayLoadedLevels)
    {
        ProcessLevelStreamingRequests(*owner);

        if(std::exchange(m_levelStreamingRefresh, false))
        {
            RefreshStreamedLevels(*owner);
        }

        for(std::size_t count = 0; count < (std::min)(RefreshedPerFrame, world->levels.size()); ++count)
        {
            m_levelStreamingCursor = (m_levelStreamingCursor + 1) % world->levels.size();
            RefreshStreamedLevel(*owner, m_levelStreamingCursor);
        }

        ApplyLevelStreamingDecisions(*owner, deltaTime);
    }

    const LevelStreaming::RequestProgress blocking = m_levelScripts.Blocking();
    m_levelStreamingView.loadingScreen = m_gameSaves.IsRestarting() ? std::optional(0.0f) :
        blocking.Complete() ? (IsLoadedWeatherPending() ? std::optional(1.0f) : std::nullopt) :
        std::optional(static_cast<float>(blocking.done) / static_cast<float>(blocking.levels));
    m_editor.SetLevelStreamingView(&m_levelStreamingView);

    // Every level's line costs time in a large World: only for a panel or overlay on screen.
    if(!m_editor.TakeLevelStreamingViewUse())
    {
        return;
    }

    m_levelStreamingView.aroundCamera = m_streamAroundCamera;
    m_levelStreamingView.worldByDistance = world->streaming.byDistance;
    m_levelStreamingView.baking = m_worldBake != nullptr;
    m_levelStreamingView.queued = m_requestedLevels.size() + m_pendingLevelUnloads.size();
    m_levelStreamingView.lastCommitMilliseconds = m_lastLevelWorkMilliseconds;
    m_levelStreamingView.commitBudgetMilliseconds = static_cast<double>(LevelCommitBudgetNs()) * 1.0e-6;
    m_levelStreamingView.levels.resize(world->levels.size());

    for(std::size_t index = 0; index < world->levels.size(); ++index)
    {
        const SceneLevels::LevelRow* row = owner->m_runtime->GetLevelTable().Find(index + 1);
        m_levelStreamingView.levels[index] = {StreamedLevelState(*owner, index), m_levelStreaming.Reports()[index],
            m_levelStreaming.ClaimsOn(index), m_levelStreaming.Levels()[index].byDistance, static_cast<bool>(m_keptLevels[index]), !row || row->eyeVisible,
            m_levelUnloadRefusals.contains(index) ? m_levelUnloadRefusals[index] : std::string(), WorldBakes::State::Outdated, {}};

        // A level that was never baked needs no look at its file.
        if(index < m_levelBakes.size() && (m_levelBakes[index].state != WorldBakes::State::Unknown ||
            !world->levels[index].streaming.proxy.inputHash.empty()))
        {
            m_levelStreamingView.levels[index].bake = m_levelBakes[index].state;
            m_levelStreamingView.levels[index].bakeDetail = m_levelBakes[index].detail;
        }
    }
}

void Engine::AdvanceLevelProxies()
{
    auto* owner = dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());

    if(!owner || !owner->m_runtime || !owner->GetCompositeWorld() ||
        m_levelStreamingRuntime != owner->GetRuntimeIdentity())
    {
        m_levelProxies.Forget();
        return;
    }

    FileSceneRuntime& runtime = *owner->m_runtime;
    const bool playing = IsEditorGameOwningSimulation() || m_gameRuntime.IsActive();
    LevelProxyPresenter::Frame frame;
    frame.viewers = m_levelViewers;
    // With a hand-picked set of levels, only those are shown.
    // ENGINE_LEVEL_STAND_INS=0 shows none, for comparisons.
    static const bool standInsOff = []
    {
        const char* value = std::getenv("ENGINE_LEVEL_STAND_INS");
        return value && std::string_view(value) == "0";
    }();
    frame.enabled = !m_levelViewers.empty() && !standInsOff;
    frame.mayRestructure = !m_spawnResidencyOutstanding && !m_pendingEditorMembership && !m_diagnosticCPUPreparation &&
        !m_diagnosticMeshToken && !m_meshResidencyPublication.HasCandidate() && !m_pendingEditorSceneOperation &&
        !m_pendingMaterialAssignment && !m_pendingIncrementalMaterial && !m_demoSceneManager.HasPendingSceneChange() &&
        !runtime.HasStagedMeshResidency() && MeshResidencyPublication::CanPrepareGeometry(m_renderer, runtime);
    frame.mayGrow = !playing;
    frame.slotsToLeave = playing ? GameRuntime::RuntimeSlotReserve : 0;
    const std::uint64_t structureBefore = runtime.GetScene().GetStructureRevision();
    const std::uint64_t growthsBefore = runtime.GetSlotGrowthCount();
    m_levelProxies.Advance(runtime, owner->m_assets, m_renderer, m_levelStreaming, frame);

    if(runtime.GetSlotGrowthCount() != growthsBefore)
    {
        AdoptSlotGrowth(runtime.GetScene(), structureBefore);
    }
}

void Engine::StartWorldBake(FileBackedDemoScene& owner, WorldBakes::Mode mode, std::optional<std::size_t> level)
{
    if(m_worldBake)
    {
        return;
    }

    const CompositeWorld& world = *owner.GetCompositeWorld();
    std::vector<LevelProxyBake::Level> levels;
    m_levelBakes.resize(world.levels.size());

    for(std::size_t index = 0; index < world.levels.size(); ++index)
    {
        if(level && *level != index)
        {
            continue;
        }

        const CompositeWorld::Level& source = world.levels[index];

        if(owner.HasUnsavedLevelEdits(index))
        {
            m_levelBakes[index] = {source.id, WorldBakes::State::Outdated, "Save the level first: a bake reads the saved file."};
            continue;
        }

        levels.push_back({source.id, source.name, source.relativePath, source.streaming,
            index >= m_levelsByDistance.size() || m_levelsByDistance[index]});
    }

    if(levels.empty())
    {
        return;
    }

    const unsigned cores = std::thread::hardware_concurrency();
    m_worldBake = std::make_unique<WorldBakes::Job>(LevelProxyBake::Project{owner.GetProjectRoot(),
        std::make_shared<const ProjectAssetRegistry>(m_projectAssetRegistry)}, std::move(levels), mode, cores > 2 ? cores - 2 : 1,
        &m_backgroundTasks);
    m_worldBakeRuntime = owner.GetRuntimeIdentity();
}

void Engine::AdvanceWorldBake(FileBackedDemoScene* owner)
{
    if(!m_worldBake)
    {
        return;
    }

    const CompositeWorld* world = owner && owner->m_runtime ? owner->GetCompositeWorld() : nullptr;

    if(!world || m_worldBakeRuntime != owner->GetRuntimeIdentity())
    {
        // Another scene is open: what is still baking is dropped.
        m_worldBake->Cancel();
        m_worldBake->Take();
    }
    else if(!IsEditorGameOwningSimulation() && !m_gameRuntime.IsActive())
    {
        for(WorldBakes::Job::Result& result : m_worldBake->Take())
        {
            const auto found = std::ranges::find(world->levels, result.status.id, &CompositeWorld::Level::id);

            if(found == world->levels.end())
            {
                continue;
            }

            const auto index = static_cast<std::size_t>(found - world->levels.begin());

            if(result.files)
            {
                std::string error;
                auto asset = LevelProxyBake::Publish(ProjectPaths(owner->GetProjectRoot()), m_projectAssetRegistry, *result.files);
                LevelStreamingSettings settings = found->streaming;

                if(asset)
                {
                    settings.proxy = std::move(*asset);
                }
                else
                {
                    error = asset.error();
                }

                if(!error.empty() || !owner->SetLevelStreamingSettings(index, settings, error))
                {
                    result.status.state = WorldBakes::State::Failed;
                    result.status.detail = error;
                }

                m_levelStreamingRefresh = true;
            }

            if(result.status.state == WorldBakes::State::Failed)
            {
                Log::Warning("The stand-in of Local Level '" + found->name + "' was not baked: " + result.status.detail);
            }

            if(m_levelBakes.size() > index)
            {
                m_levelBakes[index] = std::move(result.status);
            }
        }
    }

    if(m_worldBake->IsFinished())
    {
        m_worldBake.reset();
    }
}

void Engine::ChooseLevelEnvironment(FileBackedDemoScene* owner, const RendererOptions& options)
{
    const CompositeWorld* world = owner && owner->m_runtime ? owner->GetCompositeWorld() : nullptr;

    if(!world || !m_anyOwnEnvironment || m_levelStreamingRuntime != owner->GetRuntimeIdentity() ||
        m_levelStreaming.Levels().size() != world->levels.size())
    {
        m_environmentLevel.reset();
        m_environmentBlend = {};
        m_weather.SetOwnSky(std::nullopt, 0.0);

        if(world)
        {
            owner->ShowLevelSky(nullptr);
        }

        return;
    }

    std::vector<LevelStreaming::EnvironmentViewer> viewers;

    if(options.view)
    {
        std::vector<StreamingInstance<StreamingSourceComponent>> sources;
        owner->m_runtime->CaptureStreamingSources(sources);

        for(const StreamingInstance<StreamingSourceComponent>& source : sources)
        {
            if(source.component.drivesEnvironment && m_levelScripts.IsSourceEnabled(source.objectID, source.component.enabled))
            {
                viewers.push_back({source.objectID, PlacementTranslation::FromFloat(Vector3(source.world.m[0][3], source.world.m[1][3], source.world.m[2][3])), source.component.priority});
            }
        }
    }

    if(viewers.empty())
    {
        const Vector3 position = options.view ? options.view->position : owner->GetViewSettings().GetCamera().GetPosition();
        viewers.push_back({EditorCamera, PlacementTranslation::FromFloat(position), 0});
    }

    const std::optional<std::size_t> previous = m_environmentLevel;
    m_environmentLevel = m_environmentChooser.Update(viewers, m_levelStreaming, [&](std::size_t index)
    {
        const SceneLevels::LevelRow* row = owner->m_runtime->GetLevelTable().Find(index + 1);
        return world->levels[index].streaming.HasOwnEnvironment() && row && row->revealed && row->eyeVisible;
    });

    if(m_environmentLevel)
    {
        m_environmentBlendSeconds = world->levels[*m_environmentLevel].streaming.environmentBlendSeconds;
    }

    if(previous != m_environmentLevel)
    {
        Log::Info("Environment: " + (m_environmentLevel ? "Local Level '" + world->levels[*m_environmentLevel].name + "'" :
            std::string("the World's")) + " over " + std::to_string(m_environmentBlendSeconds) + " s.");
    }

    const CompositeWorld::Level* level = m_environmentLevel && world->levels[*m_environmentLevel].streaming.ownSky ?
        &world->levels[*m_environmentLevel] : nullptr;
    // Two physical skies share the World's air and blend their clouds; any other change of sky goes through the asynchronous
    // environment request, which keeps the old sky until the new one is ready.
    const bool clouds = level && EffectiveSkyType(level->environment) == SkyType::Physical &&
        EffectiveSkyType(owner->GetEffectiveEnvironment()) == SkyType::Physical;
    m_weather.SetOwnSky(clouds ? std::optional(level->environment.physicalSky.value_or(PhysicalSkySettings{}).cloudLayers) : std::nullopt,
        m_environmentBlendSeconds);
    owner->ShowLevelSky(level && !clouds ? &level->environment : nullptr);
}

void Engine::ApplyLevelEnvironment(const FileBackedDemoScene* owner, EnvironmentalHazeSettings& haze, MistRenderSettings& mist,
    RendererOptions& options)
{
    const CompositeWorld* world = owner && owner->m_runtime ? owner->GetCompositeWorld() : nullptr;

    if(!world || !m_anyOwnEnvironment)
    {
        return;
    }

    const CameraExposure camera = options.view ? options.view->exposure : owner->GetViewSettings().GetViewportExposure();
    LevelStreaming::EnvironmentValues target{haze, mist, camera};

    if(m_environmentLevel && *m_environmentLevel < world->levels.size())
    {
        const CompositeWorld::Level& level = world->levels[*m_environmentLevel];

        if(level.streaming.ownFog)
        {
            target.haze = level.environment.environmentalHaze.value_or(EnvironmentalHazeSettings{});
            target.mist = level.environment.mistRendering.value_or(MistRenderSettings{});
        }

        target.exposure = level.streaming.ownExposure ? level.exposure : camera;
    }

    const AutoExposurePass::Readback& readback = m_renderer.GetExposureReadback();
    const LevelStreaming::EnvironmentValues& shown = m_environmentBlend.Advance(m_environmentLevel, target, m_environmentBlendSeconds,
        options.frameDeltaSeconds, readback.valid ? readback.effectiveEV100 : std::numeric_limits<float>::quiet_NaN());
    haze = shown.haze;
    mist = shown.mist;

    if(shown.exposure != camera)
    {
        options.levelExposure = shown.exposure;
    }
}

void Engine::RestartLevelStreaming(FileBackedDemoScene& owner)
{
    m_levelScripts.Reset();
    m_levelStreaming = {};
    m_levelCrossings = {};
    m_playSourceMotion.clear();
    RefreshStreamedLevels(owner);
}

void Engine::BeginWorldPlay(FileBackedDemoScene& owner)
{
    // A loaded game goes on in the same Play: Stop still returns to the Editor's levels.
    if(!m_worldPlay)
    {
        m_prePlayLoadedLevels = owner.GetCompositeWorld()->loaded;
        m_keptBeforePlay = m_keptLevels;
    }

    m_worldPlay = true;
    m_playLevelStreaming = true;
    m_nextBodyFreezeCheck = 0.0;

    for(std::size_t index = 0; index < owner.GetCompositeWorld()->levels.size(); ++index)
    {
        if(owner.GetCompositeWorld()->loaded[index])
        {
            owner.m_runtime->SetLevelActivityState(index + 1, false);
        }
    }

    RestartLevelStreaming(owner);
    const WorldStreamingSettings& streaming = owner.GetCompositeWorld()->streaming;
    m_levelCrossings.SetStartLevels(m_levelStreaming, streaming.byDistance ? std::span<const std::string>() : streaming.startLevels);

    if(const auto saved = std::exchange(m_savedHeldLevels, std::nullopt))
    {
        std::vector<LevelStreaming::Crossings::HeldLevel> held;

        for(const auto& [level, active] : *saved)
        {
            held.push_back({level, active});
        }

        m_levelCrossings.Restore(m_levelStreaming, held);
    }

    if(const std::vector<LevelStreaming::Source> sources = PlaySources(owner, 0.0f); !sources.empty())
    {
        std::vector<std::string> waited;

        for(const LevelStreaming::Crossings::HeldLevel& level : m_levelCrossings.Held())
        {
            if(level.active)
            {
                waited.push_back(level.level);
            }
        }

        m_levelScripts.HoldStart(sources.front().position, waited);
    }

    FreezeBodiesOverInactiveLevels(owner);
}

void Engine::EndWorldPlay(FileBackedDemoScene& owner)
{
    m_worldPlay = false;
    m_playLevelStreaming = false;

    for(std::size_t index = 0; index < owner.GetCompositeWorld()->levels.size(); ++index)
    {
        owner.m_runtime->SetLevelActivityState(index + 1, true);
    }

    m_keptLevels = std::move(m_keptBeforePlay);
    RestartLevelStreaming(owner);

    for(std::size_t index = 0; index < m_keptLevels.size(); ++index)
    {
        KeepLevelLoaded(index, m_keptLevels[index]);
    }
}

std::vector<LevelStreaming::Source> Engine::PlaySources(FileBackedDemoScene& owner, float deltaTime)
{
    std::vector<StreamingInstance<StreamingSourceComponent>> authored;
    owner.m_runtime->CaptureStreamingSources(authored);
    std::vector<LevelStreaming::Source> sources;
    std::map<std::string, PlaySourceMotion> motion;
    const auto add = [&](const std::string& id, const Vector3& position, const StreamingSourceComponent& component)
    {
        LevelStreaming::Source source;
        source.id = id;
        source.position = PlacementTranslation::FromFloat(position);
        source.distanceScale = component.distanceScale;
        source.predictSeconds = component.predictSeconds;
        source.priority = component.priority;
        // Not behind the loading screen, where waiting is expected.
        source.reportsStalls = !m_levelScripts.IsHoldingStart();

        if(const auto previous = m_playSourceMotion.find(id); previous != m_playSourceMotion.end())
        {
            source.velocity = previous->second.velocity;

            if(deltaTime > 0.0f)
            {
                // Physics moves it in fixed steps, none in one frame and two in another: the speed is an average over a moment.
                constexpr float Moment = 0.25f;
                const Vector3 velocity = (position - previous->second.position) * (1.0f / deltaTime);
                source.velocity = source.velocity + (velocity - source.velocity) * (std::min)(1.0f, deltaTime / Moment);

                // A teleport is not a speed.
                if(velocity.Length() > 200.0f)
                {
                    source.velocity = Vector3(0.0f, 0.0f, 0.0f);
                }
            }
        }

        motion[id] = {position, source.velocity};
        sources.push_back(std::move(source));
    };

    for(const StreamingInstance<StreamingSourceComponent>& source : authored)
    {
        if(m_levelScripts.IsSourceEnabled(source.objectID, source.component.enabled))
        {
            add(source.objectID, Vector3(source.world.m[0][3], source.world.m[1][3], source.world.m[2][3]), source.component);
        }
    }

    // A World without a streaming source streams around its camera.
    if(authored.empty())
    {
        std::optional<RenderView> view;
        std::string error;

        if(m_gameRuntime.ResolveView(*owner.m_runtime, 16, 9, view, error) && view)
        {
            add("Main Camera", view->position, {});
        }
    }

    m_playSourceMotion = std::move(motion);
    return sources;
}

void Engine::SetPlayLevelActive(FileBackedDemoScene& owner, std::size_t levelIndex, bool active)
{
    const std::string& id = owner.GetCompositeWorld()->levels[levelIndex].id;
    std::string error;

    if(!active)
    {
        QueueLevelEvent(LevelEventType::Deactivating, id);
    }
    // The controller asks again next frame: nothing may fall through a floor whose collision is on its way.
    // Nor may it run before what was spawned into it earlier is back.
    else if(m_gameRuntime.RestoreLevelSpawns(*owner.m_runtime, m_renderer, &owner.m_assets, static_cast<std::uint32_t>(levelIndex + 1)) ||
        m_physicsSimulation.IsLevelAwaitingCollisions(*owner.m_runtime, static_cast<std::uint32_t>(levelIndex + 1)))
    {
        return;
    }

    if(!m_gameRuntime.SetLevelEnabled(*owner.m_runtime, static_cast<std::uint32_t>(levelIndex + 1), active, error))
    {
        Log::Warning("Local Level '" + owner.GetCompositeWorld()->levels[levelIndex].name + "' could not " +
            (active ? "join" : "leave") + " the simulation: " + error);
        return;
    }

    owner.m_runtime->SetLevelActivityState(levelIndex + 1, active);
    m_nextBodyFreezeCheck = 0.0;

    if(active)
    {
        QueueLevelEvent(LevelEventType::Activated, id);
    }
}

std::optional<std::map<std::string, bool>> Engine::HeldLevels() const
{
    if(!m_worldPlay)
    {
        return std::nullopt;
    }

    std::map<std::string, bool> levels;

    for(const LevelStreaming::Crossings::HeldLevel& level : m_levelCrossings.Held())
    {
        levels.emplace(level.level, level.active);
    }

    return levels;
}

void Engine::FreezeBodiesOverInactiveLevels(FileBackedDemoScene& owner)
{
    if(m_levelStreamingSeconds < m_nextBodyFreezeCheck)
    {
        return;
    }

    m_nextBodyFreezeCheck = m_levelStreamingSeconds + 1.0;
    m_gameRuntime.FreezeWorldBodies(*owner.m_runtime, [&](const Vector3& position)
    {
        const PlacementTranslation place = PlacementTranslation::FromFloat(position);
        bool inactive = false;

        for(std::size_t index = 0; index < m_levelStreaming.Levels().size(); ++index)
        {
            if(m_levelStreaming.DistanceTo(index, place) > 0.0f)
            {
                continue;
            }

            if(GameRuntime::IsLevelEnabled(*owner.m_runtime, static_cast<std::uint32_t>(index + 1)))
            {
                return false;
            }

            // An interior nothing has asked for does not hold up the street outside it.
            inactive = inactive || m_levelStreaming.Levels()[index].byDistance || !m_levelStreaming.ClaimsOn(index).empty();
        }

        return inactive;
    });
    m_gameRuntime.WarnBodiesOutsideLevels(*owner.m_runtime, [this](std::uint32_t level, const Vector3& position)
    {
        constexpr float Margin = 10.0f;
        const std::size_t index = level - 1;
        return index < m_levelStreaming.Levels().size() && !m_levelStreaming.Levels()[index].settings.bounds.empty() &&
            m_levelStreaming.DistanceTo(index, PlacementTranslation::FromFloat(position)) > Margin;
    });
}

void Engine::ApplyLevelStreamingDecisions(FileBackedDemoScene& owner, float deltaTime)
{
    const CompositeWorld& world = *owner.GetCompositeWorld();
    std::vector<LevelStreaming::Source> sources;

    if(m_worldPlay)
    {
        sources = PlaySources(owner, deltaTime);
    }
    else if(m_streamAroundCamera)
    {
        const Vector3 position = owner.GetViewSettings().GetCamera().GetPosition();
        LevelStreaming::Source camera;
        camera.id = EditorCamera;
        camera.position = PlacementTranslation::FromFloat(position);

        if(m_levelStreamingCamera && deltaTime > 0.0f)
        {
            camera.velocity = (position - *m_levelStreamingCamera) * (1.0f / deltaTime);
            // A jump (a focus or a saved view) is not a speed.
            camera.velocity = camera.velocity.Length() > 200.0f ? Vector3(0.0f, 0.0f, 0.0f) : camera.velocity;
        }

        m_levelStreamingCamera = position;
        sources.push_back(std::move(camera));
    }
    else
    {
        m_levelStreamingCamera.reset();
    }

    for(const LevelStreaming::Source& source : sources)
    {
        m_levelViewers.push_back(source.position);
    }

    // Crossings react to the Editor camera too while it is a source, so a doorway can be tried without playing.
    {
        std::vector<StreamingInstance<StreamingSourceComponent>> authoredSources;
        std::vector<StreamingInstance<const StreamingCrossingComponent*>> authoredCrossings;
        owner.m_runtime->CaptureStreamingSources(authoredSources);
        owner.m_runtime->CaptureStreamingCrossings(authoredCrossings);
        RefreshCrossingLists(owner, authoredCrossings, false);
        std::vector<LevelStreaming::Crossings::Crossing> crossings;
        std::vector<LevelStreaming::Crossings::Traveller> travellers;

        for(StreamingInstance<const StreamingCrossingComponent*>& crossing : authoredCrossings)
        {
            crossings.push_back({std::move(crossing.objectID), crossing.component, crossing.world});
        }

        for(const LevelStreaming::Source& source : sources)
        {
            const auto authored = std::ranges::find(authoredSources, source.id, &StreamingInstance<StreamingSourceComponent>::objectID);

            if(authored != authoredSources.end() && !authored->component.drivesCrossings)
            {
                continue;
            }

            travellers.push_back({source.id, source.position.ToFloat()});
        }

        if(m_worldPlay || m_streamAroundCamera)
        {
            m_levelCrossings.SetStartLevels(m_levelStreaming, world.streaming.byDistance ? std::span<const std::string>() : world.streaming.startLevels);
            m_levelCrossings.Update(m_levelStreaming, crossings, travellers);
        }
    }

    // Only a watched level's state can have changed; the refresh finds one that was loaded some other way.
    for(const std::size_t index : m_levelStreaming.Watched())
    {
        m_levelStreaming.SetState(index, StreamedLevelState(owner, index), m_levelStreamingSeconds);
    }

    // The warm cache gives its memory back at soft pressure; nothing new loads at hard pressure.
    const auto fits = [](std::size_t)
    {
        return MemoryBudget::GetPressure() != MemoryBudget::Pressure::Hard;
    };
    const auto decisions = m_levelStreaming.Update(m_levelStreamingSeconds, sources, fits);

    for(const LevelStreaming::Decision& decision : decisions)
    {
        std::string error;

        switch(decision.action)
        {
        case LevelStreaming::Action::Load:
            if(!SubmitLevelLoad(owner, decision.level, error))
            {
                m_levelStreaming.ReportFailure(decision.level, m_levelStreamingSeconds, error);
            }

            break;
        case LevelStreaming::Action::Cancel:
            CancelRequestedLevelLoad(decision.level);
            break;
        case LevelStreaming::Action::Unload:
            if(QueueLevelUnload(owner, decision.level, error))
            {
                m_levelUnloadRefusals.erase(decision.level);
            }
            else if(m_levelUnloadRefusals[decision.level] != error)
            {
                Log::Warning("Local Level '" + world.levels[decision.level].name + "' stays loaded: " + error);
                m_levelUnloadRefusals[decision.level] = error;
            }

            break;
        // The Editor's levels do not simulate.
        case LevelStreaming::Action::Activate:
        case LevelStreaming::Action::Deactivate:
            if(m_worldPlay)
            {
                SetPlayLevelActive(owner, decision.level, decision.action == LevelStreaming::Action::Activate);
            }

            break;
        }
    }
}
