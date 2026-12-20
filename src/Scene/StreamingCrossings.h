#pragma once

#include "Math/Matrix4.h"
#include "Scene/LevelStreaming.h"
#include "Scene/StreamingComponents.h"

#include <map>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

// Which Local Levels the game has asked for without distances: its World's start levels, then whatever the Streaming Crossings its
// sources walk into load and unload. Crossings test each source's path since the last update against each box themselves, so they
// need no physics bodies and give the same result at any frame rate.
namespace LevelStreaming
{
class Crossings
{
public:
    struct Crossing
    {
        std::string objectID;
        // Not kept after the update.
        const StreamingCrossingComponent* component = nullptr;
        Matrix4 world;
    };

    struct Traveller
    {
        std::string id;
        Vector3 position;
    };

    struct HeldLevel
    {
        std::string level;
        // Loaded and visible only, without physics and scripts.
        bool active = true;

        bool operator==(const HeldLevel&) const = default;
    };

    // The World's start levels: new ones are held active, those no longer listed are let go unless a crossing has asked for them since.
    void SetStartLevels(Controller& controller, std::span<const std::string> levels);
    // A traveller that enters a box has the box's levels loaded and unloaded, once, until it enters again; leaving does nothing. Boxes
    // entered in one step count in the order of the path. A traveller that jumps or appears enters the boxes it is in, and the levels
    // that do not stream by distance and contain it load too, so it is never left without a floor (at the start only without start
    // levels).
    void Update(Controller& controller, std::span<const Crossing> crossings, std::span<const Traveller> travellers);
    // Nothing is held and no path is known any more.
    void Reset(Controller& controller);

    // What is held now, for saved games, by level ID.
    std::vector<HeldLevel> Held() const;
    // Replaces what is held; boxes the travellers are in on the next update count as entered before.
    void Restore(Controller& controller, std::span<const HeldLevel> levels);

private:
    // A longer step than this is a jump, not a walk through the box (metres).
    static constexpr float LongestStep = 50.0f;

    struct Claim
    {
        ClaimKind kind = ClaimKind::Crossing;
        LevelState wanted = LevelState::Active;
        std::string owner;
    };

    void Hold(Controller& controller, const std::string& level, Claim claim);
    void Drop(Controller& controller, const std::string& level);

    std::map<std::string, Claim> m_held;
    std::vector<std::string> m_startLevels;
    std::map<std::string, Vector3> m_previous;
    // (crossing, traveller) pairs where the traveller is in the box.
    std::set<std::pair<std::string, std::string>> m_inside;
    bool m_started = false;
    bool m_restored = false;
};
}
