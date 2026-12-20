#pragma once

// ECS phase 4: the structural history record (create, destroy, reparent, duplicate), replacing whole-scene before/after copies.
//
// A delta holds only the objects an edit touched: those it removed (with every component, the subtree snapshot of a delete),
// those it added (creation, duplication) and those it changed in place (reparenting, its transform compensation). An object
// whose place in the document order changed is recorded as removed and added again. The unchanged objects are not stored:
// the delta is applied to the current document, checking that each recorded object is still exactly as the edit left it,
// so an undo or redo of a changed scene is refused instead of overwriting it.

#include "Scene/SceneDocument.h"

#include <cstddef>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

struct SceneStructureDelta
{
    struct PlacedObject
    {
        // Position in the document the object belongs to (before for removed, after for added).
        std::size_t index = 0;
        SceneObjectDocument object;
    };

    struct ChangedObject
    {
        SceneObjectDocument before;
        SceneObjectDocument after;
    };

    std::size_t beforeCount = 0;
    std::size_t afterCount = 0;
    // Ascending positions.
    std::vector<PlacedObject> removed;
    std::vector<PlacedObject> added;
    std::vector<ChangedObject> changed;
    // Duplication: duplicate id -> source id, for the runtime's material binding reuse on redo.
    std::map<std::string, std::string> bindingSources;
};

// `arriving` put into `values` at their final positions (ascending). Only the values behind the first position move, and the storage
// grows with room to spare: a large scene gains a batch without being copied.
template<typename Value>
void InsertPlaced(std::vector<Value>& values, std::span<const std::size_t> positions, std::vector<Value>& arriving)
{
    const std::size_t before = values.size();
    const std::size_t count = before + arriving.size();

    if(values.capacity() < count)
    {
        std::vector<Value> grown;
        grown.reserve(count + count / 2);

        for(Value& value : values)
        {
            grown.push_back(std::move(value));
        }

        values = std::move(grown);
    }

    values.resize(count);
    std::size_t source = before;
    std::size_t next = arriving.size();

    for(std::size_t target = count; next > 0;)
    {
        --target;

        if(positions[next - 1] == target)
        {
            values[target] = std::move(arriving[--next]);
        }
        else
        {
            values[target] = std::move(values[--source]);
        }
    }
}

// The delta from `before` to `after`; false when they differ outside their objects (not a structural edit).
bool MakeSceneStructureDelta(const SceneDocument& before, const SceneDocument& after, SceneStructureDelta& delta,
    std::string& error);

// `current` with the delta applied forward (it must equal the edit's before side) or backward (its after side). Each recorded
// object of the side `current` must be on is compared exactly; false with `error` when the scene no longer matches.
bool ApplySceneStructureDelta(const SceneDocument& current, const SceneStructureDelta& delta, bool forward,
    SceneDocument& result, std::string& error);

// History payload accounting: the recorded objects' storage and text.
std::size_t SceneStructureDeltaPayloadBytes(const SceneStructureDelta& delta);
