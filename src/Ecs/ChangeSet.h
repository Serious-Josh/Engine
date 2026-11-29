#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// ECS phase 1: the dense slots of one pool written since the last frame boundary.
//
// Each slot appears at most once. Marking, unmarking and following a swap-and-pop move are O(1): every dense slot
// records its position in the list (or NotMarked). The list order is the order slots were first marked, except that a
// removal moves the last list entry into the removed entry's place; consumers must not rely on it.
//
// Storage follows the pool's dense capacity (GrowTo), so Mark never allocates and Replace/Patch never allocate.
namespace Ecs
{
    class ChangeSet
    {
        public:
        // Grows the per-slot table and list capacity to `capacity` dense slots. New slots are unmarked.
        void GrowTo(std::size_t capacity)
        {
            if(capacity > m_positions.capacity())
            {
                m_positions.reserve(capacity);
                m_slots.reserve(capacity);
            }
        }

        // Called when the pool appends a dense slot (its index is the previous slot count).
        void AppendSlot() noexcept
        {
            m_positions.push_back(NotMarked);
        }

        void Mark(std::uint32_t slot) noexcept
        {
            if(m_positions[slot] != NotMarked)
            {
                return;
            }

            m_positions[slot] = static_cast<std::uint32_t>(m_slots.size());
            m_slots.push_back(slot);
        }

        bool IsMarked(std::uint32_t slot) const noexcept
        {
            return m_positions[slot] != NotMarked;
        }

        // The pool removed `removedSlot` by moving `lastSlot` into it and dropping the last dense slot.
        void SwapRemove(std::uint32_t removedSlot, std::uint32_t lastSlot) noexcept
        {
            Unmark(removedSlot);

            if(removedSlot != lastSlot && m_positions[lastSlot] != NotMarked)
            {
                // The moved value keeps its mark, now at its new slot.
                const std::uint32_t position = m_positions[lastSlot];
                m_slots[position] = removedSlot;
                m_positions[removedSlot] = position;
                m_positions[lastSlot] = NotMarked;
            }

            m_positions.pop_back();
        }

        std::span<const std::uint32_t> Slots() const noexcept
        {
            return m_slots;
        }

        void Clear() noexcept
        {
            for(const std::uint32_t slot : m_slots)
            {
                m_positions[slot] = NotMarked;
            }

            m_slots.clear();
        }

        // Only when the pool is empty and releasing its storage.
        void ReleaseStorage() noexcept
        {
            std::vector<std::uint32_t>().swap(m_positions);
            std::vector<std::uint32_t>().swap(m_slots);
        }

        std::size_t MemoryBytes() const noexcept
        {
            return (m_positions.capacity() + m_slots.capacity()) * sizeof(std::uint32_t);
        }

        private:
        static constexpr std::uint32_t NotMarked = UINT32_MAX;

        void Unmark(std::uint32_t slot) noexcept
        {
            const std::uint32_t position = m_positions[slot];

            if(position == NotMarked)
            {
                return;
            }

            // Swap-and-pop within the list, fixing the moved entry's recorded position.
            const std::uint32_t movedSlot = m_slots.back();
            m_slots[position] = movedSlot;
            m_positions[movedSlot] = position;
            m_slots.pop_back();
            m_positions[slot] = NotMarked;
        }

        // Per dense slot: its index in m_slots, or NotMarked.
        std::vector<std::uint32_t> m_positions;
        std::vector<std::uint32_t> m_slots;
    };
}
