#include "Engine/LevelFiles.h"

#include "Project/ProjectPaths.h"
#include "Scene/SceneDocumentCache.h"
#include "Scene/SceneHierarchy.h"
#include "Scene/SceneHierarchyTransforms.h"
#include "assets/ImportedMesh.h"
#include "assets/ModelImporter.h"
#include "assets/PrimitiveMeshAssets.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/ProjectMeshDiskCache.h"
#include "assets/SourceDigestMemo.h"

#include <Windows.h>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace LevelFiles
{
namespace
{
    constexpr std::size_t MeshByteLimit = std::size_t{1} << 30;
}

std::string DigestOf(const std::filesystem::path& path)
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    if(file == INVALID_HANDLE_VALUE)
    {
        throw std::runtime_error("Cannot read " + path.generic_string() + ".");
    }

    try
    {
        std::string digest = SourceDigestMemo::Digest(path, file);
        CloseHandle(file);
        return digest;
    }
    catch(...)
    {
        CloseHandle(file);
        throw;
    }
}

std::optional<std::filesystem::path> Resolve(const Project& project, const std::string& reference, AssetType type, const AssetRecord** record)
{
    if(reference.starts_with("builtin:"))
    {
        return std::nullopt;
    }

    const std::optional<AssetID> id = AssetID::ParseReference(reference);
    const AssetRecord* found = id ? project.registry->Find(*id) : nullptr;

    if(!found || found->type != type)
    {
        throw std::runtime_error("The project has no " + std::string(type == AssetType::Mesh ? "mesh " : "asset ") + reference + ".");
    }

    const AssetResolution resolved = ProjectAssetResolver::Resolve(ProjectPaths(project.root), *project.registry, *id);

    if(resolved.status != AssetAvailability::Available)
    {
        throw std::runtime_error("The file " + found->relativePath.generic_string() + " is missing.");
    }

    if(record)
    {
        *record = found;
    }

    return resolved.resolvedPath;
}

std::shared_ptr<const ImportedMesh> LoadMesh(const Project& project, const std::string& reference)
{
    const AssetRecord* record = nullptr;
    const std::optional<std::filesystem::path> path = Resolve(project, reference, AssetType::Mesh, &record);

    if(!path)
    {
        if(reference == "builtin:sphere")
        {
            auto mesh = std::make_shared<ImportedMesh>(PrimitiveMeshAssets::Generate(ScenePrimitive::Sphere));
            mesh->metadata = DefaultMeshMetadata(static_cast<std::uint32_t>(mesh->indices.size()));
            return mesh;
        }

        throw std::runtime_error("The built-in mesh " + reference + " cannot be baked.");
    }

    const std::filesystem::path entry = ProjectMeshDiskCache::EntryPath(project.root, DigestOf(*path), ModelImporter::kImportRevision,
        MeshUVOrientation::FlipV, record->meshImportUnits, ModelImporter::LevelFilesDigest(*path));

    if(ProjectMeshDiskCache::Enabled())
    {
        if(auto stored = ProjectMeshDiskCache::Read(entry, MeshByteLimit))
        {
            return std::make_shared<ImportedMesh>(std::move(*stored));
        }
    }

    auto mesh = std::make_shared<ImportedMesh>(ModelImporter::LoadFlattened(*path, MeshUVOrientation::FlipV, MeshByteLimit,
        record->meshImportUnits));

    if(ProjectMeshDiskCache::Enabled())
    {
        ProjectMeshDiskCache::Write(entry, *mesh, MeshByteLimit);
    }

    return mesh;
}

Level::Level(const Project& project, const std::filesystem::path& relativePath, const std::optional<Matrix4>& placement)
{
    SceneDocumentCache::Parsed parsed;
    std::string error;

    if(!SceneDocumentCache::Load(project.root / relativePath, parsed, &error, "LevelFiles"))
    {
        throw std::runtime_error("Cannot read " + relativePath.generic_string() + ": " + error);
    }

    m_document = parsed.document;
    Place(relativePath.generic_string(), placement);
}

Level::Level(std::shared_ptr<const SceneDocument> document) : m_document(std::move(document))
{
    Place(m_document->name, std::nullopt);
}

void Level::Place(const std::string& name, const std::optional<Matrix4>& placement)
{
    const std::vector<SceneObjectDocument>& objects = m_document->objects;
    SceneHierarchy::Forest forest;
    std::string error;

    if(!SceneHierarchy::Build(objects, forest, &error))
    {
        throw std::runtime_error("The hierarchy of " + name + " is invalid: " + error);
    }

    m_objects.resize(objects.size());

    for(const std::size_t index : forest.parentBeforeChild)
    {
        const SceneObjectDocument& object = objects[index];
        const Object* parent = forest.parents[index] ? &m_objects[*forest.parents[index]] : nullptr;
        const Matrix4* above = parent ? &parent->world : placement ? &*placement : nullptr;
        Object& placed = m_objects[index];
        placed.object = &object;

        if(!above)
        {
            placed.world = object.transform.GetModelMatrix();
        }
        else if(const char* failure = SceneHierarchy::EvaluateChildWorld(*above, object.transform, placed.world))
        {
            throw std::runtime_error("The place of " + object.name + " is invalid: " + failure);
        }

        placed.moves = object.characterController.has_value() || (object.physics && object.physics->bodyType != Physics::BodyType::Static) ||
            (parent && parent->moves);
    }

    std::ranges::sort(m_objects, {}, [](const Object& placed) { return placed.object->id; });
}
}
