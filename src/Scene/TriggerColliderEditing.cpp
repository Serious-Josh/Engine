#include "Scene/FileSceneRuntime.h"

bool FileSceneRuntime::SetObjectTriggerCollider(const SceneObjectMetadata& selection,
    const std::optional<Physics::TriggerColliderComponent>& expected,
    const std::optional<Physics::TriggerColliderComponent>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}
