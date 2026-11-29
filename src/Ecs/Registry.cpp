#include "Ecs/Registry.h"

#include "Ecs/EcsMemory.h"

namespace Ecs
{
    Registry::Registry(RegistryOptions options)
        : m_options(options)
    {
    }

    Registry::~Registry()
    {
        // Pools subtract their own bytes as they are destroyed; the entity tables are subtracted here.
        Memory::ApplyDelta(m_accountedEntityBytes, 0);
    }

    Entity Registry::Create()
    {
        if(RefuseStructuralChange())
        {
            return NullEntity;
        }

        return CreateEntity();
    }

    bool Registry::Destroy(Entity entity)
    {
        if(RefuseStructuralChange())
        {
            return false;
        }

        return DestroyEntity(entity);
    }

    CommandApplyResult Registry::Apply(CommandBuffer& commands)
    {
        CommandApplyResult result;

        if(RefuseStructuralChange())
        {
            result.refusedDuringIteration = true;
            return result;
        }

        result.created.assign(commands.m_pendingCount, NullEntity);

        // A pending entity from another buffer (an ordinal this buffer never issued) resolves to NullEntity and is
        // refused like any dead handle.
        const auto resolve = [&](const OperationTarget& target)
        {
            if(!target.IsPending())
            {
                return target.entity;
            }

            return target.pendingOrdinal < result.created.size() ? result.created[target.pendingOrdinal] : NullEntity;
        };

        for(StagedOperation& operation : commands.m_operations)
        {
            bool applied = false;

            switch(operation.kind)
            {
                case OperationKind::Create:
                {
                    result.created[operation.target.pendingOrdinal] = CreateEntity();
                    applied = true;
                    break;
                }
                case OperationKind::Destroy:
                {
                    applied = DestroyEntity(resolve(operation.target));
                    break;
                }
                case OperationKind::Add:
                {
                    const Entity entity = resolve(operation.target);

                    if(IsAlive(entity))
                    {
                        ComponentPoolBase& pool = EnsurePool(operation.typeId, *operation.component);

                        if(!pool.Contains(entity))
                        {
                            pool.Reserve(1, 0, std::span<const std::uint32_t>(&entity.index, 1));
                            pool.AddReserved(entity, operation.component->Value());
                            ++m_storageVersion;
                            applied = true;
                        }
                    }

                    break;
                }
                case OperationKind::Remove:
                {
                    ComponentPoolBase* pool = FindPool(operation.typeId);

                    if(pool != nullptr && pool->Remove(resolve(operation.target)))
                    {
                        ++m_storageVersion;
                        applied = true;
                    }

                    break;
                }
                case OperationKind::Replace:
                {
                    // Command buffers record structural operations only; a Replace never reaches here.
                    break;
                }
            }

            if(applied)
            {
                ++result.applied;
            }
            else
            {
                ++result.refused;
            }
        }

        commands.Clear();
        return result;
    }

    EndFrameResult Registry::EndFrame()
    {
        EndFrameResult result;

        if(RefuseStructuralChange())
        {
            result.refusedDuringIteration = true;
            return result;
        }

        // 1. Forget this frame's changes and events, and release storage that is no longer used.
        for(const std::unique_ptr<ComponentPoolBase>& pool : m_pools)
        {
            if(pool)
            {
                pool->EndFrame();
            }
        }

        ++m_storageVersion;

        // 2. Apply the commands deferred during the frame; their events and changes are the new frame's first. The
        // buffer is swapped out first, so the registry's own buffer is empty while it applies.
        CommandBuffer deferred;
        std::swap(deferred, m_deferredCommands);
        result.deferredCommands = Apply(deferred);

        // Keep the recording capacity for the next frame.
        std::swap(deferred, m_deferredCommands);
        return result;
    }

    RegistryMemoryReport Registry::MemoryReport() const
    {
        RegistryMemoryReport report;
        report.entityTableBytes = m_entities.MemoryBytes();
        report.totalBytes = report.entityTableBytes;

        for(const std::unique_ptr<ComponentPoolBase>& pool : m_pools)
        {
            if(!pool)
            {
                continue;
            }

            PoolMemoryReport entry;
            entry.typeId = pool->TypeId();
            entry.typeName = pool->TypeName();
            entry.components = pool->Size();
            entry.bytes = pool->MemoryBytes();
            report.totalBytes += entry.bytes;
            report.pools.push_back(entry);
        }

        return report;
    }

    bool Registry::RefuseStructuralChange() noexcept
    {
        if(m_iterationDepth == 0)
        {
            return false;
        }

        ++m_guardViolations;

        if(m_options.iterationGuard == IterationGuardPolicy::AssertAndRefuse)
        {
            ENGINE_ASSERT(!"Ecs::Registry: structural change during Each; record it in a CommandBuffer instead");
        }

        return true;
    }

    ComponentPoolBase& Registry::EnsurePool(ComponentTypeId typeId, const ErasedComponent& prototype)
    {
        ComponentPoolBase* pool = FindPool(typeId);

        if(pool != nullptr)
        {
            return *pool;
        }

        std::unique_ptr<ComponentPoolBase> created = prototype.CreatePool();
        ComponentPoolBase& result = *created;
        InstallPool(std::move(created));
        return result;
    }

    void Registry::InstallPool(std::unique_ptr<ComponentPoolBase> pool)
    {
        const ComponentTypeId typeId = pool->TypeId();

        if(typeId >= m_pools.size())
        {
            m_pools.resize(static_cast<std::size_t>(typeId) + 1);
        }

        m_pools[typeId] = std::move(pool);
    }

    Entity Registry::CreateEntity()
    {
        const Entity entity = m_entities.Create();
        RefreshEntityAccounting();
        ++m_storageVersion;
        return entity;
    }

    bool Registry::DestroyEntity(Entity entity)
    {
        if(!IsAlive(entity))
        {
            return false;
        }

        // Components first: every pool's Removed event is recorded while the handle is still alive.
        for(const std::unique_ptr<ComponentPoolBase>& pool : m_pools)
        {
            if(pool)
            {
                pool->Remove(entity);
            }
        }

        m_entities.Destroy(entity);
        RefreshEntityAccounting();
        ++m_storageVersion;
        return true;
    }

    void Registry::RefreshEntityAccounting() noexcept
    {
        const std::size_t bytes = m_entities.MemoryBytes();
        Memory::ApplyDelta(m_accountedEntityBytes, bytes);
        m_accountedEntityBytes = bytes;
    }
}
