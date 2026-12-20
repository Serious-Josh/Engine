#pragma once

#include "Ecs/Entity.h"
#include "Math/Vector3.h"
#include "Scene/LevelStreamingSettings.h"
#include "Scene/PlacementTranslation.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

class FileSceneAssetCatalog;
class FileSceneRuntime;
class Renderer;

namespace LevelStreaming
{
class Controller;
}

// Shows the baked stand-ins (LevelProxyAsset) of Local Levels that are not in the World: each is one mesh in a render slot of its own,
// owned by a runtime entity of the World (never saved, never listed in the Editor), so it is drawn, shadowed and ray traced like any
// mesh. It is there from a little before the distance it shows at, hidden while its level is, so a level's reveal and its stand-in's
// disappearance land in the same frame. Advance runs once per frame, after the levels' own changes.
class LevelProxyPresenter
{
public:
    struct Frame
    {
        std::span<const PlacementTranslation> viewers;
        // Off: no stand-in is drawn, and none is made.
        bool enabled = false;
        // Nothing else is changing the scene's slots, so stand-ins may be made and released.
        bool mayRestructure = false;
        // Off while the game plays, when only slots that are already free are used.
        bool mayGrow = false;
        // Free slots to leave for others.
        std::size_t slotsToLeave = 0;
    };

    struct Statistics
    {
        std::size_t held = 0;
        std::size_t shown = 0;
    };

    void Advance(FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, Renderer& renderer, const LevelStreaming::Controller& levels,
        const Frame& frame);
    // The scene is gone, and the slots with it.
    void Forget() noexcept;

    // The level whose stand-in a render slot shows.
    std::optional<std::size_t> LevelOfSlot(std::size_t slot) const noexcept;

    const Statistics& GetStatistics() const noexcept
    {
        return m_statistics;
    }

private:
    struct StandIn
    {
        LevelProxyAsset asset;
        Ecs::Entity entity{};
        std::size_t slot = 0;
        Vector3 position;
        Vector3 rotation;
        bool withinReach = false;
        bool rendered = false;
        // Its material has its textures; not drawn plain white before.
        bool textured = false;
        bool traced = false;
    };

    bool Make(FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, Renderer& renderer, const LevelStreaming::Controller& levels,
        std::size_t level, const Frame& frame);
    void Release(FileSceneRuntime& runtime, Renderer& renderer, const StandIn& standIn) noexcept;

    std::uint64_t m_runtimeIdentity = 0;
    std::uint64_t m_shadowGeneration = 0;
    // By level index.
    std::unordered_map<std::size_t, StandIn> m_standIns;
    // Levels near enough for a stand-in they do not have yet.
    std::vector<std::size_t> m_wanted;
    std::size_t m_cursor = 0;
    Statistics m_statistics;
};
