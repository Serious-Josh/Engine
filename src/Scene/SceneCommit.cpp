#include "Scene/SceneCommit.h"
#include "Renderer/Mesh.h"
#include "Scene/SceneDocumentAdapter.h"
#include <type_traits>

#include <cmath>
#include <utility>

namespace
{
    bool CommitValidatedObjects(const PreparedScene& prepared, Scene& scene, SceneViewSettings& settings, SceneObjectMapping& mapping,
        SceneHierarchyTopology hierarchy, std::string* errorMessage)
    {
        SceneObjectMapping newMapping;
        std::vector<RenderSlotValue> objects;
        // ECS phase 6 (6f): capacity for in-place insertions (free slots grow by a sixteenth, at least 64), so growing the
        // slots does not move every object.
        const std::size_t slotCapacity = prepared.objects.size() + prepared.objects.size() / 8 + 128;
        objects.reserve(slotCapacity);
        newMapping.idToRuntimeIndex.reserve(prepared.objects.size());

        for (size_t index = 0; index < prepared.objects.size(); ++index)
        {
            const auto& object = prepared.objects[index];
            newMapping.idToRuntimeIndex.emplace(object.id, index);
            objects.push_back(object.renderObject);
        }

        std::string environment=prepared.environmentReference;
        // ReplaceRenderObjects allocates dirty flags and evaluates the hierarchy before swapping
        // storage; a rejection returns before any change. No throwing operations follow it. It commits every slot's binding at
        // revision 1 (a fresh runtime session; the table's columns, ECS phase 9 9h-7).
        if (!scene.ReplaceRenderObjects(std::move(objects), std::move(hierarchy), errorMessage))
        {
            return false;
        }

        Camera& camera = settings.GetCamera();
        camera.SetPosition(prepared.camera.position);
        camera.SetTarget(prepared.camera.target);
        camera.SetVerticalFov(prepared.camera.verticalFov);
        camera.SetAspectRatio(prepared.camera.aspectRatio);

        camera.SetNearPlane(prepared.camera.nearPlane);
        camera.SetFarPlane(prepared.camera.farPlane);
        settings.SetLightingSettings(prepared.lightingSettings);
        settings.SetViewportExposure(prepared.camera.exposure);
        settings.SetEnvironmentReference(std::move(environment));

        newMapping.structureRevision = scene.GetStructureRevision();
        newMapping.committed = true;
        static_assert(std::is_nothrow_move_assignable_v<SceneObjectMapping>);
        mapping = std::move(newMapping);
        return true;
    }

    bool Fail(std::string* errorMessage, const std::string& message)
    {
        if (errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    }
}

bool CommitPreparedScene(
    const PreparedScene& prepared,
    Scene& scene,
    SceneViewSettings& settings,
    SceneObjectMapping& mapping,
    std::string* errorMessage,
    SceneHierarchyTopology hierarchy)
{
    // Validate the prepared snapshot before changing the runtime scene.
    // This also protects against modifications made after PrepareScene().
    SceneDocument validation;
    validation.id = "prepared-scene-validation";
    validation.environmentReference=prepared.environmentReference;
    validation.camera = prepared.camera;
    validation.lightingSettings = prepared.lightingSettings;

    for (const ResolvedSceneObject& object : prepared.objects)
    {
        // Keep the full-preparation contract. Pending objects use the separate
        // CommitPreparedMetadataScene transaction, never this geometry-ready path.
        if(!object.renderObject.GetMaterial() ||
            (object.renderObject.GetMesh() == nullptr) != object.meshBindingEmpty)
        {
            return Fail(errorMessage, "Prepared object has an unresolved asset.");
        }

        const auto& materials = object.renderObject.GetSlotMaterials();
        const auto* mesh = object.renderObject.GetMesh();

        if((!mesh && !materials.empty()) ||
            (mesh && materials.size() != mesh->GetMetadata().materialSlots.size()))
        {
            return Fail(errorMessage, "Prepared object material slots do not match its mesh.");
        }

        if(mesh)
        {
            for(const auto& slot : mesh->GetMetadata().materialSlots)
            {
                const auto material = materials.find(slot.id);

                if(material == materials.end() || !material->second)
                {
                    return Fail(errorMessage, "Prepared object has an unresolved material slot: " + slot.id);
                }
            }
        }

        SceneObjectDocument entry;
        entry.id = object.id;
        entry.name = object.name;
        entry.transform = object.renderObject.transform;

        validation.objects.push_back(std::move(entry));
    }

    if (!ValidateSceneDocumentPersistence(validation, errorMessage))
    {
        return false;
    }

    return CommitValidatedObjects(prepared, scene, settings, mapping, std::move(hierarchy), errorMessage);
}

bool CommitPreparedEditorScene(const PreparedScene& prepared, const SceneDocument& document,
    Scene& scene, SceneViewSettings& settings, SceneObjectMapping& mapping, std::string* errorMessage, SceneHierarchyTopology hierarchy)
{
    if (!ValidateSceneDocumentPersistence(document, errorMessage) || prepared.objects.size() != document.objects.size())
    {
        return Fail(errorMessage, "Editor replacement authored document or object count is invalid.");
    }

    SceneDocument validation = document;
    validation.environmentReference=prepared.environmentReference;
    validation.camera = prepared.camera;
    validation.lightingSettings = prepared.lightingSettings;

    for (size_t index = 0; index < prepared.objects.size(); ++index)
    {
        const auto& object = prepared.objects[index];
        const auto& authored = document.objects[index];
        const auto& runtime = object.renderObject;
        const auto residency = GetSceneMeshResidency(authored.meshReference, runtime.GetMesh());

        if (object.id != authored.id || object.name != authored.name || !runtime.GetMaterial() || !residency ||
            object.meshBindingEmpty != authored.meshReference.empty())
        {
            return Fail(errorMessage, "Editor replacement object identity or authored binding is inconsistent: " + authored.id);
        }

        if (*residency == SceneMeshResidency::Empty &&
            (!authored.materialSlotBindings.empty() || !runtime.GetSlotMaterials().empty()))
        {
            return Fail(errorMessage, "Empty editor mesh assignment cannot carry material-slot overrides: " + authored.id);
        }

        if (*residency == SceneMeshResidency::Resident)
        {
            std::string error;
            const auto& mesh = *runtime.GetMesh();

            if (!mesh.GetVertexBufferResource() || !mesh.GetVertexCount() || !mesh.GetBounds().valid ||
                !ValidateMeshMetadata(mesh.GetMetadata(), mesh.IsIndexed() ? mesh.GetIndexCount() : mesh.GetVertexCount(), error) ||
                runtime.GetSlotMaterials().size() != mesh.GetMetadata().materialSlots.size())
            {
                return Fail(errorMessage, "Editor replacement resident geometry/slots are incompatible: " + authored.id + ": " + error);
            }

            for (const auto& [slot, reference] : authored.materialSlotBindings)
            {
                if (!runtime.GetSlotMaterials().contains(slot))
                {
                    return Fail(errorMessage, "Resident editor replacement has an unknown authored material slot: " + slot);
                }
            }

            for (const auto& slot : mesh.GetMetadata().materialSlots)
            {
                const auto binding = runtime.GetSlotMaterials().find(slot.id);

                if (binding == runtime.GetSlotMaterials().end() || !binding->second)
                {
                    return Fail(errorMessage, "Editor replacement resident material slot is unresolved: " + slot.id);
                }
            }
        }
        else
        {
            if (runtime.GetSlotMaterials().size() != authored.materialSlotBindings.size())
            {
                return Fail(errorMessage, "Pending editor replacement must retain exactly authored overrides: " + authored.id);
            }

            for (const auto& [slot, reference] : authored.materialSlotBindings)
            {
                const auto binding = runtime.GetSlotMaterials().find(slot);

                if (binding == runtime.GetSlotMaterials().end() || !binding->second)
                {
                    return Fail(errorMessage, "Pending editor replacement material override is unresolved: " + slot);
                }
            }
        }

        validation.objects[index].transform = runtime.transform;
    }

    if (!SceneDocumentsEqual(document, validation))
    {
        return Fail(errorMessage, "Editor replacement transforms or scene settings differ from the authored snapshot.");
    }

    return CommitValidatedObjects(prepared, scene, settings, mapping, std::move(hierarchy), errorMessage);
}
