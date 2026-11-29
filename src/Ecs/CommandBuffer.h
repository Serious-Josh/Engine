#pragma once

#include "Ecs/StagedOperation.h"

#include <cstddef>
#include <type_traits>
#include <utility>
#include <vector>

// ECS phase 1: structural operations recorded during iteration and applied later.
//
// Registry::Each refuses structural changes (create, destroy, add, remove) because they move dense slots and may
// reallocate the arrays being iterated. Code that discovers such a change mid-iteration records it here instead; the
// registry's own buffer (Registry::Commands) is applied by EndFrame, and any other buffer by Registry::Apply outside
// iteration. Operations apply in recording order. Application is per operation, not all-or-nothing: an operation
// that is invalid when its turn comes (an add to an entity destroyed earlier, a duplicate add, a remove of a missing
// component) is refused and counted, and the rest still apply. Use EditTransaction when a change must be atomic.
//
// Recording never touches a registry, so it is safe inside Each. A buffer is single-threaded.
namespace Ecs
{
    class CommandBuffer
    {
        public:
        PendingEntity Create()
        {
            const PendingEntity pending{m_pendingCount};
            ++m_pendingCount;

            StagedOperation operation;
            operation.kind = OperationKind::Create;
            operation.target = OperationTarget::Pending(pending);
            m_operations.push_back(std::move(operation));
            return pending;
        }

        void Destroy(Entity entity)
        {
            RecordDestroy(OperationTarget::Existing(entity));
        }

        void Destroy(PendingEntity entity)
        {
            RecordDestroy(OperationTarget::Pending(entity));
        }

        template<typename Component>
        void Add(Entity entity, Component value)
        {
            m_operations.push_back(MakeComponentOperation(OperationKind::Add, OperationTarget::Existing(entity),
                std::move(value)));
        }

        template<typename Component>
        void Add(PendingEntity entity, Component value)
        {
            m_operations.push_back(MakeComponentOperation(OperationKind::Add, OperationTarget::Pending(entity),
                std::move(value)));
        }

        template<typename Component>
        void Remove(Entity entity)
        {
            RecordRemove(OperationTarget::Existing(entity), ComponentTypeIdOf<Component>());
        }

        template<typename Component>
        void Remove(PendingEntity entity)
        {
            RecordRemove(OperationTarget::Pending(entity), ComponentTypeIdOf<Component>());
        }

        std::size_t Size() const noexcept
        {
            return m_operations.size();
        }

        bool Empty() const noexcept
        {
            return m_operations.empty();
        }

        // Drops every recorded operation (and the values they own). Pending ordinals restart at 0.
        void Clear() noexcept
        {
            m_operations.clear();
            m_pendingCount = 0;
        }

        private:
        friend class Registry;

        void RecordDestroy(OperationTarget target)
        {
            StagedOperation operation;
            operation.kind = OperationKind::Destroy;
            operation.target = target;
            m_operations.push_back(std::move(operation));
        }

        void RecordRemove(OperationTarget target, ComponentTypeId typeId)
        {
            StagedOperation operation;
            operation.kind = OperationKind::Remove;
            operation.target = target;
            operation.typeId = typeId;
            m_operations.push_back(std::move(operation));
        }

        std::vector<StagedOperation> m_operations;
        std::uint32_t m_pendingCount = 0;
    };
}
