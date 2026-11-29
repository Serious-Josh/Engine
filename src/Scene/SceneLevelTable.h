#pragma once

#include "Scene/PlacementTranslation.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <string>
#include <vector>

// ECS phase 8 (8a, streaming design 19.2): one row per level of a World session. Row 0 is the World (or a standalone scene) and
// never unloads; row i + 1 is CompositeWorld::levels[i]. Every entity carries LevelOwner{index}. The state machine's transitions
// and the claim controller come with phase 9 and W7; this phase stores the fields, wires the render mask (drawn = revealed &&
// eyeVisible) and reads simulation activity from here.
namespace SceneLevels
{
using LevelIndex = std::uint16_t;
inline constexpr std::size_t MaximumLevels = (std::numeric_limits<LevelIndex>::max)();

enum class LevelState : std::uint8_t
{
    Unloaded,
    Loading,
    Committing,
    Resident,
    Revealed,
    Active,
    Unloading
};

enum class ClaimKind : std::uint8_t
{
    Spatial,
    Crossing,
    Manual,
    AlwaysLoaded,
    AlwaysActive,
    Blocking,
    Editor,
    DirtyPin
};

// One claim on a level: who asks, what kind of claim and the state it wants. The wanted state of a level is the highest any of
// its claims asks for; a level unloads only when no claim remains (W7's controller).
struct LevelClaim
{
    std::string owner;
    ClaimKind kind = ClaimKind::Manual;
    LevelState wanted = LevelState::Resident;

    bool operator==(const LevelClaim&) const = default;
};

// ECS phase 9 (9d-1): the level state machine's transitions (streaming design 19.2). Loading (staged off-thread) -> Committing (the
// owner thread commits its entities) -> Resident -> Revealed (the reveal gate passed) -> Active (simulating), and back down;
// any loaded state -> Unloading -> Unloaded. A load can be canceled before it commits (Loading -> Unloaded), and a commit that
// fails unwinds (Committing -> Unloading).
inline bool IsLevelTransitionAllowed(LevelState from, LevelState to) noexcept
{
    switch(from)
    {
    case LevelState::Unloaded:
        return to == LevelState::Loading;
    case LevelState::Loading:
        return to == LevelState::Committing || to == LevelState::Unloaded;
    case LevelState::Committing:
        return to == LevelState::Resident || to == LevelState::Unloading;
    case LevelState::Resident:
        return to == LevelState::Revealed || to == LevelState::Unloading;
    case LevelState::Revealed:
        return to == LevelState::Active || to == LevelState::Resident || to == LevelState::Unloading;
    case LevelState::Active:
        return to == LevelState::Revealed || to == LevelState::Unloading;
    case LevelState::Unloading:
        return to == LevelState::Unloaded;
    }

    return false;
}

inline const char* LevelStateName(LevelState state) noexcept
{
    switch(state)
    {
    case LevelState::Unloaded: return "Unloaded";
    case LevelState::Loading: return "Loading";
    case LevelState::Committing: return "Committing";
    case LevelState::Resident: return "Resident";
    case LevelState::Revealed: return "Revealed";
    case LevelState::Active: return "Active";
    case LevelState::Unloading: return "Unloading";
    }

    return "?";
}

struct LevelRow
{
    // The level's asset id (empty for row 0 of a standalone scene).
    std::string id;
    LevelState state = LevelState::Active;
    // Simulation activity (D4/D12): bodies enabled and scripts updating.
    bool active = true;
    // Render mask inputs: the level is drawn when revealed (its commit passed the reveal gate) and eye-visible.
    bool revealed = true;
    bool eyeVisible = true;
    std::vector<LevelClaim> claims;
    // 8b (D2): a Local Level's placement translation in double (zero for row 0). The LevelRoot component takes it while the
    // root object's float position is still its conversion; a moved root's edited float position wins.
    PlacementTranslation placement;

    bool Drawn() const noexcept
    {
        return revealed && eyeVisible;
    }

    bool operator==(const LevelRow&) const = default;
};

// ECS phase 9 (9d-4): the World-wide roles decided once when a World opens (its sun and its Main Camera: a level id and the
// object's id in its document), which a level composed on its own (a staged load) applies. Empty for a standalone scene.
struct WorldRole
{
    std::string levelID;
    std::string objectID;

    bool operator==(const WorldRole&) const = default;
};

struct WorldPolicies
{
    std::optional<WorldRole> sun;
    std::optional<WorldRole> mainCamera;

    bool operator==(const WorldPolicies&) const = default;
};

class LevelTable
{
public:
    void SetWorldPolicies(WorldPolicies policies)
    {
        m_policies = std::move(policies);
    }

    const WorldPolicies& GetWorldPolicies() const noexcept
    {
        return m_policies;
    }

    // Rows for `ids` (row 0 first); fails (leaving the table unchanged) past MaximumLevels.
    bool Reset(const std::vector<std::string>& ids)
    {
        if(ids.size() > MaximumLevels)
        {
            return false;
        }

        std::vector<LevelRow> rows(ids.size());

        for(std::size_t index = 0; index < ids.size(); ++index)
        {
            rows[index].id = ids[index];
        }

        m_rows = std::move(rows);
        return true;
    }

    std::size_t Size() const noexcept
    {
        return m_rows.size();
    }

    // ECS phase 9 (9d-1): one more row at the end, Unloaded (its load drives it up), with a stable index: rows are never
    // renumbered, because every entity's LevelOwner names its row. Nothing changes past MaximumLevels.
    std::optional<std::size_t> AddRow(const std::string& id, const PlacementTranslation& placement)
    {
        if(m_rows.size() >= MaximumLevels)
        {
            return std::nullopt;
        }

        LevelRow row;
        row.id = id;
        row.state = LevelState::Unloaded;
        row.placement = placement;
        m_rows.push_back(std::move(row));
        return m_rows.size() - 1;
    }

    // The row's state moves along an allowed transition (IsLevelTransitionAllowed); false (unchanged) otherwise. Row 0 never
    // leaves the loaded states.
    bool SetState(std::size_t index, LevelState state) noexcept
    {
        LevelRow* row = Find(index);

        if(!row || !IsLevelTransitionAllowed(row->state, state) ||
            (index == 0 && (state == LevelState::Unloading || state == LevelState::Unloaded)))
        {
            return false;
        }

        row->state = state;

        // An unloaded row keeps its id and index (a later load reuses it) but no claims and no simulation.
        if(state == LevelState::Unloaded)
        {
            row->claims.clear();
            row->active = false;
        }

        return true;
    }

    // The row's index for a level id (the first, rows are unique per id), or none.
    std::optional<std::size_t> IndexOf(std::string_view id) const noexcept
    {
        for(std::size_t index = 0; index < m_rows.size(); ++index)
        {
            if(m_rows[index].id == id)
            {
                return index;
            }
        }

        return std::nullopt;
    }

    // The level's entities exist (Committing included: its commit is under way; Unloading included: not yet removed).
    bool IsLoaded(std::size_t index) const noexcept
    {
        const LevelRow* row = Find(index);
        return row && row->state != LevelState::Unloaded && row->state != LevelState::Loading;
    }

    // Null for an index the table does not hold.
    const LevelRow* Find(std::size_t index) const noexcept
    {
        return index < m_rows.size() ? &m_rows[index] : nullptr;
    }

    LevelRow* Find(std::size_t index) noexcept
    {
        return index < m_rows.size() ? &m_rows[index] : nullptr;
    }

    // A level that is not in the table counts as active and drawn (a standalone scene before its first mirror).
    bool IsActive(std::size_t index) const noexcept
    {
        const LevelRow* row = Find(index);
        return !row || row->active;
    }

    bool IsDrawn(std::size_t index) const noexcept
    {
        const LevelRow* row = Find(index);
        return !row || row->Drawn();
    }

    // Claim storage (stub API until W7's controller): adds or replaces the owner's claim of that kind; removes it.
    bool Claim(std::size_t index, const LevelClaim& claim)
    {
        LevelRow* row = Find(index);

        if(!row)
        {
            return false;
        }

        for(LevelClaim& existing : row->claims)
        {
            if(existing.owner == claim.owner && existing.kind == claim.kind)
            {
                existing = claim;
                return true;
            }
        }

        row->claims.push_back(claim);
        return true;
    }

    bool Release(std::size_t index, const std::string& owner, ClaimKind kind)
    {
        LevelRow* row = Find(index);

        if(!row)
        {
            return false;
        }

        const auto before = row->claims.size();
        std::erase_if(row->claims, [&](const LevelClaim& claim) { return claim.owner == owner && claim.kind == kind; });
        return row->claims.size() != before;
    }

    // The highest state any claim asks for (Unloaded when none).
    LevelState WantedState(std::size_t index) const noexcept
    {
        const LevelRow* row = Find(index);
        LevelState wanted = LevelState::Unloaded;

        if(!row)
        {
            return wanted;
        }

        for(const LevelClaim& claim : row->claims)
        {
            wanted = static_cast<std::uint8_t>(claim.wanted) > static_cast<std::uint8_t>(wanted) ? claim.wanted : wanted;
        }

        return wanted;
    }

private:
    std::vector<LevelRow> m_rows;
    WorldPolicies m_policies;
};
}
