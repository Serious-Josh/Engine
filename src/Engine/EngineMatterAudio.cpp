#include "Engine/Engine.h"

#include "Core/Log.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <unordered_set>

// Matter MP5 (build/matter design §12.1, MD12): the particles' sound. Never one sound per particle: the GPU sums each frame's impacts
// into 2 m audio cells around the camera (MatterAudioImpact: impacts by kind and surface class, their energy and centroid) and lists
// the hard ones as heroes; the frames come back two or three frames later (MatterAudioFrame). Here the busiest cells drive looping
// FMOD events, one per cell and kind, placed at the impacts' centroid (Steam Audio spatializes them like any event) with intensity
// parameters, and heroes fire one-shots. Only while impact audio is live (a game session with audio running).
//
// The project has no Matter sound content yet; the events are placeholders that a project's banks provide:
//   event:/Matter/Impacts/{Drops,Hot,Grains,Ice}  looping, parameters Surface (0 smooth, 1 medium, 2 rough, 3 wet), Rate (impacts a
//                                                 second, 0-2000) and Energy (mean joules an impact, 0-1); fades out on stop;
//   event:/Matter/Hero/{Drops,Hot,Grains,Ice}     one-shot, parameters Surface and Energy (joules).
// A missing event is logged once and skipped.

namespace
{
    constexpr std::array<const char*, 4> KindNames = {"Drops", "Hot", "Grains", "Ice"};
    // Loops kept playing at most, by how loud they are (rate x mean energy).
    constexpr std::size_t MaximumLoops = 16;
    // A loop's cell quiet this long fades out.
    constexpr float LoopQuietSeconds = 0.5f;
    // The rate's smoothing time.
    constexpr float RateSeconds = 0.2f;
    // Hero one-shots started a frame at most (the GPU lists up to MatterGpu::Audio::Heroes).
    constexpr std::size_t HeroesPerFrame = 8;

    struct AudioKey
    {
        std::uint32_t kind = 0;
        std::uint32_t surface = 0;
        std::array<std::int32_t, 3> cell{};
    };

    AudioKey Decode(std::uint32_t key, const std::int32_t cameraCell[3])
    {
        AudioKey decoded;
        decoded.kind = key & 3u;
        decoded.surface = (key >> 2u) & 3u;
        const std::int32_t range = static_cast<std::int32_t>(MatterGpu::Audio::CellRange);

        for(int axis = 0; axis < 3; ++axis)
        {
            decoded.cell[axis] = cameraCell[axis] + static_cast<std::int32_t>((key >> (4u + 7u * axis)) & 0x7Fu) - range;
        }

        return decoded;
    }

    std::uint64_t LoopId(const AudioKey& key)
    {
        const auto part = [](std::int32_t value) { return static_cast<std::uint64_t>(static_cast<std::uint32_t>(value) & 0xFFFFFu); };
        return (part(key.cell[0]) << 44u) | (part(key.cell[1]) << 24u) | (part(key.cell[2]) << 4u) | key.kind;
    }
}

void Engine::UpdateMatterAudio(bool live)
{
    MatterAudioState& state = m_matterAudio;
    std::vector<MatterAudioFrame> frames;
    m_renderer.TakeMatterAudioFrames(frames);

    if(!live)
    {
        for(auto& [id, loop] : state.loops)
        {
            if(loop.started)
            {
                m_audio.StopEvent(loop.handle, true);
                m_audio.ReleaseEvent(loop.handle);
            }
        }

        state.loops.clear();
        return;
    }

    const auto findEvent = [this, &state](const std::string& path) -> std::optional<Audio::Guid>
    {
        const auto cached = state.events.find(path);

        if(cached != state.events.end())
        {
            return cached->second;
        }

        const std::optional<Audio::Guid> event = m_audio.FindEvent(path);

        if(!event)
        {
            Log::Info("Matter audio: no event " + path + " in the project's banks; those sounds are skipped.");
        }

        state.events.emplace(path, event);
        return event;
    };

    std::string error;
    // MP6 (design 12.4): scripts hear the hardest impacts (OnMatterImpact), a few a frame.
    constexpr std::size_t ScriptImpactsPerFrame = 4;
    auto* scriptScene = m_gameRuntime.IsActive() ? dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene()) : nullptr;

    for(const MatterAudioFrame& frame : frames)
    {
        if(scriptScene && scriptScene->m_runtime && !frame.heroes.empty())
        {
            std::vector<MatterAudioHeroGpu> hardest = frame.heroes;
            std::sort(hardest.begin(), hardest.end(), [](const MatterAudioHeroGpu& a, const MatterAudioHeroGpu& b) { return a.energy > b.energy; });
            hardest.resize((std::min)(hardest.size(), ScriptImpactsPerFrame));

            for(const MatterAudioHeroGpu& hero : hardest)
            {
                m_gameRuntime.DeliverMatterImpact(*scriptScene->m_runtime, hero.position, hero.energy, KindNames[hero.kind & 3u]);
            }
        }

        const float seconds = (std::max)(frame.seconds, 1.0e-3f);
        const float blend = 1.0f - std::exp(-seconds / RateSeconds);
        state.statistics.frames += 1;
        state.statistics.impacts += frame.impacts;

        // The frame's cells, one entry per cell and kind (the surface classes of one cell merged: the busiest names the surface).
        struct Cell
        {
            AudioKey key;
            double impacts = 0.0;
            double energy = 0.0;
            double surfaceImpacts = 0.0;
            std::array<double, 3> centroid{};
            double hits = 0.0;
        };
        std::map<std::uint64_t, Cell> cells;

        for(const MatterAudioEntryGpu& entry : frame.entries)
        {
            const AudioKey key = Decode(entry.key, frame.cameraCell);
            Cell& cell = cells[LoopId(key)];

            if(cell.hits == 0.0 || entry.impacts > cell.surfaceImpacts)
            {
                cell.key = key;
                cell.surfaceImpacts = entry.impacts;
            }

            cell.impacts += entry.impacts;
            cell.energy += double(entry.energy) * MatterGpu::Audio::EnergyUnit;
            cell.hits += entry.hits;

            for(int axis = 0; axis < 3; ++axis)
            {
                cell.centroid[axis] += double(entry.offset[axis]) * 0.01;
            }
        }

        for(auto& [id, cell] : cells)
        {
            const auto existing = state.loops.find(id);
            MatterAudioLoop& loop = existing != state.loops.end() ? existing->second : state.loops[id];
            const float rate = static_cast<float>(cell.impacts / seconds);
            loop.rate = existing != state.loops.end() ? loop.rate + (rate - loop.rate) * blend : rate;
            loop.energy = static_cast<float>(cell.energy / (std::max)(cell.impacts, 1.0));
            loop.surface = cell.key.surface;
            loop.kind = cell.key.kind;
            loop.quiet = 0.0f;

            for(int axis = 0; axis < 3; ++axis)
            {
                loop.position[axis] = static_cast<float>(cell.key.cell[axis] * MatterGpu::Audio::CellSize +
                    cell.centroid[axis] / (std::max)(cell.hits, 1.0));
            }
        }

        // Cells this frame did not hear fade towards silence.
        for(auto& [id, loop] : state.loops)
        {
            if(!cells.contains(id))
            {
                loop.rate -= loop.rate * blend;
                loop.quiet += seconds;
            }
        }

        // Heroes: one-shots at the impact.
        std::size_t started = 0;

        for(const MatterAudioHeroGpu& hero : frame.heroes)
        {
            if(started >= HeroesPerFrame)
            {
                break;
            }

            const std::optional<Audio::Guid> event = findEvent(std::string("event:/Matter/Hero/") + KindNames[hero.kind & 3u]);
            const std::optional<Audio::EventHandle> handle = event ? m_audio.CreateEventInstance(*event, error) : std::nullopt;

            if(!handle)
            {
                continue;
            }

            Audio::Attributes3D attributes;
            attributes.position = {hero.position[0], hero.position[1], hero.position[2]};
            m_audio.SetEventAttributes(*handle, attributes, error);
            m_audio.SetEventParameter(*handle, "Surface", static_cast<float>((hero.kind >> 2u) & 3u), error);
            m_audio.SetEventParameter(*handle, "Energy", hero.energy, error);
            m_audio.StartEvent(*handle);
            m_audio.ReleaseEvent(*handle);
            ++started;
            state.statistics.heroes += 1;
        }
    }

    // The loudest loops play; the rest (and long-quiet ones) stop.
    std::vector<std::pair<float, std::uint64_t>> loudness;

    for(const auto& [id, loop] : state.loops)
    {
        if(loop.quiet < LoopQuietSeconds)
        {
            loudness.emplace_back(loop.rate * (std::max)(loop.energy, 1.0e-6f), id);
        }
    }

    std::sort(loudness.begin(), loudness.end(), [](const auto& a, const auto& b) { return a.first > b.first || (a.first == b.first &&
        a.second < b.second); });
    std::unordered_set<std::uint64_t> playing;

    for(std::size_t index = 0; index < loudness.size() && index < MaximumLoops; ++index)
    {
        playing.insert(loudness[index].second);
    }

    for(auto it = state.loops.begin(); it != state.loops.end();)
    {
        MatterAudioLoop& loop = it->second;

        if(!playing.contains(it->first))
        {
            // Silenced (it starts again when it is loud enough), and forgotten once quiet.
            if(loop.started)
            {
                m_audio.StopEvent(loop.handle, true);
                m_audio.ReleaseEvent(loop.handle);
                loop.started = false;
            }

            it = loop.quiet >= LoopQuietSeconds ? state.loops.erase(it) : std::next(it);
            continue;
        }

        if(!loop.started)
        {
            const std::optional<Audio::Guid> event = findEvent(std::string("event:/Matter/Impacts/") + KindNames[loop.kind & 3u]);
            const std::optional<Audio::EventHandle> handle = event ? m_audio.CreateEventInstance(*event, error) : std::nullopt;

            if(handle)
            {
                loop.handle = *handle;
                loop.started = true;
                m_audio.StartEvent(loop.handle);
            }
        }

        if(loop.started)
        {
            Audio::Attributes3D attributes;
            attributes.position = loop.position;
            m_audio.SetEventAttributes(loop.handle, attributes, error);
            m_audio.SetEventParameter(loop.handle, "Surface", static_cast<float>(loop.surface), error);
            m_audio.SetEventParameter(loop.handle, "Rate", loop.rate, error);
            m_audio.SetEventParameter(loop.handle, "Energy", loop.energy, error);
        }

        ++it;
    }

    state.statistics.loops = static_cast<std::uint32_t>(std::count_if(state.loops.begin(), state.loops.end(),
        [](const auto& entry) { return entry.second.started; }));
}
