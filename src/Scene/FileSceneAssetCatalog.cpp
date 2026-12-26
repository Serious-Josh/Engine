#include "Scene/SceneSwitchTiming.h"
#include "Debug/MemoryRegistry.h"
#include "Scene/PreparedScene.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Debug/StreamingTelemetry.h"
#include "Renderer/MeshArena.h"
#include "Scene/MaterialParameterPropagation.h"
#include "Core/Log.h"
#include "Renderer/Renderer.h"
#include "Renderer/Preview/MaterialThumbnailValidation.h"

#include "Renderer/ResourceUploader.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Vertex.h"
#include "Renderer/TangentGenerator.h"

#include "Renderer/Geometry/SphereGenerator.h"
#include "Renderer/ImageLoader.h"
#include "Renderer/DDSLoader.h"
#include "Renderer/MaterialTextureInterpretations.h"
#include "Renderer/ProjectTextureLoader.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/SourceDigestMemo.h"
#include "assets/MaterialAssetSerializer.h"
#include "assets/CookedSurface.h"
#include "assets/TextureImportSettings.h"
#include "assets/ModelImporter.h"
#include "Debug/MeshLoadTiming.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <atomic>
#include <cctype>
#include <cstring>
#include <exception>
#include <limits>
#include <stdexcept>
#include <utility>

bool FileSceneAssetCatalog::IsGeneratedMeshReference(std::string_view reference) noexcept
{
    constexpr std::string_view prefix = "generated:";

    if(!reference.starts_with(prefix) || reference.size() != prefix.size() + 16)
    {
        return false;
    }

    return std::all_of(reference.begin() + prefix.size(), reference.end(),
        [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

namespace
{
    // Foliage wind: the trunk at the bottom of a mesh's full-detail geometry. Its lowest vertices (the bottom 3 percent of its
    // height) around their median centre: the radius most of them lie within. A bottom wider than a trunk could be (6 percent of
    // the height: leaves or blades to the ground, a card) is none.
    Mesh::WindTrunk EstimateWindTrunk(const ImportedMesh& geometry)
    {
        Mesh::WindTrunk trunk;
        const float bottom = geometry.boundsMin.y;
        const float height = geometry.boundsMax.y - geometry.boundsMin.y;
        trunk.bottom = bottom;
        trunk.height = height;

        if(!(height > 0.0f) || geometry.vertices.empty())
        {
            return trunk;
        }

        const float band = bottom + 0.03f * height;
        std::vector<float> xs;
        std::vector<float> zs;

        for(const Vertex& vertex : geometry.vertices)
        {
            if(vertex.position[1] <= band)
            {
                xs.push_back(vertex.position[0]);
                zs.push_back(vertex.position[2]);
            }
        }

        if(xs.size() < 6)
        {
            return trunk;
        }

        const auto median = [](std::vector<float> values)
        {
            const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
            std::nth_element(values.begin(), middle, values.end());
            return *middle;
        };

        const float centreX = median(xs);
        const float centreZ = median(zs);
        std::vector<float> distances(xs.size());

        for(std::size_t index = 0; index < xs.size(); ++index)
        {
            distances[index] = std::sqrt((xs[index] - centreX) * (xs[index] - centreX) +
                (zs[index] - centreZ) * (zs[index] - centreZ));
        }

        const auto within = distances.begin() + static_cast<std::ptrdiff_t>(distances.size() * 8 / 10);
        std::nth_element(distances.begin(), within, distances.end());
        const float radius = *within;
        trunk.radius = radius > 0.0f && radius <= 0.06f * height ? radius : 0.0f;
        return trunk;
    }

    // Foliage wind: a mesh's (or level's) wind and stream, and a Thread Set cell's spans. Every level of a mesh reaches as far as
    // the full-detail one, and has its trunk.
    // H1: `trunk`, when given, is the full-detail geometry's trunk already estimated for this mesh (its levels share it).
    bool InitializeMeshWind(ID3D12Device* device, ResourceUploader& uploader, DescriptorHeap& descriptorHeap,
        const ImportedMesh& geometry, const std::vector<std::uint32_t>& stream, Mesh& mesh,
        const Mesh::WindTrunk* trunk = nullptr)
    {
        const float size = (std::max)({geometry.boundsMax.x - geometry.boundsMin.x, geometry.boundsMax.y - geometry.boundsMin.y,
            geometry.boundsMax.z - geometry.boundsMin.z});
        const float reach = geometry.wind.profile == MeshWindProfile::Thread ? MeshWind::ThreadReach(geometry.threadWindSpans) :
            MeshWind::Reach(geometry.wind, size);
        mesh.SetWind(geometry.wind, reach);
        mesh.SetWindTrunk(trunk ? *trunk : EstimateWindTrunk(geometry));
        mesh.SetThreadWindSpans(geometry.wind.profile == MeshWindProfile::Thread ? geometry.threadWindSpans : std::vector<float>{});
        return stream.empty() || mesh.InitializeWindStream(device, uploader, descriptorHeap, stream.data(), stream.size());
    }
}

std::optional<std::string> FileSceneAssetCatalog::RegisterGeneratedMesh(ImportedMesh geometry, std::string* error,
    const std::vector<float>& widening)
{
    if(m_archiveScene)
    {
        if(error)
        {
            *error = "Archive catalogs take no generated geometry (cooked builds bake it).";
        }

        return std::nullopt;
    }

    if(!m_initialized || !m_device || !m_uploader || !m_descriptorHeap)
    {
        if(error)
        {
            *error = "Generated geometry requires an initialized catalog.";
        }

        return std::nullopt;
    }

    return RegisterPreparedGeneratedMesh(PrepareGeneratedMesh(std::move(geometry), widening, m_vertexLayout), error);
}

FileSceneAssetCatalog::PreparedGeneratedMesh FileSceneAssetCatalog::PrepareGeneratedMesh(ImportedMesh geometry,
    std::vector<float> widening, const VertexLayout& layout)
{
    PreparedGeneratedMesh prepared;
    prepared.geometry = std::move(geometry);
    prepared.widening = std::move(widening);
    const ImportedMesh& mesh = prepared.geometry;
    std::string metadataError;

    if(mesh.vertices.empty() || mesh.indices.empty() || mesh.indices.size() % 3 != 0 ||
        !ValidateMeshMetadata(mesh.metadata, mesh.indices.size(), metadataError))
    {
        prepared.error = "Generated geometry is empty or its metadata is invalid: " + metadataError;
        return prepared;
    }

    for(const std::uint32_t index : mesh.indices)
    {
        if(index >= mesh.vertices.size())
        {
            prepared.error = "Generated geometry has an index out of range.";
            return prepared;
        }
    }

    // FNV-1a over the exact bytes: vertices, indices, and the metadata's ranges and slot names.
    std::uint64_t hash = 14695981039346656037ull;
    const auto mix = [&hash](const void* data, std::size_t size)
    {
        const auto* bytes = static_cast<const unsigned char*>(data);

        for(std::size_t i = 0; i < size; ++i)
        {
            hash = (hash ^ bytes[i]) * 1099511628211ull;
        }
    };
    const auto mixCount = [&](std::uint64_t count) { mix(&count, sizeof(count)); };
    mixCount(mesh.vertices.size());
    mix(mesh.vertices.data(), mesh.vertices.size() * sizeof(Vertex));
    mixCount(mesh.indices.size());
    mix(mesh.indices.data(), mesh.indices.size() * sizeof(std::uint32_t));

    for(const MeshSubmesh& submesh : mesh.metadata.submeshes)
    {
        const std::uint32_t range[3] = {submesh.firstIndex, submesh.indexCount, submesh.materialSlot};
        mix(range, sizeof(range));
        mixCount(submesh.name.size());
        mix(submesh.name.data(), submesh.name.size());
    }

    for(const MeshMaterialSlot& slot : mesh.metadata.materialSlots)
    {
        mixCount(slot.id.size());
        mix(slot.id.data(), slot.id.size());
        mixCount(slot.name.size());
        mix(slot.name.data(), slot.name.size());
    }

    char digits[17] = {};
    static constexpr char hex[] = "0123456789abcdef";

    for(int i = 0; i < 16; ++i)
    {
        digits[i] = hex[(hash >> (60 - 4 * i)) & 0xF];
    }

    prepared.reference = std::string("generated:") + digits;
    // What Mesh::Initialize and InitializeMeshWind would compute from the same geometry.
    prepared.silhouetteEdges = Mesh::CalculateSilhouetteEdges(mesh.vertices.data(), mesh.vertices.size(), layout,
        mesh.indices.data(), mesh.indices.size());

    if(mesh.wind.profile == MeshWindProfile::Thread)
    {
        prepared.windTrunk = EstimateWindTrunk(mesh);
    }

    return prepared;
}

std::optional<std::string> FileSceneAssetCatalog::RegisterPreparedGeneratedMesh(PreparedGeneratedMesh prepared, std::string* error)
{
    const auto fail = [&](const std::string& message) -> std::optional<std::string>
    {
        if(error)
        {
            *error = message;
        }

        return std::nullopt;
    };

    if(m_archiveScene)
    {
        return fail("Archive catalogs take no generated geometry (cooked builds bake it).");
    }

    if(!m_initialized || !m_device || !m_uploader || !m_descriptorHeap)
    {
        return fail("Generated geometry requires an initialized catalog.");
    }

    if(prepared.reference.empty())
    {
        return fail(prepared.error);
    }

    ImportedMesh& geometry = prepared.geometry;
    const std::vector<float>& widening = prepared.widening;
    std::string metadataError;
    std::string reference = std::move(prepared.reference);

    if(const auto found = m_generatedMeshes.find(reference); found != m_generatedMeshes.end())
    {
        const ImportedMesh& existing = found->second->geometry;

        // Same hash, different content: refuse rather than alias another cell's mesh.
        if(existing.vertices.size() != geometry.vertices.size() || existing.indices != geometry.indices ||
            existing.metadata != geometry.metadata ||
            std::memcmp(existing.vertices.data(), geometry.vertices.data(), geometry.vertices.size() * sizeof(Vertex)) != 0)
        {
            return fail("Generated geometry hash collision: " + reference);
        }

        return reference;
    }

    auto generated = std::make_unique<GeneratedMesh>();

    if(!generated->mesh.Initialize(m_device, *m_uploader, *m_descriptorHeap, geometry.vertices.data(), geometry.vertices.size(),
           m_vertexLayout, geometry.indices.data(), geometry.indices.size(), &prepared.silhouetteEdges))
    {
        return fail("Generated geometry upload failed.");
    }

    if(!generated->mesh.SetMetadata(geometry.metadata, metadataError))
    {
        generated->mesh.Shutdown();
        return fail("Generated geometry metadata was refused: " + metadataError);
    }

    // Without it the cell still draws, at its true width and without view culling.
    if(!widening.empty() && !generated->mesh.InitializeThreadWidening(m_device, *m_uploader, *m_descriptorHeap, widening.data(),
           widening.size()))
    {
        Log::Warning("A generated mesh has no minimum-width buffer (" + std::to_string(widening.size()) + " values for " +
            std::to_string(geometry.vertices.size()) + " vertices).");
    }

    // Foliage wind: a Thread Set cell whose threads move in the wind. Without it the cell still draws, still.
    if(geometry.wind.profile == MeshWindProfile::Thread && !InitializeMeshWind(m_device, *m_uploader, *m_descriptorHeap, geometry,
           geometry.windStream, generated->mesh, &prepared.windTrunk))
    {
        generated->mesh.SetWind({}, 0.0f);
        Log::Warning("A Thread Set cell's wind could not be uploaded; it stands still.");
    }

    generated->geometry = std::move(geometry);
    generated->geometry.boundsMin = generated->mesh.GetBounds().min;
    generated->geometry.boundsMax = generated->mesh.GetBounds().max;
    m_generatedMeshes.emplace(reference, std::move(generated));
    return reference;
}

const Mesh* FileSceneAssetCatalog::FindBuiltinMesh(std::string_view reference) const noexcept
{
    if(IsGeneratedMeshReference(reference))
    {
        if(const auto found = m_generatedMeshes.find(reference); found != m_generatedMeshes.end())
        {
            return &found->second->mesh;
        }

        // UV tiling per object: a derived copy shares the generated reference form.
        const auto derived = m_derivedMeshes.find(reference);
        return derived != m_derivedMeshes.end() ? &derived->second.asset->mesh : nullptr;
    }

    if (reference == "builtin:sphere")
    {
        return &m_sphereMesh;
    }

    if (reference == "builtin:plane")
    {
        return &m_planeMesh;
    }

    return reference == "builtin:triangle" ? &m_triangleMesh : nullptr;
}

Mesh* FileSceneAssetCatalog::ResolveMesh(std::string_view reference)
{
    if(m_archiveScene) { m_meshError = "Archive geometry requires the explicit cooked preparation worker; no loose fallback."; return nullptr; }
    m_meshError.clear();
    const auto fail = [&](const std::string& message) -> Mesh*
    {
        m_meshError = message;
        return nullptr;
    };

    if(!m_initialized || !m_device || !m_uploader || !m_descriptorHeap)
    {
        return fail("Mesh resolution requires an initialized catalog.");
    }

    if (ClassifyMeshReference(reference) == MeshReferenceKind::Builtin)
    {
        return const_cast<Mesh*>(FindBuiltinMesh(reference));
    }

    SceneSwitchTiming::Measure validationTiming(SceneSwitchTiming::Stage::MeshValidation);

    if(!m_registry)
    {
        return fail("Project mesh resolution requires the live project registry.");
    }

    try
    {
        const auto id = AssetID::ParseReference(reference);

        if(!id)
        {
            return fail("Mesh reference must be a canonical asset:<uuid> reference.");
        }

        const auto* record = m_registry->Find(*id);

        if(!record || record->type != AssetType::Mesh)
        {
            return fail("Mesh reference is not registered as a Mesh asset.");
        }

        const ProjectPaths paths(m_projectRoot);
        const auto resolved = ProjectAssetResolver::Resolve(paths, *m_registry, *id);

        if(resolved.status != AssetAvailability::Available)
        {
            switch(resolved.status)
            {
            case AssetAvailability::Missing:
                return fail("Registered mesh file is missing.");
            case AssetAvailability::Unreadable:
                return fail("Registered mesh path is inaccessible.");
            case AssetAvailability::InvalidPath:
                return fail("Registered mesh path is invalid or escapes the project's Meshes directory.");
            default:
                return fail("Mesh asset is no longer registered.");
            }
        }

        if(_wcsicmp(resolved.resolvedPath.extension().c_str(), L".fbx") != 0)
        {
            return fail("Registered mesh source must have the .fbx extension.");
        }

        // Pin source bytes while hashing and importing. The checked uploader is
        // synchronous, so an unpublished candidate can be destroyed on failure.
        struct SourceLock
        {
            HANDLE handle = INVALID_HANDLE_VALUE;
            ~SourceLock()
            {
                if(handle != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(handle);
                }
            }
        };

        SourceLock source;
        source.handle = CreateFileW(resolved.resolvedPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);

        if(source.handle == INVALID_HANDLE_VALUE)
        {
            return fail("Cannot lock mesh source for reading (Windows error " +
                std::to_string(GetLastError()) + ").");
        }

        MaterialThumbnailValidation validation;
        const auto digest = validation.Digest(resolved.resolvedPath);

        if(SceneSwitchTiming::active)
        {
            ++SceneSwitchTiming::active->fullDigests;
        }

        const auto projectIdentity = std::filesystem::canonical(paths.GetRoot());
        const MeshCacheKey key{projectIdentity, id->ToString(), digest, kMeshImportRevision,
            MeshUVOrientation::FlipV, MeshPreparationSourceKind::FBX, record->meshImportUnits};
        const auto cached = m_projectMeshes.find(key);
        validationTiming.Stop();

        if(cached != m_projectMeshes.end())
        {
            if(SceneSwitchTiming::active)
            {
                ++SceneSwitchTiming::active->meshCacheHits;
            }

            return &cached->second->mesh;
        }

        for(const auto& [existingKey, asset] : m_projectMeshes)
        {
            if(std::get<0>(existingKey) == projectIdentity && std::get<1>(existingKey) == id->ToString())
            {
                return fail("Registered mesh source changed; reload the scene to use the new geometry.");
            }
        }

        auto asset = std::make_unique<MeshAsset>();

        if(m_meshCPUCache)
        {
            asset->geometry = m_meshCPUCache->FindVerified(key);

            if(SceneSwitchTiming::active)
            {
                if(asset->geometry)
                {
                    ++SceneSwitchTiming::active->cpuMeshCacheHits;
                }
                else
                {
                    ++SceneSwitchTiming::active->cpuMeshCacheMisses;
                }
            }
        }

        if(!asset->geometry)
        {
            auto imported = SceneSwitchTiming::MeasureCall(SceneSwitchTiming::Stage::MeshImport, [&]()
            {
                return ModelImporter::LoadFlattened(resolved.resolvedPath, MeshUVOrientation::FlipV,
                    (std::numeric_limits<size_t>::max)(), record->meshImportUnits);
            });

            if(SceneSwitchTiming::active)
            {
                ++SceneSwitchTiming::active->imports;
            }

            // Fresh hasher: equal size/timestamps must not conceal changed bytes.
            MaterialThumbnailValidation verification;
            const auto verifiedDigest = SceneSwitchTiming::MeasureCall(SceneSwitchTiming::Stage::MeshValidation, [&]()
            {
                return verification.Digest(resolved.resolvedPath);
            });

            if(SceneSwitchTiming::active)
            {
                ++SceneSwitchTiming::active->fullDigests;
            }

            if(verifiedDigest != digest)
            {
                return fail("Mesh source changed during import; retry.");
            }

            // LoadFlattened validates metadata, indices and bounds before returning.
            // The verified CPU output is reusable even if later GPU initialization fails.
            asset->geometry = m_meshCPUCache ? m_meshCPUCache->StoreVerified(key, std::move(imported)) :
                std::make_shared<const ImportedMesh>(std::move(imported));
        }

        return CreateProjectMesh(key, std::move(asset->geometry));
    }
    catch(const std::exception& error)
    {
        return fail("Project mesh " + std::string(reference) + " resolution failed: " + error.what());
    }
}

FileSceneAssetCatalog::MeshAsset::~MeshAsset()
{
    // Published resources require explicit checked catalog Shutdown. Unexpected
    // owner destruction must not release resources still referenced by GPU work.
    if(!published)
    {
        mesh.Shutdown();
    }
}

const ImportedMesh* FileSceneAssetCatalog::GetMeshGeometry(const Mesh& mesh) const noexcept
{
    if(m_initialized && &mesh == &m_sphereMesh)
    {
        return &m_sphereGeometry;
    }

    if(m_initialized && &mesh == &m_triangleMesh)
    {
        return &m_triangleGeometry;
    }

    if(m_initialized && &mesh == &m_planeMesh)
    {
        return &m_planeGeometry;
    }

    for(const auto& [reference, generated] : m_generatedMeshes)
    {
        if(&generated->mesh == &mesh)
        {
            return &generated->geometry;
        }
    }

    if(const auto derived = m_derivedByMesh.find(&mesh); derived != m_derivedByMesh.end())
    {
        const auto found = m_derivedMeshes.find(derived->second);
        return found != m_derivedMeshes.end() ? found->second.asset->geometry.get() : nullptr;
    }

    for(const auto& [key, asset] : m_projectMeshes)
    {
        if(&asset->mesh == &mesh)
        {
            return asset->geometry.get();
        }
    }

    return nullptr;
}

std::shared_ptr<const ImportedMesh> FileSceneAssetCatalog::ShareMeshGeometry(std::string_view reference) const
{
    if(!m_initialized)
    {
        return nullptr;
    }

    if(ClassifyMeshReference(reference) == MeshReferenceKind::Builtin)
    {
        // A derived copy (UV tiling per object) already holds its geometry shared.
        if(const auto derived = m_derivedMeshes.find(reference); derived != m_derivedMeshes.end())
        {
            return derived->second.asset->geometry;
        }

        if(const auto shared = m_sharedBuiltinGeometry.find(reference); shared != m_sharedBuiltinGeometry.end())
        {
            return shared->second;
        }

        const Mesh* builtin = FindBuiltinMesh(reference);
        const ImportedMesh* geometry = builtin ? GetMeshGeometry(*builtin) : nullptr;
        return geometry ? m_sharedBuiltinGeometry.emplace(std::string(reference), std::make_shared<const ImportedMesh>(*geometry)).first->second :
            nullptr;
    }

    const auto id = AssetID::ParseReference(reference);

    if(!id)
    {
        return nullptr;
    }

    const std::string assetID = id->ToString();

    for(const auto& [key, asset] : m_projectMeshes)
    {
        if(std::get<1>(key) == assetID && asset->geometry)
        {
            return asset->geometry;
        }
    }

    return nullptr;
}

void FileSceneAssetCatalog::SetProjectAssets(
    const ProjectPaths& paths,
    const ProjectAssetRegistry& registry)
{
    m_archiveScene.reset();
    m_projectRoot = paths.GetRoot();
    m_registry = &registry;
}

FileSceneAssetCatalog::MaterialVersion::~MaterialVersion()
{
    // Only unpublished uploads may be cleaned by unwinding. Published resources require
    // checked scene teardown; unexpected owner destruction must not free in-flight assets.
    if(!published)
    {
        ReleaseTextures();
    }
}

void FileSceneAssetCatalog::MaterialVersion::ReleaseTextures()
{
    for(auto& [key, texture] : textures)
    {
        texture.Shutdown();
    }
}

Material* FileSceneAssetCatalog::ResolveMaterial(std::string_view reference)
{
    return ResolveMaterialVersion(reference, false);
}

Material* FileSceneAssetCatalog::ResolveFreshMaterial(std::string_view reference)
{
    return ResolveMaterialVersion(reference, true);
}

Material* FileSceneAssetCatalog::ResolveMaterialVersion(std::string_view reference, bool fresh)
{
    m_materialError.clear();

    const auto fail = [&](const std::string& message) -> Material*
    {
        m_materialError = message;
        return nullptr;
    };

    if(!m_initialized)
    {
        return fail("Material resolution requires an initialized catalog.");
    }

    if(reference == "builtin:default")
    {
        return &m_defaultMaterial;
    }

    if(m_archiveScene)
    {
        auto* material = FindRetainedMaterial(reference);
        if(material) return material;
        if(m_archiveStreaming && !fresh) return ResolveArchiveMaterial(reference);
        return fail("Packaged material is not admitted; no loose-file fallback.");
    }
    if(!m_registry)
    {
        return fail("Project material resolution requires the live project registry.");
    }

    try
    {
        const auto id = AssetID::ParseReference(reference);

        if(!id)
        {
            return fail("Material reference must be a canonical asset:<uuid> reference.");
        }

        const auto* record = m_registry->Find(*id);

        if(!record || record->type != AssetType::Material)
        {
            return fail("Material reference is not registered as a Material asset.");
        }

        if(!fresh && IsRecentReference(reference))
        {
            const auto loaded = m_projectMaterials.find(MaterialCacheKey{CanonicalProjectRoot(), id->ToString()});

            if(loaded != m_projectMaterials.end())
            {
                return &loaded->second;
            }
        }

        const ProjectPaths paths(m_projectRoot);
        const auto resolved = ProjectAssetResolver::Resolve(paths, *m_registry, *id);

        if(resolved.status != AssetAvailability::Available)
        {
            switch(resolved.status)
            {
            case AssetAvailability::Missing:
                return fail("Registered material file is missing.");
            case AssetAvailability::Unreadable:
                return fail("Registered material path is inaccessible.");
            case AssetAvailability::InvalidPath:
                return fail("Registered material path is invalid or escapes the project's Materials directory.");
            default:
                return fail("Material asset is no longer registered.");
            }
        }

        // The pass's canonical root when a validation pass is open (one resolution per pass), else resolved now.
        const MaterialCacheKey key{CanonicalProjectRoot(), id->ToString()};
        const auto cached = m_projectMaterials.find(key);

        if(!fresh && cached != m_projectMaterials.end())
        {
            RememberReference(reference);
            return &cached->second;
        }

        if(fresh && m_materialVersions.size() >= kMaterialVersionCapacity)
        {
            return fail("Fresh material-version capacity reached; save/reload the scene before assigning more versions.");
        }

        auto version = fresh ? std::make_unique<MaterialVersion>() : nullptr;
        MaterialAssetData data;
        std::string error;
        const auto modified = std::filesystem::last_write_time(resolved.resolvedPath);
        const auto size = std::filesystem::file_size(resolved.resolvedPath);

        // C9 (W-20b): a level's materials were usually read and parsed on a worker already (WarmLevelAssets).
        if(!MaterialAssetSerializer::TakePreloaded(resolved.resolvedPath, modified, size, data) &&
            !MaterialAssetSerializer::LoadFromFile(resolved.resolvedPath, data, &error))
        {
            return fail("Failed to load material " + std::string(reference) + ": " + error);
        }

        Material material{};
        material.pipeline = &m_pipeline;
        material.texture = &m_whiteTexture;
        MaterialParameterPropagation::Apply(material, data);

        const auto attach = [&](
            const std::optional<std::string>& textureReference,
            ProjectTextureInterpretation interpretation,
            Texture*& destination)
        {
            if(!textureReference)
            {
                return true;
            }

            if(m_textureStreamingEnabled && !fresh)
            {
                const auto textureID = AssetID::ParseReference(*textureReference);
                const auto* textureRecord = textureID ? m_registry->Find(*textureID) : nullptr;
                const auto resolution = textureID ? ProjectAssetResolver::Resolve(paths, *m_registry, *textureID) : AssetResolution{};

                if(!textureRecord || textureRecord->type != AssetType::Texture ||
                    resolution.status != AssetAvailability::Available)
                {
                    m_materialError = "Material texture reference is invalid, missing, inaccessible, or unsafe: " +
                        *textureReference;
                    return false;
                }

                // Keep white base color / absent optional maps. The authored references
                // remain in MaterialAssetData, independent of these runtime bindings.
                return true;
            }

            Texture* texture = nullptr;

            if(version)
            {
                const auto textureID = AssetID::ParseReference(*textureReference);
                const auto* textureRecord = textureID ? m_registry->Find(*textureID) : nullptr;
                const auto resolution = textureID ? ProjectAssetResolver::Resolve(paths, *m_registry, *textureID) : AssetResolution{};

                if(!textureRecord || textureRecord->type != AssetType::Texture || resolution.status != AssetAvailability::Available)
                {
                    error = "Fresh material texture is invalid, missing, inaccessible, or unsafe.";
                }
                else
                {
                    const auto textureKey = std::pair{textureID->ToString(), interpretation};
                    auto [entry, inserted] = version->textures.try_emplace(textureKey);

                    if(!inserted)
                    {
                        texture = &entry->second;
                    }
                    else
                    {
                        const auto evidence = InspectTextureSource(resolution.resolvedPath, interpretation);
                        const auto textureSize = std::filesystem::file_size(resolution.resolvedPath);
                        const auto textureTime = std::filesystem::last_write_time(resolution.resolvedPath);

                        const ProjectTextureImportContext import{m_projectRoot};
                        const bool loaded = LoadProjectTexture(m_device, *m_uploader, *m_descriptorHeap,
                            resolution.resolvedPath, interpretation, entry->second, &error, &import);

                        if(loaded && textureSize == std::filesystem::file_size(resolution.resolvedPath) &&
                           textureTime == std::filesystem::last_write_time(resolution.resolvedPath) &&
                           evidence == InspectTextureSource(resolution.resolvedPath, interpretation))
                        {
                            version->textureSources.emplace(textureKey, evidence);
                            texture = &entry->second;
                        }
                        else if(loaded)
                        {
                            error = "Texture changed during fresh material loading; retry.";
                        }
                    }
                }
            }
            else
            {
                texture = ResolveTexture(*textureReference, interpretation, paths, *m_registry, &error);
            }

            if(!texture)
            {
                m_materialError = "Material " + std::string(reference) + " texture " + *textureReference + ": " + error;
                return false;
            }

            destination = texture;
            return true;
        };

        if(!attach(data.baseColorTexture, MaterialTextureInterpretations::BaseColor, material.texture) ||
           !attach(data.normalTexture, MaterialTextureInterpretations::Normal, material.normalTexture) ||
           !attach(data.roughnessTexture, ProjectTextureInterpretation::ScalarData, material.roughnessTexture) ||
           !attach(data.metallicTexture, ProjectTextureInterpretation::ScalarData, material.metallicTexture))
        {
            return nullptr;
        }

        if(!attach(data.armTexture, MaterialTextureInterpretations::Arm, material.armTexture) ||
           !attach(data.aoTexture, ProjectTextureInterpretation::ScalarData, material.aoTexture) ||
           !attach(data.heightTexture, ProjectTextureInterpretation::ScalarData, material.heightTexture) ||
           !attach(MaterialOpacityTexture(data), ProjectTextureInterpretation::Opacity, material.opacityTexture) ||
           !attach(data.emissionTexture, MaterialTextureInterpretations::Emission, material.emissionTexture) ||
           !attach(data.subsurfaceTexture, ProjectTextureInterpretation::SRGBColor, material.subsurfaceTexture))
        {
            return nullptr;
        }

        if(!attach(data.layersTexture, ProjectTextureInterpretation::PackedData, material.layersTexture) ||
           !attach(data.specularTexture, ProjectTextureInterpretation::SRGBColorAlpha, material.specularTexture) ||
           !attach(data.anisotropyTexture, ProjectTextureInterpretation::PackedData, material.anisotropyTexture))
        {
            return nullptr;
        }

        if(fresh)
        {
            if(modified != std::filesystem::last_write_time(resolved.resolvedPath) ||
               size != std::filesystem::file_size(resolved.resolvedPath))
            {
                return fail("Material changed during fresh loading; retry.");
            }

            version->source = data;
            version->projectIdentity = key.first;
            version->assetID = *id;
            version->material = material;

            auto* result = &version->material;
            m_materialVersions.push_back(std::move(version));
            m_materialVersions.back()->published = true;
            return result;
        }

        // Streaming catalogs publish stable material identity with valid fallbacks.
        m_materialSources.insert_or_assign(key, data);
        auto* result = &m_projectMaterials.emplace(key, material).first->second;

        if(m_textureStreamingEnabled)
        {
            m_materialBindingRevisions.try_emplace(key, 1);
            QueueMaterialTextures(key, data);
        }

        return result;
    }
    catch(const std::exception& exception)
    {
        return fail("Project material resolution failed: " + std::string(exception.what()));
    }
}

Material* FileSceneAssetCatalog::ResolveArchiveMaterial(std::string_view reference)
{
    try
    {
        const auto id = AssetID::ParseReference(reference);

        if(!id)
        {
            throw std::runtime_error("the reference is not canonical.");
        }

        const CookedMeshSource::ArchiveProvider& provider = *m_archiveScene->provider;
        const CookedSurface::Material cooked = CookedSurface::DecodeMaterial(provider.ReadEntry(*id, EngineAssetPak::Type::Material,
            CookedSurface::Version, CookedSurface::MaterialLimit));

        if(cooked.id != *id)
        {
            throw std::runtime_error("the entry holds another material.");
        }

        Material material{};
        material.pipeline = &m_pipeline;
        material.texture = &m_whiteTexture;
        MaterialParameterPropagation::Apply(material, cooked.parameters);
        std::string digest = CookedSurface::Identity(provider, *id);

        // Its textures stream in as a loose project's do.
        const MaterialCacheKey key{std::filesystem::path{}, id->ToString()};
        m_materialSources.insert_or_assign(key, cooked.parameters);
        m_admittedMaterialDigests.insert_or_assign(key.second, std::move(digest));
        Material* result = &m_projectMaterials.emplace(key, material).first->second;
        m_materialBindingRevisions.try_emplace(key, 1);
        QueueMaterialTextures(key, cooked.parameters);
        return result;
    }
    catch(const std::exception& exception)
    {
        m_materialError = "Packaged material " + std::string(reference) + ": " + exception.what();
        return nullptr;
    }
}

bool FileSceneAssetCatalog::OwnsMaterial(const Material& material) const noexcept
{
    if(!m_initialized)
    {
        return false;
    }

    if(&material == &m_defaultMaterial)
    {
        return true;
    }

    for(const auto& [key, owned] : m_projectMaterials)
    {
        if(&owned == &material)
        {
            return true;
        }
    }

    for(const auto& version : m_materialVersions)
    {
        if(&version->material == &material)
        {
            return true;
        }
    }

    return false;
}

std::vector<Material*> FileSceneAssetCatalog::GetMaterials()
{
    if (!m_initialized)
    {
        return {};
    }

    std::vector<Material*> materials{&m_defaultMaterial};
    materials.reserve(1 + m_projectMaterials.size() + m_materialVersions.size());

    for(auto& [key, material] : m_projectMaterials)
    {
        materials.push_back(&material);
    }

    for(const auto& version : m_materialVersions)
    {
        materials.push_back(&version->material);
    }

    return materials;
}

bool FileSceneAssetCatalog::Initialize(
    ID3D12Device* device,
    ResourceUploader& uploader,
    DescriptorHeap& descriptorHeap,
    const Shader* vertexShader,
    const Shader* pixelShader)
{
    if (m_initialized)
    {
        return false;
    }

    if (!device || !vertexShader || !pixelShader)
    {
        return false;
    }

    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);

    // Clear any resources left by an earlier failed initialization.
    // The caller must ensure no GPU work references those resources.
    Shutdown();

    m_vertexLayout = CreateVertexLayout();

    PipelineDescription description{};

    description.vertexShader = vertexShader;
    description.pixelShader = pixelShader;
    const VertexLayout gpuLayout = CreatePackedVertexLayout();
    description.vertexLayout = &gpuLayout;
    description.sampler = MaterialSamplerDescription();

    description.renderTargets.count = GBuffer::RenderTargetCount();
    description.renderTargets.formats[0] =
        GBuffer::MaterialFormat;
    description.renderTargets.formats[1] =
        DXGI_FORMAT_R16G16B16A16_FLOAT;
    description.renderTargets.formats[2] =
        DXGI_FORMAT_R16G16B16A16_FLOAT;
    description.renderTargets.formats[3] =
        DXGI_FORMAT_R16G16B16A16_FLOAT;
    description.renderTargets.formats[4] =
        GBuffer::IdentityFormat;
    description.renderTargets.formats[5] = GBuffer::MipFootprintFormat; // Phase E (count 6 while mip streaming is on).

    // MaterialConstants: the vertex shader reads the material's UV transform through them too (Triangle.hlsl VSMain).
    description.rootParameters.push_back({
        RootParameterType::Constants,
        0,
        11,
        D3D12_SHADER_VISIBILITY_ALL
    });

    description.rootParameters.push_back({
        RootParameterType::ConstantBuffer,
        1,
        0,
        D3D12_SHADER_VISIBILITY_ALL
    });

    // ObjectConstants: the pixel shader reads the model matrix too (Triangle.hlsl's primary surface lift scale).
    description.rootParameters.push_back({
        RootParameterType::ConstantBuffer,
        2,
        0,
        D3D12_SHADER_VISIBILITY_ALL
    });

    description.depthEnabled = true;
    description.mirroredWindingVariant = true;
    description.depthFormat = DXGI_FORMAT_D32_FLOAT;

    if (!m_pipeline.Initialize(device, description))
    {
        Shutdown();
        return false;
    }

    SphereGeometry sphere =
        SphereGenerator::Generate(1.0f, 32, 64);

    TangentGenerator::GenerateTangents(
        sphere.vertices,
        sphere.indices);

    if (!m_sphereMesh.Initialize(
            device,
            uploader,
            descriptorHeap,
            sphere.vertices.data(),
            sphere.vertices.size(),
            m_vertexLayout,
            sphere.indices.data(),
            sphere.indices.size()))
    {
        Shutdown();
        return false;
    }

    // Opaque white base texture. The material's baseColor
    // controls the final tint.
    m_sphereGeometry.vertices = std::move(sphere.vertices);
    m_sphereGeometry.indices = std::move(sphere.indices);
    m_sphereGeometry.boundsMin = m_sphereMesh.GetBounds().min;
    m_sphereGeometry.boundsMax = m_sphereMesh.GetBounds().max;
    m_sphereGeometry.metadata = m_sphereMesh.GetMetadata();
    // Close-range displacement: the built-in shapes can be displaced too (the catalog owns their geometry).
    m_sphereGeometry.displacementAdjacency = BuildMeshDisplacementAdjacency(m_sphereGeometry.vertices, m_sphereGeometry.indices);
    SetDisplacementSource(m_sphereMesh, m_sphereGeometry, {});

    // 4x4 right triangle in the XZ plane facing +Y.
    m_triangleGeometry.vertices.resize(3);
    const float corners[3][2] = {{-2.0f, -2.0f}, {-2.0f, 2.0f}, {2.0f, -2.0f}};

    for (std::size_t index = 0; index < 3; ++index)
    {
        auto& vertex = m_triangleGeometry.vertices[index];
        vertex.position[0] = corners[index][0];
        vertex.position[2] = corners[index][1];
        vertex.normal[1] = 1.0f;
        vertex.uv[0] = (corners[index][0] + 2.0f) * 0.25f;
        vertex.uv[1] = (corners[index][1] + 2.0f) * 0.25f;
        vertex.tangent[0] = 1.0f;
        vertex.tangent[3] = 1.0f;
    }

    m_triangleGeometry.indices = {0, 1, 2};

    if (!m_triangleMesh.Initialize(device, uploader, descriptorHeap, m_triangleGeometry.vertices.data(),
            m_triangleGeometry.vertices.size(), m_vertexLayout, m_triangleGeometry.indices.data(),
            m_triangleGeometry.indices.size()))
    {
        Shutdown();
        return false;
    }

    m_triangleGeometry.boundsMin = m_triangleMesh.GetBounds().min;
    m_triangleGeometry.boundsMax = m_triangleMesh.GetBounds().max;
    m_triangleGeometry.metadata = m_triangleMesh.GetMetadata();

    // ECS phase 9 (9h-6): builtin:plane, the former procedural demos' 2 x 2 floor and mirror quad (x and z in -1..1 at y = 0,
    // facing +Y, UV (x, z) -> 0..1), used by the built-in scenes. Registered meshes are FBX only, so the plane is built in.
    const float planeCorners[4][2] = {{-1.0f, -1.0f}, {-1.0f, 1.0f}, {1.0f, 1.0f}, {1.0f, -1.0f}};
    m_planeGeometry.vertices.resize(4);

    for (std::size_t index = 0; index < 4; ++index)
    {
        auto& vertex = m_planeGeometry.vertices[index];
        vertex.position[0] = planeCorners[index][0];
        vertex.position[2] = planeCorners[index][1];
        vertex.normal[1] = 1.0f;
        vertex.uv[0] = (planeCorners[index][0] + 1.0f) * 0.5f;
        vertex.uv[1] = (planeCorners[index][1] + 1.0f) * 0.5f;
    }

    m_planeGeometry.indices = {0, 1, 2, 0, 2, 3};
    TangentGenerator::GenerateTangents(m_planeGeometry.vertices, m_planeGeometry.indices);

    if (!m_planeMesh.Initialize(device, uploader, descriptorHeap, m_planeGeometry.vertices.data(),
            m_planeGeometry.vertices.size(), m_vertexLayout, m_planeGeometry.indices.data(),
            m_planeGeometry.indices.size()))
    {
        Shutdown();
        return false;
    }

    m_planeGeometry.boundsMin = m_planeMesh.GetBounds().min;
    m_planeGeometry.boundsMax = m_planeMesh.GetBounds().max;
    m_planeGeometry.metadata = m_planeMesh.GetMetadata();
    m_planeGeometry.displacementAdjacency = BuildMeshDisplacementAdjacency(m_planeGeometry.vertices, m_planeGeometry.indices);
    SetDisplacementSource(m_planeMesh, m_planeGeometry, {});

    constexpr unsigned char whitePixel[4] = {
        255, 255, 255, 255
    };

    if (!m_whiteTexture.Initialize(
            device,
            whitePixel,
            1,
            1,
            DXGI_FORMAT_R8G8B8A8_UNORM,
            4))
    {
        Shutdown();
        return false;
    }

    if (!uploader.UploadTexture(
        m_whiteTexture.GetResource(),
        m_whiteTexture.GetInitialData(),
        m_whiteTexture.GetInitialDataSize()))
    {
        Shutdown();
        return false;
    }

    if (!m_whiteTexture.CreateSRV(
            device,
            descriptorHeap))
    {
        Shutdown();
        return false;
    }

    m_defaultMaterial = Material{};
    m_defaultMaterial.pipeline = &m_pipeline;
    m_defaultMaterial.texture = &m_whiteTexture;

    m_defaultMaterial.baseColor[0] = 0.8f;
    m_defaultMaterial.baseColor[1] = 0.8f;
    m_defaultMaterial.baseColor[2] = 0.8f;

    m_defaultMaterial.roughness = 0.5f;
    m_defaultMaterial.ior = 1.5f;

    // Publish assets only after all initialization succeeds.
    m_device = device;
    m_uploader = &uploader;
    m_descriptorHeap = &descriptorHeap;
    static std::atomic<std::uint64_t> nextIdentity{1};
    m_catalogIdentity = nextIdentity.fetch_add(1);
    m_initialized = true;
    return true;
}

void FileSceneAssetCatalog::Shutdown()
{
    ShutdownWarmCache();

    // S0.8B: copies not yet recorded must not outlive their destinations. Recorded ones were drained with the scene's
    // resources (Renderer::ReleaseSceneResources) before any catalog shutdown that follows activation.
    if(m_geometryRenderer)
    {
        for(const auto& [key, asset] : m_projectMeshes)
        {
            if(asset->uploadTicket)
            {
                m_geometryRenderer->CancelGeometryUpload(asset->uploadTicket);
            }
        }

        m_geometryRenderer = nullptr;
    }

    CancelTextureStreaming();
    m_mipStreaming.clear(); // Phase E (its jobs were cancelled above).
    m_mipCounters = {};
    m_streamingTextures.clear();
    m_materialBindingRevisions.clear();
    m_streamingStatistics = {};
    m_streamingActivated = {};
    m_streamingReported = false;

    CancelSavedMaterialRevision();
    m_initialized = false;
    m_catalogIdentity = 0;

    // Renderer must have drained/discarded commands and released BLAS/TLAS first.
    for(auto& [key, asset] : m_projectMeshes)
    {
        asset->mesh.Shutdown();
    }

    m_heldSources.clear();
    m_projectMeshes.clear();
    m_cookedMetadata.clear();
    m_meshCPUCache = nullptr;
    m_meshError.clear();

    m_defaultMaterial = Material{};
    m_projectMaterials.clear();
    m_admittedMaterialDigests.clear();
    m_materialSources.clear();

    // Same checked GPU completion precondition as every other scene-owned descriptor.
    for(auto& version : m_materialVersions)
    {
        version->ReleaseTextures();
    }

    m_materialVersions.clear();
    m_decalTextureLoads.clear();
    m_decalMipTextures.clear();
    m_liveTextures.clear();
    m_registry = nullptr;
    m_archiveScene.reset();
    m_projectRoot.clear();
    m_materialError.clear();

    // Same precondition as built-in assets: Renderer has released the scene after
    // checked GPU completion. Texture::Shutdown immediately returns descriptors.
    for(auto& [key, texture] : m_projectTextures)
    {
        texture.Shutdown();
    }

    m_projectTextures.clear();
    m_projectTextureSources.clear();
    m_device = nullptr;
    m_uploader = nullptr;
    m_descriptorHeap = nullptr;

    m_whiteTexture.Shutdown();
    m_sphereMesh.Shutdown();
    m_sphereGeometry = ImportedMesh{};
    m_triangleMesh.Shutdown();
    m_triangleGeometry = ImportedMesh{};
    m_planeMesh.Shutdown();
    m_planeGeometry = ImportedMesh{};

    for(auto& [reference, generated] : m_generatedMeshes)
    {
        generated->mesh.Shutdown();
    }

    m_generatedMeshes.clear();

    for(auto& [reference, derived] : m_derivedMeshes)
    {
        derived.asset->mesh.Shutdown();
        derived.asset->published = false;
    }

    m_derivedMeshes.clear();
    m_derivedByMesh.clear();
    m_sharedBuiltinGeometry.clear();
    m_pipeline.Shutdown();

    m_vertexLayout = VertexLayout{};
}

Texture* FileSceneAssetCatalog::ResolveTexture(
    std::string_view reference,
    ProjectTextureInterpretation interpretation,
    const ProjectPaths& paths,
    const ProjectAssetRegistry& registry,
    std::string* errorMessage)
{
    const auto fail = [&](const std::string& message) -> Texture*
    {
        if(errorMessage)
        {
            *errorMessage = message;
        }

        return nullptr;
    };

    if(m_archiveScene) return fail("Packaged texture admission is deferred; no loose texture fallback.");

    if(errorMessage)
    {
        errorMessage->clear();
    }

    if(!m_initialized || !m_device || !m_uploader || !m_descriptorHeap)
    {
        return fail("Texture loading requires an initialized file-scene asset catalog.");
    }

    // Preserve interpretation rejection before reference/registry validation.
    switch(interpretation)
    {
    case ProjectTextureInterpretation::SRGBColor:
    case ProjectTextureInterpretation::LinearData:
    case ProjectTextureInterpretation::NormalMap:
    case ProjectTextureInterpretation::Opacity:
    case ProjectTextureInterpretation::ScalarData:
    case ProjectTextureInterpretation::PackedData:
    case ProjectTextureInterpretation::SRGBColorAlpha:
        break;
    default:
        return fail("Unsupported project texture sampling interpretation.");
    }

    const auto id = AssetID::ParseReference(reference);

    if(!id)
    {
        return fail("Texture reference must be a canonical asset:<uuid> reference.");
    }

    const auto* record = registry.Find(*id);

    if(!record || record->type != AssetType::Texture)
    {
        return fail("Texture reference is not registered as a Texture asset.");
    }

    const auto resolved = ProjectAssetResolver::Resolve(paths, registry, *id);

    if(resolved.status != AssetAvailability::Available)
    {
        switch(resolved.status)
        {
        case AssetAvailability::Missing:
            return fail("Registered texture file is missing.");
        case AssetAvailability::Unreadable:
            return fail("Registered texture path is inaccessible.");
        case AssetAvailability::InvalidPath:
            return fail("Registered texture path is invalid or escapes the project's Textures directory.");
        default:
            return fail("Texture asset is no longer registered.");
        }
    }

    Texture texture;

    try
    {
        std::error_code pathError;
        const auto root = std::filesystem::canonical(paths.GetRoot(), pathError);

        if(pathError)
        {
            return fail("Cannot resolve the texture's project root: " + pathError.message());
        }

        // Revalidate registry type and containment even on cache hits. Renames retain
        // the cached resource; other projects cannot alias it through a reused UUID.
        const TextureCacheKey key{root, id->ToString(), interpretation};
        const auto cached = m_projectTextures.find(key);

        if(cached != m_projectTextures.end())
        {
            return &cached->second;
        }

        const auto evidence = InspectTextureSource(resolved.resolvedPath, interpretation);

        const ProjectTextureImportContext import{root};
        if(!LoadProjectTexture(m_device, *m_uploader, *m_descriptorHeap,
                resolved.resolvedPath, interpretation, texture, errorMessage, &import))
        {
            texture.Shutdown();
            return nullptr;
        }

        if(evidence != InspectTextureSource(resolved.resolvedPath, interpretation))
        {
            texture.Shutdown();
            return fail("Texture changed during upload; retry.");
        }

        m_projectTextureSources.insert_or_assign(key, evidence);

        // Upload success proves completion on the uploader queue. Publication does
        // not imply shader-read state or authorize destruction after future draws.
        const auto inserted = m_projectTextures.emplace(key, std::move(texture));
        return &inserted.first->second;
    }
    catch(const std::exception& error)
    {
        // Uploader uncertainty terminates rather than returning/throwing here.
        // Only this unpublished, upload-complete texture may be released.
        texture.Shutdown();
        return fail(std::string("Project texture loading failed: ") + error.what());
    }
}

std::optional<RuntimeMaterialVersions> FileSceneAssetCatalog::GetMaterialVersions(
    const std::filesystem::path& canonicalProject, const AssetID& id, std::string* errorMessage) const
{
    return GetOwnedMaterialVersions(canonicalProject, id, true, errorMessage);
}

std::optional<RuntimeMaterialVersions> FileSceneAssetCatalog::GetOwnedMaterialVersions(
    const std::filesystem::path& canonicalProject, const AssetID& id, bool requireRegistration, std::string* errorMessage) const
{
    if(errorMessage)
    {
        errorMessage->clear();
    }

    std::error_code error;
    const auto root = std::filesystem::canonical(m_projectRoot, error);
    const auto* record = m_registry ? m_registry->Find(id) : nullptr;

    if(!m_initialized || error || root != canonicalProject || (requireRegistration &&
       (!record || record->type != AssetType::Material || !ValidateAssetRecord(*record))))
    {
        if(errorMessage)
        {
            *errorMessage = "Runtime material identity is unavailable for this project or registration.";
        }

        return std::nullopt;
    }

    RuntimeMaterialVersions result{root, id, m_catalogIdentity};
    const auto cached = m_projectMaterials.find({root, id.ToString()});

    if(cached != m_projectMaterials.end())
    {
        result.versions.push_back({0, cached->second.gpuIndex});
    }

    for(size_t index = 0; index < m_materialVersions.size(); ++index)
    {
        const auto& version = *m_materialVersions[index];

        if(version.projectIdentity == root && version.assetID && *version.assetID == id)
        {
            result.versions.push_back({index + 1, version.material.gpuIndex});
        }
    }

    return result;
}

FileSceneAssetCatalog::TextureSource FileSceneAssetCatalog::InspectTextureSource(const std::filesystem::path& path,
    ProjectTextureInterpretation interpretation)
{
    // Reuse the existing checked, streaming SHA-256 utility with a fresh cache so
    // equal timestamps cannot hide a content change. No image decoding or GPU work.
    MaterialThumbnailValidation validation;
    TextureSource source{path, std::filesystem::file_size(path), std::filesystem::last_write_time(path), validation.Digest(path),
        TextureImport::KeyFor(path, interpretation)};

    if(source.size != std::filesystem::file_size(path) || source.modified != std::filesystem::last_write_time(path))
    {
        throw std::runtime_error("Texture changed during source validation.");
    }

    return source;
}

bool FileSceneAssetCatalog::PublishSavedMaterialParameters(const RuntimeMaterialVersions& expected,
    const MaterialAssetData& data, std::vector<GPUMaterial> table,
    const std::function<bool(const std::vector<GPUMaterial>&)>& publisher, std::string* errorMessage)
{
    const auto fail = [&](const std::string& message)
    {
        if(errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    };
    const auto current = GetMaterialVersions(expected.projectIdentity, expected.assetID);

    if(!current || current->catalogIdentity != expected.catalogIdentity || current->versions != expected.versions)
    {
        return fail("Runtime material versions changed before parameter publication.");
    }

    try
    {
        MaterialAssetSerializer::Serialize(data); // Existing validation; never writes a file.
        const MaterialCacheKey materialKey{expected.projectIdentity, expected.assetID.ToString()};
        std::vector<Material*> targets;
        std::map<std::pair<std::filesystem::path, ProjectTextureInterpretation>, TextureSource> checkedSources;
        const ProjectPaths paths(expected.projectIdentity);
        const auto verify = [&](const MaterialAssetData& source, const auto& findEvidence)
        {
            if(!MaterialParameterPropagation::SameTextures(source, data))
            {
                return false;
            }

            const auto references = CookedSurface::References(source);

            for(size_t slot = 0; slot < references.size(); ++slot)
            {
                if(!references[slot])
                {
                    continue;
                }

                const auto id = AssetID::ParseReference(*references[slot]);
                const auto* record = id ? m_registry->Find(*id) : nullptr;

                if(!record || record->type != AssetType::Texture)
                {
                    return false;
                }

                const auto resolved = ProjectAssetResolver::Resolve(paths, *m_registry, *id);

                if(resolved.status != AssetAvailability::Available)
                {
                    return false;
                }

                const auto interpretation = CookedSurface::Interpretation(slot);
                const auto* evidence = findEvidence(id->ToString(), interpretation);
                const auto checkedKey = std::pair{resolved.resolvedPath, interpretation};
                auto found = checkedSources.find(checkedKey);

                if(found == checkedSources.end())
                {
                    found = checkedSources.emplace(checkedKey, InspectTextureSource(resolved.resolvedPath, interpretation)).first;
                }

                if(!evidence || *evidence != found->second)
                {
                    return false;
                }
            }

            return true;
        };

        for(const auto& version : current->versions)
        {
            Material* material = nullptr;

            if(version.version == 0)
            {
                const auto source = m_materialSources.find(materialKey);

                if(source == m_materialSources.end() || !verify(source->second, [&](const std::string& id, auto interpretation)
                    -> const TextureSource*
                    {
                        const auto evidence = m_projectTextureSources.find({expected.projectIdentity, id, interpretation});
                        return evidence == m_projectTextureSources.end() ? nullptr : &evidence->second;
                    }))
                {
                    return fail("Saved revision changes texture bindings, interpretation, or source contents; reload the scene to apply it.");
                }

                material = &m_projectMaterials.at(materialKey);
            }
            else
            {
                auto& owned = *m_materialVersions.at(static_cast<size_t>(version.version - 1));

                if(!verify(owned.source, [&](const std::string& id, auto interpretation) -> const TextureSource*
                    {
                        const auto evidence = owned.textureSources.find({id, interpretation});
                        return evidence == owned.textureSources.end() ? nullptr : &evidence->second;
                    }))
                {
                    return fail("Saved revision changes a fresh version's texture dependencies; reload the scene to apply it.");
                }

                material = &owned.material;
            }

            if(material->gpuIndex != version.gpuIndex)
            {
                return fail("Runtime material GPU index changed.");
            }

            targets.push_back(material);
        }

        return MaterialParameterPropagation::Publish(targets, data, std::move(table), publisher, errorMessage);
    }
    catch(const std::exception& error)
    {
        return fail(std::string("Saved material parameter preparation failed: ") + error.what());
    }
}

Texture* FileSceneAssetCatalog::FindReusableTexture(const std::string& id, ProjectTextureInterpretation interpretation,
    const TextureSource& source)
{
    const TextureCacheKey key{m_archiveScene ? std::filesystem::path{} : std::filesystem::canonical(m_projectRoot), id, interpretation};
    const auto evidence = m_projectTextureSources.find(key);
    const auto cached = m_projectTextures.find(key);

    if(evidence != m_projectTextureSources.end() && cached != m_projectTextures.end() && evidence->second == source)
    {
        return &cached->second;
    }

    for(auto& version : m_materialVersions)
    {
        const auto textureKey = std::pair{id, interpretation};
        const auto found = version->textureSources.find(textureKey);
        const auto texture = version->textures.find(textureKey);

        if(found != version->textureSources.end() && texture != version->textures.end() && found->second == source)
        {
            return &texture->second;
        }
    }

    for(auto& texture : m_liveTextures)
    {
        if(texture->assetID == id && texture->interpretation == interpretation && texture->source == source)
        {
            return &texture->texture;
        }
    }

    return nullptr;
}

void FileSceneAssetCatalog::CancelSavedMaterialRevision()
{
    if(m_savedRevisionJob)
    {
        for(auto& dependency : m_savedRevisionJob->dependencies)
        {
            if(dependency.ticket)
            {
                m_savedRevisionJob->renderer->CancelPreparedTextureUpload(dependency.ticket);
            }
        }

        m_savedRevisionJob.reset(); // Uploaded-but-unpublished textures have already completed.
    }
}

void FileSceneAssetCatalog::PruneUnusedTextures(const std::vector<Texture*>& used)
{
    // Decal phase P3: a texture a decal material row names stays (decal rows are not materials).
    const auto unused = [&](const Texture* texture)
    {
        return std::find(used.begin(), used.end(), texture) == used.end() && !IsDecalTexture(texture);
    };

    for(auto entry = m_projectTextures.begin(); entry != m_projectTextures.end();)
    {
        if(unused(&entry->second))
        {
            entry->second.Shutdown(); // Old GPU tables retain K.4A allocation leases.
            m_projectTextureSources.erase(entry->first);
            entry = m_projectTextures.erase(entry);
        }
        else
        {
            ++entry;
        }
    }

    for(auto& version : m_materialVersions)
    {
        for(auto entry = version->textures.begin(); entry != version->textures.end();)
        {
            if(unused(&entry->second))
            {
                entry->second.Shutdown();
                version->textureSources.erase(entry->first);
                entry = version->textures.erase(entry);
            }
            else
            {
                ++entry;
            }
        }
    }

    std::erase_if(m_liveTextures, [&](const auto& texture)
    {
        if(!unused(&texture->texture))
        {
            return false;
        }

        // Phase E: a pruned texture's mip streaming ends with it (its jobs are cancelled; the renderer retains GPU work).
        if(const auto found = m_mipStreaming.find(texture.get()); found != m_mipStreaming.end())
        {
            CancelMipStreamingJob(found->second);
            m_mipStreaming.erase(found);
        }

        // Decal phase P3: a decal texture no decal row names any more loads again if a row asks for it later.
        std::erase_if(m_decalTextureLoads, [&](const auto& load) { return load.second.live == texture.get(); });
        return true;
    });
}

SavedMaterialRevisionResult FileSceneAssetCatalog::AdvanceSavedMaterialRevision(const RuntimeMaterialVersions& expected,
    const MaterialAssetData& data, const std::string& sourceIdentity, Renderer& renderer,
    const std::function<bool()>& sourceStillCurrent, std::string& error)
{
    error.clear();
    const auto reject = [&](const std::string& message)
    {
        error = message;
        CancelSavedMaterialRevision();
        return SavedMaterialRevisionResult::Rejected;
    };

    try
    {
        const auto current = GetMaterialVersions(expected.projectIdentity, expected.assetID);

        if(!current || current->catalogIdentity != expected.catalogIdentity || current->versions != expected.versions)
        {
            return reject("Runtime material versions changed.");
        }

        if(m_savedRevisionJob && (m_savedRevisionJob->sourceIdentity != sourceIdentity ||
           !m_savedRevisionJob->expected.Matches(expected)))
        {
            CancelSavedMaterialRevision();
        }

        const ProjectPaths paths(expected.projectIdentity);

        if(!m_savedRevisionJob)
        {
            MaterialAssetSerializer::Serialize(data);
            SavedRevisionJob job{expected, data, sourceIdentity, &renderer};
            static_assert(std::tuple_size_v<decltype(job.slots)> == CookedSurface::TextureSlotCount);
            job.slots.fill(-1);
            const auto references = CookedSurface::References(data);

            for(size_t slot = 0; slot < references.size(); ++slot)
            {
                if(!references[slot])
                {
                    continue;
                }

                const auto id = AssetID::ParseReference(*references[slot]);
                const auto* record = id ? m_registry->Find(*id) : nullptr;
                const auto resolved = id ? ProjectAssetResolver::Resolve(paths, *m_registry, *id) : AssetResolution{};

                if(!record || record->type != AssetType::Texture || resolved.status != AssetAvailability::Available)
                {
                    return reject("Saved revision contains a missing, invalid, or unsafe texture reference.");
                }

                const auto interpretation = CookedSurface::Interpretation(slot);
                auto found = std::find_if(job.dependencies.begin(), job.dependencies.end(), [&](const RevisionDependency& entry)
                {
                    return entry.assetID == id->ToString() && entry.interpretation == interpretation;
                });

                if(found == job.dependencies.end())
                {
                    auto source = InspectTextureSource(resolved.resolvedPath, interpretation);
                    auto* reused = FindReusableTexture(id->ToString(), interpretation, source);
                    job.dependencies.push_back({id->ToString(), interpretation, std::move(source), reused});
                    job.slots[slot] = static_cast<int>(job.dependencies.size() - 1);
                }
                else
                {
                    job.slots[slot] = static_cast<int>(found - job.dependencies.begin());
                }
            }

            m_savedRevisionJob.emplace(std::move(job));
        }

        auto& job = *m_savedRevisionJob;

        for(auto& dependency : job.dependencies)
        {
            if(dependency.reused || dependency.uploaded)
            {
                continue;
            }

            if(dependency.ticket)
            {
                const auto state = renderer.GetPreparedTextureUploadState(dependency.ticket, &error);

                if(!state || *state == PreparedTextureUpload::State::Rejected || *state == PreparedTextureUpload::State::Cancelled ||
                   *state == PreparedTextureUpload::State::Uncertain)
                {
                    return reject("Prepared texture upload failed or became unavailable: " + error);
                }

                if(*state != PreparedTextureUpload::State::Ready)
                {
                    return SavedMaterialRevisionResult::Pending;
                }

                auto uploaded = std::make_unique<LiveTexture>();
                uploaded->assetID = dependency.assetID;
                uploaded->interpretation = dependency.interpretation;
                uploaded->source = dependency.source;

                if(!renderer.TakeCompletedPreparedTextureUpload(dependency.ticket, uploaded->texture))
                {
                    return SavedMaterialRevisionResult::Pending;
                }

                dependency.ticket = 0;
                dependency.uploaded = std::move(uploaded);
                continue;
            }

            if(!dependency.prepared)
            {
                // Multi-frame jobs must resolve containment again before opening a stored path.
                const auto id = AssetID::Parse(dependency.assetID);
                const auto* record = id ? m_registry->Find(*id) : nullptr;
                const auto resolved = id ? ProjectAssetResolver::Resolve(paths, *m_registry, *id) : AssetResolution{};

                if(!record || record->type != AssetType::Texture || resolved.status != AssetAvailability::Available ||
                   resolved.resolvedPath != dependency.source.path)
                {
                    return reject("Texture registration or safe project path changed before preparation.");
                }

                PreparedProjectTexture prepared;

                const ProjectTextureImportContext import{m_projectRoot};
                if(!PrepareProjectTexture(dependency.source.path, dependency.interpretation, import, prepared, &error) ||
                   dependency.source != InspectTextureSource(dependency.source.path, dependency.interpretation))
                {
                    return reject("Texture preparation failed or source changed: " + error);
                }

                dependency.prepared = std::move(prepared);
            }

            if(!renderer.QueuePreparedTextureUpload(*dependency.prepared, dependency.ticket, error))
            {
                if(error.starts_with("Deferred:"))
                {
                    return SavedMaterialRevisionResult::Pending;
                }

                return reject(error);
            }

            dependency.prepared.reset();
            return SavedMaterialRevisionResult::Pending; // At most one new preparation/queue operation per advance.
        }

        // All uploads completed. Revalidate every source, including reused dependencies.
        for(const auto& dependency : job.dependencies)
        {
            const auto id = AssetID::Parse(dependency.assetID);
            const auto* record = id ? m_registry->Find(*id) : nullptr;
            const auto resolved = id ? ProjectAssetResolver::Resolve(paths, *m_registry, *id) : AssetResolution{};

            if(!record || record->type != AssetType::Texture || resolved.status != AssetAvailability::Available ||
               dependency.source != InspectTextureSource(resolved.resolvedPath, dependency.interpretation))
            {
                return reject("Texture source changed while preparing the saved revision.");
            }
        }

        const auto tableIdentity = renderer.GetMaterialTableIdentity();
        std::vector<GPUMaterial> table;

        if(!renderer.CopyMaterialTableSnapshot(tableIdentity, table, &error))
        {
            return reject(error);
        }

        Texture* slots[CookedSurface::TextureSlotCount] = {&m_whiteTexture, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

        for(size_t slot = 0; slot < CookedSurface::TextureSlotCount; ++slot)
        {
            if(job.slots[slot] >= 0)
            {
                auto& dependency = job.dependencies[static_cast<size_t>(job.slots[slot])];
                slots[slot] = dependency.reused ? dependency.reused : &dependency.uploaded->texture;
            }
        }

        struct Candidate
        {
            Material* target;

            Material value;

            MaterialAssetData* baseline;

            MaterialAssetData source;
        };

        std::vector<Candidate> candidates;
        const MaterialCacheKey key{expected.projectIdentity, expected.assetID.ToString()};

        for(const auto& version : expected.versions)
        {
            auto* target = version.version == 0 ? &m_projectMaterials.at(key) :
                &m_materialVersions.at(static_cast<size_t>(version.version - 1))->material;
            auto* baseline = version.version == 0 ? &m_materialSources.at(key) :
                &m_materialVersions.at(static_cast<size_t>(version.version - 1))->source;

            if(target->gpuIndex != version.gpuIndex || target->gpuIndex >= table.size())
            {
                return reject("Material index changed before saved revision publication.");
            }

            Material candidate = *target;
            MaterialParameterPropagation::Apply(candidate, job.data);
            candidate.texture = slots[0];
            candidate.normalTexture = slots[1];
            candidate.roughnessTexture = slots[2];
            candidate.metallicTexture = slots[3];

            candidate.armTexture = slots[4];
            candidate.aoTexture = slots[5];
            candidate.heightTexture = slots[6];
            candidate.opacityTexture = slots[CookedSurface::OpacityTextureSlot];
            candidate.emissionTexture = slots[CookedSurface::EmissionTextureSlot];
            candidate.subsurfaceTexture = slots[CookedSurface::SubsurfaceTextureSlot];
            candidate.layersTexture = slots[CookedSurface::LayersTextureSlot];
            candidate.specularTexture = slots[CookedSurface::SpecularTextureSlot];
            candidate.anisotropyTexture = slots[CookedSurface::AnisotropyTextureSlot];
            table[target->gpuIndex] = candidate.GetGPUData();
            candidates.push_back({target, candidate, baseline, job.data});
        }

        std::vector<Texture*> used;
        std::vector<Texture::Dependency> leases;

        for(auto* material : GetMaterials())
        {
            const auto found = std::find_if(candidates.begin(), candidates.end(),
                [material](const Candidate& entry) { return entry.target == material; });
            const auto& value = found == candidates.end() ? *material : found->value;
            Texture* textures[] = {value.texture, value.normalTexture, value.roughnessTexture, value.metallicTexture,
                value.armTexture, value.aoTexture, value.heightTexture, value.opacityTexture, value.emissionTexture,
                value.subsurfaceTexture, value.layersTexture, value.specularTexture, value.anisotropyTexture};

            for(auto* texture : textures)
            {
                if(texture)
                {
                    used.push_back(texture);
                    leases.push_back(texture->Retain());
                }
            }
        }

        m_liveTextures.reserve(m_liveTextures.size() + job.dependencies.size());

        if(!sourceStillCurrent())
        {
            return reject("Saved material source changed before publication.");
        }

        if(!renderer.SubmitMaterialTableRevision(tableIdentity, table, std::move(leases), &error))
        {
            if(error.starts_with("Deferred:"))
            {
                return SavedMaterialRevisionResult::Pending;
            }

            return reject(error);
        }

        static_assert(std::is_nothrow_copy_assignable_v<Material>);
        static_assert(std::is_nothrow_move_assignable_v<MaterialAssetData>);

        for(auto& candidate : candidates)
        {
            *candidate.target = candidate.value;
            *candidate.baseline = std::move(candidate.source);
        }

        const auto bindingRevision = m_materialBindingRevisions.find(key);

        if(bindingRevision != m_materialBindingRevisions.end())
        {
            ++bindingRevision->second;
        }

        for(auto& dependency : job.dependencies)
        {
            if(dependency.uploaded)
            {
                m_liveTextures.push_back(std::move(dependency.uploaded));
            }
        }

        m_savedRevisionJob.reset();
        PruneUnusedTextures(used);
        return SavedMaterialRevisionResult::Applied;
    }
    catch(const std::exception& exception)
    {
        return reject(std::string("Saved material revision rejected: ") + exception.what());
    }
}

bool FileSceneAssetCatalog::PublishWorkingMaterialParameters(const RuntimeMaterialVersions& expected,
    const std::optional<MaterialAssetData>& parameters, Renderer& renderer, std::string& error)
{
    error.clear();
    const auto current = GetOwnedMaterialVersions(expected.projectIdentity, expected.assetID, parameters.has_value(), &error);

    if(!current || current->catalogIdentity != expected.catalogIdentity || current->versions != expected.versions)
    {
        error = "Working material identity changed before parameter publication.";
        return false;
    }

    try
    {
        if(parameters)
        {
            MaterialAssetSerializer::Serialize(*parameters);
        }

        const auto identity = renderer.GetMaterialTableIdentity();
        std::vector<GPUMaterial> table;

        if(!renderer.CopyMaterialTableSnapshot(identity, table, &error))
        {
            return false;
        }

        struct Candidate
        {
            Material* target;

            Material value;
        };

        std::vector<Candidate> candidates;
        const MaterialCacheKey key{expected.projectIdentity, expected.assetID.ToString()};

        for(const auto& version : current->versions)
        {
            auto* target = version.version == 0 ? &m_projectMaterials.at(key) :
                &m_materialVersions.at(static_cast<size_t>(version.version - 1))->material;
            const auto& baseline = version.version == 0 ? m_materialSources.at(key) :
                m_materialVersions.at(static_cast<size_t>(version.version - 1))->source;

            if(target->gpuIndex != version.gpuIndex || target->gpuIndex >= table.size())
            {
                error = "Working material GPU index changed.";
                return false;
            }

            Material candidate = *target;
            MaterialParameterPropagation::Apply(candidate, parameters ? *parameters : baseline);
            // Opacity mode and sidedness choose pipelines, draw buckets and acceleration-structure flags, which this
            // parameter-only path does not rebuild: they keep the live material's values until a save reloads it.
            candidate.opacityMode = target->opacityMode;
            candidate.twoSided = target->twoSided;
            candidate.airSolid = target->airSolid;
            // Forward transparency: the flags packed with the opacity mode, and whether the material is forward at all
            // (transmission_weight crossing 0), stay live for the same reason.
            candidate.thinWalled = target->thinWalled;
            candidate.refractionModel = target->refractionModel;
            candidate.screenRefraction = target->screenRefraction;
            candidate.pathTracedTransmission = target->pathTracedTransmission;
            candidate.shadowMode = target->shadowMode;
            candidate.passOrder = target->passOrder;

            if(candidate.IsForward() != target->IsForward())
            {
                candidate.transmissionWeight = target->transmissionWeight;
            }

            // Thin-walled translucency draws both faces, so the subsurface fields that switch it on or off (weight and
            // color crossing 0, metalness reaching 1, transmission) keep the live values until a save reloads it.
            if(candidate.IsThinTranslucent() != target->IsThinTranslucent())
            {
                candidate.subsurfaceWeight = target->subsurfaceWeight;
                std::copy(std::begin(target->subsurfaceColor), std::end(target->subsurfaceColor), candidate.subsurfaceColor);
                candidate.metallic = target->metallic;
                candidate.transmissionWeight = target->transmissionWeight;
            }
            // Texture pointers, pipeline and GPU index remain exactly those of the live material.
            table[target->gpuIndex] = candidate.GetGPUData();
            candidates.push_back({target, candidate});
        }

        if(!renderer.SubmitMaterialTableSnapshot(identity, table, &error))
        {
            return false;
        }

        for(const auto& candidate : candidates)
        {
            *candidate.target = candidate.value;
        }

        return true;
    }
    catch(const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

void FileSceneAssetCatalog::SetDisplacementSource(Mesh& mesh, const ImportedMesh& geometry,
    std::shared_ptr<const void> owner)
{
    if(geometry.displacementAdjacency.Empty())
    {
        return;
    }

    Mesh::DisplacementSource source;
    source.owner = std::move(owner);
    source.vertices = geometry.vertices.data();
    source.vertexCount = geometry.vertices.size();
    source.indices = geometry.indices.data();
    source.indexCount = geometry.indices.size();
    source.adjacency = &geometry.displacementAdjacency;
    mesh.SetDisplacementSource(std::move(source));
}

bool FileSceneAssetCatalog::CreateMeshLevels(const MeshCreation& creation, const ImportedMesh& geometry, Mesh& mesh,
    std::string& error)
{
    mesh.SetRayClusters(geometry.rayClusters);

    // A mesh without clusters is drawn by the vertex shader.
    if(MeshClusters::Enabled())
    {
        mesh.InitializeClusters(creation.device, *creation.uploader, *creation.descriptorHeap, geometry.clusters ? *geometry.clusters :
            BuildMeshClusters(geometry.vertices, geometry.indices, geometry.metadata.submeshes, geometry.levelMorph));
    }

    // ENGINE_MESH_LODS=0: every mesh renders at full detail.
    static const bool enabled = []
    {
        const char* value = std::getenv("ENGINE_MESH_LODS");
        return !value || std::string_view(value) != "0";
    }();

    if(!enabled)
    {
        return true;
    }

    if(!geometry.levelMorph.empty() && !mesh.InitializeLevelMorph(creation.device, *creation.uploader, *creation.descriptorHeap,
        geometry.levelMorph.data(), geometry.levelMorph.size() * sizeof(MeshLevelMorph)))
    {
        return false;
    }

    for(const ImportedMeshLevel& source : geometry.coarserLevels)
    {
        auto level = std::make_unique<Mesh>();
        const bool created = level->Initialize(creation.device, *creation.uploader, *creation.descriptorHeap, source.vertices.data(),
            source.vertices.size(), creation.layout, source.indices.data(), source.indices.size(),
            source.silhouetteEdges ? &*source.silhouetteEdges : nullptr) &&
            (source.vertexColors.empty() || level->InitializeVertexColors(creation.device, *creation.uploader, *creation.descriptorHeap,
                source.vertexColors.data(), source.vertexColors.size())) &&
            (source.levelMorph.empty() || level->InitializeLevelMorph(creation.device, *creation.uploader, *creation.descriptorHeap,
                source.levelMorph.data(), source.levelMorph.size() * sizeof(MeshLevelMorph))) &&
            InitializeMeshWind(creation.device, *creation.uploader, *creation.descriptorHeap, geometry, source.windStream, *level, &mesh.GetWindTrunk());

        if(!created)
        {
            return false;
        }

        level->SetRayClusters(source.rayClusters);
        std::string metadataError;

        if(!level->SetMetadata({source.submeshes, geometry.metadata.materialSlots}, metadataError))
        {
            error = "Mesh level metadata is invalid: " + metadataError;
            return false;
        }

        if(source.submeshes.size() > 1 || source.submeshes.front().materialSlot != 0)
        {
            std::vector<std::uint32_t> slots;
            slots.reserve(source.indices.size() / 3);

            for(const MeshSubmesh& submesh : source.submeshes)
            {
                slots.insert(slots.end(), submesh.indexCount / 3, submesh.materialSlot);
            }

            if(!level->InitializeTriangleSlots(creation.device, *creation.uploader, *creation.descriptorHeap, slots))
            {
                return false;
            }
        }

        if(MeshClusters::Enabled())
        {
            level->InitializeClusters(creation.device, *creation.uploader, *creation.descriptorHeap, source.clusters ? *source.clusters :
                BuildMeshClusters(source.vertices, source.indices, source.submeshes, source.levelMorph));
        }

        mesh.AddLevel(std::move(level), source.error);
    }

    return true;
}

std::size_t FileSceneAssetCatalog::EstimateGeometryUploadBytes(const ImportedMesh& geometry) const
{
    return EstimateGeometryUploadBytes(geometry, m_vertexLayout);
}

std::size_t FileSceneAssetCatalog::EstimateGeometryUploadBytes(const ImportedMesh& geometry, const VertexLayout& layout)
{
    size_t bytes = geometry.vertices.size() * layout.GetStride() + geometry.indices.size() * sizeof(unsigned int) +
        geometry.vertexColors.size() * sizeof(std::uint32_t) + geometry.levelMorph.size() * sizeof(MeshLevelMorph) +
        geometry.windStream.size() * sizeof(std::uint32_t) + (geometry.clusters ? geometry.clusters->words.size() * sizeof(std::uint32_t) : 0);

    for(const ImportedMeshLevel& level : geometry.coarserLevels)
    {
        bytes += level.vertices.size() * layout.GetStride() + level.indices.size() * sizeof(unsigned int) +
            level.vertexColors.size() * sizeof(std::uint32_t) + level.levelMorph.size() * sizeof(MeshLevelMorph) +
            level.windStream.size() * sizeof(std::uint32_t) + (level.clusters ? level.clusters->words.size() * sizeof(std::uint32_t) : 0);
    }

    return bytes;
}

bool FileSceneAssetCatalog::InitializeMeshAsset(const MeshCreation& creation, MeshAsset& asset, std::string& error)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::MeshesTextures);
    const ImportedMesh& geometry = *asset.geometry;
    // Mesh loading P2: the preparation job computed the silhouette edges.
    const auto* silhouetteEdges = geometry.silhouetteEdges ? &*geometry.silhouetteEdges : nullptr;

    if(!asset.mesh.Initialize(creation.device, *creation.uploader, *creation.descriptorHeap,
            geometry.vertices.data(), geometry.vertices.size(), creation.layout,
            geometry.indices.data(), geometry.indices.size(), silhouetteEdges) ||
        (!geometry.vertexColors.empty() && !asset.mesh.InitializeVertexColors(creation.device, *creation.uploader,
            *creation.descriptorHeap, geometry.vertexColors.data(), geometry.vertexColors.size())) ||
        !InitializeMeshWind(creation.device, *creation.uploader, *creation.descriptorHeap, geometry, geometry.windStream, asset.mesh) ||
        !CreateMeshLevels(creation, geometry, asset.mesh, error))
    {
        if(error.empty())
        {
            error = "Failed to create mesh GPU buffers or descriptors.";
        }

        return false;
    }

    std::string metadataError;

    if(!asset.mesh.SetMetadata(geometry.metadata, metadataError))
    {
        error = "Imported mesh metadata is invalid: " + metadataError;
        return false;
    }

    if(!asset.mesh.GetBounds().valid)
    {
        error = "Uploaded mesh has invalid bounds.";
        return false;
    }

    // Close-range displacement: a displaced draw builds its triangle records from the level 0 geometry the asset keeps.
    SetDisplacementSource(asset.mesh, geometry, asset.geometry);
    return true;
}

struct FileSceneAssetCatalog::MeshBuild::State
{
    std::unique_ptr<MeshAsset> asset = std::make_unique<MeshAsset>();
    DeferredBufferUploadBatch batch;
    bool succeeded = false;
};

FileSceneAssetCatalog::MeshBuild::~MeshBuild()
{
    if(m_job.Valid())
    {
        m_job.Cancel();
        m_job.Wait();
    }
}

std::unique_ptr<FileSceneAssetCatalog::MeshBuild> FileSceneAssetCatalog::StartMeshBuild(std::shared_ptr<const ImportedMesh> geometry,
    JobPool::Priority priority) const
{
    auto build = std::make_unique<MeshBuild>();
    build->m_state = std::make_shared<MeshBuild::State>();
    build->m_state->asset->geometry = std::move(geometry);
    const std::size_t bytes = EstimateGeometryUploadBytes(*build->m_state->asset->geometry);
    // H1: the batch's uploads share one staging buffer; what does not fit the estimate gets its own.
    build->m_state->batch.stagingCapacity = bytes + 4096;
    build->m_job = JobPool::Pool::Shared().Submit(priority, 2 * bytes,
        [state = build->m_state.get(), creation = MeshCreation{m_device, nullptr, m_descriptorHeap, m_vertexLayout}]
        (const JobPool::Context&) mutable
    {
        ResourceUploader uploader;
        uploader.InitializeDeferredOnly(creation.device);
        uploader.SetDeferredBufferBatch(&state->batch);
        creation.uploader = &uploader;
        std::string error;
        state->succeeded = InitializeMeshAsset(creation, *state->asset, error);
    });
    return build;
}

Mesh* FileSceneAssetCatalog::CreateProjectMesh(const ProjectMeshCPUCache::Key& key,
    std::shared_ptr<const ImportedMesh> prepared, std::shared_ptr<const CookedMeshResidencyEvidence> cooked,
    Renderer* deferredUploads, MeshBuild* build)
{
    std::unique_ptr<MeshAsset> asset;
    std::string error;
    const bool uploaded = SceneSwitchTiming::MeasureCall(SceneSwitchTiming::Stage::MeshUpload, [&]()
    {
        if(build && build->Finished() && build->m_state->succeeded && build->m_state->asset->geometry == prepared &&
            deferredUploads && deferredUploads->CanQueueGeometryUploads(build->m_state->batch.bytes))
        {
            asset = std::move(build->m_state->asset);
            asset->uploadTicket = deferredUploads->QueueGeometryUploads(std::move(build->m_state->batch));
            m_geometryRenderer = deferredUploads;
            return asset->uploadTicket != 0;
        }

        asset = std::make_unique<MeshAsset>();
        asset->geometry = prepared;
        const MeshCreation creation{m_device, m_uploader, m_descriptorHeap, m_vertexLayout};
        // S0.8B: an ordinary mesh's copies are deferred to the Renderer when it has room; the buffers, views and tracked
        // states are created exactly as by the synchronous upload.
        const size_t bytes = EstimateGeometryUploadBytes(*asset->geometry);

        if(deferredUploads && deferredUploads->CanQueueGeometryUploads(bytes))
        {
            DeferredBufferUploadBatch batch;
            // H1: the batch's uploads share one staging buffer (one upload-heap allocation per mesh instead of one per buffer);
            // what does not fit the estimate gets its own, as before.
            batch.stagingCapacity = bytes + 4096;
            m_uploader->SetDeferredBufferBatch(&batch);
            const bool initialized = InitializeMeshAsset(creation, *asset, error);
            m_uploader->SetDeferredBufferBatch(nullptr);

            if(!initialized)
            {
                return false; // Nothing was queued; the staging buffers are released with the batch.
            }

            asset->uploadTicket = deferredUploads->QueueGeometryUploads(std::move(batch));
            m_geometryRenderer = deferredUploads;
            return asset->uploadTicket != 0;
        }

        return InitializeMeshAsset(creation, *asset, error);
    });

    if (!uploaded)
    {
        m_meshError = (error.empty() ? "Failed to queue mesh uploads." : error) + " Asset:" + std::get<1>(key) + ".";
        return nullptr;
    }

    asset->cooked = std::move(cooked);
    const auto inserted = m_projectMeshes.emplace(key, std::move(asset));
    inserted.first->second->published = inserted.first->second->uploadTicket == 0;
    m_meshUploadsPending |= !inserted.first->second->published;
    return &inserted.first->second->mesh;
}

void FileSceneAssetCatalog::PollMeshUploads(Renderer& renderer)
{
    if(!m_meshUploadsPending)
    {
        return;
    }

    m_meshUploadsPending = false;

    for(auto entry = m_projectMeshes.begin(); entry != m_projectMeshes.end();)
    {
        MeshAsset& asset = *entry->second;

        if(asset.published || !asset.uploadTicket)
        {
            ++entry;
            continue;
        }

        const Renderer::GeometryUploadState state = renderer.TakeGeometryUploadState(asset.uploadTicket);

        // Submitted: every later recording on the frame queue (BLAS builds, draws) follows the copies.
        if(state == Renderer::GeometryUploadState::Submitted)
        {
            asset.uploadTicket = 0;
            asset.published = true;
        }
        // H2 (load hitches): the Renderer no longer knows the ticket. Its copies were dropped with a GPU drain before they ran
        // (Renderer::ReleaseGeometryUploads in a scene resource re-initialization for this same scene, such as the runtime slot
        // growth Thread Set cells make), so the mesh never received its data; unpublished, it was never drawn either. Without
        // this the residency scan waited on it forever. Drop it (nothing on the GPU can use it after the drain): residency
        // makes it again.
        else if(state == Renderer::GeometryUploadState::Unknown)
        {
            Log::Info("Mesh residency: asset:" + std::get<1>(entry->first) +
                "'s geometry copies were dropped by a GPU drain before they ran; it is uploaded again.");
            entry = m_projectMeshes.erase(entry); // Unpublished: ~MeshAsset releases the mesh.
            continue;
        }

        m_meshUploadsPending |= !asset.published;
        ++entry;
    }
}

bool FileSceneAssetCatalog::IsMeshUploadPending(std::string_view reference) const
{
    if(!m_meshUploadsPending)
    {
        return false;
    }

    const auto id = AssetID::ParseReference(reference);

    if(!id)
    {
        return false;
    }

    const auto text = id->ToString();
    return std::any_of(m_projectMeshes.begin(), m_projectMeshes.end(), [&](const auto& entry)
    {
        return std::get<1>(entry.first) == text && !entry.second->published && entry.second->uploadTicket != 0;
    });
}

Mesh* FileSceneAssetCatalog::ResolvePreparedMesh(std::string_view reference,
    const ProjectMeshPreparationService::Completion& completion, std::string* errorMessage, Renderer* deferredUploads,
    MeshBuild* build)
{
    m_meshError.clear();
    const auto fail = [&](const std::string& message) -> Mesh*
    {
        m_meshError = message;

        if (errorMessage)
        {
            *errorMessage = message;
        }

        return nullptr;
    };

    try
    {
        const auto& identity = completion.identity;
        const auto id = AssetID::ParseReference(reference);

        if (!m_initialized || !m_registry || !m_device || !m_uploader || !m_descriptorHeap ||
            identity.sourceKind != MeshPreparationSourceKind::FBX ||
            completion.status != ProjectMeshPreparationService::Status::Available || !completion.geometry ||
            !completion.current || !completion.current->load() || !id || id->ToReference() != reference ||
            id->ToString() != identity.assetID || identity.digest.empty() ||
            identity.importerRevision != ModelImporter::kImportRevision || identity.uvPolicy != MeshUVOrientation::FlipV)
        {
            return fail("Prepared mesh completion, authored asset or import policy is invalid.");
        }

        const auto project = CanonicalProjectRoot();
        const auto* record = m_registry->Find(*id);
        const auto resolved = ProjectAssetResolver::Resolve(ProjectPaths(project), *m_registry, *id);

        if (project != identity.project || !record || record->type != AssetType::Mesh ||
            record->meshImportUnits != identity.units ||
            resolved.status != AssetAvailability::Available || resolved.resolvedPath != identity.path ||
            _wcsicmp(resolved.resolvedPath.extension().c_str(), L".fbx") != 0)
        {
            return fail("Prepared mesh project, registration or contained source is stale.");
        }

        double validateMilliseconds = 0.0;
        double createMilliseconds = 0.0;
        {
            const MeshLoadTiming::AddScope validateTiming(validateMilliseconds);
            HANDLE handle = CreateFileW(identity.path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);

            if (handle == INVALID_HANDLE_VALUE)
            {
                return fail("Cannot pin prepared mesh source for consumption validation.");
            }

            MeshResidencySourceLock source(handle);

            // P4: the preparation job's digest is remembered under this identity, so this normally hashes nothing.
            if (SourceDigestMemo::Identity(handle) != identity.sourceIdentity ||
                SourceDigestMemo::Digest(identity.path, handle) != identity.digest)
            {
                return fail("Prepared mesh source changed before GPU consumption.");
            }
        } // No source pin spans synchronous GPU submission or waiting.

        const auto key = identity.CacheKey();
        const auto existing = m_projectMeshes.find(key);

        if (existing != m_projectMeshes.end())
        {
            return &existing->second->mesh;
        }

        for (const auto& [existingKey, asset] : m_projectMeshes)
        {
            if (std::get<0>(existingKey) == project && std::get<1>(existingKey) == identity.assetID)
            {
                return fail("Registered mesh source changed; reload the scene to replace retained geometry.");
            }
        }

        std::string metadataError;
        const auto& geometry = *completion.geometry;

        if (geometry.vertices.empty() || geometry.indices.empty() ||
            !ValidateMeshMetadata(geometry.metadata, geometry.indices.size(), metadataError))
        {
            return fail("Prepared mesh geometry/metadata is invalid: " + metadataError);
        }

        Mesh* mesh = nullptr;
        {
            const MeshLoadTiming::AddScope createTiming(createMilliseconds);
            mesh = CreateProjectMesh(key, completion.geometry, {}, deferredUploads, build);
        }

        if (MeshLoadTiming::Enabled())
        {
            const double geometryMiB = static_cast<double>(geometry.vertices.size() * sizeof(geometry.vertices[0]) +
                geometry.indices.size() * sizeof(geometry.indices[0])) / (1024.0 * 1024.0);
            MeshLoadTiming::Log("resolve|validateMs=" + std::to_string(validateMilliseconds) + "|createMs=" +
                std::to_string(createMilliseconds) + "|geometryMiB=" + std::to_string(geometryMiB) + "|vertices=" +
                std::to_string(geometry.vertices.size()));
        }

        if (!mesh)
        {
            return fail(m_meshError);
        }

        return mesh;
    }
    catch (const std::exception& exception)
    {
        return fail("Prepared mesh consumption failed: " + std::string(exception.what()));
    }
}

FileSceneAssetCatalog::MeshReferenceKind FileSceneAssetCatalog::ClassifyMeshReference(std::string_view reference)
{
    if (reference == "builtin:sphere" || reference == "builtin:triangle" || reference == "builtin:plane" ||
        IsGeneratedMeshReference(reference))
    {
        return MeshReferenceKind::Builtin;
    }

    if (reference.starts_with("generated:"))
    {
        return MeshReferenceKind::Invalid;
    }

    if (reference.starts_with("builtin:"))
    {
        return MeshReferenceKind::UnknownBuiltin;
    }

    const auto id = AssetID::ParseReference(reference);
    return id && id->ToReference() == reference ? MeshReferenceKind::RegisteredAsset : MeshReferenceKind::Invalid;
}

Mesh* FileSceneAssetCatalog::FindRetainedMesh(std::string_view reference)
{
    if (!m_initialized)
    {
        return nullptr;
    }

    if (ClassifyMeshReference(reference) == MeshReferenceKind::Builtin)
    {
        return const_cast<Mesh*>(FindBuiltinMesh(reference));
    }

    const auto id = AssetID::ParseReference(reference);

    if (!id || id->ToReference() != reference)
    {
        return nullptr;
    }

    const std::string text = id->ToString();

    // Ordered by asset id, so one mesh's versions are together.
    for (auto found = m_projectMeshes.lower_bound(MeshCacheKey::FirstOf(text));
        found != m_projectMeshes.end() && std::get<1>(found->first) == text; ++found)
    {
        const auto& [key, asset] = *found;

        if ((std::get<5>(key) == MeshPreparationSourceKind::FBX || m_archiveStreaming) && asset->published && asset->geometry)
        {
            return &asset->mesh;
        }
    }

    return nullptr;
}

bool FileSceneAssetCatalog::PrepareEditorObject(const SceneObjectDocument& authored,
    ResolvedSceneObject& output, std::string* errorMessage, SharedReferences* shared)
{
    const auto fail = [&](const std::string& message)
    {
        if (errorMessage)
        {
            *errorMessage = message;
        }

        return false;
    };
    const bool timed = shared && StreamingTelemetry::Enabled();
    // Only successful answers are shared; a failure is found, and explained, for each object.
    const auto resolveMaterial = [&](const std::string& reference) -> Material*
    {
        if (shared)
        {
            if (const auto found = shared->materials.find(reference); found != shared->materials.end())
            {
                return found->second;
            }
        }

        const auto lookup = timed ? StreamingTelemetry::Clock::now() : StreamingTelemetry::Clock::time_point{};
        Material* const resolved = ResolveMaterial(reference);

        if (timed)
        {
            shared->materialNanoseconds += StreamingTelemetry::ElapsedNanoseconds(lookup);
        }

        // This catalog's own resolver only returns its own materials; a streamed level does not search them all to confirm it.
        assert(!resolved || OwnsMaterial(*resolved));

        if (!resolved || (!shared && !OwnsMaterial(*resolved)))
        {
            return nullptr;
        }

        if (shared)
        {
            shared->materials.emplace(reference, resolved);
        }

        return resolved;
    };
    const auto sharedMesh = shared ? shared->meshes.find(authored.meshReference) : decltype(shared->meshes.end()){};
    const bool meshKnown = shared && sharedMesh != shared->meshes.end();
    const auto meshCheck = timed && !meshKnown ? StreamingTelemetry::Clock::now() : StreamingTelemetry::Clock::time_point{};
    bool meshValid = meshKnown || ValidateMetadataMeshReference(authored.meshReference, errorMessage);

    if (timed && !meshKnown)
    {
        shared->meshCheckNanoseconds += StreamingTelemetry::ElapsedNanoseconds(meshCheck);
    }

    if (!meshValid)
    {
        // Undo may restore an authored instance after its source file disappears.
        // Missing is reported only after resolver containment checks succeed.
        // Keep that instance pending (or reuse retained geometry), never import it.
        const auto id = AssetID::ParseReference(authored.meshReference);
        const auto* record = id && m_registry ? m_registry->Find(*id) : nullptr;
        const auto resolved = id && m_registry ?
            ProjectAssetResolver::Resolve(ProjectPaths(m_projectRoot), *m_registry, *id) : AssetResolution{};

        if (!m_initialized || !id || id->ToReference() != authored.meshReference || !record ||
            record->type != AssetType::Mesh || resolved.status != AssetAvailability::Missing ||
            _wcsicmp(std::filesystem::path(record->relativePath).extension().c_str(), L".fbx") != 0)
        {
            return false;
        }

        if (errorMessage)
        {
            errorMessage->clear();
        }
    }

    const std::string reference = authored.materialReference.empty() ? "builtin:default" : authored.materialReference;
    Material* material = resolveMaterial(reference);

    if (!material)
    {
        return fail("Editor object material ownership/resolution failed: " + GetLastMaterialError());
    }

    ResolvedSceneObject object;
    object.id = authored.id;
    object.name = authored.name;
    object.meshBindingEmpty = authored.meshReference.empty();

    RenderSlotBinding runtime;
    const auto meshFind = timed && !meshKnown ? StreamingTelemetry::Clock::now() : StreamingTelemetry::Clock::time_point{};
    runtime.mesh = meshKnown ? sharedMesh->second : FindRetainedMesh(authored.meshReference);
    runtime.material = material;

    if (timed && !meshKnown)
    {
        shared->meshFindNanoseconds += StreamingTelemetry::ElapsedNanoseconds(meshFind);
    }

    if (shared && !meshKnown && meshValid)
    {
        shared->meshes.emplace(authored.meshReference, runtime.mesh);
    }

    if (runtime.mesh)
    {
        for (const auto& slot : runtime.mesh->GetMetadata().materialSlots)
        {
            runtime.slotMaterials.emplace(slot.id, material);
        }
    }

    for (const auto& [slot, overrideReference] : authored.materialSlotBindings)
    {
        if (runtime.mesh && !runtime.slotMaterials.contains(slot))
        {
            return fail("Editor object has an unknown resident material slot: " + slot);
        }

        Material* overrideMaterial = resolveMaterial(overrideReference);

        if (!overrideMaterial)
        {
            return fail("Editor object override material ownership/resolution failed: " + GetLastMaterialError());
        }

        runtime.slotMaterials.insert_or_assign(slot, overrideMaterial);
    }

    object.renderObject = RenderSlotValue(std::move(runtime), authored.transform);
    output = std::move(object);
    return true;
}

bool FileSceneAssetCatalog::ValidateEditorBindings(const SceneDocument& document, PreparedScene& prepared,
    std::string* errorMessage)
{
    if (!m_initialized || document.objects.size() != prepared.objects.size())
    {
        if (errorMessage)
        {
            *errorMessage = "Editor replacement catalog ownership or authored object count is invalid.";
        }

        return false;
    }

    for (size_t index = 0; index < prepared.objects.size(); ++index)
    {
        auto& object = prepared.objects[index];
        const auto& authored = document.objects[index];
        auto& runtime = object.renderObject;

        // UV tiling per object: a derived copy of the authored mesh is that mesh's binding too.
        if (runtime.GetMesh() && !AcceptsMeshFor(runtime.GetMesh(), authored.meshReference))
        {
            // Never dereference/transfer an incompatible old mesh borrow. Resolve
            // only this object's metadata; absence of retained geometry stays pending.
            if (!PrepareEditorObject(authored, object, errorMessage))
            {
                return false;
            }
        }

        if (!runtime.GetMaterial() || !OwnsMaterial(*runtime.GetMaterial()))
        {
            if (errorMessage)
            {
                *errorMessage = "Editor replacement base material is not retained by its catalog: " + authored.id;
            }

            return false;
        }

        for (const auto& [slot, material] : runtime.GetSlotMaterials())
        {
            if (!material || !OwnsMaterial(*material))
            {
                if (errorMessage)
                {
                    *errorMessage = "Editor replacement slot material is not retained by its catalog: " + slot;
                }

                return false;
            }
        }
    }

    return true;
}

const MeshMetadata* FileSceneAssetCatalog::FindRetainedSlotMetadata(std::string_view reference) const
{
    if (!m_initialized)
    {
        return nullptr;
    }

    if (ClassifyMeshReference(reference) == MeshReferenceKind::Builtin)
    {
        // A generated reference may name geometry this catalog does not hold.
        const Mesh* builtin = FindBuiltinMesh(reference);
        const ImportedMesh* geometry = builtin ? GetMeshGeometry(*builtin) : nullptr;
        return geometry ? &geometry->metadata : nullptr;
    }

    const auto id = AssetID::ParseReference(reference);

    if (!id)
    {
        return nullptr;
    }

    const std::string text = id->ToString();

    // Ordered by asset id, so one mesh's versions are together.
    for (auto found = m_projectMeshes.lower_bound(MeshCacheKey::FirstOf(text));
        found != m_projectMeshes.end() && std::get<1>(found->first) == text; ++found)
    {
        const auto& [key, asset] = *found;

        if ((std::get<5>(key) == MeshPreparationSourceKind::FBX || m_archiveStreaming) && asset->published && asset->geometry)
        {
            return &asset->geometry->metadata;
        }
    }

    return nullptr;
}

Material* FileSceneAssetCatalog::FindPublishedMaterial(std::string_view reference, const Renderer& renderer)
{
    if(auto* retained = FindRetainedMaterial(reference); retained && renderer.HasPublishedMaterial(*retained))
        return retained;
    if(m_archiveScene) return nullptr; // Archive lookup above never probes a project path.
    const auto id = AssetID::ParseReference(reference);
    if(!m_initialized || !id) return nullptr;
    const auto project = CanonicalProjectRoot();
    for(const auto& version : m_materialVersions)
        if(version->assetID == id && version->projectIdentity == project && renderer.HasPublishedMaterial(version->material))
            return &version->material;
    return nullptr;
}

Material* FileSceneAssetCatalog::FindRetainedMaterial(std::string_view reference)
{
    if (!m_initialized)
    {
        return nullptr;
    }

    if (reference.empty() || reference == "builtin:default")
    {
        return &m_defaultMaterial;
    }

    const auto id = AssetID::ParseReference(reference);

    if (!id)
    {
        return nullptr;
    }

    const std::string text = id->ToString();

    // Ordered by asset id (MaterialCacheKey).
    const auto found = m_projectMaterials.lower_bound(MaterialCacheKey{std::filesystem::path{}, text});
    return found != m_projectMaterials.end() && found->first.second == text ? &found->second : nullptr;
}
