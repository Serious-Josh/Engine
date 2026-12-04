#include "assets/CookedValidation.h"
#include "assets/CookedEnvironment.h"
#include "assets/CookedSurface.h"
#include "Scene/SceneSerializer.h"

#include <map>
#include <set>
#include <stdexcept>

namespace CookedValidation
{
using namespace CookedScene;

namespace
{
void Require(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}
} // namespace

bool IsSupportedMaterialReference(std::string_view text)
{
    return text.empty() || text == "builtin:default" ||
           (AssetID::ParseReference(text) && AssetID::ParseReference(text)->ToReference() == text);
}

void ValidateMetadata(const Metadata& sceneMetadata, const Policy& policy)
{
    std::string error;
    if (!ValidateSceneDocument(sceneMetadata.document, &error))
    {
        throw std::runtime_error("Invalid cooked scene document: " + error);
    }
    // Physical sky S0: only an Hdri sky with an asset reference is bound to a cooked environment.
    Require(sceneMetadata.environment.has_value() == SceneSkyUsesEnvironmentAsset(sceneMetadata.document),
        "Environment binding does not match scene selection.");
    Require(sceneMetadata.document.objects.size() <= policy.maxObjects &&
                sceneMetadata.meshes.size() == sceneMetadata.document.objects.size(),
            "Invalid cooked scene object count.");
    for (size_t index = 0; index < sceneMetadata.meshes.size(); ++index)
    {
        const auto& object = sceneMetadata.document.objects[index];
        const auto& binding = sceneMetadata.meshes[index];
        Require(IsSupportedMaterialReference(object.materialReference), "Unsupported material reference.");
        Require(binding.has_value() == !object.meshReference.empty(), "Missing cooked mesh binding.");
        if (!binding)
        {
            Require(object.materialSlotBindings.empty(), "Empty mesh has slot bindings.");
            continue;
        }
        const auto id = AssetID::ParseReference(object.meshReference);
        Require(id && id->ToReference() == object.meshReference,
                "Cooked scene mesh must be a canonical asset identity.");
        Require(binding->generation && binding->payload.formatVersion == CookedMesh::V1::Version &&
                    binding->payload.cookCompatibility == CookedMesh::V1::CookCompatibility &&
                    binding->payload.payloadBytes >= CookedMesh::V1::HeaderBytes &&
                    binding->payload.payloadBytes <= CookedMesh::Policy{}.maxPayloadBytes &&
                    binding->payload.payloadSHA256 != std::array<std::uint8_t, 32>{},
                "Invalid cooked mesh generation/evidence.");
        Require(!binding->slots.empty() && binding->slots.size() <= policy.maxSlots,
                "Invalid cooked mesh slot count.");
        std::set<std::string> slots;
        for (const auto& slot : binding->slots)
        {
            Require(!slot.id.empty() && !slot.name.empty() && slots.insert(slot.id).second,
                    "Invalid/duplicate cooked mesh slot.");
        }
        for (const auto& [slot, reference] : object.materialSlotBindings)
        {
            Require(slots.contains(slot) && AssetID::ParseReference(reference) &&
                        AssetID::ParseReference(reference)->ToReference() == reference,
                    "Unknown slot or invalid material assignment.");
        }
    }
}

Metadata BuildMetadata(const SceneDocument& document, std::span<const MeshInput> meshes,
    const ProjectAssetRegistry& registry, const Policy& policy, const EnvironmentInput* environment)
{
    std::string persistenceError;

    if(!ValidateSceneDocumentPersistence(document, &persistenceError))
    {
        throw std::runtime_error(persistenceError);
    }

    Require(meshes.size() <= policy.maxObjects && document.objects.size() <= policy.maxObjects &&
                document.objects.size() <= UINT32_MAX,
            "Scene/input object count exceeds admission.");
    Metadata sceneMetadata{document, {}};
    sceneMetadata.meshes.reserve(document.objects.size());
    std::map<std::string, const MeshInput*> inputs;
    for (const auto& mesh : meshes)
    {
        Require(mesh.generation && inputs.emplace(mesh.id.ToString(), &mesh).second,
                "Duplicate or invalid prepared mesh input.");
    }
    std::map<std::string, MeshBinding> resolved;
    const auto material = [&](const std::string& reference)
    {
        Require(IsSupportedMaterialReference(reference), "Unsupported authored material reference.");
        if (auto id = AssetID::ParseReference(reference))
        {
            auto* materialRecord = registry.Find(*id);
            Require(materialRecord && materialRecord->type == AssetType::Material,
                    "Unresolved authored material AssetID/type.");
        }
    };
    for (const auto& object : document.objects)
    {
        material(object.materialReference);
        for (const auto& [slot, reference] : object.materialSlotBindings)
        {
            material(reference);
        }
        if (object.meshReference.empty())
        {
            sceneMetadata.meshes.emplace_back();
            continue;
        }
        const auto id = AssetID::ParseReference(object.meshReference);
        Require(id && id->ToReference() == object.meshReference,
                "Unsupported mesh reference; prepared cooked AssetID required.");
        const auto input = inputs.find(id->ToString());
        Require(input != inputs.end(), "Unresolved cooked mesh reference.");
        auto found = resolved.find(id->ToString());
        if (found == resolved.end())
        {
            auto metadata = input->second->metadata
                ? CookedMesh::MetadataResult{CookedMesh::Status::Success, {}, input->second->metadata}
                : CookedMesh::DecodeMetadata(input->second->payload, {});
            Require(metadata.status == CookedMesh::Status::Success,
                    "Incompatible or invalid prepared cooked mesh.");
            found = resolved
                        .emplace(id->ToString(),
                                 MeshBinding{metadata.snapshot->evidence, input->second->generation,
                                             metadata.snapshot->metadata.materialSlots})
                        .first;
        }
        sceneMetadata.meshes.push_back(found->second);
    }
    // Physical sky S0: a Neutral or Physical sky keeps its stored HDRI reference but needs no environment; none is cooked.
    if (SceneSkyUsesEnvironmentAsset(document))
    {
        const auto id = AssetID::ParseReference(document.environmentReference);
        const auto* record = id ? registry.Find(*id) : nullptr;
        Require(id && record && record->type == AssetType::Texture && environment && environment->id == *id,
                "Missing authored HDR environment input/type.");
        CookedEnvironment::Decode(environment->payload, *id, environment->generation);
        sceneMetadata.environment =
            EnvironmentBinding{environment->generation, CookedSurface::Hash(environment->payload)};
    }
    else
    {
        Require(!environment, "Unexpected environment input for unassigned scene.");
    }
    return sceneMetadata;
}
} // namespace CookedValidation
