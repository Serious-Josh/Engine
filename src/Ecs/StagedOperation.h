#pragma once

#include "Ecs/ComponentPool.h"
#include "Ecs/ComponentType.h"
#include "Ecs/Entity.h"

#include <cstdint>
#include <memory>
#include <utility>

// ECS phase 1: an operation recorded now and applied to a registry later, shared by CommandBuffer (applied at the frame
// boundary) and EditTransaction (prepared, then committed as a whole).
namespace Ecs
{
    // An entity that a buffer or transaction will create; its handle exists only once the operation is applied.
    // Ordinals are local to the buffer or transaction that returned them.
    struct PendingEntity
    {
        std::uint32_t ordinal = UINT32_MAX;
    };

    // Either an existing entity or a pending one.
    struct OperationTarget
    {
        static constexpr std::uint32_t NotPending = UINT32_MAX;

        Entity entity = NullEntity;
        std::uint32_t pendingOrdinal = NotPending;

        static OperationTarget Existing(Entity entity) noexcept
        {
            return OperationTarget{entity, NotPending};
        }

        static OperationTarget Pending(PendingEntity pending) noexcept
        {
            return OperationTarget{NullEntity, pending.ordinal};
        }

        bool IsPending() const noexcept
        {
            return pendingOrdinal != NotPending;
        }
    };

    // A component value of a type known only at recording time. Owns the value until it is moved into a pool.
    class ErasedComponent
    {
        public:
        virtual ~ErasedComponent() = default;

        virtual void* Value() noexcept = 0;
        virtual const void* Value() const noexcept = 0;
        // Creates an empty pool for this value's type, for a registry that has none yet.
        virtual std::unique_ptr<ComponentPoolBase> CreatePool() const = 0;
    };

    template<typename Component>
    class TypedErasedComponent final : public ErasedComponent
    {
        public:
        explicit TypedErasedComponent(Component value) noexcept
            : m_value(std::move(value))
        {
        }

        void* Value() noexcept override
        {
            return &m_value;
        }

        const void* Value() const noexcept override
        {
            return &m_value;
        }

        std::unique_ptr<ComponentPoolBase> CreatePool() const override
        {
            return std::make_unique<ComponentPool<Component>>();
        }

        private:
        Component m_value;
    };

    enum class OperationKind : std::uint8_t
    {
        Create,
        Destroy,
        Add,
        Remove,
        Replace
    };

    struct StagedOperation
    {
        OperationKind kind = OperationKind::Create;
        // Create: the pending entity it creates. Otherwise: the entity it acts on.
        OperationTarget target;
        // Add, Remove and Replace only.
        ComponentTypeId typeId = InvalidComponentTypeId;
        // Add and Replace only.
        std::unique_ptr<ErasedComponent> component;
    };

    template<typename Component>
    StagedOperation MakeComponentOperation(OperationKind kind, OperationTarget target, Component value)
    {
        using Plain = std::remove_cvref_t<Component>;

        StagedOperation operation;
        operation.kind = kind;
        operation.target = target;
        operation.typeId = ComponentTypeIdOf<Plain>();
        operation.component = std::make_unique<TypedErasedComponent<Plain>>(std::move(value));
        return operation;
    }
}
