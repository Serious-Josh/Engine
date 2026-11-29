#pragma once

#include "Ecs/Entity.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <vector>

// ECS phase 8 (8d, streaming design 19.7): a persistent reference to an entity, by its level and its GUID inside that level.
//
// `level` is the target level's asset id; empty means the level that owns the reference, so a reference duplicated (or a level
// copied) into another level keeps pointing into its own level. A reference into another level always names that level
// (MakeEntityRef). Resolving gives the live handle or "unavailable" (NullEntity): the level is not resident or holds no entity
// of that GUID. Resolving never loads anything.
//
// Availability: a watched reference records an event whenever a structural change (an entity created or destroyed, a registry
// rebuilt, a level loaded or unloaded) changes what it resolves to. Events are recorded at the change, never delivered inline:
// no callback runs inside a structural change. The frame drains them once, at FrameStart, for the script layer (W8a).
namespace Ecs
{
    struct EntityRef
    {
        std::string level;
        std::string id;

        bool operator==(const EntityRef&) const = default;
    };

    // The level index a reference names: `ownerLevel` when its level is empty, else the index of its level among `levelIDs`;
    // nullopt when that level is not in the session's level list.
    std::optional<std::size_t> ResolveRefLevel(const EntityRef& ref, std::size_t ownerLevel, std::span<const std::string> levelIDs);

    // A reference from an entity of `ownerLevel` to `guid` in `targetLevel`: the level stays empty for a target in the owner's
    // own level and names the target level otherwise.
    EntityRef MakeEntityRef(std::size_t targetLevel, std::string guid, std::size_t ownerLevel, std::span<const std::string> levelIDs);

    struct AvailabilityEvent
    {
        std::uint32_t watch = 0;
        bool available = false;
        // The handle the reference now resolves to (NullEntity when unavailable).
        Entity entity = NullEntity;

        bool operator==(const AvailabilityEvent&) const = default;
    };

    // The references something watches, the handle each resolved to at the last structural change, and the recorded events.
    class AvailabilityQueue
    {
    public:
        // The live handle `ref` (held by an entity of `ownerLevel`) resolves to, or NullEntity.
        using Resolver = std::function<Entity(const EntityRef& ref, std::size_t ownerLevel)>;

        // Starts watching; the current resolution is the baseline (no event). Returns the watch id (never 0).
        std::uint32_t Watch(EntityRef ref, std::size_t ownerLevel, const Resolver& resolve);
        bool Unwatch(std::uint32_t watch);

        // After a structural change: an event for each watched reference whose resolution changed (a handle replaced by another
        // records unavailable, then available).
        void Record(const Resolver& resolve);

        // The recorded events, oldest first; the queue is empty afterwards.
        std::vector<AvailabilityEvent> Drain();

        std::size_t WatchCount() const noexcept
        {
            return m_watches.size();
        }

        std::size_t PendingCount() const noexcept
        {
            return m_events.size();
        }

        // Drops every watch and event (a session ends).
        void Clear() noexcept;

    private:
        struct Watched
        {
            std::uint32_t watch = 0;
            EntityRef ref;
            std::size_t ownerLevel = 0;
            Entity resolved = NullEntity;
        };

        std::vector<Watched> m_watches;
        std::vector<AvailabilityEvent> m_events;
        std::uint32_t m_nextWatch = 1;
    };
}
