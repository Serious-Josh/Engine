#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// ECS phase 1: entity handles and their allocator.
//
// An entity is a 32-bit index plus a 32-bit generation. The index addresses the allocator's tables and every pool's
// sparse array; the generation distinguishes successive entities that reuse one index. Destroying an entity advances
// its index's generation, so every handle to it fails the generation compare from then on (a stale handle is never
// mistaken for the index's next occupant).
//
// Generations start at 1, so a zero-initialised handle is never alive. An index whose generation would wrap is
// retired instead of reused: no handle can ever become valid again by wrapping round.
namespace Ecs
{
    struct Entity
    {
        std::uint32_t index = UINT32_MAX;
        std::uint32_t generation = 0;

        friend constexpr bool operator==(const Entity&, const Entity&) = default;
    };

    // Never alive in any registry.
    inline constexpr Entity NullEntity{};

    // Owns the index/generation tables. Single-threaded: it belongs to one Registry, used from that Registry's thread.
    class EntityAllocator
    {
        public:
        // A new entity, reusing the most recently freed index when there is one. Allocates table capacity only when no
        // freed index is available and the tables are full (see Reserve).
        Entity Create();

        // Destroys an alive entity. False for a stale, null or never-created handle, which changes nothing.
        bool Destroy(Entity entity);

        bool IsAlive(Entity entity) const noexcept;

        // Makes the next `count` Create calls, and `destroyCount` Destroy calls, allocation-free.
        void Reserve(std::size_t count, std::size_t destroyCount);

        // The indices the next `count` Create calls will use, in order, given no other allocator change in between.
        // Transactions use it to prepare per-index storage (sparse pages) before committing.
        void PeekNextIndices(std::size_t count, std::vector<std::uint32_t>& indices) const;

        // Create/Destroy after a matching Reserve: they cannot allocate and never throw.
        Entity CreateReserved() noexcept;
        bool DestroyReserved(Entity entity) noexcept;

        std::size_t AliveCount() const noexcept
        {
            return m_aliveCount;
        }

        // ECS phase 7: the alive entity at an index (its current generation), or NullEntity.
        Entity EntityAt(std::uint32_t index) const noexcept
        {
            return index < m_generations.size() && m_alive[index] != 0 ? Entity{index, m_generations[index]} : Entity{};
        }

        // One past the highest index ever handed out.
        std::uint32_t IndexLimit() const noexcept
        {
            return static_cast<std::uint32_t>(m_generations.size());
        }

        // Every alive entity, in index order. Allocates the output only.
        void CollectAlive(std::vector<Entity>& entities) const;

        // Bytes held by the tables (capacities, not sizes).
        std::size_t MemoryBytes() const noexcept;

        private:
        // Per index: the generation of its current or next occupant, and whether that occupant is alive.
        std::vector<std::uint32_t> m_generations;
        std::vector<std::uint8_t> m_alive;
        // Freed indices, reused last-in first-out. The tables never shrink while the allocator lives: forgetting an
        // index's generation would let an old handle match a later occupant.
        std::vector<std::uint32_t> m_freeIndices;
        std::size_t m_aliveCount = 0;
    };
}
