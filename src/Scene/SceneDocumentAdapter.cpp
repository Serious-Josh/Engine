#include "Scene/SceneDocumentAdapter.h"
#include "Core/JobPool.h"
#include "Scene/SceneViewSettings.h"
#include "Scene/SceneEcsComponents.h"

#include "Scene/Scene.h"
#include "Scene/SceneCommit.h"

#include <cstdlib>
#include <memory>
#include <utility>
#include <vector>

bool ApplySceneDocumentSettings(
    const SceneDocument& document,
    SceneViewSettings& settings,
    std::string* errorMessage)
{
    if (!ValidateSceneDocument(document, errorMessage))
    {
        return false;
    }

    Camera& camera = settings.GetCamera();

    camera.SetPosition(document.camera.position);
    camera.SetTarget(document.camera.target);
    camera.SetVerticalFov(document.camera.verticalFov);
    camera.SetAspectRatio(document.camera.aspectRatio);
    camera.SetNearPlane(document.camera.nearPlane);
    camera.SetFarPlane(document.camera.farPlane);

    settings.SetLightingSettings(document.lightingSettings);
    settings.SetEnvironmentReference(document.environmentReference);

    return true;
}

bool CaptureSceneDocument(
    const SceneDocument& source,
    const Scene& scene,
    const SceneViewSettings& settings,
    const SceneObjectMapping& mapping,
    SceneDocument& captured,
    std::string* errorMessage)
{
    const auto fail = [&](const char* message)
    {
        if (errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    };

    if (!ValidateSceneDocument(source, errorMessage))
    {
        return false;
    }

    const auto& objects = scene.GetSlots();

    if (!mapping.committed || mapping.structureRevision != scene.GetStructureRevision())
    {
        return fail("Runtime scene structure no longer matches the committed document.");
    }

    // ECS phase 6: one live slot per document object; deleted objects' slots (tombstoned or free) stay in place.
    if (scene.GetAuthoredSlotCount() != source.objects.size() || mapping.idToRuntimeIndex.size() != source.objects.size() ||
        scene.GetSlots().GetCommittedBindings().size() != objects.size())
    {
        return fail("Runtime scene object count or mapping does not match the document.");
    }

    // Authored references and slot overrides survive absent resident geometry.
    // Capture updates transforms/settings only; residency is not serialized.
    // Optional Camera values remain authored document data, independent of the
    // fly camera, evaluated physics poses and any future gameplay view override.
    SceneDocument candidate = source;
    std::vector<bool> visited(objects.size(), false);

    for (auto& object : candidate.objects)
    {
        const auto found = mapping.idToRuntimeIndex.find(object.id);

        if (found == mapping.idToRuntimeIndex.end() || found->second >= objects.size())
        {
            return fail("Document object has no valid runtime mapping.");
        }

        const auto index = found->second;

        if (visited[index])
        {
            return fail("Multiple document objects map to the same runtime object.");
        }

        visited[index] = true;
        const auto& runtime = objects[index];
        const auto& committed = scene.GetSlots().GetCommittedBinding(index);

        if(!MatchesCommittedSceneObjectBindings(object, runtime.GetBinding(), committed))
        {
            return fail("Runtime asset replacement cannot be persisted as a transform edit.");
        }

        object.transform = runtime.GetLocalTransform();
    }

    CaptureLiveSceneSettings(source, settings, candidate);

    if (!ValidateSceneDocument(candidate, errorMessage))
    {
        return false;
    }

    captured = std::move(candidate);
    return true;
}

void CaptureLiveSceneSettings(const SceneDocument& source, const SceneViewSettings& settings, SceneDocument& candidate)
{
    candidate.environmentReference = settings.GetEnvironmentReference();
    const Camera& camera = settings.GetCamera();
    candidate.camera.position = camera.GetPosition();
    candidate.camera.target = camera.GetTarget();
    candidate.camera.verticalFov = camera.GetVerticalFov();
    candidate.camera.nearPlane = camera.GetNearPlane();
    candidate.camera.farPlane = camera.GetFarPlane();
    // The Viewport Camera Exposure panel edits only the live Scene; without this, every capture committed into a
    // replacement runtime (membership edits, history replay) would restore the last saved exposure.
    candidate.camera.exposure = settings.GetViewportExposure();
    candidate.lightingSettings = settings.GetLightingSettings();

    // W3: for a Local Level's inherited sky and exposure groups the runtime Scene shows the effective (World or default) values,
    // which are not the Local Level's own. Its stored values stay authoritative for those groups, so no capture (save, dirty
    // checks, history, residency publication) ever writes inherited values into the document.
    if(source.kind == SceneKind::Local)
    {
        if(!source.environmentOverrides.sky)
        {
            candidate.environmentReference = source.environmentReference;
            candidate.lightingSettings.environmentLuminanceScale = source.lightingSettings.environmentLuminanceScale;
            candidate.lightingSettings.environmentRotationDegrees = source.lightingSettings.environmentRotationDegrees;
        }

        if(!source.environmentOverrides.exposure)
        {
            candidate.lightingSettings.referenceEV100 = source.lightingSettings.referenceEV100;
        }
    }
}

namespace
{
    bool SameVector(const Vector3& a, const Vector3& b)
    {
        return a.x == b.x && a.y == b.y && a.z == b.z;
    }
}

bool SceneDocumentsEqual(
    const SceneDocument& left,
    const SceneDocument& right)
{
    if(left.objects.size() != right.objects.size() || !SceneDocumentHeadersEqual(left, right))
    {
        return false;
    }

    for (std::size_t index = 0; index < left.objects.size(); ++index)
    {
        if(!SceneObjectDocumentsEqual(left.objects[index], right.objects[index]))
        {
            return false;
        }
    }

    return true;
}

void FreeSceneDocumentOnWorker(SceneDocument&& document) noexcept
{
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_SCENE_DOCUMENT_WORKER_FREE");
        return !value || *value != '0';
    }();

    // Small documents are not worth a job.
    if(!enabled || document.objects.size() < 1024)
    {
        SceneDocument released = std::move(document);
        return;
    }

    try
    {
        auto released = std::make_shared<SceneDocument>(std::move(document));
        JobPool::Pool::Shared().Submit(JobPool::Priority::Background, 0,
            [released = std::move(released)](const JobPool::Context&) mutable { released.reset(); });
    }
    catch(...)
    {
        // Not handed off: freed here (the moved-from document keeps nothing, or the shared copy is released by the unwind).
    }
}

void FreeSceneDocumentOnWorker(std::shared_ptr<const SceneDocument>&& document) noexcept
{
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_SCENE_DOCUMENT_WORKER_FREE");
        return !value || *value != '0';
    }();

    if(!enabled || !document || document->objects.size() < 1024)
    {
        document.reset();
        return;
    }

    try
    {
        JobPool::Pool::Shared().Submit(JobPool::Priority::Background, 0,
            [released = std::move(document)](const JobPool::Context&) mutable { released.reset(); });
    }
    catch(...)
    {
        document.reset();
    }
}

SceneDocument CopySceneDocumentHeader(const SceneDocument& document)
{
    SceneDocument header;
    header.schemaVersion = document.schemaVersion;
    header.kind = document.kind;
    header.owningWorld = document.owningWorld;
    header.members = document.members;
    header.levelStreaming = document.levelStreaming;
    header.environmentOverrides = document.environmentOverrides;
    header.id = document.id;
    header.name = document.name;
    header.environmentReference = document.environmentReference;
    header.skyType = document.skyType;
    header.physicalSky = document.physicalSky;
    header.camera = document.camera;
    header.lightingSettings = document.lightingSettings;
    header.voxelBake = document.voxelBake;
    header.mistRendering = document.mistRendering;
    header.airEnvironment = document.airEnvironment;
    header.airSimulation = document.airSimulation;
    header.environmentalHaze = document.environmentalHaze;
    header.weather = document.weather;
    header.postLook = document.postLook;
    return header;
}

bool SceneDocumentHeadersEqual(const SceneDocument& left, const SceneDocument& right)
{
    if (left.schemaVersion != right.schemaVersion || left.kind != right.kind || left.owningWorld != right.owningWorld ||
        left.members != right.members || left.levelStreaming != right.levelStreaming ||
        left.environmentOverrides != right.environmentOverrides || left.id != right.id ||
        left.name != right.name || left.environmentReference!=right.environmentReference)
    {
        return false;
    }

    if (!SameVector(left.camera.position, right.camera.position) || !SameVector(left.camera.target, right.camera.target))
    {
        return false;
    }

    if (left.camera.verticalFov != right.camera.verticalFov ||
        left.camera.aspectRatio != right.camera.aspectRatio ||
        left.camera.nearPlane != right.camera.nearPlane ||
        left.camera.farPlane != right.camera.farPlane || !(left.camera.exposure == right.camera.exposure))
    {
        return false;
    }

    if(left.lightingSettings != right.lightingSettings) return false;
    if(left.voxelBake != right.voxelBake) return false;
    if(left.mistRendering != right.mistRendering) return false;
    if(left.airEnvironment != right.airEnvironment) return false;
    if(left.airSimulation != right.airSimulation) return false;
    if(left.environmentalHaze != right.environmentalHaze) return false;
    if(left.postLook != right.postLook) return false;

    return left.skyType == right.skyType && left.physicalSky == right.physicalSky;
}

bool SceneObjectDocumentEqualsWithTransform(const SceneObjectDocument& object, const Transform& transform)
{
    // The identity, reference and binding fields equal themselves; the components are compared as SceneObjectDocumentsEqual
    // does (a value that does not equal itself fails there too).
    return SceneEcs::DocumentComponentsEqual(object, object) && SameVector(object.transform.position, transform.position) &&
        SameVector(object.transform.rotation, transform.rotation) && SameVector(object.transform.scale, transform.scale);
}

bool SceneObjectDocumentsEqual(const SceneObjectDocument& a, const SceneObjectDocument& b)
{
    if (a.id != b.id || a.parentID != b.parentID || a.name != b.name || a.meshReference != b.meshReference ||
        a.materialReference != b.materialReference || a.materialSlotBindings != b.materialSlotBindings)
    {
        return false;
    }

    // ECS phase 3: every optional component, compared field by field from its descriptor.
    if(!SceneEcs::DocumentComponentsEqual(a, b))
    {
        return false;
    }

    return SameVector(a.transform.position, b.transform.position) && SameVector(a.transform.rotation, b.transform.rotation) &&
        SameVector(a.transform.scale, b.transform.scale);
}
