#include "Ecs/Entity.h"

#include <algorithm>
#include <stdexcept>

namespace Ecs
{
    namespace
    {
        constexpr std::uint32_t FirstGeneration = 1;
        // A freed index whose generation reaches this value is retired rather than reused.
        constexpr std::uint32_t LastGeneration = UINT32_MAX;
        // UINT32_MAX is the null index, so the highest usable index is one below it.
        constexpr std::size_t MaximumIndexCount = UINT32_MAX;
    }

    Entity EntityAllocator::Create()
    {
        Reserve(1, 0);
        return CreateReserved();
    }

    bool EntityAllocator::Destroy(Entity entity)
    {
        if(!IsAlive(entity))
        {
            return false;
        }

        Reserve(0, 1);
        return DestroyReserved(entity);
    }

    bool EntityAllocator::IsAlive(Entity entity) const noexcept
    {
        if(entity.index >= m_generations.size())
        {
            return false;
        }

        return m_alive[entity.index] != 0 && m_generations[entity.index] == entity.generation;
    }

    void EntityAllocator::Reserve(std::size_t count, std::size_t destroyCount)
    {
        // Freed indices satisfy creates first; only the remainder needs new table entries.
        const std::size_t newIndices = count > m_freeIndices.size() ? count - m_freeIndices.size() : 0;
        const std::size_t requiredIndices = m_generations.size() + newIndices;

        if(requiredIndices > MaximumIndexCount)
        {
            throw std::length_error("Ecs::EntityAllocator: entity index space exhausted");
        }

        if(requiredIndices > m_generations.capacity())
        {
            // Geometric growth keeps repeated single creates amortised constant.
            const std::size_t grown = (std::max)(requiredIndices, m_generations.capacity() * 2);
            const std::size_t capacity = (std::min)(grown, MaximumIndexCount);
            m_generations.reserve(capacity);
            m_alive.reserve(capacity);
        }

        // Every destroyed entity's index may land on the free list.
        const std::size_t requiredFree = m_freeIndices.size() + destroyCount;

        if(requiredFree > m_freeIndices.capacity())
        {
            m_freeIndices.reserve((std::max)(requiredFree, m_freeIndices.capacity() * 2));
        }
    }

    void EntityAllocator::PeekNextIndices(std::size_t count, std::vector<std::uint32_t>& indices) const
    {
        indices.clear();
        indices.reserve(count);

        std::size_t freeCursor = m_freeIndices.size();
        std::uint32_t nextNewIndex = static_cast<std::uint32_t>(m_generations.size());

        for(std::size_t created = 0; created < count; ++created)
        {
            if(freeCursor > 0)
            {
                --freeCursor;
                indices.push_back(m_freeIndices[freeCursor]);
            }
            else
            {
                indices.push_back(nextNewIndex);
                ++nextNewIndex;
            }
        }
    }

    Entity EntityAllocator::CreateReserved() noexcept
    {
        std::uint32_t index = 0;

        if(!m_freeIndices.empty())
        {
            index = m_freeIndices.back();
            m_freeIndices.pop_back();
        }
        else
        {
            // Reserve guaranteed the capacity, so these push_backs cannot reallocate.
            index = static_cast<std::uint32_t>(m_generations.size());
            m_generations.push_back(FirstGeneration);
            m_alive.push_back(0);
        }

        m_alive[index] = 1;
        ++m_aliveCount;
        return Entity{index, m_generations[index]};
    }

    bool EntityAllocator::DestroyReserved(Entity entity) noexcept
    {
        if(!IsAlive(entity))
        {
            return false;
        }

        m_alive[entity.index] = 0;
        --m_aliveCount;

        if(m_generations[entity.index] == LastGeneration)
        {
            // Retired: the index keeps its final generation and never returns to the free list.
            return true;
        }

        ++m_generations[entity.index];
        m_freeIndices.push_back(entity.index);
        return true;
    }

    void EntityAllocator::CollectAlive(std::vector<Entity>& entities) const
    {
        entities.clear();
        entities.reserve(m_aliveCount);

        for(std::uint32_t index = 0; index < m_generations.size(); ++index)
        {
            if(m_alive[index] != 0)
            {
                entities.push_back(Entity{index, m_generations[index]});
            }
        }
    }

    std::size_t EntityAllocator::MemoryBytes() const noexcept
    {
        return m_generations.capacity() * sizeof(std::uint32_t) + m_alive.capacity() * sizeof(std::uint8_t) +
            m_freeIndices.capacity() * sizeof(std::uint32_t);
    }
}
