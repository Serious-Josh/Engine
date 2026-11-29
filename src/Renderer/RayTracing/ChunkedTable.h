#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <memory>
#include <vector>

// W6.2: a copy-on-write table of per-object values. Copying shares the chunks (O(objects / ChunkSize) pointers); Mutable clones
// only a chunk another table still shares. A residency candidate copies the active membership's tables and changes its batch's
// entries, so it costs O(batch), and a published membership's chunks are never written. Owner (main) thread only.
template<typename Value>
class ChunkedTable
{
public:
    // ECS phase 9 (9e-0): about 4 KB of entries a chunk (a power of two, 32 to 1024 entries): a candidate's changes clone
    // their chunks (256 entries made a large scene's changes clone 20 KB each), a table copy shares one pointer a chunk.
    static constexpr std::size_t ChunkSize = std::bit_floor(std::clamp<std::size_t>(4096 / sizeof(Value), 32, 1024));

    std::size_t size() const noexcept
    {
        return m_size;
    }

    bool empty() const noexcept
    {
        return m_size == 0;
    }

    const Value& operator[](std::size_t index) const
    {
        return (*m_chunks[index / ChunkSize])[index % ChunkSize];
    }

    // An entry this table may change. Clones its chunk first when any other table shares it.
    Value& Mutable(std::size_t index)
    {
        auto& chunk = m_chunks[index / ChunkSize];

        if(chunk.use_count() > 1)
        {
            chunk = std::make_shared<std::vector<Value>>(*chunk);
        }

        return (*chunk)[index % ChunkSize];
    }

    void Assign(const std::vector<Value>& values)
    {
        Resize(values.size());

        for(std::size_t index = 0; index < values.size(); ++index)
        {
            (*m_chunks[index / ChunkSize])[index % ChunkSize] = values[index];
        }
    }

    // ECS phase 9 (9a-2): Assign from `count` values read by index (`value(index)`).
    template <typename ValueAt>
    void AssignFrom(std::size_t count, ValueAt&& value)
    {
        Resize(count);

        for(std::size_t index = 0; index < count; ++index)
        {
            (*m_chunks[index / ChunkSize])[index % ChunkSize] = value(index);
        }
    }

    // ECS phase 6 (6f): `count` default-valued entries after the last; a shared last chunk is copied first.
    void Append(std::size_t count)
    {
        while(count > 0)
        {
            if(m_chunks.empty() || m_chunks.back()->size() == ChunkSize)
            {
                m_chunks.push_back(std::make_shared<std::vector<Value>>());
            }
            else if(m_chunks.back().use_count() > 1)
            {
                m_chunks.back() = std::make_shared<std::vector<Value>>(*m_chunks.back());
            }

            const std::size_t take = (std::min)(count, ChunkSize - m_chunks.back()->size());
            m_chunks.back()->resize(m_chunks.back()->size() + take);
            m_size += take;
            count -= take;
        }
    }

    // Default-valued entries in unshared chunks.
    void Resize(std::size_t count)
    {
        m_chunks.clear();
        m_size = count;

        for(std::size_t first = 0; first < count; first += ChunkSize)
        {
            m_chunks.push_back(std::make_shared<std::vector<Value>>((std::min)(ChunkSize, count - first)));
        }
    }

    void clear() noexcept
    {
        m_chunks.clear();
        m_size = 0;
    }

    void swap(ChunkedTable& other) noexcept
    {
        m_chunks.swap(other.m_chunks);
        std::swap(m_size, other.m_size);
    }

    class ConstIterator
    {
    public:
        ConstIterator(const ChunkedTable* table, std::size_t index) : m_table(table), m_index(index)
        {
        }

        const Value& operator*() const
        {
            return (*m_table)[m_index];
        }

        ConstIterator& operator++()
        {
            ++m_index;
            return *this;
        }

        bool operator!=(const ConstIterator& other) const noexcept
        {
            return m_index != other.m_index;
        }

    private:
        const ChunkedTable* m_table = nullptr;
        std::size_t m_index = 0;
    };

    ConstIterator begin() const
    {
        return {this, 0};
    }

    ConstIterator end() const
    {
        return {this, m_size};
    }

    // ECS phase 9 (9e-0): `count` copies of `value` (unshared chunks).
    void Assign(std::size_t count, const Value& value)
    {
        Resize(count);

        for(auto& chunk : m_chunks)
        {
            std::fill(chunk->begin(), chunk->end(), value);
        }
    }

    // ECS phase 9 (9e-0): appends `count` copies of `value`.
    void AppendFill(std::size_t count, const Value& value)
    {
        const std::size_t first = m_size;
        Append(count);

        for(std::size_t index = first; index < m_size; ++index)
        {
            Mutable(index) = value;
        }
    }

    // ECS phase 9 (9e-0): appends one value (a shared last chunk is copied first).
    void PushBack(const Value& value)
    {
        Append(1);
        Mutable(m_size - 1) = value;
    }

    // ECS phase 9 (9e-0): appends `count` values.
    void AppendValues(const Value* values, std::size_t count)
    {
        const std::size_t first = m_size;
        Append(count);

        for(std::size_t index = 0; index < count; ++index)
        {
            Mutable(first + index) = values[index];
        }
    }

    // ECS phase 9 (9e-0): drops entries after the first `count` (shared chunks are not written).
    void Truncate(std::size_t count)
    {
        if(count >= m_size)
        {
            return;
        }

        m_chunks.resize((count + ChunkSize - 1) / ChunkSize);

        if(!m_chunks.empty() && m_chunks.back()->size() != count - (m_chunks.size() - 1) * ChunkSize)
        {
            auto copy = std::make_shared<std::vector<Value>>(*m_chunks.back());
            copy->resize(count - (m_chunks.size() - 1) * ChunkSize);
            m_chunks.back() = std::move(copy);
        }

        m_size = count;
    }

    const Value& back() const
    {
        return (*this)[m_size - 1];
    }

    // ECS phase 9 (9e-0): each chunk's values in order, as (first index, data, count): uploads and copies read whole chunks.
    template <typename Visit>
    void ForEachChunk(Visit&& visit) const
    {
        std::size_t first = 0;

        for(const auto& chunk : m_chunks)
        {
            visit(first, chunk->data(), chunk->size());
            first += chunk->size();
        }
    }

    // ECS phase 9 (9e-0): `count` values from `first` as one contiguous vector (a table's appended tail for its upload).
    std::vector<Value> CopyRange(std::size_t first, std::size_t count) const
    {
        std::vector<Value> values;
        values.reserve(count);

        for(std::size_t index = first; index < first + count && index < m_size; ++index)
        {
            values.push_back((*this)[index]);
        }

        return values;
    }

    // ECS phase 9 (9e-0): the values as one contiguous vector (a full copy: whole uploads and tests).
    std::vector<Value> ToVector() const
    {
        std::vector<Value> values;
        values.reserve(m_size);
        ForEachChunk([&](std::size_t, const Value* data, std::size_t count) { values.insert(values.end(), data, data + count); });
        return values;
    }

    // ECS phase 9 (9e-0): whether the chunk holding `index` is shared with another table (Debug checks of the copy-on-write).
    bool SharesChunk(const ChunkedTable& other, std::size_t index) const noexcept
    {
        const std::size_t chunk = index / ChunkSize;
        return chunk < m_chunks.size() && chunk < other.m_chunks.size() && m_chunks[chunk] == other.m_chunks[chunk];
    }

private:
    std::vector<std::shared_ptr<std::vector<Value>>> m_chunks;
    std::size_t m_size = 0;
};
