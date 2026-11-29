#pragma once

#include "Scene/SceneDocument.h"

#include <string>

class Scene;
class SceneViewSettings;

// Applies scene-level settings only (ECS phase 9, 9h-3: to the scene owner's view settings).
// Does not create render objects or resolve assets.
bool ApplySceneDocumentSettings(
    const SceneDocument& document,
    SceneViewSettings& settings,
    std::string* errorMessage = nullptr);
struct SceneObjectMapping;

// Preserves saved aspect ratio: viewport resizing is not a document edit.
// Output is unchanged on failure. Does not mutate Scene or GPU resources.
bool CaptureSceneDocument(
    const SceneDocument& source,
    const Scene& scene,
    const SceneViewSettings& settings,
    const SceneObjectMapping& mapping,
    SceneDocument& captured,
    std::string* errorMessage = nullptr);

// The live scene-level values a capture takes from the runtime Scene (camera, viewport exposure, lighting, environment), with the
// W3 rule: a Local Level's inherited sky and exposure groups keep `source`'s own values. Shared by CaptureSceneDocument and the
// registry extraction (8f).
void CaptureLiveSceneSettings(const SceneDocument& source, const SceneViewSettings& settings, SceneDocument& candidate);

bool SceneDocumentsEqual(
    const SceneDocument& left,
    const SceneDocument& right);

// The two parts of SceneDocumentsEqual: everything but the objects (the object count excluded), and one object.
bool SceneDocumentHeadersEqual(const SceneDocument& left, const SceneDocument& right);
bool SceneObjectDocumentsEqual(const SceneObjectDocument& left, const SceneObjectDocument& right);
