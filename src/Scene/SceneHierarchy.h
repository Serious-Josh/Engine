#pragma once

#include "Scene/ResidencyPacing.h"
#include "Scene/SceneDocument.h"
#include "Scene/SharedIdList.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>

namespace SceneHierarchy
{
    struct Policy
    {
        // The resident cap (MaximumResidentEntities, 8c): the hierarchy holds one runtime's objects (a composite World's resident
        // levels and level nodes included).
        size_t maxObjects = MaximumResidentEntities;
        size_t maxParentIDBytes = 4096;
    };

    struct Forest
    {
        // Indices address this document snapshot, never runtime/render slots.
        // ECS phase 8: shared id storage (copying a forest for an incremental edit copies pointers, not every id string).
        SharedIdList objectIDs;
        SharedIdList parentIDs;
        std::vector<std::optional<size_t>> parents;
        std::vector<std::vector<size_t>> children;
        std::vector<size_t> roots;
        std::vector<size_t> parentBeforeChild;
        bool operator==(const Forest&) const = default;
    };

    inline bool Fail(std::string* error, std::string message)
    {
        if(error)
        {
            *error = std::move(message);
        }

        return false;
    }

    // Value-only shared seam: no assets, renderer, scene pointers or recursive traversal.
    // Build everything before replacing output, including on rejected cyclic candidates.
    inline bool Build(std::span<const SceneObjectDocument> objects, Forest& output,
        std::string* error = nullptr, const Policy& policy = {})
    {
        if(error)
        {
            error->clear();
        }

        if(objects.size() > policy.maxObjects)
        {
            return Fail(error, "Hierarchy exceeds the admitted object count.");
        }

        Forest candidate;
        candidate.parents.resize(objects.size());
        candidate.children.resize(objects.size());
        candidate.objectIDs.reserve(objects.size());
        candidate.parentIDs.reserve(objects.size());
        std::unordered_map<std::string, size_t> indices;
        indices.reserve(objects.size());

        for(size_t index = 0; index < objects.size(); ++index)
        {
            const auto& object = objects[index];

            if(object.id.empty() || !indices.emplace(object.id, index).second)
            {
                return Fail(error, "Hierarchy requires unique nonempty object IDs: " + object.id);
            }

            if(object.parentID.size() > policy.maxParentIDBytes || object.parentID.find('\0') != std::string::npos)
            {
                return Fail(error, "Invalid hierarchy parent reference for object: " + object.id);
            }

            if(!object.parentID.empty() && !object.parentIsLevelNode &&
                (object.physics || object.triggerCollider || object.characterController))
            {
                return Fail(error, "Physics, Trigger Collider and Character Controller require a root object: " + object.id);
            }

            candidate.objectIDs.push_back(object.id);
            candidate.parentIDs.push_back(object.parentID);
        }

        for(size_t index = 0; index < objects.size(); ++index)
        {
            const auto& object = objects[index];

            if(object.parentID.empty())
            {
                candidate.roots.push_back(index);
                continue;
            }

            const auto parent = indices.find(object.parentID);

            if(parent == indices.end() || parent->second == index)
            {
                return Fail(error, "Missing or self hierarchy parent for object: " + object.id);
            }

            candidate.parents[index] = parent->second;
            candidate.children[parent->second].push_back(index);
        }

        // Reverse stack insertion produces deterministic preorder without recursion.
        // Every node has at most one incoming edge. Unvisited nodes imply a cycle.
        std::vector<size_t> pending(candidate.roots.rbegin(), candidate.roots.rend());
        candidate.parentBeforeChild.reserve(objects.size());

        while(!pending.empty())
        {
            const size_t index = pending.back();
            pending.pop_back();
            candidate.parentBeforeChild.push_back(index);
            const auto& children = candidate.children[index];
            pending.insert(pending.end(), children.rbegin(), children.rend());
        }

        if(candidate.parentBeforeChild.size() != objects.size())
        {
            return Fail(error, "Hierarchy contains a parent cycle.");
        }

        output = std::move(candidate);
        return true;
    }

    inline bool RequireFlat(std::span<const SceneObjectDocument> objects, std::string* error = nullptr)
    {
        for(const auto& object : objects)
        {
            if(!object.parentID.empty())
            {
                return Fail(error, "Hierarchy relationships are internal-only until world evaluation and persistence are implemented: " + object.id);
            }
        }

        return true;
    }

    class State
    {
    public:
        bool Update(std::span<const SceneObjectDocument> objects, std::string* error = nullptr)
        {
            Forest candidate;
            Policy policy;

            if(std::all_of(objects.begin(), objects.end(),
                [](const SceneObjectDocument& object) { return object.parentID.empty(); }))
            {
                policy.maxObjects = (std::max)(policy.maxObjects, objects.size());
            }

            if(!Build(objects, candidate, error, policy))
            {
                return false;
            }

            if(m_revision != 0 && candidate == *m_forest)
            {
                return true;
            }

            if(m_revision == (std::numeric_limits<std::uint64_t>::max)())
            {
                return Fail(error, "Hierarchy revision is exhausted.");
            }

            m_forest = std::make_shared<Forest>(std::move(candidate));
            ++m_revision;
            return true;
        }

        // ECS phase 6 (6b): the forest without the objects at `removed` (document indices of the current forest; a parent-closed set,
        // so every kept object keeps its parent), without rebuilding or revalidating it. False when the set is not parent-closed.
        bool RemoveObjects(const std::vector<std::uint8_t>& removed)
        {
            const Forest& current = *m_forest;
            const std::size_t count = current.objectIDs.size();

            if(removed.size() != count || m_revision == (std::numeric_limits<std::uint64_t>::max)())
            {
                return false;
            }

            constexpr std::size_t gone = (std::numeric_limits<std::size_t>::max)();
            std::vector<std::size_t> remap(count, gone);
            std::size_t kept = 0;

            for(std::size_t index = 0; index < count; ++index)
            {
                if(!removed[index])
                {
                    remap[index] = kept++;
                }
            }

            Forest next;
            next.objectIDs = SharedIdList::SharingWith(current.objectIDs);
            next.parentIDs = SharedIdList::SharingWith(current.parentIDs);
            next.objectIDs.reserve(kept);
            next.parentIDs.reserve(kept);
            next.parents.reserve(kept);
            next.children.reserve(kept);

            for(std::size_t index = 0; index < count; ++index)
            {
                if(removed[index])
                {
                    continue;
                }

                const auto parent = current.parents[index];

                if(parent && remap[*parent] == gone)
                {
                    return false;
                }

                next.objectIDs.PushFrom(current.objectIDs, index);
                next.parentIDs.PushFrom(current.parentIDs, index);
                next.parents.push_back(parent ? std::optional<size_t>(remap[*parent]) : std::nullopt);
                std::vector<size_t> children;

                for(const size_t child : current.children[index])
                {
                    if(remap[child] != gone)
                    {
                        children.push_back(remap[child]);
                    }
                }

                next.children.push_back(std::move(children));
            }

            next.roots.reserve(current.roots.size());
            next.parentBeforeChild.reserve(kept);

            for(const size_t root : current.roots)
            {
                if(remap[root] != gone)
                {
                    next.roots.push_back(remap[root]);
                }
            }

            for(const size_t index : current.parentBeforeChild)
            {
                if(remap[index] != gone)
                {
                    next.parentBeforeChild.push_back(remap[index]);
                }
            }

            m_forest = std::make_shared<Forest>(std::move(next));
            ++m_revision;
            return true;
        }

        // ECS phase 6 (6b): the forest with `objectID` appended as a root (a new object at the end of the document).
        bool AppendRoot(const std::string& objectID)
        {
            if(m_revision == (std::numeric_limits<std::uint64_t>::max)())
            {
                return false;
            }

            Forest next = *m_forest;
            const std::size_t index = next.objectIDs.size();
            next.objectIDs.push_back(objectID);
            next.parentIDs.emplace_back();
            next.parents.push_back(std::nullopt);
            next.children.emplace_back();
            next.roots.push_back(index);
            next.parentBeforeChild.push_back(index);
            m_forest = std::make_shared<Forest>(std::move(next));
            ++m_revision;
            return true;
        }

        // ECS phase 8 (incremental reorder): the forest with the object at document index `from` moved to index `to` (indices of
        // the forest after the move); parents, children and roots keep their edges, children and roots in document order, and the
        // evaluation order is rebuilt as Build orders it, so the result equals a whole Build of the reordered objects. False
        // (unchanged) for an index out of range.
        bool MoveObject(std::size_t from, std::size_t to)
        {
            const Forest& current = *m_forest;
            const std::size_t count = current.objectIDs.size();

            if(from >= count || to >= count || m_revision == (std::numeric_limits<std::uint64_t>::max)())
            {
                return false;
            }

            // Old index -> new index: the objects between the two positions shift by one toward `from`.
            const auto remap = [&](std::size_t index) -> std::size_t
            {
                if(index == from)
                {
                    return to;
                }

                if(from < to && index > from && index <= to)
                {
                    return index - 1;
                }

                if(to < from && index >= to && index < from)
                {
                    return index + 1;
                }

                return index;
            };

            Forest next;
            next.objectIDs = current.objectIDs;
            next.parentIDs = current.parentIDs;
            next.parents.resize(count);
            next.children.resize(count);
            const auto rotate = [&](SharedIdList& values)
            {
                if(from < to)
                {
                    values.Rotate(from, from + 1, to + 1);
                }
                else
                {
                    values.Rotate(to, from, from + 1);
                }
            };
            rotate(next.objectIDs);
            rotate(next.parentIDs);

            for(std::size_t index = 0; index < count; ++index)
            {
                const std::size_t moved = remap(index);
                next.parents[moved] = current.parents[index] ? std::optional<size_t>(remap(*current.parents[index])) : std::nullopt;
                std::vector<size_t> children;
                children.reserve(current.children[index].size());

                for(const size_t child : current.children[index])
                {
                    children.push_back(remap(child));
                }

                std::sort(children.begin(), children.end());
                next.children[moved] = std::move(children);
            }

            next.roots.reserve(current.roots.size());

            for(const size_t root : current.roots)
            {
                next.roots.push_back(remap(root));
            }

            std::sort(next.roots.begin(), next.roots.end());
            // Build's preorder: roots in document order, each node's children in document order.
            std::vector<size_t> pending(next.roots.rbegin(), next.roots.rend());
            next.parentBeforeChild.reserve(count);

            while(!pending.empty())
            {
                const size_t index = pending.back();
                pending.pop_back();
                next.parentBeforeChild.push_back(index);
                const auto& children = next.children[index];
                pending.insert(pending.end(), children.rbegin(), children.rend());
            }

            if(next.parentBeforeChild.size() != count)
            {
                return false;
            }

            m_forest = std::make_shared<Forest>(std::move(next));
            ++m_revision;
            return true;
        }

        // ECS phase 7 (7g-3): one new object for InsertObjects: its position in the new forest, its id and its parent's id (empty for
        // a root; an existing object or another inserted one).
        struct InsertedObject
        {
            std::size_t position = 0;
            std::string id;
            std::string parentID;
        };

        // ECS phase 6 (6f), phase 7 (7g-3): the forest with new objects at their positions (ascending); every other object keeps its
        // parent, children and order. Children lists stay in document order; the new objects join the evaluation order after
        // everything else, each after its parent. False (unchanged) for a position out of range or repeated, an unknown parent or
        // a cycle among the new objects.
        bool InsertObjects(const std::vector<InsertedObject>& inserted)
        {
            if(CanAppendInPlace(inserted))
            {
                return AppendInPlace(inserted);
            }

            const Forest& current = *m_forest;
            const std::size_t count = current.objectIDs.size() + inserted.size();

            if(m_revision == (std::numeric_limits<std::uint64_t>::max)())
            {
                return false;
            }

            std::vector<std::uint8_t> isNew(count, 0);
            std::unordered_map<std::string_view, std::size_t> newPositions;

            for(const InsertedObject& object : inserted)
            {
                if(object.position >= count || isNew[object.position] || !newPositions.emplace(object.id, object.position).second)
                {
                    return false;
                }

                isNew[object.position] = 1;
            }

            std::vector<std::size_t> remap(current.objectIDs.size());
            std::size_t old = 0;

            for(std::size_t position = 0; position < count; ++position)
            {
                if(!isNew[position])
                {
                    remap[old++] = position;
                }
            }

            // Existing parents of new objects, by one scan of the old ids.
            std::unordered_map<std::string_view, std::size_t> oldParents;

            for(const InsertedObject& object : inserted)
            {
                if(!object.parentID.empty() && !newPositions.contains(object.parentID))
                {
                    oldParents.emplace(object.parentID, (std::numeric_limits<std::size_t>::max)());
                }
            }

            for(std::size_t index = 0; index < current.objectIDs.size() && !oldParents.empty(); ++index)
            {
                if(const auto found = oldParents.find(current.objectIDs[index]); found != oldParents.end())
                {
                    found->second = remap[index];
                }
            }

            Forest next;
            next.objectIDs = SharedIdList::SucceedingTo(current.objectIDs);
            next.parentIDs = SharedIdList::SucceedingTo(current.parentIDs);
            next.objectIDs.resize(count);
            next.parentIDs.resize(count);
            next.parents.resize(count);
            next.children.resize(count);

            for(std::size_t index = 0; index < current.objectIDs.size(); ++index)
            {
                const std::size_t to = remap[index];
                next.objectIDs.AssignFrom(to, current.objectIDs, index);
                next.parentIDs.AssignFrom(to, current.parentIDs, index);
                next.parents[to] = current.parents[index] ? std::optional<size_t>(remap[*current.parents[index]]) : std::nullopt;
                next.children[to].reserve(current.children[index].size());

                for(const size_t child : current.children[index])
                {
                    next.children[to].push_back(remap[child]);
                }
            }

            for(const InsertedObject& object : inserted)
            {
                next.objectIDs.Assign(object.position, object.id);
                next.parentIDs.Assign(object.position, object.parentID);

                if(object.parentID.empty())
                {
                    continue;
                }

                const auto fresh = newPositions.find(object.parentID);
                const std::size_t parent = fresh != newPositions.end() ? fresh->second : oldParents.at(object.parentID);

                if(parent == (std::numeric_limits<std::size_t>::max)() || parent == object.position)
                {
                    return false;
                }

                next.parents[object.position] = parent;
                auto& siblings = next.children[parent];
                siblings.insert(std::upper_bound(siblings.begin(), siblings.end(), object.position), object.position);
            }

            // Roots in document order: each new root before the first old root that follows it.
            auto newRoot = inserted.begin();
            const auto nextNewRoot = [&]
            {
                while(newRoot != inserted.end() && !newRoot->parentID.empty())
                {
                    ++newRoot;
                }
            };
            nextNewRoot();

            for(const size_t root : current.roots)
            {
                while(newRoot != inserted.end() && newRoot->position < remap[root])
                {
                    next.roots.push_back((newRoot++)->position);
                    nextNewRoot();
                }

                next.roots.push_back(remap[root]);
            }

            for(; newRoot != inserted.end(); ++newRoot, nextNewRoot())
            {
                next.roots.push_back(newRoot->position);
            }

            next.parentBeforeChild.reserve(count);

            for(const size_t index : current.parentBeforeChild)
            {
                next.parentBeforeChild.push_back(remap[index]);
            }

            // The new objects, each after its parent (parents inserted with them may come later in document order).
            std::vector<std::uint8_t> placed(count, 0);
            std::size_t remaining = inserted.size();

            for(std::size_t round = 0; remaining > 0; ++round)
            {
                if(round > inserted.size())
                {
                    return false;
                }

                for(const InsertedObject& object : inserted)
                {
                    const auto parent = next.parents[object.position];

                    if(!placed[object.position] && (!parent || !isNew[*parent] || placed[*parent]))
                    {
                        next.parentBeforeChild.push_back(object.position);
                        placed[object.position] = 1;
                        --remaining;
                    }
                }
            }

            m_forest = std::make_shared<Forest>(std::move(next));
            ++m_revision;
            return true;
        }

        // ECS phase 6 (6f): the forest with new roots at `inserted` (positions in the new forest, ascending, with their ids); every
        // other object keeps its parent, children and order. False (unchanged) for a position out of range or repeated.
        bool InsertRoots(const std::vector<std::pair<std::size_t, std::string>>& inserted)
        {
            const Forest& current = *m_forest;
            const std::size_t count = current.objectIDs.size() + inserted.size();

            if(m_revision == (std::numeric_limits<std::uint64_t>::max)())
            {
                return false;
            }

            std::vector<std::uint8_t> isNew(count, 0);

            for(const auto& [position, id] : inserted)
            {
                if(position >= count || isNew[position])
                {
                    return false;
                }

                isNew[position] = 1;
            }

            std::vector<std::size_t> remap(current.objectIDs.size());
            std::size_t old = 0;

            for(std::size_t position = 0; position < count; ++position)
            {
                if(!isNew[position])
                {
                    remap[old++] = position;
                }
            }

            Forest next;
            next.objectIDs = SharedIdList::SucceedingTo(current.objectIDs);
            next.parentIDs = SharedIdList::SucceedingTo(current.parentIDs);
            next.objectIDs.resize(count);
            next.parentIDs.resize(count);
            next.parents.resize(count);
            next.children.resize(count);

            for(std::size_t index = 0; index < current.objectIDs.size(); ++index)
            {
                const std::size_t to = remap[index];
                next.objectIDs.AssignFrom(to, current.objectIDs, index);
                next.parentIDs.AssignFrom(to, current.parentIDs, index);
                next.parents[to] = current.parents[index] ? std::optional<size_t>(remap[*current.parents[index]]) : std::nullopt;
                next.children[to].reserve(current.children[index].size());

                for(const size_t child : current.children[index])
                {
                    next.children[to].push_back(remap[child]);
                }
            }

            for(const auto& [position, id] : inserted)
            {
                next.objectIDs.Assign(position, id);
            }

            // Roots in document order: each new root before the first old root that follows it.
            auto newRoot = inserted.begin();

            for(const size_t root : current.roots)
            {
                while(newRoot != inserted.end() && newRoot->first < remap[root])
                {
                    next.roots.push_back((newRoot++)->first);
                }

                next.roots.push_back(remap[root]);
            }

            for(; newRoot != inserted.end(); ++newRoot)
            {
                next.roots.push_back(newRoot->first);
            }

            next.parentBeforeChild.reserve(count);

            for(const size_t index : current.parentBeforeChild)
            {
                next.parentBeforeChild.push_back(remap[index]);
            }

            for(const auto& [position, id] : inserted)
            {
                next.parentBeforeChild.push_back(position);
            }

            m_forest = std::make_shared<Forest>(std::move(next));
            ++m_revision;
            return true;
        }

        // Scene replacement leaves no admitted forest until the next commit rebuilds it.
        // The revision still advances so a cached revision from the previous scene cannot match.
        void Reset()
        {
            m_forest = std::make_shared<Forest>();

            if(m_revision != (std::numeric_limits<std::uint64_t>::max)())
            {
                ++m_revision;
            }
        }

        const Forest& GetForest() const noexcept
        {
            return *m_forest;
        }

        // ECS phase 6: the same forest, shared; copies of the state and the Editor's hierarchy tree reuse it. It never changes while
        // anyone else holds it.
        std::shared_ptr<const Forest> GetSharedForest() const noexcept
        {
            return m_forest;
        }

        std::uint64_t GetRevision() const noexcept
        {
            return m_revision;
        }

    private:
        // A level's batch usually goes after every object there is. Nothing is renumbered then, so a forest nobody else holds takes
        // the batch in place. A list with mostly strings of objects long gone takes the rebuilding path, which drops them.
        bool CanAppendInPlace(const std::vector<InsertedObject>& inserted) const
        {
            const std::size_t count = m_forest->objectIDs.size();

            for(std::size_t index = 0; index < inserted.size(); ++index)
            {
                if(inserted[index].position != count + index)
                {
                    return false;
                }
            }

            return ResidencyPacing::PreparedRecordsEnabled() && m_forest.use_count() == 1 &&
                !m_forest->objectIDs.NeedsNewArena() && !m_forest->parentIDs.NeedsNewArena();
        }

        // Every check comes before the first change; a failed allocation takes the batch out again.
        bool AppendInPlace(const std::vector<InsertedObject>& inserted)
        {
            constexpr std::size_t Unknown = (std::numeric_limits<std::size_t>::max)();
            // Pairs with another thread's release of its last reference.
            std::atomic_thread_fence(std::memory_order_acquire);
            Forest& forest = *m_forest;
            const std::size_t oldCount = forest.objectIDs.size();

            if(m_revision == (std::numeric_limits<std::uint64_t>::max)())
            {
                return false;
            }

            std::unordered_map<std::string_view, std::size_t> positions;
            positions.reserve(inserted.size());

            for(const InsertedObject& object : inserted)
            {
                if(!positions.emplace(object.id, object.position).second)
                {
                    return false;
                }
            }

            std::unordered_map<std::string_view, std::size_t> oldParents;

            for(const InsertedObject& object : inserted)
            {
                if(!object.parentID.empty() && !positions.contains(object.parentID))
                {
                    oldParents.emplace(object.parentID, Unknown);
                }
            }

            // From the end: a parent in the same level arrived just before.
            std::size_t missing = oldParents.size();

            for(std::size_t index = oldCount; index > 0 && missing > 0; --index)
            {
                if(const auto found = oldParents.find(forest.objectIDs[index - 1]); found != oldParents.end())
                {
                    found->second = index - 1;
                    --missing;
                }
            }

            std::vector<std::optional<std::size_t>> parents(inserted.size());

            for(std::size_t index = 0; index < inserted.size(); ++index)
            {
                const InsertedObject& object = inserted[index];

                if(object.parentID.empty())
                {
                    continue;
                }

                const auto fresh = positions.find(object.parentID);
                parents[index] = fresh != positions.end() ? fresh->second : oldParents.at(object.parentID);

                if(*parents[index] == Unknown || *parents[index] == object.position)
                {
                    return false;
                }
            }

            // Each new object after its parent; a round that places nothing means a cycle.
            std::vector<std::size_t> order;
            order.reserve(inserted.size());
            std::vector<std::uint8_t> placed(inserted.size(), 0);

            while(order.size() < inserted.size())
            {
                const std::size_t before = order.size();

                for(std::size_t index = 0; index < inserted.size(); ++index)
                {
                    if(!placed[index] && (!parents[index] || *parents[index] < oldCount || placed[*parents[index] - oldCount]))
                    {
                        order.push_back(inserted[index].position);
                        placed[index] = 1;
                    }
                }

                if(order.size() == before)
                {
                    return false;
                }
            }

            const std::size_t oldRoots = forest.roots.size();

            try
            {
                for(std::size_t index = 0; index < inserted.size(); ++index)
                {
                    forest.objectIDs.push_back(inserted[index].id);
                    forest.parentIDs.push_back(inserted[index].parentID);
                    forest.parents.push_back(parents[index]);
                    forest.children.emplace_back();

                    if(!parents[index])
                    {
                        forest.roots.push_back(inserted[index].position);
                    }
                }

                for(std::size_t index = 0; index < inserted.size(); ++index)
                {
                    if(parents[index])
                    {
                        forest.children[*parents[index]].push_back(inserted[index].position);
                    }
                }

                forest.parentBeforeChild.insert(forest.parentBeforeChild.end(), order.begin(), order.end());
            }
            catch(...)
            {
                for(const std::optional<std::size_t>& parent : parents)
                {
                    while(parent && *parent < oldCount && !forest.children[*parent].empty() && forest.children[*parent].back() >= oldCount)
                    {
                        forest.children[*parent].pop_back();
                    }
                }

                forest.objectIDs.resize(oldCount);
                forest.parentIDs.resize(oldCount);
                forest.parents.resize(oldCount);
                forest.children.resize(oldCount);
                forest.roots.resize(oldRoots);
                forest.parentBeforeChild.resize(oldCount);
                throw;
            }

            ++m_revision;
            return true;
        }

        std::shared_ptr<Forest> m_forest = std::make_shared<Forest>();
        std::uint64_t m_revision = 0;
    };
}
