#pragma once

#include "Ecs/StagedOperation.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

// ECS phase 1: an all-or-nothing edit of a registry.
//
// Stage component changes (Replace) and structural operations (Create, Destroy, Add, Remove), then:
//
//   Prepare(registry, descriptors)  checks every operation in order against the registry as the earlier staged
//                                   operations would leave it, runs the descriptors' validators and rules, then
//                                   reserves every allocation the commit will need. On failure it returns false with
//                                   Error() set; when validation fails the registry is untouched (byte for byte), and
//                                   when a reservation fails only spare capacity may have grown.
//   Commit(registry)                noexcept; only moves values into reserved storage. It applies the operations in
//                                   order, or (if the registry changed since Prepare) nothing at all.
//
// Commit refuses (returns false, changes nothing) when the transaction is not prepared for this registry, when Each is
// running, or when the registry's StorageVersion moved since Prepare (any structural change, EndFrame or another
// commit); prepare again in that case. Replace/Patch calls on the registry in between do not invalidate it.
//
// A transaction is used once: after a successful Commit, staging and Prepare are refused. Single-threaded.
namespace Ecs
{
    class DescriptorRegistry;
    class Registry;

    class EditTransaction
    {
        public:
        PendingEntity Create()
        {
            const PendingEntity pending{m_pendingCount};
            ++m_pendingCount;

            StagedOperation operation;
            operation.kind = OperationKind::Create;
            operation.target = OperationTarget::Pending(pending);
            Stage(std::move(operation));
            return pending;
        }

        void Destroy(Entity entity)
        {
            StageDestroy(OperationTarget::Existing(entity));
        }

        void Destroy(PendingEntity entity)
        {
            StageDestroy(OperationTarget::Pending(entity));
        }

        template<typename Component>
        void Add(Entity entity, Component value)
        {
            Stage(MakeComponentOperation(OperationKind::Add, OperationTarget::Existing(entity), std::move(value)));
        }

        template<typename Component>
        void Add(PendingEntity entity, Component value)
        {
            Stage(MakeComponentOperation(OperationKind::Add, OperationTarget::Pending(entity), std::move(value)));
        }

        template<typename Component>
        void Remove(Entity entity)
        {
            StageRemove(OperationTarget::Existing(entity), ComponentTypeIdOf<Component>());
        }

        template<typename Component>
        void Remove(PendingEntity entity)
        {
            StageRemove(OperationTarget::Pending(entity), ComponentTypeIdOf<Component>());
        }

        template<typename Component>
        void Replace(Entity entity, Component value)
        {
            Stage(MakeComponentOperation(OperationKind::Replace, OperationTarget::Existing(entity), std::move(value)));
        }

        template<typename Component>
        void Replace(PendingEntity entity, Component value)
        {
            Stage(MakeComponentOperation(OperationKind::Replace, OperationTarget::Pending(entity), std::move(value)));
        }

        // `descriptors` may be null: then no validators or rules run.
        bool Prepare(Registry& registry, const DescriptorRegistry* descriptors = nullptr);

        bool Commit(Registry& registry) noexcept;

        // Why the last Prepare failed.
        const std::string& Error() const noexcept
        {
            return m_error;
        }

        // Why the last Commit was refused (static text; empty after a successful commit).
        const char* CommitFailure() const noexcept
        {
            return m_commitFailure;
        }

        // After a successful Commit: per pending ordinal, the entity its Create made.
        std::span<const Entity> CreatedEntities() const noexcept
        {
            return m_created;
        }

        std::size_t Size() const noexcept
        {
            return m_operations.size();
        }

        bool IsPrepared() const noexcept
        {
            return m_prepared;
        }

        bool IsCommitted() const noexcept
        {
            return m_committed;
        }

        private:
        struct Plan;

        void Stage(StagedOperation operation);
        void StageDestroy(OperationTarget target);
        void StageRemove(OperationTarget target, ComponentTypeId typeId);

        bool Validate(const Registry& registry, const DescriptorRegistry* descriptors, Plan& plan);
        void Reserve(Registry& registry, const Plan& plan);
        Entity Resolve(const OperationTarget& target) const noexcept;

        std::vector<StagedOperation> m_operations;
        std::uint32_t m_pendingCount = 0;

        // Prepared state.
        bool m_prepared = false;
        bool m_committed = false;
        // Set when staging was refused (after commit); reported by the next Prepare.
        bool m_stagingRefused = false;
        Registry* m_preparedRegistry = nullptr;
        std::uint64_t m_preparedVersion = 0;
        // Per pending ordinal, the index its Create will receive (EntityAllocator::PeekNextIndices).
        std::vector<std::uint32_t> m_createdIndices;
        // Capacity reserved by Prepare so Commit can record without allocating.
        std::vector<Entity> m_created;
        std::vector<Entity> m_destroyed;

        std::string m_error;
        const char* m_commitFailure = "";
    };
}
