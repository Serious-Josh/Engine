#include "Ecs/EditTransaction.h"

#include "Ecs/ComponentDescriptor.h"
#include "Ecs/Registry.h"

#include <cstddef>
#include <functional>
#include <new>
#include <unordered_map>
#include <unordered_set>

namespace Ecs
{
    namespace
    {
        // Identifies an operation target during validation: an existing handle or a pending ordinal.
        struct TargetKey
        {
            std::uint32_t index = 0;
            std::uint32_t generation = 0;
            std::uint32_t pendingOrdinal = OperationTarget::NotPending;

            friend bool operator==(const TargetKey&, const TargetKey&) = default;
        };

        struct ComponentKey
        {
            TargetKey target;
            ComponentTypeId typeId = InvalidComponentTypeId;

            friend bool operator==(const ComponentKey&, const ComponentKey&) = default;
        };

        struct TargetKeyHash
        {
            std::size_t operator()(const TargetKey& key) const noexcept
            {
                const std::uint64_t handle = (static_cast<std::uint64_t>(key.index) << 32) | key.generation;
                return std::hash<std::uint64_t>{}(handle) ^ (std::hash<std::uint32_t>{}(key.pendingOrdinal) << 1);
            }
        };

        struct ComponentKeyHash
        {
            std::size_t operator()(const ComponentKey& key) const noexcept
            {
                return TargetKeyHash{}(key.target) ^ (std::hash<std::uint32_t>{}(key.typeId) * 0x9E3779B97F4A7C15ull);
            }
        };

        TargetKey KeyOf(const OperationTarget& target) noexcept
        {
            if(target.IsPending())
            {
                return TargetKey{0, 0, target.pendingOrdinal};
            }

            return TargetKey{target.entity.index, target.entity.generation, OperationTarget::NotPending};
        }

        const char* KindName(OperationKind kind) noexcept
        {
            switch(kind)
            {
                case OperationKind::Create:
                    return "create";
                case OperationKind::Destroy:
                    return "destroy";
                case OperationKind::Add:
                    return "add";
                case OperationKind::Remove:
                    return "remove";
                case OperationKind::Replace:
                    return "replace";
            }

            return "operation";
        }
    }

    // What validation learned, for the reservation step.
    struct EditTransaction::Plan
    {
        struct TypeReservation
        {
            std::size_t additions = 0;
            std::size_t removals = 0;
            std::vector<OperationTarget> addedTargets;
            // Creates the pool when the registry has none for the type.
            const ErasedComponent* prototype = nullptr;
        };

        std::size_t creates = 0;
        std::size_t destroys = 0;
        std::unordered_map<ComponentTypeId, TypeReservation> types;
    };

    void EditTransaction::Stage(StagedOperation operation)
    {
        if(m_committed)
        {
            m_stagingRefused = true;
            return;
        }

        // Any new operation invalidates an earlier Prepare.
        m_prepared = false;
        m_operations.push_back(std::move(operation));
    }

    void EditTransaction::StageDestroy(OperationTarget target)
    {
        StagedOperation operation;
        operation.kind = OperationKind::Destroy;
        operation.target = target;
        Stage(std::move(operation));
    }

    void EditTransaction::StageRemove(OperationTarget target, ComponentTypeId typeId)
    {
        StagedOperation operation;
        operation.kind = OperationKind::Remove;
        operation.target = target;
        operation.typeId = typeId;
        Stage(std::move(operation));
    }

    bool EditTransaction::Prepare(Registry& registry, const DescriptorRegistry* descriptors)
    {
        m_prepared = false;
        m_preparedRegistry = nullptr;
        m_error.clear();

        if(m_committed || m_stagingRefused)
        {
            m_error = m_committed ? "transaction was already committed" : "operations were staged after commit";
            return false;
        }

        if(registry.IsIterating())
        {
            m_error = "cannot prepare a transaction while Each is running";
            return false;
        }

        Plan plan;

        try
        {
            // 1. Validation: reads the registry only, so a rejection leaves it exactly as it was.
            if(!Validate(registry, descriptors, plan))
            {
                return false;
            }

            // 2. Reservation: the only step that allocates registry storage.
            Reserve(registry, plan);
        }
        catch(const std::bad_alloc&)
        {
            m_error = "out of memory while preparing the transaction";
            return false;
        }

        m_preparedRegistry = &registry;
        m_preparedVersion = registry.StorageVersion();
        m_prepared = true;
        return true;
    }

    bool EditTransaction::Validate(const Registry& registry, const DescriptorRegistry* descriptors, Plan& plan)
    {
        // Overlays of what the operations so far have done; anything absent reads through to the registry.
        std::vector<bool> pendingAlive(m_pendingCount, false);
        std::unordered_map<TargetKey, bool, TargetKeyHash> aliveOverride;
        std::unordered_map<ComponentKey, bool, ComponentKeyHash> hasOverride;
        std::vector<OperationTarget> reshapedTargets;
        std::unordered_set<TargetKey, TargetKeyHash> reshapedKeys;
        std::vector<ComponentTypeId> addedRootOnlyTypes;

        const auto isAlive = [&](const OperationTarget& target)
        {
            if(target.IsPending())
            {
                return target.pendingOrdinal < pendingAlive.size() && pendingAlive[target.pendingOrdinal];
            }

            const auto found = aliveOverride.find(KeyOf(target));
            return found != aliveOverride.end() ? found->second : registry.IsAlive(target.entity);
        };

        const auto has = [&](const OperationTarget& target, ComponentTypeId typeId)
        {
            const auto found = hasOverride.find(ComponentKey{KeyOf(target), typeId});

            if(found != hasOverride.end())
            {
                return found->second;
            }

            if(target.IsPending())
            {
                return false;
            }

            const ComponentPoolBase* pool = registry.FindPool(typeId);
            return pool != nullptr && pool->Contains(target.entity);
        };

        const auto fail = [&](std::size_t operationIndex, const StagedOperation& operation, const std::string& reason)
        {
            m_error = "operation " + std::to_string(operationIndex) + " (" + KindName(operation.kind) + "): " + reason;
            return false;
        };

        const auto validateValue = [&](std::size_t operationIndex, const StagedOperation& operation)
        {
            const ComponentDescriptor* descriptor = descriptors != nullptr ? descriptors->FindByType(operation.typeId) :
                nullptr;

            if(descriptor == nullptr || descriptor->validate == nullptr)
            {
                return true;
            }

            std::string reason;

            if(!descriptor->validate(operation.component->Value(), reason))
            {
                return fail(operationIndex, operation, "'" + std::string(descriptor->key) + "' rejected: " + reason);
            }

            return true;
        };

        for(std::size_t operationIndex = 0; operationIndex < m_operations.size(); ++operationIndex)
        {
            const StagedOperation& operation = m_operations[operationIndex];
            const OperationTarget& target = operation.target;

            switch(operation.kind)
            {
                case OperationKind::Create:
                {
                    pendingAlive[target.pendingOrdinal] = true;
                    ++plan.creates;
                    break;
                }
                case OperationKind::Destroy:
                {
                    if(!isAlive(target))
                    {
                        return fail(operationIndex, operation, "the entity is not alive");
                    }

                    if(target.IsPending())
                    {
                        pendingAlive[target.pendingOrdinal] = false;
                    }
                    else
                    {
                        aliveOverride[KeyOf(target)] = false;
                    }

                    ++plan.destroys;
                    break;
                }
                case OperationKind::Add:
                {
                    if(!isAlive(target))
                    {
                        return fail(operationIndex, operation, "the entity is not alive");
                    }

                    if(has(target, operation.typeId))
                    {
                        return fail(operationIndex, operation, "the entity already has the component");
                    }

                    if(!validateValue(operationIndex, operation))
                    {
                        return false;
                    }

                    hasOverride[ComponentKey{KeyOf(target), operation.typeId}] = true;

                    Plan::TypeReservation& reservation = plan.types[operation.typeId];
                    ++reservation.additions;
                    reservation.addedTargets.push_back(target);
                    reservation.prototype = operation.component.get();

                    if(reshapedKeys.insert(KeyOf(target)).second)
                    {
                        reshapedTargets.push_back(target);
                    }

                    const ComponentDescriptor* descriptor = descriptors != nullptr ?
                        descriptors->FindByType(operation.typeId) : nullptr;

                    if(descriptor != nullptr && descriptor->rules.rootOnly)
                    {
                        addedRootOnlyTypes.push_back(operation.typeId);
                    }

                    break;
                }
                case OperationKind::Remove:
                {
                    if(!isAlive(target))
                    {
                        return fail(operationIndex, operation, "the entity is not alive");
                    }

                    if(!has(target, operation.typeId))
                    {
                        return fail(operationIndex, operation, "the entity does not have the component");
                    }

                    hasOverride[ComponentKey{KeyOf(target), operation.typeId}] = false;
                    ++plan.types[operation.typeId].removals;

                    if(reshapedKeys.insert(KeyOf(target)).second)
                    {
                        reshapedTargets.push_back(target);
                    }

                    break;
                }
                case OperationKind::Replace:
                {
                    if(!isAlive(target))
                    {
                        return fail(operationIndex, operation, "the entity is not alive");
                    }

                    if(!has(target, operation.typeId))
                    {
                        return fail(operationIndex, operation, "the entity does not have the component");
                    }

                    if(!validateValue(operationIndex, operation))
                    {
                        return false;
                    }

                    break;
                }
            }
        }

        if(descriptors == nullptr)
        {
            return true;
        }

        // Phase 1 has no hierarchy, so a root-only rule cannot be checked: refuse rather than assume a root.
        if(!addedRootOnlyTypes.empty())
        {
            const ComponentDescriptor* descriptor = descriptors->FindByType(addedRootOnlyTypes.front());
            m_error = "'" + std::string(descriptor->key) +
                "' is root-only, and root-only rules cannot be checked before the hierarchy component exists";
            return false;
        }

        // Rules apply to the component set each reshaped entity ends with.
        for(const OperationTarget& target : reshapedTargets)
        {
            if(!isAlive(target))
            {
                continue;
            }

            for(const ComponentDescriptor& descriptor : descriptors->All())
            {
                if(!has(target, descriptor.typeId))
                {
                    continue;
                }

                for(const std::string_view requiredKey : descriptor.rules.required)
                {
                    const ComponentDescriptor* required = descriptors->Find(requiredKey);

                    if(required == nullptr)
                    {
                        m_error = "'" + std::string(descriptor.key) + "' requires unknown component '" +
                            std::string(requiredKey) + "'";
                        return false;
                    }

                    if(!has(target, required->typeId))
                    {
                        m_error = "'" + std::string(descriptor.key) + "' requires '" + std::string(requiredKey) +
                            "' on the same entity";
                        return false;
                    }
                }

                for(const std::string_view exclusiveKey : descriptor.rules.exclusiveWith)
                {
                    const ComponentDescriptor* exclusive = descriptors->Find(exclusiveKey);

                    if(exclusive == nullptr)
                    {
                        m_error = "'" + std::string(descriptor.key) + "' is exclusive with unknown component '" +
                            std::string(exclusiveKey) + "'";
                        return false;
                    }

                    if(has(target, exclusive->typeId))
                    {
                        m_error = "'" + std::string(descriptor.key) + "' and '" + std::string(exclusiveKey) +
                            "' cannot be on the same entity";
                        return false;
                    }
                }
            }
        }

        return true;
    }

    void EditTransaction::Reserve(Registry& registry, const Plan& plan)
    {
        // Entity handles: creates and destroys become allocation-free, and the created indices are known now.
        registry.m_entities.Reserve(plan.creates, plan.destroys);
        registry.m_entities.PeekNextIndices(m_pendingCount, m_createdIndices);
        registry.RefreshEntityAccounting();

        m_created.reserve(m_pendingCount);
        m_destroyed.reserve(plan.destroys);

        // Pools for types the registry does not store yet.
        for(const auto& [typeId, reservation] : plan.types)
        {
            if(reservation.additions > 0)
            {
                registry.EnsurePool(typeId, *reservation.prototype);
            }
        }

        // Every pool: its own adds and removes, plus one removal per destroy (any destroyed entity may hold it).
        std::vector<std::uint32_t> addedIndices;

        for(const std::unique_ptr<ComponentPoolBase>& pool : registry.m_pools)
        {
            if(!pool)
            {
                continue;
            }

            std::size_t additions = 0;
            std::size_t removals = plan.destroys;
            addedIndices.clear();

            const auto found = plan.types.find(pool->TypeId());

            if(found != plan.types.end())
            {
                additions = found->second.additions;
                removals += found->second.removals;

                for(const OperationTarget& target : found->second.addedTargets)
                {
                    addedIndices.push_back(target.IsPending() ? m_createdIndices[target.pendingOrdinal] :
                        target.entity.index);
                }
            }

            pool->Reserve(additions, removals, addedIndices);
        }
    }

    Entity EditTransaction::Resolve(const OperationTarget& target) const noexcept
    {
        return target.IsPending() ? m_created[target.pendingOrdinal] : target.entity;
    }

    bool EditTransaction::Commit(Registry& registry) noexcept
    {
        if(!m_prepared || m_preparedRegistry != &registry)
        {
            m_commitFailure = "the transaction is not prepared for this registry";
            return false;
        }

        if(registry.IsIterating())
        {
            m_commitFailure = "cannot commit while Each is running";
            return false;
        }

        if(registry.StorageVersion() != m_preparedVersion)
        {
            m_commitFailure = "the registry changed since Prepare; prepare again";
            m_prepared = false;
            return false;
        }

        // Within the capacity Prepare reserved, so neither allocates.
        m_created.assign(m_pendingCount, NullEntity);
        m_destroyed.clear();

        for(StagedOperation& operation : m_operations)
        {
            switch(operation.kind)
            {
                case OperationKind::Create:
                {
                    m_created[operation.target.pendingOrdinal] = registry.m_entities.CreateReserved();
                    break;
                }
                case OperationKind::Destroy:
                {
                    const Entity entity = Resolve(operation.target);

                    for(const std::unique_ptr<ComponentPoolBase>& pool : registry.m_pools)
                    {
                        if(pool)
                        {
                            pool->RemoveReserved(entity);
                        }
                    }

                    // The handle is freed after every operation, so no later Create in this transaction can take its
                    // index (Prepare predicted the created indices without reuse of these).
                    m_destroyed.push_back(entity);
                    break;
                }
                case OperationKind::Add:
                {
                    ComponentPoolBase* pool = registry.FindPool(operation.typeId);
                    pool->AddReserved(Resolve(operation.target), operation.component->Value());
                    break;
                }
                case OperationKind::Remove:
                {
                    registry.FindPool(operation.typeId)->RemoveReserved(Resolve(operation.target));
                    break;
                }
                case OperationKind::Replace:
                {
                    ComponentPoolBase* pool = registry.FindPool(operation.typeId);
                    pool->ReplaceFrom(pool->SlotOf(Resolve(operation.target)), operation.component->Value());
                    break;
                }
            }
        }

        for(const Entity entity : m_destroyed)
        {
            registry.m_entities.DestroyReserved(entity);
        }

        registry.RefreshEntityAccounting();
        ++registry.m_storageVersion;

        m_prepared = false;
        m_committed = true;
        m_commitFailure = "";
        return true;
    }
}
