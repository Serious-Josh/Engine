#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace SceneHierarchy
{
    struct Forest;
}

struct SceneHierarchyEntry
{
    std::string objectID;
    std::string name;
    // Empty-mesh instances still have runtime entries. Null means unavailable,
    // never an index synthesized from the document position.
    std::optional<std::size_t> runtimeIndex;
    std::string parentID;
};

struct SceneHierarchySnapshot
{
    std::string sceneName;
    std::vector<SceneHierarchyEntry> entries;
    // ECS phase 6: the runtime's validated forest of exactly these entries (same ids, parents and order), when it has one; the
    // Editor's hierarchy tree reuses it instead of building its own.
    std::shared_ptr<const SceneHierarchy::Forest> forest;

    // ECS phase 6 (6c): an in-place structural edit patches the runtime's retained snapshot instead of replacing it. Each patch
    // raises `revision`; `lastPatch` says what the latest one did to the entries of revision `lastPatch.fromRevision`, so a
    // reader holding that revision (the Editor's hierarchy panel and icons) patches its own derived rows the same way.
    struct Patch
    {
        std::uint64_t fromRevision = 0;
        // Positions (ascending) of the removed entries in the snapshot before the patch.
        std::vector<std::size_t> removedPositions;
        // Positions (ascending) of the inserted entries in the snapshot after the patch (6f: roots at any position; a creation
        // inserts at the end).
        std::vector<std::size_t> insertedPositions;
    };

    std::uint64_t revision = 0;
    Patch lastPatch;
};
