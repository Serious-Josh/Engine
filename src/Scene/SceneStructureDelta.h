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
#include <string>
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

// The delta from `before` to `after`; false when they differ outside their objects (not a structural edit).
bool MakeSceneStructureDelta(const SceneDocument& before, const SceneDocument& after, SceneStructureDelta& delta,
    std::string& error);

// `current` with the delta applied forward (it must equal the edit's before side) or backward (its after side). Each recorded
// object of the side `current` must be on is compared exactly; false with `error` when the scene no longer matches.
bool ApplySceneStructureDelta(const SceneDocument& current, const SceneStructureDelta& delta, bool forward,
    SceneDocument& result, std::string& error);

// History payload accounting: the recorded objects' storage and text.
std::size_t SceneStructureDeltaPayloadBytes(const SceneStructureDelta& delta);
