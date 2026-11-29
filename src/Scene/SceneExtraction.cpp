#include "Scene/SceneExtraction.h"

#include "Scene/Scene.h"
#include "Scene/SceneCommit.h"
#include "Scene/SceneDocumentAdapter.h"
#include "Scene/SceneEcsShadow.h"

#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

bool ExtractSceneDocument(
    SceneEcsShadow& shadow,
    const Scene& scene,
    const SceneViewSettings& settings,
    const SceneObjectMapping& mapping,
    SceneDocument& extracted,
    std::string* errorMessage)
{
    const auto fail = [&](std::string message)
    {
        if(errorMessage)
        {
            *errorMessage = std::move(message);
        }

        return false;
    };

    const SceneEcs::LevelSettings* levelSettings = shadow.GetLevelSettings(0);

    if(levelSettings == nullptr || !levelSettings->header)
    {
        return fail("The scene's settings have not reached the registry.");
    }

    SceneDocument candidate = *levelSettings->header;
    std::string error;

    if(!shadow.ExtractObjects(candidate.objects, error))
    {
        return fail("The scene cannot be extracted from the registry: " + error);
    }

    // The runtime still presents exactly these objects (as CaptureSceneDocument requires).
    const auto& objects = scene.GetSlots();

    if(!mapping.committed || mapping.structureRevision != scene.GetStructureRevision())
    {
        return fail("Runtime scene structure no longer matches the committed document.");
    }

    if(scene.GetAuthoredSlotCount() != candidate.objects.size() || mapping.idToRuntimeIndex.size() != candidate.objects.size() ||
        scene.GetSlots().GetCommittedBindings().size() != objects.size())
    {
        return fail("Runtime scene object count or mapping does not match the document.");
    }

    std::vector<bool> visited(objects.size(), false);

    for(const SceneObjectDocument& object : candidate.objects)
    {
        const auto found = mapping.idToRuntimeIndex.find(object.id);

        if(found == mapping.idToRuntimeIndex.end() || found->second >= objects.size())
        {
            return fail("Document object has no valid runtime mapping.");
        }

        if(visited[found->second])
        {
            return fail("Multiple document objects map to the same runtime object.");
        }

        visited[found->second] = true;

        if(!MatchesCommittedSceneObjectBindings(object, objects.GetBinding(found->second), scene.GetSlots().GetCommittedBinding(found->second)))
        {
            return fail("Runtime asset replacement cannot be persisted as a transform edit.");
        }
    }

    CaptureLiveSceneSettings(*levelSettings->header, settings, candidate);

    if(!ValidateSceneDocument(candidate, errorMessage))
    {
        return false;
    }

    extracted = std::move(candidate);
    return true;
}
