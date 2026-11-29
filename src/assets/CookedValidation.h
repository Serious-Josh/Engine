#pragma once
#include "assets/CookedScene.h"

#include <string_view>

// ECS phase 9 (9g-2): the cooked-scene rules shared by the frozen v1 reader and writer (CookedScene) and cooked v2 (CookedLevel),
// moved unchanged out of CookedScene.cpp so the two formats cannot drift: which material references a cooked scene supports, the
// validation of decoded or prepared metadata (document, mesh bindings and slots, environment binding), and building the metadata
// from a document and its prepared mesh and environment inputs (the authoring half of CookedScene::Cook).
namespace CookedValidation
{
    // Empty, builtin:default, or a canonical asset reference.
    bool IsSupportedMaterialReference(std::string_view text);

    // Throws std::runtime_error with the v1 reader's messages.
    void ValidateMetadata(const CookedScene::Metadata& sceneMetadata, const CookedScene::Policy& policy);

    // Validates the document for persistence and its references against the registry, resolves each object's mesh binding from
    // the prepared inputs and the environment binding. Throws std::runtime_error with the v1 cooker's messages.
    CookedScene::Metadata BuildMetadata(const SceneDocument& document, std::span<const CookedScene::MeshInput> meshes,
        const ProjectAssetRegistry& registry, const CookedScene::Policy& policy, const CookedScene::EnvironmentInput* environment);
}
