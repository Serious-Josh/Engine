#pragma once

#include "Core/Assert.h"
#include "Ecs/CommandBuffer.h"
#include "Ecs/ComponentPool.h"
#include "Ecs/ComponentType.h"
#include "Ecs/Entity.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// ECS phase 1: the entity registry.
//
// Owns the entity allocator and one ComponentPool per component type in use, keyed by ComponentTypeIdOf<T>(). It knows
// nothing about rendering, physics, files or any Engine component.
//
// Access rules:
// - Reads hand out const references and pointers only. They are valid until the next structural change (create,
//   destroy, add, remove, EndFrame, Apply, a transaction commit) and must not be kept longer.
// - Writes go only through Replace (a new value) and Patch (a function given the value for the duration of the call).
//   Both record the change in the type's change set, so consumers can find every written component.
// - Structural changes while Each is running are refused: they fail closed (assert in Debug, return failure, count a
//   guard violation). Record them in Commands() for EndFrame, or in another CommandBuffer applied afterwards.
//
// Ordering: pool order is not stable (removal is swap-and-pop); Each visits entities in the smallest pool's dense
// order, which is unrelated to creation order. Order-sensitive consumers must sort or keep their own order.
//
// Threading: a registry is single-threaded. All calls, Each callbacks and EndFrame happen on its owner's thread. Only
// Ecs::Memory::AccountedBytes may be read from elsewhere.
namespace Ecs
{
    class EditTransaction;

    enum class IterationGuardPolicy : std::uint8_t
    {
        // Debug builds assert, then the change is refused (the default).
        AssertAndRefuse,
        // Refuse without asserting. For tests that exercise the guard in Debug.
        Refuse
    };

    struct RegistryOptions
    {
        IterationGuardPolicy iterationGuard = IterationGuardPolicy::AssertAndRefuse;
    };

    struct CommandApplyResult
    {
        std::size_t applied = 0;
        std::size_t refused = 0;
        // Per pending ordinal, the entity its Create made (NullEntity if refused).
        std::vector<Entity> created;
        // True when the whole application was refused because Each was running.
        bool refusedDuringIteration = false;
    };

    struct EndFrameResult
    {
        // Application of the deferred commands. Their changes and structural events belong to the new frame.
        CommandApplyResult deferredCommands;
        bool refusedDuringIteration = false;
    };

    struct PoolMemoryReport
    {
        ComponentTypeId typeId = InvalidComponentTypeId;
        const char* typeName = "";
        std::size_t components = 0;
        std::size_t bytes = 0;
    };

    struct RegistryMemoryReport
    {
        std::size_t entityTableBytes = 0;
        // One entry per component type that has a pool, in type id order.
        std::vector<PoolMemoryReport> pools;
        std::size_t totalBytes = 0;
    };

    class Registry
    {
        public:
        explicit Registry(RegistryOptions options = {});
        ~Registry();

        Registry(const Registry&) = delete;
        Registry& operator=(const Registry&) = delete;

        // NullEntity when refused (during Each).
        Entity Create();

        // Removes every component of the entity, then frees its handle. False for a dead handle or during Each.
        bool Destroy(Entity entity);

        bool IsAlive(Entity entity) const noexcept
        {
            return m_entities.IsAlive(entity);
        }

        std::size_t AliveCount() const noexcept
        {
            return m_entities.AliveCount();
        }

        // ECS phase 7: the alive entity at an index (with its generation), or NullEntity.
        Entity EntityAt(std::uint32_t index) const noexcept
        {
            return m_entities.EntityAt(index);
        }

        // Every alive entity, in index order.
        void CollectAlive(std::vector<Entity>& entities) const
        {
            m_entities.CollectAlive(entities);
        }

        // False for a dead entity, an entity that already has the component, or during Each.
        template<typename Component>
        bool Add(Entity entity, Component value)
        {
            using Plain = std::remove_cvref_t<Component>;

            if(RefuseStructuralChange() || !IsAlive(entity))
            {
                return false;
            }

            if(!EnsurePool<Plain>().Add(entity, std::move(value)))
            {
                return false;
            }

            ++m_storageVersion;
            return true;
        }

        // False when the entity has no such component, or during Each.
        template<typename Component>
        bool Remove(Entity entity)
        {
            if(RefuseStructuralChange())
            {
                return false;
            }

            ComponentPoolBase* pool = FindPool(ComponentTypeIdOf<Component>());

            if(pool == nullptr || !pool->Remove(entity))
            {
                return false;
            }

            ++m_storageVersion;
            return true;
        }

        template<typename Component>
        bool Has(Entity entity) const noexcept
        {
            const ComponentPool<Component>* pool = FindTypedPool<Component>();
            return pool != nullptr && pool->Contains(entity);
        }

        template<typename Component>
        const Component* TryGet(Entity entity) const noexcept
        {
            const ComponentPool<Component>* pool = FindTypedPool<Component>();
            return pool != nullptr ? pool->Find(entity) : nullptr;
        }

        // ECS phase 8 (8g): the pool of type `typeId` (its change sets and structural events), or null when none exists.
        const ComponentPoolBase* PoolOf(ComponentTypeId typeId) const noexcept
        {
            return FindPool(typeId);
        }

        // ECS phase 8 (8f): the entity's component of type `typeId`, type-erased; null when it has none.
        const void* TryGetErased(ComponentTypeId typeId, Entity entity) const noexcept
        {
            const ComponentPoolBase* pool = FindPool(typeId);
            return pool != nullptr ? pool->FindErased(entity) : nullptr;
        }

        // Requires Has<Component>(entity). A missing component asserts in Debug and reads a default-constructed value
        // in Release, so a broken caller never reads foreign memory.
        template<typename Component>
        const Component& Get(Entity entity) const noexcept
        {
            static_assert(std::is_default_constructible_v<Component>, "Get needs a default value to fail closed with");

            const Component* value = TryGet<Component>(entity);

            if(value == nullptr)
            {
                ENGINE_ASSERT(!"Ecs::Registry::Get on an entity without the component");
                static const Component missing{};
                return missing;
            }

            return *value;
        }

        // Writes a new value over an existing component and marks it changed. Allowed during Each.
        template<typename Component>
        bool Replace(Entity entity, Component value) noexcept
        {
            using Plain = std::remove_cvref_t<Component>;
            ComponentPool<Plain>* pool = FindTypedPool<Plain>();
            return pool != nullptr && pool->Replace(entity, std::move(value));
        }

        // Calls patch(Component&) on an existing component and marks it changed. Allowed during Each. The patch must
        // not keep the reference, and must not throw (a throwing patch leaves whatever it already wrote, unmarked).
        template<typename Component, typename Patcher>
        bool Patch(Entity entity, Patcher&& patch)
        {
            ComponentPool<Component>* pool = FindTypedPool<Component>();
            return pool != nullptr && pool->Patch(entity, std::forward<Patcher>(patch));
        }

        // Calls function(Entity, const Components&...) for every entity that has all the components. Walks the
        // smallest of the pools and tests the others through their sparse arrays. Structural changes are refused
        // until it returns; Replace and Patch are allowed. Nested Each calls are allowed.
        template<typename... Components, typename Function>
        void Each(Function&& function)
        {
            static_assert(sizeof...(Components) >= 1, "Each needs at least one component type");

            const std::tuple<const ComponentPool<Components>*...> pools{FindTypedPool<Components>()...};
            const ComponentPoolBase* driver = SmallestPool(pools);

            if(driver == nullptr)
            {
                return;
            }

            IterationScope iteration(*this);
            const std::span<const Entity> entities = driver->Entities();

            std::apply([&](const ComponentPool<Components>*... typedPools)
            {
                for(const Entity entity : entities)
                {
                    const std::tuple<const Components*...> values{typedPools->Find(entity)...};
                    const bool hasAll = std::apply([](const Components*... found)
                    {
                        return ((found != nullptr) && ...);
                    }, values);

                    if(!hasAll)
                    {
                        continue;
                    }

                    std::apply([&](const Components*... found)
                    {
                        function(entity, *found...);
                    }, values);
                }
            }, pools);
        }

        // Calls function(Entity, const Component&) for every component written (added, replaced, patched) since the
        // last EndFrame. Order is unspecified.
        template<typename Component, typename Function>
        void EachChanged(Function&& function)
        {
            const ComponentPool<Component>* pool = FindTypedPool<Component>();

            if(pool == nullptr)
            {
                return;
            }

            IterationScope iteration(*this);
            const std::span<const Entity> entities = pool->Entities();
            const std::span<const Component> values = pool->Values();

            for(const std::uint32_t slot : pool->ChangedSlots())
            {
                function(entities[slot], values[slot]);
            }
        }

        // Entities that gained or lost the component since the last EndFrame, in order.
        template<typename Component>
        std::span<const StructuralEvent> StructuralEvents() const noexcept
        {
            const ComponentPool<Component>* pool = FindTypedPool<Component>();
            return pool != nullptr ? pool->StructuralEvents() : std::span<const StructuralEvent>{};
        }

        // Read-only access to a type's pool; nullptr until the registry first stores the type. An emptied pool stays
        // (with its storage released at EndFrame). Same lifetime rule as other reads.
        template<typename Component>
        const ComponentPool<Component>* Pool() const noexcept
        {
            return FindTypedPool<Component>();
        }

        // The deferred buffer that EndFrame applies. Safe to record into during Each.
        CommandBuffer& Commands() noexcept
        {
            return m_deferredCommands;
        }

        // Applies a buffer now (see CommandBuffer for the per-operation rules) and clears it. Refused during Each.
        CommandApplyResult Apply(CommandBuffer& commands);

        // The frame boundary. In order: clears every change set and structural event list, releases storage of
        // emptied pools and pages, then applies the deferred commands (whose changes start the new frame). Refused
        // during Each.
        EndFrameResult EndFrame();

        bool IsIterating() const noexcept
        {
            return m_iterationDepth > 0;
        }

        // Advances whenever entities, component sets or reserved storage may have changed (structural changes and
        // EndFrame). A prepared EditTransaction commits only while it is unchanged.
        std::uint64_t StorageVersion() const noexcept
        {
            return m_storageVersion;
        }

        // Structural changes refused because Each was running.
        std::size_t GuardViolations() const noexcept
        {
            return m_guardViolations;
        }

        RegistryMemoryReport MemoryReport() const;

        private:
        friend class EditTransaction;

        class IterationScope
        {
            public:
            explicit IterationScope(Registry& registry) noexcept
                : m_registry(registry)
            {
                ++m_registry.m_iterationDepth;
            }

            ~IterationScope()
            {
                --m_registry.m_iterationDepth;
            }

            IterationScope(const IterationScope&) = delete;
            IterationScope& operator=(const IterationScope&) = delete;

            private:
            Registry& m_registry;
        };

        // True (and the violation recorded) when a structural change must be refused.
        bool RefuseStructuralChange() noexcept;

        ComponentPoolBase* FindPool(ComponentTypeId typeId) const noexcept
        {
            if(typeId >= m_pools.size())
            {
                return nullptr;
            }

            return m_pools[typeId].get();
        }

        template<typename Component>
        ComponentPool<Component>* FindTypedPool() const noexcept
        {
            return static_cast<ComponentPool<Component>*>(FindPool(ComponentTypeIdOf<Component>()));
        }

        // Creates the pool through `prototype` when the type has none.
        ComponentPoolBase& EnsurePool(ComponentTypeId typeId, const ErasedComponent& prototype);

        template<typename Component>
        ComponentPool<Component>& EnsurePool()
        {
            ComponentPool<Component>* pool = FindTypedPool<Component>();

            if(pool != nullptr)
            {
                return *pool;
            }

            auto created = std::make_unique<ComponentPool<Component>>();
            ComponentPool<Component>& result = *created;
            InstallPool(std::move(created));
            return result;
        }

        void InstallPool(std::unique_ptr<ComponentPoolBase> pool);

        template<typename Tuple>
        static const ComponentPoolBase* SmallestPool(const Tuple& pools) noexcept
        {
            const ComponentPoolBase* smallest = nullptr;
            bool anyMissing = false;

            std::apply([&](const auto*... pool)
            {
                const auto consider = [&](const ComponentPoolBase* candidate)
                {
                    if(candidate == nullptr)
                    {
                        anyMissing = true;
                    }
                    else if(smallest == nullptr || candidate->Size() < smallest->Size())
                    {
                        smallest = candidate;
                    }
                };

                (consider(pool), ...);
            }, pools);

            return anyMissing ? nullptr : smallest;
        }

        Entity CreateEntity();
        bool DestroyEntity(Entity entity);
        void RefreshEntityAccounting() noexcept;

        RegistryOptions m_options;
        EntityAllocator m_entities;
        // Indexed by component type id; null where this registry has no pool for the type.
        std::vector<std::unique_ptr<ComponentPoolBase>> m_pools;
        CommandBuffer m_deferredCommands;
        std::uint64_t m_storageVersion = 0;
        std::size_t m_iterationDepth = 0;
        std::size_t m_guardViolations = 0;
        std::size_t m_accountedEntityBytes = 0;
    };
}
