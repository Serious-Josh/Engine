#include "Editor/Editor.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "Core/Log.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectAssetResolver.h"
#include "Project/ProjectPaths.h"

#include <imgui.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iterator>
#include <set>

// UV tiling per mesh and object (decision U1, Josh 2026-12-24): materials no longer tile. A material saved before U1 keeps its
// tiling as legacy values that still render; this tool moves them onto the objects:
//   1. Scan: every project material with legacy tiling, the open scene's object slots that draw one of them and inherit it (no
//      Inspector override and no mesh slot default), and the other project scenes whose files name the material.
//   2. Migrate: each such slot gets the legacy transform as its Inspector override (one undoable edit), then every listed
//      material that no other scene names is saved without its legacy tiling, its file first copied to
//      Cache/UVTilingMigration/<time>/ under its project path. A material another scene still uses keeps its legacy values (the
//      overrides are exact either way: a copy bakes the override relative to what the material applies).
namespace
{
    std::string Describe(const UVTransform& transform)
    {
        char text[96];
        std::snprintf(text, sizeof(text), "%g x %g", transform.tiling[0], transform.tiling[1]);
        std::string result = text;

        if(transform.offset != std::array<float, 2>{0.0f, 0.0f})
        {
            std::snprintf(text, sizeof(text), ", offset %g, %g", transform.offset[0], transform.offset[1]);
            result += text;
        }

        return result;
    }

    std::string ReadText(const std::filesystem::path& path)
    {
        std::ifstream stream(path, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    }
}

void Editor::ScanUVTilingMigration(IDemoScene& scene, const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    UVTilingMigration& state = m_uvMigration;
    state.materials.clear();
    state.planned.clear();
    state.skippedObjects = 0;
    state.status.clear();
    state.scanned = true;

    for(const AssetRecord& record : registry.GetRecords())
    {
        if(record.type != AssetType::Material || record.missing)
        {
            continue;
        }

        const auto resolved = ProjectAssetResolver::Resolve(paths, registry, record.id);
        MaterialAssetData data;
        std::string error;

        if(resolved.status != AssetAvailability::Available ||
            !MaterialAssetSerializer::LoadFromFile(resolved.resolvedPath, data, &error) || !data.HasLegacyUvTransform())
        {
            continue;
        }

        UVTilingMigration::LegacyMaterial material;
        material.reference = record.id.ToReference();
        material.name = record.relativePath.stem().generic_string();
        material.path = resolved.resolvedPath;
        material.legacy.tiling = data.legacyUvTiling;
        material.legacy.offset = data.legacyUvOffset;
        state.materials.push_back(std::move(material));
    }

    if(state.materials.empty())
    {
        state.status = "No material in this project has legacy UV tiling: there is nothing to migrate.";
        return;
    }

    // Other project scenes naming a listed material (by its asset ID in the file).
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);
    const std::filesystem::path open = owner ? owner->GetScenePath().lexically_normal() : std::filesystem::path();
    std::error_code walkError;

    for(auto entry = std::filesystem::recursive_directory_iterator(paths.GetRoot(),
            std::filesystem::directory_options::skip_permission_denied, walkError);
        !walkError && entry != std::filesystem::recursive_directory_iterator(); entry.increment(walkError))
    {
        const std::string folder = entry->path().filename().string();

        if(entry->is_directory() && (folder == "Cache" || folder == ".git" || folder == "Build"))
        {
            entry.disable_recursion_pending();
            continue;
        }

        if(!entry->is_regular_file() || !ProjectAssetRegistry::PathsEqual(entry->path().extension(), ".scene") ||
            entry->path().lexically_normal() == open)
        {
            continue;
        }

        const std::string text = ReadText(entry->path());

        for(auto& material : state.materials)
        {
            const auto id = AssetID::ParseReference(material.reference);

            if(id && text.find(id->ToString()) != std::string::npos)
            {
                ++material.otherScenes;
            }
        }
    }

    // The document as edited (unsaved edits included); a one-shot tool, so the capture's cost does not matter.
    SceneDocument captured;
    std::string captureError;

    if(!owner || owner->GetScenePath().empty() || !owner->CaptureDocumentForSave(captured, &captureError))
    {
        state.status = "Open a project scene to migrate its objects." +
            (captureError.empty() ? std::string() : " (" + captureError + ")");
        return;
    }

    const SceneDocument* document = &captured;

    const auto legacyOf = [&](const std::string& reference) -> const UVTransform*
    {
        for(const auto& material : state.materials)
        {
            if(material.reference == reference)
            {
                return &material.legacy;
            }
        }

        return nullptr;
    };

    for(const SceneObjectDocument& object : document->objects)
    {
        if(object.meshReference.empty())
        {
            continue;
        }

        bool names = legacyOf(object.materialReference) != nullptr;

        for(const auto& [slot, reference] : object.materialSlotBindings)
        {
            names = names || legacyOf(reference) != nullptr;
        }

        if(!names)
        {
            continue;
        }

        // The mesh's slots: from its resident geometry, else from the metadata the scene already read for it.
        const auto metadata = owner->GetObjectMetadata(object.id);
        const MeshMetadata* slots = nullptr;

        if(metadata && metadata->runtimeIndex < owner->GetScene().GetSlots().Count())
        {
            if(const Mesh* mesh = owner->GetScene().GetSlots().GetBinding(metadata->runtimeIndex).mesh)
            {
                slots = &mesh->GetMetadata();
            }
        }

        slots = slots ? slots : owner->GetPendingSlotMetadata(object.meshReference);

        if(!slots)
        {
            ++state.skippedObjects;
            continue;
        }

        const auto meshID = AssetID::ParseReference(object.meshReference);
        const AssetRecord* mesh = meshID ? registry.Find(*meshID) : nullptr;

        for(const MeshMaterialSlot& slot : slots->materialSlots)
        {
            const auto bound = object.materialSlotBindings.find(slot.id);
            const std::string& reference = bound != object.materialSlotBindings.end() ? bound->second : object.materialReference;
            const UVTransform* legacy = legacyOf(reference);
            const bool overridden = object.surfaceUV && SurfaceUV::FindSlot(object.surfaceUV->slots, slot.id);
            const bool meshDefault = mesh && SurfaceUV::FindSlot(mesh->defaultUVTransforms, slot.id);

            if(legacy && !overridden && !meshDefault)
            {
                state.planned.push_back({object.id, object.name, slot.id, *legacy});
            }
        }
    }
}

void Editor::ApplyUVTilingMigration(IDemoScene& scene, const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    (void)registry;
    UVTilingMigration& state = m_uvMigration;
    auto* owner = dynamic_cast<FileBackedDemoScene*>(&scene);

    if(IsSceneEditingLocked() || !owner || !m_historySession || !RenameSessionMatches(scene, *m_historySession) ||
        HasPendingSceneHistoryOperation() || m_sceneOperationPending || HasBlockingObjectCreation())
    {
        state.status = "Migrate in a stopped scene without pending edits.";
        return;
    }

    SceneDocument captured;
    std::string captureError;

    if(!owner->CaptureDocumentForSave(captured, &captureError))
    {
        state.status = "Open a project scene to migrate its objects. " + captureError;
        return;
    }

    const SceneDocument* document = &captured;

    // 1. The open scene's objects: one component edit per object, all in one history entry.
    std::map<std::string, std::vector<const UVTilingMigration::PlannedSlot*>> byObject;

    for(const auto& planned : state.planned)
    {
        byObject[planned.objectID].push_back(&planned);
    }

    std::vector<SceneObjectMetadata> selections;
    std::vector<ComponentChange::Item> items;
    selections.reserve(byObject.size());

    for(const auto& [objectID, slots] : byObject)
    {
        const auto object = std::find_if(document->objects.begin(), document->objects.end(),
            [&](const SceneObjectDocument& candidate) { return candidate.id == objectID; });
        const auto metadata = owner->GetObjectMetadata(objectID);

        if(object == document->objects.end() || !metadata)
        {
            state.status = "The scene changed since the scan; scan again.";
            return;
        }

        std::optional<SurfaceUVComponent> after = object->surfaceUV.value_or(SurfaceUVComponent{});

        for(const auto* planned : slots)
        {
            SurfaceUV::SetSlot(after->slots, planned->slot, planned->legacy);
        }

        selections.push_back(*metadata);
        items.push_back({objectID, object->surfaceUV, after});
    }

    if(!items.empty())
    {
        try
        {
            std::vector<FileSceneRuntime::ComponentEditRequest> requests;
            requests.reserve(items.size());

            for(std::size_t index = 0; index < items.size(); ++index)
            {
                requests.push_back({&selections[index], selections[index].objectID, items[index].before, items[index].after});
            }

            auto command = MakeComponentChange(items);
            const size_t bytes = ComponentChangePayloadBytes(*command);
            SceneHistoryEntry entry{std::move(command), m_historyEpoch, bytes};
            m_sceneHistory.reserve(kSceneHistoryCapacity);
            std::string error;

            if(!owner->EditObjectComponents(requests, &error))
            {
                state.status = "The objects could not be changed: " + error;
                return;
            }

            AppendSceneHistoryEntry(std::move(entry));
        }
        catch(const std::exception& exception)
        {
            state.status = std::string("The objects could not be changed: ") + exception.what();
            return;
        }
    }

    // 2. Materials no other scene names lose their legacy tiling, each file backed up first.
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm local{};
    localtime_s(&local, &now);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
    const std::filesystem::path backupRoot = paths.GetRoot() / "Cache" / "UVTilingMigration" / stamp;
    std::size_t cleared = 0;
    std::size_t kept = 0;
    std::string failures;

    for(const auto& material : state.materials)
    {
        if(material.otherScenes > 0)
        {
            ++kept;
            continue;
        }

        MaterialAssetData data;
        std::string error;
        std::error_code copyError;
        const std::filesystem::path relative = material.path.lexically_relative(paths.GetRoot());
        const std::filesystem::path backup = backupRoot / (relative.empty() ? material.path.filename() : relative);
        std::filesystem::create_directories(backup.parent_path(), copyError);

        if(copyError || !std::filesystem::copy_file(material.path, backup, std::filesystem::copy_options::overwrite_existing,
                copyError) || copyError)
        {
            failures += "\n" + material.name + ": no backup (" + copyError.message() + ")";
            continue;
        }

        if(!MaterialAssetSerializer::LoadFromFile(material.path, data, &error))
        {
            failures += "\n" + material.name + ": " + error;
            continue;
        }

        data.legacyUvTiling = {1.0f, 1.0f};
        data.legacyUvOffset = {0.0f, 0.0f};

        if(!MaterialAssetSerializer::SaveToFile(data, material.path, &error))
        {
            failures += "\n" + material.name + ": " + error;
            continue;
        }

        Log::Info("UV tiling migration: cleared the legacy tiling of " + material.name + " (backup " + backup.string() + ").");
        ++cleared;
    }

    state.status = "Moved " + std::to_string(state.planned.size()) + " slot tilings onto " + std::to_string(items.size()) +
        " objects (undo with Edit > Undo; save the scene to keep them). Cleared " + std::to_string(cleared) + " materials" +
        (cleared ? " (backups in Cache/UVTilingMigration/" + std::string(stamp) + ")" : std::string()) + "; " +
        std::to_string(kept) + " kept their legacy tiling because other scenes use them: open each and migrate it too." +
        failures;
    state.planned.clear();
}

void Editor::DrawUVTilingMigrationWindow(IDemoScene& scene, const ProjectPaths& paths, const ProjectAssetRegistry& registry)
{
    UVTilingMigration& state = m_uvMigration;

    if(!state.open)
    {
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(560.0f, 420.0f), ImGuiCond_FirstUseEver);

    if(!ImGui::Begin("Migrate Material UV Tiling", &state.open))
    {
        ImGui::End();
        return;
    }

    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted("Materials no longer tile: meshes and objects set their UV tiling (Mesh tab, Inspector). This moves "
        "the tiling of materials saved before that onto the open scene's objects that use them.");
    ImGui::PopTextWrapPos();

    if(!state.scanned)
    {
        ScanUVTilingMigration(scene, paths, registry);
    }

    if(ImGui::Button("Scan Again"))
    {
        ScanUVTilingMigration(scene, paths, registry);
    }

    ImGui::Separator();

    for(const auto& material : state.materials)
    {
        ImGui::BulletText("%s: %s%s", material.name.c_str(), Describe(material.legacy).c_str(),
            material.otherScenes ? (" (used by " + std::to_string(material.otherScenes) + " other scenes)").c_str() : "");
    }

    if(!state.materials.empty())
    {
        ImGui::Text("Object slots to migrate in this scene: %zu", state.planned.size());

        if(state.skippedObjects > 0)
        {
            ImGui::TextDisabled("%zu objects wait for their mesh to load; scan again once it has.", state.skippedObjects);
        }

        ImGui::BeginDisabled(state.planned.empty() && std::none_of(state.materials.begin(), state.materials.end(),
            [](const auto& material) { return material.otherScenes == 0; }));

        if(ImGui::Button("Migrate"))
        {
            ApplyUVTilingMigration(scene, paths, registry);
        }

        ImGui::EndDisabled();
    }

    if(!state.status.empty())
    {
        ImGui::Separator();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(state.status.c_str());
        ImGui::PopTextWrapPos();
    }

    ImGui::End();
}
