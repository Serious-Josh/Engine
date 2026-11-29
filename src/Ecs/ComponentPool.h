#pragma once

#include "Ecs/ChangeSet.h"
#include "Ecs/ComponentType.h"
#include "Ecs/EcsMemory.h"
#include "Ecs/Entity.h"
#include "Ecs/PagedSparseArray.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <span>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

// ECS phase 1: one component type's storage.
//
// Layout: a paged sparse array maps an entity index to a dense slot; the dense arrays hold, per slot, the owning entity
// and the component value. Iteration walks the dense arrays.
//
// Dense order is NOT stable. Removal is swap-and-pop: the last slot's entity and value move into the removed slot.
// Nothing may depend on pool order (draw order, save order, hierarchy order and so on need their own ordering).
//
// Allocation happens only in the Reserve* functions; every *Reserved operation, Replace and Patch then runs without
// allocating and cannot throw. That split is what lets an EditTransaction prepare everything first and commit with
// noexcept. Component types must therefore be nothrow move-constructible, move-assignable and destructible.
//
// Per frame the pool records which dense slots were written (ChangeSet) and which entities gained or lost the
// component (StructuralEvents). Both are cleared by EndFrame.
namespace Ecs
{
    enum class StructuralEventKind : std::uint8_t
    {
        Added,
        Removed
    };

    struct StructuralEvent
    {
        Entity entity;
        StructuralEventKind kind = StructuralEventKind::Added;
    };

    // Type-independent half of a pool. The registry and command/transaction code work through it.
    class ComponentPoolBase
    {
        public:
        virtual ~ComponentPoolBase()
        {
            Memory::ApplyDelta(m_accountedBytes, 0);
        }

        ComponentPoolBase(const ComponentPoolBase&) = delete;
        ComponentPoolBase& operator=(const ComponentPoolBase&) = delete;

        ComponentTypeId TypeId() const noexcept
        {
            return m_typeId;
        }

        // Compiler-provided type name, for memory reports and diagnostics only (not persistent).
        const char* TypeName() const noexcept
        {
            return m_typeName;
        }

        std::size_t Size() const noexcept
        {
            return m_entities.size();
        }

        // InvalidSlot when the entity (with this generation) has no component here.
        std::uint32_t SlotOf(Entity entity) const noexcept
        {
            const std::uint32_t slot = m_sparse.Find(entity.index);

            if(slot == PagedSparseArray::InvalidSlot || m_entities[slot] != entity)
            {
                return PagedSparseArray::InvalidSlot;
            }

            return slot;
        }

        bool Contains(Entity entity) const noexcept
        {
            return SlotOf(entity) != PagedSparseArray::InvalidSlot;
        }

        std::span<const Entity> Entities() const noexcept
        {
            return m_entities;
        }

        std::span<const std::uint32_t> ChangedSlots() const noexcept
        {
            return m_changes.Slots();
        }

        // In the order they happened this frame. An entity may appear more than once (added, removed, added again).
        std::span<const StructuralEvent> StructuralEvents() const noexcept
        {
            return m_events;
        }

        // Makes `additions` adds (for the given entity indices) and `removals` removes allocation-free.
        void Reserve(std::size_t additions, std::size_t removals, std::span<const std::uint32_t> addedIndices)
        {
            for(const std::uint32_t index : addedIndices)
            {
                m_sparse.EnsurePage(index);
            }

            const std::size_t requiredSlots = m_entities.size() + additions;

            if(requiredSlots > m_entities.capacity())
            {
                const std::size_t capacity = (std::max)(requiredSlots, m_entities.capacity() * 2);
                m_entities.reserve(capacity);
                ReserveValues(capacity);
                m_changes.GrowTo(capacity);
            }

            const std::size_t requiredEvents = m_events.size() + additions + removals;

            if(requiredEvents > m_events.capacity())
            {
                m_events.reserve((std::max)(requiredEvents, m_events.capacity() * 2));
            }

            RefreshAccounting();
        }

        // Requires Reserve for this add and !Contains(entity). Moves the value out of `value` (a T).
        void AddReserved(Entity entity, void* value) noexcept
        {
            const std::uint32_t slot = static_cast<std::uint32_t>(m_entities.size());
            m_entities.push_back(entity);
            AppendValueFrom(value);
            m_changes.AppendSlot();
            m_changes.Mark(slot);
            m_sparse.Set(entity.index, slot);
            m_events.push_back(StructuralEvent{entity, StructuralEventKind::Added});
        }

        // Requires Reserve for this removal. False (no change) when the entity has no component here.
        bool RemoveReserved(Entity entity) noexcept
        {
            const std::uint32_t slot = SlotOf(entity);

            if(slot == PagedSparseArray::InvalidSlot)
            {
                return false;
            }

            const std::uint32_t lastSlot = static_cast<std::uint32_t>(m_entities.size() - 1);

            if(slot != lastSlot)
            {
                const Entity movedEntity = m_entities[lastSlot];
                m_entities[slot] = movedEntity;
                MoveValue(lastSlot, slot);
                m_sparse.Set(movedEntity.index, slot);
            }

            m_changes.SwapRemove(slot, lastSlot);
            m_entities.pop_back();
            PopBackValue();
            m_sparse.Clear(entity.index);
            m_events.push_back(StructuralEvent{entity, StructuralEventKind::Removed});
            return true;
        }

        bool Remove(Entity entity)
        {
            if(!Contains(entity))
            {
                return false;
            }

            Reserve(0, 1, {});
            return RemoveReserved(entity);
        }

        // Requires Contains(entity). Moves the value out of `value` (a T) over the current one and marks the change.
        void ReplaceFrom(std::uint32_t slot, void* value) noexcept
        {
            AssignValueFrom(slot, value);
            m_changes.Mark(slot);
        }

        // Frame boundary: forgets this frame's changes and events, frees empty sparse pages, and releases all storage
        // when the pool is empty.
        void EndFrame() noexcept
        {
            m_changes.Clear();
            m_events.clear();
            m_sparse.ReleaseEmptyPages();

            if(m_entities.empty())
            {
                std::vector<Entity>().swap(m_entities);
                std::vector<StructuralEvent>().swap(m_events);
                m_changes.ReleaseStorage();
                ReleaseValueStorage();
            }

            RefreshAccounting();
        }

        std::size_t MemoryBytes() const noexcept
        {
            return m_sparse.MemoryBytes() + m_entities.capacity() * sizeof(Entity) + ValueMemoryBytes() +
                m_changes.MemoryBytes() + m_events.capacity() * sizeof(StructuralEvent);
        }

        protected:
        ComponentPoolBase(ComponentTypeId typeId, const char* typeName) noexcept
            : m_typeId(typeId)
            , m_typeName(typeName)
        {
        }

        void MarkChanged(std::uint32_t slot) noexcept
        {
            m_changes.Mark(slot);
        }

        virtual void ReserveValues(std::size_t capacity) = 0;
        virtual void AppendValueFrom(void* value) noexcept = 0;
        virtual void AssignValueFrom(std::uint32_t slot, void* value) noexcept = 0;
        virtual void MoveValue(std::uint32_t from, std::uint32_t to) noexcept = 0;
        virtual void PopBackValue() noexcept = 0;
        virtual void ReleaseValueStorage() noexcept = 0;
        virtual std::size_t ValueMemoryBytes() const noexcept = 0;

        public:
        // ECS phase 8 (8f): the entity's value, type-erased (null when it has none), for descriptor-driven readers.
        virtual const void* FindErased(Entity entity) const noexcept = 0;

        protected:

        private:
        void RefreshAccounting() noexcept
        {
            const std::size_t bytes = MemoryBytes();
            Memory::ApplyDelta(m_accountedBytes, bytes);
            m_accountedBytes = bytes;
        }

        ComponentTypeId m_typeId;
        const char* m_typeName;
        PagedSparseArray m_sparse;
        std::vector<Entity> m_entities;
        ChangeSet m_changes;
        std::vector<StructuralEvent> m_events;
        std::size_t m_accountedBytes = 0;
    };

    template<typename Component>
    class ComponentPool final : public ComponentPoolBase
    {
        static_assert(std::is_same_v<Component, std::remove_cvref_t<Component>>, "pool components are plain types");
        static_assert(std::is_nothrow_move_constructible_v<Component> && std::is_nothrow_move_assignable_v<Component> &&
                std::is_nothrow_destructible_v<Component>,
            "ECS components must move and destroy without throwing (transactions commit with noexcept)");

        public:
        ComponentPool() noexcept
            : ComponentPoolBase(ComponentTypeIdOf<Component>(), typeid(Component).name())
        {
        }

        ~ComponentPool() override = default;

        const Component* Find(Entity entity) const noexcept
        {
            const std::uint32_t slot = SlotOf(entity);

            if(slot == PagedSparseArray::InvalidSlot)
            {
                return nullptr;
            }

            return &m_values[slot];
        }

        // Dense values, parallel to Entities().
        std::span<const Component> Values() const noexcept
        {
            return m_values;
        }

        bool Add(Entity entity, Component value)
        {
            if(Contains(entity))
            {
                return false;
            }

            const std::uint32_t index = entity.index;
            Reserve(1, 0, std::span<const std::uint32_t>(&index, 1));
            AddReserved(entity, &value);
            return true;
        }

        bool Replace(Entity entity, Component value) noexcept
        {
            const std::uint32_t slot = SlotOf(entity);

            if(slot == PagedSparseArray::InvalidSlot)
            {
                return false;
            }

            ReplaceFrom(slot, &value);
            return true;
        }

        // Calls patch(Component&) on the stored value and marks it changed. The reference is valid only during the
        // call; keeping it is a contract violation (the value may move at the next structural change).
        template<typename Patcher>
        bool Patch(Entity entity, Patcher&& patch)
        {
            const std::uint32_t slot = SlotOf(entity);

            if(slot == PagedSparseArray::InvalidSlot)
            {
                return false;
            }

            std::forward<Patcher>(patch)(m_values[slot]);
            MarkChanged(slot);
            return true;
        }

        protected:
        void ReserveValues(std::size_t capacity) override
        {
            m_values.reserve(capacity);
        }

        void AppendValueFrom(void* value) noexcept override
        {
            m_values.push_back(std::move(*static_cast<Component*>(value)));
        }

        void AssignValueFrom(std::uint32_t slot, void* value) noexcept override
        {
            m_values[slot] = std::move(*static_cast<Component*>(value));
        }

        void MoveValue(std::uint32_t from, std::uint32_t to) noexcept override
        {
            m_values[to] = std::move(m_values[from]);
        }

        void PopBackValue() noexcept override
        {
            m_values.pop_back();
        }

        void ReleaseValueStorage() noexcept override
        {
            std::vector<Component>().swap(m_values);
        }

        const void* FindErased(Entity entity) const noexcept override
        {
            return Find(entity);
        }

        std::size_t ValueMemoryBytes() const noexcept override
        {
            return m_values.capacity() * sizeof(Component);
        }

        private:
        std::vector<Component> m_values;
    };
}
