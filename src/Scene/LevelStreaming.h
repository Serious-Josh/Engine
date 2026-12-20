#pragma once

#include "Scene/LevelStreamingSettings.h"
#include "Scene/PlacementTranslation.h"
#include "Scene/SceneLevelTable.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// Decides which Local Levels of a World load, activate and unload. It only decides: the Engine carries the decisions out and reports
// each level's state back on the next update. It reads no clock and touches no scene, so the same inputs give the same decisions.
//
// Every reason to keep a level loaded is a claim, recorded with its owner. A level's wanted state is the highest any claim asks for,
// and it unloads only when no claim is left, so one source can never drop another's level.
//
// An update looks only at levels that are loaded, claimed or near a source (found through a grid), so its cost does not depend on how
// many levels the World has.
namespace LevelStreaming
{
using SceneLevels::ClaimKind;
using SceneLevels::LevelClaim;
using SceneLevels::LevelState;

// Something levels load around: the player, a cutscene camera, the Editor camera.
struct Source
{
    std::string id;
    PlacementTranslation position;
    Vector3 velocity{0.0f, 0.0f, 0.0f};
    // Multiplies every level's distances for this source (a fast vehicle needs more).
    float distanceScale = 1.0f;
    // Levels near the position this many seconds ahead load too, after everything nearer.
    float predictSeconds = 1.5f;
    int priority = 0;
    // The furthest state the source asks for: Revealed for a camera that only looks.
    LevelState wanted = LevelState::Active;
    // Reaching a level that is not active yet is reported as a stall.
    bool reportsStalls = false;
};

struct Level
{
    std::string id;
    PlacementTranslation position;
    Vector3 rotation{0.0f, 0.0f, 0.0f};
    LevelStreamingSettings settings;
    // Sources load it by coming near. Off: the World does not stream by distance, or a Streaming Crossing names the level.
    bool byDistance = true;

    bool operator==(const Level& other) const
    {
        return id == other.id && byDistance == other.byDistance && position == other.position && rotation.x == other.rotation.x && rotation.y == other.rotation.y &&
            rotation.z == other.rotation.z && settings == other.settings;
    }
};

struct Limits
{
    // Levels being read and decoded at once.
    int loading = 2;
    // A level stays loaded at least this long after it appeared before a source may drop it.
    double minimumRevealedSeconds = 2.0;
    double retrySeconds = 2.0;
    int attempts = 2;
    // Unloads wait for loads at most this long.
    double unloadWaitSeconds = 5.0;
};

enum class Action : std::uint8_t
{
    Load,
    // The level is being read or committed and nothing wants it any more.
    Cancel,
    Activate,
    Deactivate,
    Unload
};

struct Decision
{
    Action action = Action::Load;
    std::size_t level = 0;

    bool operator==(const Decision&) const = default;
};

// Why a level is where it is, for the streaming panel.
struct LevelReport
{
    LevelState wanted = LevelState::Unloaded;
    // Metres to the nearest source, or to its predicted position if that is nearer; negative without bounds or sources.
    float distance = -1.0f;
    // Only a predicted position wants it.
    bool prefetch = false;
    // It is next to load and there is no room for it.
    bool waitsForMemory = false;
    int failures = 0;
    std::string error;
};

using ClaimHandle = std::uint64_t;

class Controller
{
public:
    // The World's levels, in CompositeWorld::levels order. Claims, failures and timings follow a level's id.
    void SetLevels(std::vector<Level> levels);
    // One level's placement or settings changed.
    void UpdateLevel(std::size_t index, Level level);
    std::optional<std::size_t> FindLevel(std::string_view id) const;
    void SetLimits(const Limits& limits);

    std::span<const Level> Levels() const noexcept
    {
        return m_levels;
    }

    // A claim its caller owns. 0 for an unknown level. A blocking claim loads before everything else and ignores the memory check.
    ClaimHandle AddClaim(std::size_t level, ClaimKind kind, LevelState wanted, std::string_view owner);
    bool ReleaseClaim(ClaimHandle handle);
    // Adds, changes or (Unloaded) removes the owner's one claim of this kind on the level.
    void SetClaim(std::size_t level, ClaimKind kind, LevelState wanted, std::string_view owner);
    std::vector<LevelClaim> ClaimsOn(std::size_t level) const;

    // `fits` says whether a level's content fits in memory (it may free some first). The levels' states are the ones last set.
    std::vector<Decision> Update(double seconds, std::span<const Source> sources, const std::function<bool(std::size_t)>& fits);
    // The same, with every level's state now.
    std::vector<Decision> Update(double seconds, std::span<const Source> sources, std::span<const LevelState> states,
        const std::function<bool(std::size_t)>& fits);
    void SetState(std::size_t level, LevelState state, double seconds);

    LevelState StateOf(std::size_t level) const
    {
        return m_tracking[level].state;
    }

    // Its load failed as often as it is tried; only a change of its claims tries again.
    bool GaveUp(std::size_t level) const
    {
        return m_tracking[level].state == LevelState::Unloaded && m_tracking[level].failures >= m_limits.attempts;
    }

    // The levels that are loaded, claimed or were near a source in the last update, ascending: those whose state can change.
    const std::set<std::size_t>& Watched() const noexcept
    {
        return m_watched;
    }

    // A load or commit failed. It is tried again once after a pause, and then not until the level's claims change.
    void ReportFailure(std::size_t level, double seconds, std::string_view error);

    const std::vector<LevelReport>& Reports() const noexcept
    {
        return m_reports;
    }

    // Levels a stall-reporting source entered before they were active, since the last update. Each is reported once per entry.
    const std::vector<std::size_t>& Stalls() const noexcept
    {
        return m_stalls;
    }

    // Distance from a point to the level's bounds: 0 inside, infinite without bounds.
    float DistanceTo(std::size_t level, const PlacementTranslation& point) const;

private:
    struct OwnedClaim
    {
        ClaimHandle handle = 0;
        LevelClaim claim;
    };

    struct Tracking
    {
        std::vector<OwnedClaim> claims;
        double revealedAt = 0.0;
        double unwantedSince = -1.0;
        double retryAt = 0.0;
        int failures = 0;
        std::string error;
        LevelState state = LevelState::Unloaded;
        bool stalled = false;
    };

    // World to level space: the rows of the inverse rotation.
    struct Axes
    {
        Vector3 x, y, z;
    };

    struct Need
    {
        float distance = -1.0f;
        int sourcePriority = 0;
        bool prefetch = true;
    };

    // Level boxes widened by the distances the level reacts at, by the cells of a ground grid they touch.
    struct Grid
    {
        static constexpr std::size_t MostCells = 64;

        double cell = 64.0;
        // The largest distance any level in the grid reacts at.
        float reach = 0.0f;
        std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> cells;
        // Levels that touch too many cells; every update looks at these.
        std::vector<std::uint32_t> wide;
    };

    void PlaceLevel(std::size_t index);
    void AddToGrid(std::size_t index);
    void RemoveFromGrid(std::size_t index);
    // Calls `visit` with each cell key of the level's widened box; false when there are too many.
    bool EachCell(std::size_t index, const std::function<void(std::uint64_t)>& visit) const;
    void FindNear(std::span<const Source> sources, std::set<std::size_t>& near) const;
    void UpdateSourceClaims(std::size_t index, double seconds, std::span<const Source> sources);
    void ForgetFailures(Tracking& tracking);
    LevelState WantedState(std::size_t level) const;
    // 0 blocking, 1 asked for by name (crossings, scripts, the Editor), 2 near a source, 3 only predicted.
    int Urgency(std::size_t level) const;

    std::vector<Level> m_levels;
    std::vector<Axes> m_axes;
    std::vector<Tracking> m_tracking;
    std::vector<Need> m_needs;
    std::vector<LevelReport> m_reports;
    std::vector<std::size_t> m_stalls;
    std::unordered_map<std::string, std::size_t> m_byID;
    Grid m_grid;
    std::set<std::size_t> m_watched;
    Limits m_limits;
    ClaimHandle m_nextHandle = 1;
};
}
