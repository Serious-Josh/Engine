#pragma once

#include "Scene/SceneDocument.h"

#include <memory>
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
// T-15: every field of the document except its objects (copying a large scene's objects only to clear them was a long
// main-thread step of opening it). A new SceneDocument field belongs here too.
SceneDocument CopySceneDocumentHeader(const SceneDocument& document);
// T-15: SceneObjectDocumentsEqual(object, copy) for a copy of the object whose transform is replaced by `transform`, without
// making the copy.
bool SceneObjectDocumentEqualsWithTransform(const SceneObjectDocument& object, const Transform& transform);
// T-15: frees a document that nothing references any more on a background worker (a large scene's objects took tens of ms
// to free on the main thread). Documents are plain data, so where they are freed changes nothing else.
// ENGINE_SCENE_DOCUMENT_WORKER_FREE=0: freed here, as before.
void FreeSceneDocumentOnWorker(SceneDocument&& document) noexcept;
// The same for a shared document: the reference is dropped on the worker (it frees the document when it was the last one).
void FreeSceneDocumentOnWorker(std::shared_ptr<const SceneDocument>&& document) noexcept;
bool SceneObjectDocumentsEqual(const SceneObjectDocument& left, const SceneObjectDocument& right);
