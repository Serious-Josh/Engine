// UV tiling per mesh and object (decisions U1-U3, Josh 2026-12-24): the catalog's derived mesh copies, whose texture
// coordinates carry an object's effective UV transform (FileSceneAssetCatalog.h, SurfaceUVPresenter.h). Engine thread only.
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/Scene.h"
#include "Renderer/Renderer.h"
#include "assets/MeshMetadata.h"
#include "Core/Log.h"

#include <algorithm>
#include <string>
#include <unordered_set>

namespace
{
    // Copies released per frame at most: each shuts down a mesh's buffers.
    constexpr std::size_t kDerivedReleasesPerFrame = 8;
}

std::string FileSceneAssetCatalog::DerivedMeshReference(std::string_view baseReference, std::string_view bakeKey)
{
    // FNV-1a over the base reference and the bake key (the geometry follows from both). Salted so a copy never shares a
    // reference with a thread cell, whose hash covers its geometry's bytes.
    std::uint64_t hash = 14695981039346656037ull;
    const auto mix = [&hash](std::string_view text)
    {
        for(const char c : text)
        {
            hash = (hash ^ static_cast<unsigned char>(c)) * 1099511628211ull;
        }

        hash = (hash ^ 0xFFu) * 1099511628211ull;
    };
    mix("surface-uv-derived-v1");
    mix(baseReference);
    mix(bakeKey);

    std::string reference = "generated:";
    static constexpr char hex[] = "0123456789abcdef";

    for(int i = 0; i < 16; ++i)
    {
        reference.push_back(hex[(hash >> (60 - 4 * i)) & 0xF]);
    }

    return reference;
}

std::optional<std::string> FileSceneAssetCatalog::RegisterDerivedMesh(std::string_view baseReference, std::string_view bakeKey,
    ImportedMesh geometry, std::string* error)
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
        return fail("Archive catalogs take no derived geometry (cooked builds bake UV tiling into cooked meshes).");
    }

    if(!m_initialized || !m_device || !m_uploader || !m_descriptorHeap)
    {
        return fail("Derived geometry requires an initialized catalog.");
    }

    if(baseReference.empty() || IsGeneratedMeshReference(baseReference))
    {
        return fail("A derived mesh needs an authored base mesh reference.");
    }

    std::string reference = DerivedMeshReference(baseReference, bakeKey);

    if(const auto found = m_derivedMeshes.find(reference); found != m_derivedMeshes.end())
    {
        if(found->second.base != baseReference)
        {
            return fail("Derived mesh reference collision: " + reference);
        }

        found->second.unboundFence = 0;
        return reference;
    }

    if(m_generatedMeshes.contains(reference))
    {
        return fail("Derived mesh reference collides with a generated mesh: " + reference);
    }

    std::string metadataError;

    if(geometry.vertices.empty() || geometry.indices.empty() || geometry.indices.size() % 3 != 0 ||
        !ValidateMeshMetadata(geometry.metadata, geometry.indices.size(), metadataError))
    {
        return fail("Derived geometry is empty or its metadata is invalid: " + metadataError);
    }

    for(const std::uint32_t index : geometry.indices)
    {
        if(index >= geometry.vertices.size())
        {
            return fail("Derived geometry has an index out of range.");
        }
    }

    auto asset = std::make_unique<MeshAsset>();
    asset->geometry = std::make_shared<const ImportedMesh>(std::move(geometry));
    const MeshCreation creation{m_device, m_uploader, m_descriptorHeap, m_vertexLayout};
    std::string creationError;

    if(!InitializeMeshAsset(creation, *asset, creationError))
    {
        return fail("Derived geometry upload failed: " + creationError);
    }

    asset->published = true;
    const Mesh* mesh = &asset->mesh;
    m_derivedMeshes.emplace(reference, DerivedMesh{std::string(baseReference), std::move(asset), 0});
    m_derivedByMesh.emplace(mesh, reference);
    return reference;
}

bool FileSceneAssetCatalog::HasDerivedMesh(std::string_view reference) const
{
    return m_derivedMeshes.find(reference) != m_derivedMeshes.end();
}

const std::string* FileSceneAssetCatalog::FindDerivedMeshBase(const Mesh* mesh) const noexcept
{
    if(!mesh)
    {
        return nullptr;
    }

    const auto reference = m_derivedByMesh.find(mesh);

    if(reference == m_derivedByMesh.end())
    {
        return nullptr;
    }

    const auto derived = m_derivedMeshes.find(reference->second);
    return derived != m_derivedMeshes.end() ? &derived->second.base : nullptr;
}

bool FileSceneAssetCatalog::IsDerivedMeshOf(const Mesh* mesh, std::string_view baseReference) const noexcept
{
    const std::string* base = FindDerivedMeshBase(mesh);
    return base && *base == baseReference;
}

bool FileSceneAssetCatalog::AcceptsMeshFor(const Mesh* mesh, std::string_view reference)
{
    return mesh && (mesh == FindRetainedMesh(reference) || IsDerivedMeshOf(mesh, reference));
}

void FileSceneAssetCatalog::AdvanceDerivedMeshes(Renderer& renderer, const Scene& scene,
    const std::set<std::string, std::less<>>& keep, bool quiescent)
{
    if(!m_initialized || m_derivedMeshes.empty())
    {
        m_derivedRelease.waitingForFrames = m_derivedRelease.heldByRenderer = 0;
        return;
    }

    if(!quiescent)
    {
        ++m_derivedRelease.skippedSweeps;
        return;
    }

    m_derivedRelease.waitingForFrames = m_derivedRelease.heldByRenderer = 0;

    std::unordered_set<const Mesh*> bound;

    for(const auto row : scene.GetSlots())
    {
        if(const Mesh* mesh = row.GetMesh())
        {
            bound.insert(mesh);
        }
    }

    const std::uint64_t submitted = renderer.GetEditorSubmissionFence();
    const std::uint64_t completed = renderer.GetEditorCompletedFence();
    std::size_t released = 0;

    for(auto derived = m_derivedMeshes.begin(); derived != m_derivedMeshes.end();)
    {
        DerivedMesh& copy = derived->second;
        const Mesh& mesh = copy.asset->mesh;

        if(bound.contains(&mesh) || keep.contains(derived->first))
        {
            copy.unboundFence = 0;
            copy.heldSweeps = 0;
            ++derived;
            continue;
        }

        // First seen unbound: no frame after the last submitted one draws it.
        if(copy.unboundFence == 0)
        {
            copy.unboundFence = (std::max<std::uint64_t>)(submitted, 1);
            ++m_derivedRelease.waitingForFrames;
            ++derived;
            continue;
        }

        if(released == kDerivedReleasesPerFrame || completed < copy.unboundFence)
        {
            ++m_derivedRelease.waitingForFrames;
            ++derived;
            continue;
        }

        // Ray tracing (membership, BLAS registry, micromap requests), wind poses and displacement entries. A copy left by a
        // swap retires with that swap's compacted membership; one left otherwise (its object deleted) waits for the next
        // residency candidate, which IsMeshInUse asks to compact the registry. A displaced material's copy also waits for the
        // displacement pass to drop its traced mesh (600 frames unused, as the pass does for every mesh).
        if(renderer.IsMeshInUse(mesh))
        {
            ++m_derivedRelease.heldByRenderer;

            if(++copy.heldSweeps == 3600)
            {
                Log::Info("UV tiling: an unused mesh copy (" + derived->first + ") is still referenced by the renderer after "
                    "3600 frames; it is freed once the renderer drops it.");
            }

            ++derived;
            continue;
        }

        renderer.NoteMeshEvicted(mesh);
        // Placed buffers return their ranges to Engine's heaps after the frames that used them; descriptors likewise.
        copy.asset->mesh.Shutdown();
        copy.asset->published = false;
        m_derivedByMesh.erase(&mesh);
        m_sharedBuiltinGeometry.erase(derived->first);
        derived = m_derivedMeshes.erase(derived);
        ++released;
        ++m_derivedRelease.released;
    }
}
