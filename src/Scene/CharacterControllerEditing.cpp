#include "Scene/FileSceneRuntime.h"

bool FileSceneRuntime::SetObjectCharacterController(const SceneObjectMetadata& selection,
    const std::optional<Physics::CharacterControllerComponent>& expected,
    const std::optional<Physics::CharacterControllerComponent>& replacement, std::string* errorMessage)
{
    const ComponentEditRequest edit{&selection, selection.objectID, expected, replacement};
    return EditObjectComponents({&edit, 1}, RulesFor(edit.replacement), errorMessage);
}

