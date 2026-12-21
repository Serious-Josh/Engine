#pragma once

#include <algorithm>
#include <cstddef>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// ECS phase 8: an immutable-by-value list of id strings whose copies share their characters. The strings live in an append-only
// arena shared by every list copied from the same origin, so copying a list, reordering it or dropping entries copies pointers,
// never strings; a new value is interned once. A list reads like a std::vector<std::string> (size, indexing, iteration,
// equality); it is written only through the named operations below.
class SharedIdList
{
public:
    class const_iterator
    {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using value_type = std::string;
        using difference_type = std::ptrdiff_t;
        using pointer = const std::string*;
        using reference = const std::string&;

        const_iterator() = default;
        explicit const_iterator(const std::string* const* at) noexcept : m_at(at) {}

        reference operator*() const noexcept { return **m_at; }
        pointer operator->() const noexcept { return *m_at; }
        reference operator[](difference_type offset) const noexcept { return *m_at[offset]; }
        const_iterator& operator++() noexcept { ++m_at; return *this; }
        const_iterator operator++(int) noexcept { const_iterator copy = *this; ++m_at; return copy; }
        const_iterator& operator--() noexcept { --m_at; return *this; }
        const_iterator operator--(int) noexcept { const_iterator copy = *this; --m_at; return copy; }
        const_iterator& operator+=(difference_type offset) noexcept { m_at += offset; return *this; }
        const_iterator& operator-=(difference_type offset) noexcept { m_at -= offset; return *this; }
        friend const_iterator operator+(const_iterator at, difference_type offset) noexcept { return at += offset; }
        friend const_iterator operator+(difference_type offset, const_iterator at) noexcept { return at += offset; }
        friend const_iterator operator-(const_iterator at, difference_type offset) noexcept { return at -= offset; }
        friend difference_type operator-(const_iterator left, const_iterator right) noexcept { return left.m_at - right.m_at; }
        friend bool operator==(const_iterator left, const_iterator right) noexcept { return left.m_at == right.m_at; }
        friend auto operator<=>(const_iterator left, const_iterator right) noexcept { return left.m_at <=> right.m_at; }

    private:
        const std::string* const* m_at = nullptr;
    };

    using value_type = std::string;
    using size_type = std::size_t;
    using iterator = const_iterator;

    SharedIdList() : m_arena(std::make_shared<Arena>()) {}

    // An empty list sharing `other`'s arena (entries taken from it are then shared, not copied).
    static SharedIdList SharingWith(const SharedIdList& other)
    {
        SharedIdList list;
        list.m_arena = other.m_arena;
        return list;
    }

    // An empty list for a successor of `other` that takes over most of its entries and adds new ones. It shares the arena until that
    // holds mostly strings of entries long gone (levels streamed in and out); then it starts a new one, and the old arena goes with
    // the last list that reads it.
    static SharedIdList SucceedingTo(const SharedIdList& other)
    {
        return other.NeedsNewArena() ? SharedIdList() : SharingWith(other);
    }

    // Whether this list's arena holds mostly strings of entries long gone.
    bool NeedsNewArena() const
    {
        constexpr std::size_t KeptStrings = 16'384;
        return StoredStrings() > 4 * size() + KeptStrings;
    }

    // The strings this list's arena holds, for every list that shares it.
    std::size_t StoredStrings() const
    {
        const std::lock_guard lock(m_arena->mutex);
        return m_arena->strings.size();
    }

    std::size_t size() const noexcept { return m_items.size(); }
    bool empty() const noexcept { return m_items.empty(); }
    const std::string& operator[](std::size_t index) const noexcept { return *m_items[index]; }
    const std::string& front() const noexcept { return *m_items.front(); }
    const std::string& back() const noexcept { return *m_items.back(); }
    const_iterator begin() const noexcept { return const_iterator(m_items.data()); }
    const_iterator end() const noexcept { return const_iterator(m_items.data() + m_items.size()); }

    void reserve(std::size_t count) { m_items.reserve(count); }
    void clear() noexcept { m_items.clear(); }
    // New entries hold the empty string until assigned.
    void resize(std::size_t count) { m_items.resize(count, &Empty()); }
    // A new value (interned once in this list's arena).
    void push_back(const std::string& value) { m_items.push_back(Intern(value)); }
    void emplace_back() { m_items.push_back(&Empty()); }
    void Assign(std::size_t index, const std::string& value) { m_items[index] = Intern(value); }
    // Another list's entry: shared when both lists share an arena, interned otherwise.
    void PushFrom(const SharedIdList& source, std::size_t index) { m_items.push_back(Share(source, index)); }
    void AssignFrom(std::size_t index, const SharedIdList& source, std::size_t sourceIndex)
    {
        m_items[index] = Share(source, sourceIndex);
    }
    // std::rotate over entries [first, last) so that `middle` becomes first.
    void Rotate(std::size_t first, std::size_t middle, std::size_t last)
    {
        std::rotate(m_items.begin() + static_cast<std::ptrdiff_t>(first), m_items.begin() + static_cast<std::ptrdiff_t>(middle),
            m_items.begin() + static_cast<std::ptrdiff_t>(last));
    }

    friend bool operator==(const SharedIdList& left, const SharedIdList& right) noexcept
    {
        if(left.m_items.size() != right.m_items.size())
        {
            return false;
        }

        for(std::size_t index = 0; index < left.m_items.size(); ++index)
        {
            if(left.m_items[index] != right.m_items[index] && *left.m_items[index] != *right.m_items[index])
            {
                return false;
            }
        }

        return true;
    }

private:
    struct Arena
    {
        std::mutex mutex;
        // A deque never moves its elements on push_back: every pointer handed out stays valid while the arena lives.
        std::deque<std::string> strings;
    };

    static const std::string& Empty() noexcept
    {
        static const std::string empty;
        return empty;
    }

    const std::string* Intern(const std::string& value)
    {
        if(value.empty())
        {
            return &Empty();
        }

        const std::lock_guard lock(m_arena->mutex);
        return &m_arena->strings.emplace_back(value);
    }

    const std::string* Share(const SharedIdList& source, std::size_t index)
    {
        const std::string* value = source.m_items[index];
        return source.m_arena == m_arena || value->empty() ? value : Intern(*value);
    }

    std::shared_ptr<Arena> m_arena;
    std::vector<const std::string*> m_items;
};
