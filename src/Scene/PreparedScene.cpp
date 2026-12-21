#include "Scene/PreparedScene.h"
#include "Core/JobPool.h"

#include <cstdlib>
#include <memory>

#include "Scene/SceneAssetResolver.h"

#include <utility>

bool PrepareScene(
    const SceneDocument& document,
    SceneAssetResolver& resolver,
    PreparedScene& output,
    std::string* errorMessage)
{
    if (!ValidateSceneDocumentPersistence(document, errorMessage))
    {
        return false;
    }

    PreparedScene prepared;
    prepared.environmentReference = document.environmentReference;
    prepared.camera = document.camera;
    prepared.lightingSettings = document.lightingSettings;

    if (!ResolveSceneObjects(
            document,
            resolver,
            prepared.objects,
            errorMessage))
    {
        return false;
    }

    output = std::move(prepared);
    return true;
}

void FreeResolvedObjectsOnWorker(std::vector<ResolvedSceneObject>&& objects) noexcept
{
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_SCENE_DOCUMENT_WORKER_FREE");
        return !value || *value != '0';
    }();

    if(!enabled || objects.size() < 1024)
    {
        std::vector<ResolvedSceneObject> released = std::move(objects);
        return;
    }

    try
    {
        auto released = std::make_shared<std::vector<ResolvedSceneObject>>(std::move(objects));
        JobPool::Pool::Shared().Submit(JobPool::Priority::Background, 0,
            [released = std::move(released)](const JobPool::Context&) mutable { released.reset(); });
    }
    catch(...)
    {
    }
}
