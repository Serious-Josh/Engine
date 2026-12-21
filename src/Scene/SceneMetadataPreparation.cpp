#include "assets/CookedScene.h"
#include "Scene/PreparedScene.h"
#include "Scene/SceneCommit.h"
#include "Scene/SceneDocumentAdapter.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/SceneEcsShadow.h"
#include "Scene/SceneLighting.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/MaterialAssetSerializer.h"

#include <array>
#include <cstdlib>
#include <exception>
#include <set>
#include <type_traits>
#include <utility>

namespace
{
    bool Fail(std::string* error, const std::string& message)
    {
        if(error)
        {
            *error = message;
        }

        return false;
    }
}

bool FileSceneAssetCatalog::ValidateMetadataMeshReference(std::string_view reference, std::string* error) const
{
    if(m_archiveScene)
    {
        if(reference.empty()) return m_initialized && m_archiveScene->ValidateReferences(error);
        return ValidateArchiveMesh(reference,nullptr,nullptr,error);
    }
    if(!m_initialized || !m_registry)
    {
        return Fail(error, "Metadata mesh validation requires an initialized catalog.");
    }

    try
    {
        const auto project = CanonicalProjectRoot();

        if(reference.empty() || ClassifyMeshReference(reference) == MeshReferenceKind::Builtin)
        {
            return true;
        }

        const auto id = AssetID::ParseReference(reference);
        const auto* record = id ? m_registry->Find(*id) : nullptr;

        if(!id || id->ToReference() != reference || !record || record->type != AssetType::Mesh)
        {
            return Fail(error, "Metadata mesh reference must identify a registered canonical Mesh asset: " +
                std::string(reference));
        }

        if(IsRecentReference(reference))
        {
            return true;
        }

        const auto resolved = ProjectAssetResolver::Resolve(ProjectPaths(project), *m_registry, *id);

        if(resolved.status != AssetAvailability::Available)
        {
            return Fail(error, "Metadata mesh source is missing, inaccessible, or outside the project Meshes directory: " +
                std::string(reference));
        }

        if(_wcsicmp(resolved.resolvedPath.extension().c_str(), L".fbx") != 0)
        {
            return Fail(error, "Registered metadata mesh source must have the .fbx extension.");
        }

        RememberReference(reference);
        return true;
    }
    catch(const std::exception& exception)
    {
        return Fail(error, "Metadata mesh validation failed: " + std::string(exception.what()));
    }
}

bool FileSceneAssetCatalog::ValidateMetadataMaterialReference(std::string_view reference, std::string* error) const
{
    auto* pass = ActiveValidationPass();

    if(!pass || m_archiveScene || reference.empty() || reference == "builtin:default")
    {
        return ValidateMetadataMaterialReferenceOnDisk(reference, error);
    }

    // The result is a function of the exact reference, this catalog and the disk.
    // Within one pass the catalog is unchanged, so equal references share it.
    const std::string key(reference);
    auto found = pass->materials.find(key);

    if(found == pass->materials.end())
    {
        ValidationPassState::MaterialResult result;
        result.valid = ValidateMetadataMaterialReferenceOnDisk(reference, &result.error);
        found = pass->materials.emplace(key, std::move(result)).first;
    }

    if(!found->second.valid)
    {
        return Fail(error, found->second.error);
    }

    return true;
}

bool FileSceneAssetCatalog::ValidateMetadataMaterialReferenceOnDisk(std::string_view reference, std::string* error) const
{
    if(m_archiveScene)
    {
        const auto id = AssetID::ParseReference(reference);
        return m_initialized && (reference.empty() || reference == "builtin:default" || (id && id->ToReference() == reference));
    }
    if(!m_initialized || !m_registry)
    {
        return Fail(error, "Metadata material validation requires an initialized project catalog.");
    }

    if(reference.empty() || reference == "builtin:default")
    {
        return true;
    }

    try
    {
        bool wholeValidation = !LightExtractionEnabled();
#ifndef NDEBUG
        wholeValidation = wholeValidation || SceneEcsShadow::CheckEnabled();
#endif

        // ECS phase 9 (9e-0): with the registry and the project root as when the file was validated, an unchanged file (path,
        // size, write time) is valid without resolving the reference again (resolution touches the filesystem per call).
        if(const auto known = m_materialDiskStamps.find(reference); !wholeValidation && known != m_materialDiskStamps.end() &&
            known->second.registry == m_registry && known->second.registryRevision == m_registry->GetRevision() &&
            known->second.projectRoot == m_projectRoot)
        {
            std::error_code knownError;
            const std::uintmax_t knownSize = std::filesystem::file_size(known->second.path, knownError);
            const auto knownTime = knownError ? std::filesystem::file_time_type{} :
                std::filesystem::last_write_time(known->second.path, knownError);

            if(!knownError && knownSize == known->second.size && knownTime == known->second.writeTime)
            {
                return true;
            }
        }

        const auto project = CanonicalProjectRoot();
        const auto id = AssetID::ParseReference(reference);
        const auto* record = id ? m_registry->Find(*id) : nullptr;
        const ProjectPaths paths(project);
        const auto resolved = id ? ProjectAssetResolver::Resolve(paths, *m_registry, *id) : AssetResolution{};

        if(!id || id->ToReference() != reference || !record || record->type != AssetType::Material ||
            resolved.status != AssetAvailability::Available)
        {
            return Fail(error, "Metadata material reference is invalid, missing, or outside the project: " +
                std::string(reference));
        }

        // ECS phase 6 (6f): an unchanged file validated before (with ENGINE_ECS_EXTRACTION=0, and as the Debug compare with the
        // ECS check on, the whole validation runs).
        std::error_code statError;
        const std::uintmax_t size = std::filesystem::file_size(resolved.resolvedPath, statError);
        const auto writeTime = statError ? std::filesystem::file_time_type{} :
            std::filesystem::last_write_time(resolved.resolvedPath, statError);
        const auto stamp = m_materialDiskStamps.find(reference);
        const bool unchanged = !statError && stamp != m_materialDiskStamps.end() && stamp->second.path == resolved.resolvedPath &&
            stamp->second.size == size && stamp->second.writeTime == writeTime;

        if(unchanged && !wholeValidation)
        {
            // The resolution's inputs, for the next call's quick check.
            stamp->second.registry = m_registry;
            stamp->second.registryRevision = m_registry->GetRevision();
            stamp->second.projectRoot = m_projectRoot;
            return true;
        }

        MaterialAssetData data;

        if(!MaterialAssetSerializer::LoadFromFile(resolved.resolvedPath, data, error))
        {
            return false;
        }

        const auto baseline = m_materialSources.find({project, id->ToString()});

        if(baseline != m_materialSources.end() &&
            MaterialAssetSerializer::Serialize(data) != MaterialAssetSerializer::Serialize(baseline->second))
        {
            return Fail(error, "Material source changed after metadata preparation: " + std::string(reference));
        }

        const std::array references = {data.baseColorTexture, data.normalTexture, data.roughnessTexture,
            data.metallicTexture, data.armTexture, data.aoTexture, data.heightTexture, MaterialOpacityTexture(data),
            data.emissionTexture, data.subsurfaceTexture, data.layersTexture, data.specularTexture,
            data.anisotropyTexture};

        for(const auto& texture : references)
        {
            if(!texture)
            {
                continue;
            }

            const auto textureID = AssetID::ParseReference(*texture);
            const auto* textureRecord = textureID ? m_registry->Find(*textureID) : nullptr;
            const auto resolution = textureID ? ProjectAssetResolver::Resolve(paths, *m_registry, *textureID) : AssetResolution{};

            if(!textureID || textureID->ToReference() != *texture || !textureRecord ||
                textureRecord->type != AssetType::Texture || resolution.status != AssetAvailability::Available)
            {
                return Fail(error, "Metadata material has an invalid or unavailable texture reference: " + *texture);
            }
        }

        if(!statError)
        {
            m_materialDiskStamps.insert_or_assign(std::string(reference), MaterialDiskStamp{resolved.resolvedPath, size, writeTime,
                m_registry, m_registry->GetRevision(), m_projectRoot});
        }

        return true;
    }
    catch(const std::exception& exception)
    {
        return Fail(error, "Metadata material validation failed: " + std::string(exception.what()));
    }
}

Material* FileSceneAssetCatalog::ResolveMetadataMaterial(std::string_view reference)
{
    if(!m_textureStreamingEnabled)
    {
        m_materialError = "Metadata preparation requires the catalog's fallback texture policy.";
        return nullptr;
    }

    auto* pass = ActiveValidationPass();

    if(!pass)
    {
        return ResolveMaterial(reference);
    }

    // H1: the answer is a function of the exact reference, the registry and the disk, none of which change during one
    // pass; every object sharing a material reuses it instead of resolving its path again.
    const std::string key(reference);
    const auto found = pass->resolvedMaterials.find(key);

    if(found != pass->resolvedMaterials.end())
    {
        m_materialError = found->second.error;
        return found->second.material;
    }

    Material* material = ResolveMaterial(reference);
    pass->resolvedMaterials.emplace(key, ValidationPassState::ResolvedMaterial{material, material ? std::string{} : m_materialError});
    return material;
}

bool PrepareSceneMetadata(const SceneDocument& document, FileSceneAssetCatalog& catalog,
    PreparedMetadataScene& output, std::string* error)
{
    if(error)
    {
        error->clear();
    }

    if(!ValidateSceneDocumentPersistence(document, error))
    {
        return false;
    }

    // Even an empty scene must have a valid initialized canonical project context.
    if(!catalog.ValidateMetadataMeshReference({}, error))
    {
        return false;
    }

    // S0.7B: one catalog validation pass for this preparation (canonical root and per-reference results are shared).
    // Each call (preparation, and the commit's re-verification) opens its own pass, so commit still re-checks the disk.
    const FileSceneAssetCatalog::ValidationPass validationPass(catalog);
    PreparedMetadataScene candidate;
    candidate.document = document;
    candidate.objects.reserve(document.objects.size());
    std::set<std::string> checkedMaterials;
    // S0.7B: like materials, each distinct mesh reference is validated once per preparation. The result is a function of
    // the reference, the registry and the disk, none of which change during this call; per-object canonicalization and
    // resolution were most of the activation staging cost of scenes sharing a mesh.
    std::set<std::string> checkedMeshes;

    for(const auto& authored : document.objects)
    {
        if(checkedMeshes.insert(authored.meshReference).second &&
            !catalog.ValidateMetadataMeshReference(authored.meshReference, error))
        {
            return false;
        }

        if(authored.meshReference.empty() && !authored.materialSlotBindings.empty())
        {
            return Fail(error, "An empty mesh assignment cannot have material-slot overrides: " + authored.id);
        }

        const auto reference = authored.materialReference.empty() ? "builtin:default" : authored.materialReference;

        if(checkedMaterials.insert(reference).second && !catalog.ValidateMetadataMaterialReference(reference, error))
        {
            return false;
        }

        const bool deferred = catalog.IsArchiveActivation() &&
            (AssetID::ParseReference(reference).has_value() || !authored.materialSlotBindings.empty());
        if(deferred)
        {
            ResolvedSceneObject object;
            object.id = authored.id; object.name = authored.name; object.meshBindingEmpty = authored.meshReference.empty();
            RenderSlotBinding binding;
            binding.materialsDeferred = true;
            for(const auto& [slot, ref] : authored.materialSlotBindings)
            {
                if(!catalog.ValidateMetadataMaterialReference(ref,error)) return false;
                binding.slotMaterials.emplace(slot,nullptr);
            }
            object.renderObject = RenderSlotValue(std::move(binding), authored.transform);
            candidate.objects.push_back(std::move(object));
            continue;
        }

        Material* material = catalog.ResolveMetadataMaterial(reference);

        if(!material || !catalog.OwnsMaterial(*material))
        {
            return Fail(error, "Metadata material resolution failed for object " + authored.id + ": " +
                catalog.GetLastMaterialError());
        }

        ResolvedSceneObject object;
        object.id = authored.id;
        object.name = authored.name;
        object.meshBindingEmpty = authored.meshReference.empty();

        RenderSlotBinding binding;
        binding.material = material;

        // These are retained explicit bindings only, not an invented complete
        // mesh-slot table. Slot existence must be checked when metadata arrives.
        for(const auto& [slot, overrideReference] : authored.materialSlotBindings)
        {
            if(checkedMaterials.insert(overrideReference).second &&
                !catalog.ValidateMetadataMaterialReference(overrideReference, error))
            {
                return false;
            }

            Material* overrideMaterial = catalog.ResolveMetadataMaterial(overrideReference);

            if(!overrideMaterial || !catalog.OwnsMaterial(*overrideMaterial))
            {
                return Fail(error, "Metadata slot material resolution failed for object " + authored.id +
                    ", slot " + slot + ": " + catalog.GetLastMaterialError());
            }

            binding.slotMaterials.emplace(slot, overrideMaterial);
        }

        object.renderObject = RenderSlotValue(std::move(binding), authored.transform);

        if(!MatchesCommittedSceneObjectBindings(authored, object.renderObject.GetBinding(), object.renderObject.GetBinding()))
        {
            return Fail(error, "Metadata object has an inconsistent authored/pending binding: " + authored.id);
        }

        candidate.objects.push_back(std::move(object));
    }

    output = std::move(candidate);
    return true;
}

bool CommitPreparedMetadataScene(const PreparedMetadataScene& prepared, Scene& scene, SceneViewSettings& settings,
    SceneObjectMapping& mapping, std::string* error, SceneHierarchyTopology hierarchy, bool documentValidated)
{
    if(!documentValidated && !ValidateSceneDocumentPersistence(prepared.document, error))
    {
        return false;
    }

    if(prepared.objects.size() != prepared.document.objects.size())
    {
        return Fail(error, "Prepared metadata object count does not match its authored document.");
    }

    // T-15: the transform check below compares each object with its runtime transform in place (copying the whole document to
    // compare it was a long main-thread step of a large scene's commit). ENGINE_SCENE_COPY_TRIM=0: the copy, as before.
    static const bool compareInPlace = []
    {
        const char* value = std::getenv("ENGINE_SCENE_COPY_TRIM");
        return !value || *value != '0';
    }();
    SceneDocument validation = compareInPlace ? SceneDocument{} : prepared.document;
    bool transformsMatch = !compareInPlace || SceneDocumentHeadersEqual(prepared.document, prepared.document);
    SceneObjectMapping newMapping;
    std::vector<RenderSlotValue> objects;
    // ECS phase 6 (6f): capacity for in-place insertions (free slots grow by a sixteenth, at least 64), so growing the
    // slots does not move every object.
    const std::size_t slotCapacity = prepared.objects.size() + prepared.objects.size() / 8 + 128;
    objects.reserve(slotCapacity);
    newMapping.idToRuntimeIndex.reserve(prepared.objects.size());

    for(size_t index = 0; index < prepared.objects.size(); ++index)
    {
        const auto& authored = prepared.document.objects[index];
        const auto& object = prepared.objects[index];
        const auto& runtime = object.renderObject;

        if(object.id != authored.id || object.name != authored.name || runtime.GetMesh() || (!runtime.GetMaterial() && !runtime.AreMaterialsDeferred()) ||
            (runtime.AreMaterialsDeferred() && runtime.GetMaterial()) ||
            object.meshBindingEmpty != authored.meshReference.empty() ||
            !MatchesCommittedSceneObjectBindings(authored, runtime.GetBinding(), runtime.GetBinding()))
        {
            return Fail(error, "Prepared metadata object identity or pending binding is inconsistent: " + authored.id);
        }

        if(runtime.GetSlotMaterials().size() != authored.materialSlotBindings.size())
        {
            return Fail(error, "Prepared metadata must retain exactly the authored slot overrides: " + authored.id);
        }

        for(const auto& [slot, reference] : authored.materialSlotBindings)
        {
            const auto retained = runtime.GetSlotMaterials().find(slot);

            if(retained == runtime.GetSlotMaterials().end() || (runtime.AreMaterialsDeferred() ? retained->second != nullptr : retained->second == nullptr))
            {
                return Fail(error, "Prepared metadata has an unresolved slot override: " + slot);
            }
        }

        if(compareInPlace)
        {
            transformsMatch = transformsMatch && SceneObjectDocumentEqualsWithTransform(authored, runtime.transform);
        }
        else
        {
            validation.objects[index].transform = runtime.transform;
        }

        newMapping.idToRuntimeIndex.emplace(authored.id, index);
        objects.push_back(runtime);
    }

    if(compareInPlace ? !transformsMatch : !SceneDocumentsEqual(prepared.document, validation))
    {
        return Fail(error, "Prepared metadata transforms differ from the authored document.");
    }

    std::string environment=prepared.document.environmentReference;
    // ReplaceRenderObjects allocates all dirty flags and evaluates the hierarchy before touching
    // scene storage. Everything following its commit point is assignment/swap of prepared state.
    if(!scene.ReplaceRenderObjects(std::move(objects), std::move(hierarchy), error))
    {
        return false;
    }

    Camera& camera = settings.GetCamera();
    const auto& source = prepared.document.camera;
    camera.SetPosition(source.position);
    camera.SetTarget(source.target);
    camera.SetVerticalFov(source.verticalFov);
    camera.SetAspectRatio(source.aspectRatio);

    camera.SetNearPlane(source.nearPlane);
    camera.SetFarPlane(source.farPlane);
    settings.SetLightingSettings(prepared.document.lightingSettings);
    // The saved Viewport Camera Exposure, as the geometry-ready commit applies it (SceneCommit.cpp).
    settings.SetViewportExposure(source.exposure);
    settings.SetEnvironmentReference(std::move(environment));

    newMapping.structureRevision = scene.GetStructureRevision();
    newMapping.committed = true;
    static_assert(std::is_nothrow_move_assignable_v<SceneObjectMapping>);
    mapping = std::move(newMapping);
    return true;
}
