#pragma once

#include "Scene/SceneDocument.h"
#include "Scene/RenderSlotTable.h"

#include <string>
#include <vector>

class SceneAssetResolver;

struct ResolvedSceneObject
{
    std::string id;
    std::string name;
    RenderSlotValue renderObject;

    // Preparation provenance, not mutable runtime residency state. Full commit
    // requires geometry; metadata commit crosschecks the authored document snapshot.
    bool meshBindingEmpty = false;
};

// Resolves every document object before returning any results.
// On failure, output remains unchanged.
bool ResolveSceneObjects(
    const SceneDocument& document,
    SceneAssetResolver& resolver,
    std::vector<ResolvedSceneObject>& output,
    std::string* errorMessage = nullptr);
