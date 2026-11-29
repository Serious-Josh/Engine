#pragma once

#include "Scene/SceneDocument.h"

#include <string>

class Scene;
class SceneEcsShadow;
class SceneViewSettings;
struct SceneObjectMapping;

// ECS phase 8 (8f): a runtime's document extracted from its registry for a save: level 0's LevelSettings (the scene-level
// settings), the live scene settings a capture takes (camera, lighting, environment, with the W3 rule for a Local Level's
// inherited groups) and every authored entity in document order (SceneEcsShadow::ExtractObjects). The runtime's slots must
// still match the mapping, and every runtime asset binding the committed one, as for CaptureSceneDocument. Output is unchanged on
// failure.
bool ExtractSceneDocument(
    SceneEcsShadow& shadow,
    const Scene& scene,
    const SceneViewSettings& settings,
    const SceneObjectMapping& mapping,
    SceneDocument& extracted,
    std::string* errorMessage = nullptr);
