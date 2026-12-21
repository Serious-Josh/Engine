#include "Scene/FileSceneRuntime.h"

#include "Core/Log.h"

// Decal phase P4: the scene's accumulation volume (FileSceneRuntime.h, Accumulation::Store). Levels bring their bricks when they
// load and take them when they unload; the checks run when the level table changes, not every frame.

void FileSceneRuntime::SplatAccumulation(std::span<const Accumulation::Splat> splats)
{
    AccumulationState& state = m_accumulation;

    // A brick belongs to the level holding its centre; without a lookup, to the scene's own row, once its bricks are loaded.
    const Accumulation::Store::OwnerOf ownScene = [&state](const std::array<float, 3>&)
    {
        return state.loaded.contains(0u) ? std::optional<std::uint32_t>(0u) : std::nullopt;
    };
    const Accumulation::Store::OwnerOf loadedOwner = [&state](const std::array<float, 3>& centre)
    {
        const std::optional<std::uint32_t> owner = state.ownerOf(centre);
        return owner && state.loaded.contains(*owner) ? owner : std::nullopt;
    };

    state.store.Apply(splats, state.ownerOf ? loadedOwner : ownScene);
}

void FileSceneRuntime::CaptureAccumulation(Accumulation::FrameInput& frame, const AccumulationLoader& loader,
    const AccumulationUnloading& unloading)
{
    AccumulationState& state = m_accumulation;
    const std::uint64_t structure = m_scene.GetStructureRevision();
    const std::size_t rows = m_levelTable.Size();

    // Stage 1: levels that unloaded give their bricks back; levels that loaded bring theirs.
    if(state.observedReveal != m_levelRevealRevision || state.observedStructure != structure || state.observedRows != rows)
    {
        state.observedReveal = m_levelRevealRevision;
        state.observedStructure = structure;
        state.observedRows = rows;

        for(const std::uint32_t owner : std::set(state.loaded))
        {
            const SceneLevels::LevelRow* level = m_levelTable.Find(owner);

            if(owner != 0u && (!level || !m_levelTable.IsLoaded(owner)))
            {
                if(unloading)
                {
                    unloading(owner, level ? level->id : std::string());
                }

                state.store.RemoveOwner(owner);
                state.loaded.erase(owner);
            }
        }

        for(std::uint32_t owner = 0; owner < rows; ++owner)
        {
            if(state.loaded.contains(owner) || (owner != 0u && !m_levelTable.IsLoaded(owner)))
            {
                continue;
            }

            Accumulation::BrickSet bricks;
            const SceneLevels::LevelRow* level = m_levelTable.Find(owner);

            // A level whose file cannot be read starts empty (the loader names the problem).
            if(loader && !loader(owner, level ? level->id : std::string(), bricks))
            {
                bricks.clear();
            }

            state.store.InsertOwner(owner, std::move(bricks));
            state.loaded.insert(owner);
        }
    }

    // Stage 2: this frame's changes.
    state.store.TakeFrame(frame);
}

void FileSceneRuntime::ReloadAccumulation()
{
    AccumulationState& state = m_accumulation;
    state.store.Clear();
    state.loaded.clear();
    state.session.reset();
    state.observedReveal = UINT64_MAX;
    state.observedStructure = UINT64_MAX;
}

void FileSceneRuntime::BeginAccumulationSession()
{
    AccumulationState& state = m_accumulation;
    state.session.emplace();

    for(const std::uint32_t owner : state.loaded)
    {
        (*state.session)[owner] = state.store.CopyOwner(owner);
    }
}

void FileSceneRuntime::EndAccumulationSession()
{
    AccumulationState& state = m_accumulation;

    if(!state.session)
    {
        return;
    }

    // The levels loaded at the start get their bricks back; levels the session loaded leave and load again from their files at
    // the next capture.
    for(const std::uint32_t owner : std::set(state.loaded))
    {
        const auto snapshot = state.session->find(owner);
        state.store.RemoveOwner(owner);

        if(snapshot != state.session->end())
        {
            state.store.InsertOwner(owner, std::move(snapshot->second));
        }
        else
        {
            state.loaded.erase(owner);
        }
    }

    state.session.reset();
    state.observedReveal = UINT64_MAX;
}
