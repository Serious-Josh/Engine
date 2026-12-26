#include <optional>
#include "Debug/StreamingTelemetry.h"

#include "Renderer/Vertex.h"
#include "assets/CookedSurface.h"
#include "Scene/MeshResidency.h"
#include "Scene/ResidencyPacing.h"
#include "Core/Log.h"
#include "Scene/FileSceneRuntime.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Renderer/Preview/MaterialThumbnailValidation.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/SourceDigestMemo.h"

#include <Windows.h>
#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <limits>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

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

namespace
{
    // C9 (W-20b): released source pins close on a worker, so the main thread does not wait in CloseHandle (a batch releases one
    // pin per object). The pin's guarantee ends with its acceptance either way; the file stays open a little longer.
    // ENGINE_RESIDENCY_WORKER_CLOSE=0: closed where released (before C9).
    bool WorkerCloseEnabled()
    {
        static const bool enabled = []
        {
            const char* value = std::getenv("ENGINE_RESIDENCY_WORKER_CLOSE");
            return !value || value[0] != '0';
        }();
        return enabled;
    }

    // One thread closes the released handles, woken per release; Submitting a pool job per release cost as much as the close.
    class HandleCloser
    {
        public:
            HandleCloser() : m_thread([this] { Run(); }) {}

            ~HandleCloser()
            {
                {
                    const std::lock_guard lock(m_mutex);
                    m_stopping = true;
                }

                m_changed.notify_one();
                m_thread.join();
            }

            void Close(HANDLE handle)
            {
                {
                    const std::lock_guard lock(m_mutex);
                    m_handles.push_back(handle);
                }

                m_changed.notify_one();
            }

        private:
            void Run()
            {
                SetThreadDescription(GetCurrentThread(), L"Mesh source pin closer");
                std::vector<HANDLE> handles;

                while(true)
                {
                    {
                        std::unique_lock lock(m_mutex);
                        m_changed.wait(lock, [&] { return m_stopping || !m_handles.empty(); });
                        handles.swap(m_handles);

                        if(handles.empty() && m_stopping)
                        {
                            return;
                        }
                    }

                    for(HANDLE handle : handles)
                    {
                        CloseHandle(handle);
                    }

                    handles.clear();
                }
            }

            std::mutex m_mutex;
            std::condition_variable m_changed;
            std::vector<HANDLE> m_handles;
            bool m_stopping = false;
            std::thread m_thread;
    };

    void CloseOnWorker(HANDLE handle)
    {
        try
        {
            static HandleCloser closer;
            closer.Close(handle);
        }
        catch(...)
        {
            CloseHandle(handle);
        }
    }
}

MeshResidencySourceLock::~MeshResidencySourceLock()
{
    if(m_handle)
    {
        if(WorkerCloseEnabled())
        {
            CloseOnWorker(m_handle);
        }
        else
        {
            CloseHandle(m_handle);
        }
    }
}

std::optional<MeshResidencyCandidate> FileSceneAssetCatalog::DescribeMeshResidencyCandidate(
    std::string_view reference, const Mesh& mesh, std::string* error) const
{
    if (ClassifyMeshReference(reference) == MeshReferenceKind::Builtin && &mesh == FindBuiltinMesh(reference))
    {
        MeshResidencyCandidate candidate;
        // The receipt exposes the catalog's existing mutable runtime borrow;
        // this const observation never changes the primitive.
        candidate.mesh = const_cast<Mesh*>(&mesh);
        candidate.catalogIdentity = m_catalogIdentity;
        candidate.vertexAddress = mesh.GetVertexBufferAddress();

        candidate.indexAddress = mesh.GetIndexBufferAddress();
        candidate.sourceKind = MeshResidencyCandidate::SourceKind::Builtin;
        candidate.builtinReference = reference;
        auto source = ValidateMeshResidencyCandidate(candidate, reference, error);

        if (!source)
        {
            return std::nullopt;
        }

        return candidate;
    }

    for(const auto& [key, asset] : m_projectMeshes)
    {
        if(&asset->mesh != &mesh)
        {
            continue;
        }

        MeshResidencyCandidate candidate{key, &asset->mesh, m_catalogIdentity,
            mesh.GetVertexBufferAddress(), mesh.GetIndexBufferAddress()};
        if(asset->cooked)
        {
            candidate.sourceKind = MeshResidencyCandidate::SourceKind::Cooked;
            candidate.cooked = asset->cooked;
        }
        auto source = ValidateMeshResidencyCandidate(candidate, reference, error);

        if(!source)
        {
            return std::nullopt;
        }

        return candidate;
    }

    Fail(error, "Residency candidate is not a prepared supported mesh owned by this catalog.");
    return std::nullopt;
}

FileSceneAssetCatalog::ValidationPass::ValidationPass(const FileSceneAssetCatalog& catalog)
    : m_catalog(catalog)
{
    if(!catalog.m_validationPass)
    {
        catalog.m_validationPass.emplace();
        catalog.m_validationPass->owner = std::this_thread::get_id();
        catalog.m_validationPass->sources = std::exchange(catalog.m_heldSources, {});
        m_outermost = true;
    }
}

FileSceneAssetCatalog::ValidationPass::~ValidationPass()
{
    if(m_outermost)
    {
        if(m_catalog.m_holdMeshSources)
        {
            m_catalog.m_heldSources = std::move(m_catalog.m_validationPass->sources);
        }

        m_catalog.m_validationPass.reset(); // Releases every pass-held source pin that is not held.
    }
}

void FileSceneAssetCatalog::HoldMeshSources(bool hold)
{
    constexpr std::chrono::milliseconds HoldTime{250};
    m_holdMeshSources = hold;
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(m_heldSources, [&](const auto& entry) { return !hold || now - entry.second.lastUsed > HoldTime; });
}

bool FileSceneAssetCatalog::IsRecentReference(std::string_view reference) const
{
    constexpr std::chrono::seconds Lifetime{2};
    const std::scoped_lock lock(m_recentReferencesMutex);
    const auto found = m_recentReferences.find(std::string(reference));
    return found != m_recentReferences.end() && m_registry && found->second.registry == m_registry &&
        found->second.registryRevision == m_registry->GetRevision() && found->second.projectRoot.native() == m_projectRoot.native() &&
        std::chrono::steady_clock::now() - found->second.checked < Lifetime;
}

void FileSceneAssetCatalog::RememberReference(std::string_view reference) const
{
    const std::scoped_lock lock(m_recentReferencesMutex);
    m_recentReferences[std::string(reference)] = {m_registry, m_registry->GetRevision(), m_projectRoot,
        std::chrono::steady_clock::now()};
}

std::filesystem::path FileSceneAssetCatalog::CanonicalProjectRoot() const
{
    if(m_archiveScene)
    {
        return {}; // An archive has no folder; its assets are keyed by an empty one.
    }

    // The open project's folder keeps its place for the session; resolving it for each object of a streamed level took longer than
    // the rest of the object.
    const std::scoped_lock lock(m_canonicalRootMutex);

    if(m_canonicalRoot.first != m_projectRoot || m_canonicalRoot.second.empty())
    {
        m_canonicalRoot = {m_projectRoot, std::filesystem::canonical(m_projectRoot)};
    }

    return m_canonicalRoot.second;
}

FileSceneAssetCatalog::ValidationPassState* FileSceneAssetCatalog::ActiveValidationPass() const noexcept
{
    if(!m_validationPass || m_validationPass->owner != std::this_thread::get_id())
    {
        return nullptr;
    }

    return &*m_validationPass;
}

MeshResidencySourceLock FileSceneAssetCatalog::ValidateMeshResidencyCandidate(
    const MeshResidencyCandidate& candidate, std::string_view authoredReference, std::string* error) const
{
    if(error)
    {
        error->clear();
    }

    // UV tiling per object: a derived copy of the authored mesh is validated as the built-in geometry it is, under its own
    // reference, when it is a copy of exactly the reference the object authors.
    std::string_view reference = authoredReference;

    if(candidate.sourceKind == MeshResidencyCandidate::SourceKind::Builtin && candidate.builtinReference != authoredReference)
    {
        const auto derived = m_derivedMeshes.find(candidate.builtinReference);

        if(derived != m_derivedMeshes.end() && derived->second.base == authoredReference)
        {
            reference = candidate.builtinReference;
        }
    }

    const auto reject = [&](const std::string& message)
    {
        Fail(error, message);
        return MeshResidencySourceLock{};
    };

    if(!m_initialized || !candidate.catalogIdentity || candidate.catalogIdentity != m_catalogIdentity)
    {
        return reject("Residency candidate catalog lifetime is stale.");
    }

    if(m_archiveScene && candidate.sourceKind != MeshResidencyCandidate::SourceKind::Cooked)
        return reject("Archive catalogs accept only verified cooked candidates; no loose or builtin mesh fallback.");
    // Prove catalog ownership before dereferencing any copied mesh borrow.
    const Mesh* ownedMesh = nullptr;
    const ImportedMesh* ownedGeometry = nullptr;
    const bool builtin = candidate.sourceKind == MeshResidencyCandidate::SourceKind::Builtin;
    const bool cooked = candidate.sourceKind == MeshResidencyCandidate::SourceKind::Cooked;

    if (builtin)
    {
        if (ClassifyMeshReference(reference) != MeshReferenceKind::Builtin ||
            candidate.builtinReference != reference || !candidate.mesh || candidate.mesh != FindBuiltinMesh(reference) ||
            candidate.key != ProjectMeshCPUCache::Key{} || candidate.cooked)
        {
            return reject("Built-in residency reference or catalog geometry identity changed.");
        }

        ownedMesh = candidate.mesh;
        ownedGeometry = GetMeshGeometry(*ownedMesh);
    }
    else
    {
        const auto owned = m_projectMeshes.find(candidate.key);

        if ((!cooked && candidate.sourceKind != MeshResidencyCandidate::SourceKind::ProjectAsset) ||
            !candidate.builtinReference.empty() || (!m_registry && !m_archiveScene) || owned == m_projectMeshes.end() ||
            candidate.mesh != &owned->second->mesh || !owned->second->published || !owned->second->geometry)
        {
            return reject("Residency candidate is not retained and upload-complete in this catalog.");
        }

        const auto id = AssetID::ParseReference(reference);

        if (!id || id->ToReference() != reference || id->ToString() != std::get<1>(candidate.key))
        {
            return reject("Residency candidate authored AssetID does not match.");
        }

        if(cooked)
        {
            if(!candidate.cooked || candidate.cooked != owned->second->cooked)
            {
                return reject("Cooked candidate evidence is not the catalog's retained preparation receipt.");
            }

            std::string validation;
            if(!ValidateCookedMeshResidencyEvidence(*candidate.cooked, reference, &validation)) { return reject(validation); }
            ProjectMeshPreparationService::Identity identity;
            identity.sourceKind = MeshPreparationSourceKind::Cooked;
            identity.cooked = candidate.cooked->asset;

            if(candidate.key != identity.CacheKey())
            {
                return reject("Cooked candidate cache/payload compatibility identity differs.");
            }
        }
        else if(candidate.cooked || owned->second->cooked || std::get<5>(candidate.key) != MeshPreparationSourceKind::FBX ||
            !m_registry->Find(*id) || m_registry->Find(*id)->meshImportUnits != std::get<6>(candidate.key) ||
            std::get<3>(candidate.key) != ModelImporter::kImportRevision || std::get<4>(candidate.key) != MeshUVOrientation::FlipV)
        {
            return reject("FBX residency candidate import/source policy does not match.");
        }

        ownedMesh = &owned->second->mesh;
        ownedGeometry = owned->second->geometry.get();
    }

    auto* const checkedPass = !builtin && ResidencyPacing::CheckMeshesOnceEnabled() ? ActiveValidationPass() : nullptr;
    const std::uint64_t registryRevision = m_registry ? m_registry->GetRevision() : 0;
#ifndef NDEBUG
    static thread_local bool checkingAgain = false;
    const bool useChecked = checkedPass && !checkingAgain;
#else
    const bool useChecked = checkedPass != nullptr;
#endif

    if(const auto checked = useChecked ? checkedPass->checkedMeshes.find(ownedMesh) : decltype(checkedPass->checkedMeshes.end()){};
        useChecked && checked != checkedPass->checkedMeshes.end() && checked->second.reference == reference &&
        checked->second.vertexAddress == candidate.vertexAddress && checked->second.indexAddress == candidate.indexAddress &&
        checked->second.registryRevision == registryRevision && checked->second.cookedPreparation == candidate.cooked)
    {
        HANDLE handle = nullptr;

        if(!cooked && !DuplicateHandle(GetCurrentProcess(), static_cast<HANDLE>(checked->second.source->pin.m_handle),
            GetCurrentProcess(), &handle, 0, FALSE, DUPLICATE_SAME_ACCESS))
        {
            handle = nullptr;
        }

        MeshResidencySourceLock source(handle);

        if(cooked)
        {
            source.m_cookedPreparation = checked->second.cookedPreparation;
            source.m_cookedAcceptance = checked->second.cookedAcceptance;
        }

#ifndef NDEBUG
        checkingAgain = true;
        std::string again;
        const bool passes = static_cast<bool>(ValidateMeshResidencyCandidate(candidate, reference, &again));
        checkingAgain = false;

        if(!passes)
        {
            Log::Error("Residency mesh check: the kept answer differs from a whole check: " + again);
        }
#endif

        if(source)
        {
            return source;
        }
    }

    const auto& mesh = *ownedMesh;
    const auto& geometry = *ownedGeometry;
    std::string metadataError;

    if(!mesh.GetVertexBufferResource() || !mesh.GetIndexBufferResource() || !mesh.IsIndexed() ||
        !candidate.vertexAddress || !candidate.indexAddress ||
        candidate.vertexAddress != mesh.GetVertexBufferAddress() || candidate.indexAddress != mesh.GetIndexBufferAddress() ||
        mesh.GetVertexBufferDescriptorIndex() == UINT_MAX || mesh.GetIndexBufferDescriptorIndex() == UINT_MAX ||
        mesh.GetVertexStride() != sizeof(PackedVertex) || mesh.GetIndexFormat() != DXGI_FORMAT_R32_UINT ||
        mesh.GetVertexCount() != geometry.vertices.size() || mesh.GetIndexCount() != geometry.indices.size() ||
        !mesh.GetBounds().valid || mesh.GetMetadata() != geometry.metadata ||
        !ValidateMeshMetadata(mesh.GetMetadata(), mesh.GetIndexCount(), metadataError))
    {
        return reject("Residency candidate geometry/metadata is incomplete or changed: " + metadataError);
    }

    if (builtin)
    {
        // Immutable primitive geometry is catalog-owned for this lifetime. There
        // are no source bytes to lock/hash, and no synthetic Windows handle.
        MeshResidencySourceLock source;
        source.m_builtinValidated = true;
        return source;
    }

    if(cooked)
    {
        const auto& metadata = *candidate.cooked->metadata;
        const auto id = AssetID::ParseReference(reference);
        const auto* record = m_registry ? m_registry->Find(*id) : nullptr;

        if((m_archiveScene ? !ValidateArchiveMesh(reference,candidate.cooked->asset.get(),&metadata,error) :
            (!record || record->type != AssetType::Mesh || record->meshImportUnits != candidate.cooked->asset->units)) ||
            metadata.metadata != geometry.metadata ||
            metadata.vertexCount != geometry.vertices.size() || metadata.indexCount != geometry.indices.size() ||
            metadata.boundsMin.x != geometry.boundsMin.x || metadata.boundsMin.y != geometry.boundsMin.y ||
            metadata.boundsMin.z != geometry.boundsMin.z || metadata.boundsMax.x != geometry.boundsMax.x ||
            metadata.boundsMax.y != geometry.boundsMax.y || metadata.boundsMax.z != geometry.boundsMax.z)
        {
            return reject("Cooked catalog geometry, registration or CPU metadata is inconsistent.");
        }

        // Repeat current mapping acceptance under write/delete exclusion. The
        // coordinator holds this lease across its no-fail ownership transfer.
        MeshResidencySourceLock source;
        source.m_cookedPreparation = candidate.cooked;
        const auto acceptance = candidate.cooked->provider->PinAcceptance(*candidate.cooked->asset);
        if(acceptance.status != CookedMeshSource::Status::Success)
        {
            return reject(std::string(acceptance.message));
        }
        source.m_cookedAcceptance = acceptance.lease;

        if(checkedPass && source)
        {
            checkedPass->checkedMeshes.insert_or_assign(ownedMesh, ValidationPassState::CheckedMesh{std::string(reference),
                candidate.vertexAddress, candidate.indexAddress, registryRevision, nullptr, source.m_cookedPreparation,
                source.m_cookedAcceptance});
        }

        return source;
    }

    try
    {
        const auto id = AssetID::ParseReference(reference);
        const auto* record = m_registry ? m_registry->Find(*id) : nullptr;
        auto* pass = ActiveValidationPass();
        ValidationPassState::ResolvedSource resolution;
        const auto cachedResolution = pass ? pass->resolutions.find(std::string(reference)) :
            std::unordered_map<std::string, ValidationPassState::ResolvedSource>::iterator{};
        // ECS phase 9 (9e-0): a source's first use in the pass (its resolution, lock and digest below) is timed on its own.
        std::optional<StreamingTelemetry::Scope> firstUse;

        if(!pass || cachedResolution == pass->resolutions.end())
        {
            firstUse.emplace(StreamingTelemetry::Metric::MeshSourceFirstUseNs);
        }

        // S0.7A: the filesystem resolution runs once per reference per pass (canonicalization and resolution were the
        // dominant per-entry cost of each publication); the registry checks below still run for every call.
        // ECS phase 9 (9e-0): across passes too, while the registry and the project root are unchanged (SourceCacheEntry).
        const std::string key(reference);
        const auto cachedSource = m_sourceCache.find(key);
        const bool sourceCached = cachedSource != m_sourceCache.end() && m_registry && cachedSource->second.registry == m_registry &&
            cachedSource->second.registryRevision == m_registry->GetRevision() && cachedSource->second.projectRoot == m_projectRoot;

        if(pass && cachedResolution != pass->resolutions.end())
        {
            resolution = cachedResolution->second;
        }
        else if(sourceCached)
        {
            resolution.project = cachedSource->second.project;
            resolution.path = cachedSource->second.path;
        }
        else
        {
            resolution.project = CanonicalProjectRoot();
            const auto resolved = ProjectAssetResolver::Resolve(ProjectPaths(resolution.project), *m_registry, *id);

            if(resolved.status != AssetAvailability::Available)
            {
                m_sourceCache.erase(key);
                return reject("Residency candidate project, registration, type or contained source changed.");
            }

            resolution.path = resolved.resolvedPath;
        }

        if(resolution.project != std::get<0>(candidate.key) || !record || record->type != AssetType::Mesh ||
            _wcsicmp(resolution.path.extension().c_str(), L".fbx") != 0)
        {
            m_sourceCache.erase(key);
            return reject("Residency candidate project, registration, type or contained source changed.");
        }

        ValidationPassState::PinnedSource* pinned = nullptr;

        if(pass)
        {
            const auto found = pass->sources.find(resolution.path);
            pinned = found == pass->sources.end() ? nullptr : &found->second;

            if(pinned)
            {
                pinned->lastUsed = std::chrono::steady_clock::now();
            }
        }

        // A source already pinned by this pass is locked by duplicating the pass handle: the same file object, so writer
        // and deleter exclusion is continuous and the returned lock still owns its own handle beyond the pass.
        HANDLE handle = INVALID_HANDLE_VALUE;

        if(!pinned && !firstUse)
        {
            firstUse.emplace(StreamingTelemetry::Metric::MeshSourceFirstUseNs);
        }

        if(pinned)
        {
            if(!DuplicateHandle(GetCurrentProcess(), static_cast<HANDLE>(pinned->pin.m_handle), GetCurrentProcess(), &handle,
                0, FALSE, DUPLICATE_SAME_ACCESS))
            {
                handle = INVALID_HANDLE_VALUE;
            }
        }
        else
        {
            handle = CreateFileW(resolution.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        }

        if(handle == INVALID_HANDLE_VALUE)
        {
            return reject("Cannot lock residency source for freshness verification.");
        }

        MeshResidencySourceLock source(handle);

        if(pass && cachedResolution == pass->resolutions.end())
        {
            pass->resolutions.emplace(std::string(reference), resolution);
        }

        std::string digest;

        if(pinned)
        {
            digest = pinned->digest; // The pass pin has excluded writers since this digest.
        }
        else
        {
            // ECS phase 9 (9e-0): the locked file's identity; the same file as when its digest was taken reuses the digest.
            BY_HANDLE_FILE_INFORMATION information{};
            const bool identified = GetFileInformationByHandle(handle, &information) != 0;
            const std::uint64_t fileIndex = (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32) | information.nFileIndexLow;
            const std::uint64_t size = (static_cast<std::uint64_t>(information.nFileSizeHigh) << 32) | information.nFileSizeLow;
            const std::uint64_t writeTime = (static_cast<std::uint64_t>(information.ftLastWriteTime.dwHighDateTime) << 32) |
                information.ftLastWriteTime.dwLowDateTime;
            const auto entry = m_sourceCache.find(key);

            if(identified && entry != m_sourceCache.end() && !entry->second.digest.empty() && entry->second.path == resolution.path &&
                entry->second.volume == information.dwVolumeSerialNumber && entry->second.fileIndex == fileIndex &&
                entry->second.size == size && entry->second.writeTime == writeTime)
            {
                digest = entry->second.digest;
                StreamingTelemetry::Add(StreamingTelemetry::Metric::MeshSourceDigestReuses, 1);
            }
            else
            {
                // P4: the digest the preparation job already took of this file identity, or a new one.
                digest = SourceDigestMemo::Digest(resolution.path, handle);

                if(identified && m_registry)
                {
                    m_sourceCache[key] = SourceCacheEntry{m_registry, m_registry->GetRevision(), m_projectRoot, resolution.project,
                        resolution.path, information.dwVolumeSerialNumber, fileIndex, size, writeTime, digest};
                }
                else
                {
                    m_sourceCache.erase(key);
                }
            }

            // Open the pass pin while `source` still excludes writers, so exclusion is continuous from before the digest until
            // the pass ends (a duplicate of the lock: the same file object).
            if(pass)
            {
                HANDLE passHandle = INVALID_HANDLE_VALUE;

                if(!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &passHandle, 0, FALSE, DUPLICATE_SAME_ACCESS))
                {
                    passHandle = INVALID_HANDLE_VALUE;
                }

                if(passHandle != INVALID_HANDLE_VALUE)
                {
                    pass->sources.emplace(resolution.path,
                        ValidationPassState::PinnedSource{MeshResidencySourceLock(passHandle), digest,
                            std::chrono::steady_clock::now()});
                }
            }
        }

        if(digest != std::get<2>(candidate.key))
        {
            m_sourceCache.erase(key);
            return reject("Residency candidate source content changed; prepare a new candidate.");
        }

        if(checkedPass)
        {
            // Only while the pass itself keeps the file locked.
            if(const auto kept = checkedPass->sources.find(resolution.path); kept != checkedPass->sources.end())
            {
                checkedPass->checkedMeshes.insert_or_assign(ownedMesh, ValidationPassState::CheckedMesh{std::string(reference),
                    candidate.vertexAddress, candidate.indexAddress, registryRevision, &kept->second, nullptr, nullptr});
            }
        }

        return source;
    }
    catch(const std::exception& exception)
    {
        return reject("Residency source validation failed: " + std::string(exception.what()));
    }
}

Material* FileSceneAssetCatalog::ResolveResidencyMaterial(std::string_view reference, Material* retained, std::string* error)
{
    const auto effective = reference.empty() ? std::string_view("builtin:default") : reference;
    Material* resolved = ResolveMaterial(effective); // Existing type/containment and fallback policy.

    if(!resolved)
    {
        Fail(error, GetLastMaterialError());
        return nullptr;
    }

    if(!retained || retained == resolved)
    {
        return resolved;
    }

    const auto id = AssetID::ParseReference(effective);

    // Preserve a currently assigned fresh version, rather than reverting the
    // user's assignment to the ordinary material cache entry for the same AssetID.
    for(const auto& version : m_materialVersions)
    {
        if(id && version->assetID == id && version->projectIdentity == CanonicalProjectRoot() &&
            &version->material == retained)
        {
            return retained;
        }
    }

    Fail(error, "Current retained material does not belong to its authored asset reference.");
    return nullptr;
}

std::optional<MeshResidencyToken> FileSceneRuntime::PrepareMeshResidencyBatch(
    std::span<const MeshResidencyRequest> requests, FileSceneAssetCatalog& catalog, std::string* error,
    std::string* failedObjectID, MeshResidencySourcePins* pins)
{
    if(pins)
    {
        pins->locks.clear();
    }

    if(error)
    {
        error->clear();
    }

    if(failedObjectID)
    {
        failedObjectID->clear();
    }

    if(m_meshResidency || m_materialAssignment || HasPreparedScene() ||
        m_nextMeshResidency == (std::numeric_limits<std::uint64_t>::max)())
    {
        Fail(error, "Residency preparation requires no outstanding residency, scene preparation or material assignment.");
        return std::nullopt;
    }

    if(requests.empty() || requests.size() > MaxMeshResidencyBatch)
    {
        Fail(error, "Residency batch must contain between 1 and " + std::to_string(MaxMeshResidencyBatch) + " requests.");
        return std::nullopt;
    }

    // Every entry is validated and fully built before anything is staged, so a
    // failure leaves the runtime exactly as it was.
    MeshResidencyPreparation prepared;
    prepared.catalog = &catalog;
    prepared.entries.reserve(requests.size());

    // S0.3: entry validation only reads the runtime; its per-entry metadata lookups share one whole-scene validation.
    // The pass ends with this block, before the staging below mutates the runtime.
    std::optional<MetadataValidationPass> metadataPass(std::in_place, *this);

    // For `pins`: what ValidatePreparedMeshResidency checks beyond the entry's own preparation, each material once per batch.
    bool proven = pins != nullptr;
    MeshResidencySourcePins held;
    std::vector<const Mesh*> pinnedMeshes;
    std::vector<std::pair<std::string_view, const Material*>> checkedMaterials;
    const auto materialHolds = [&](std::string_view reference, const Material* material)
    {
        const std::pair check{reference, material};

        if(std::ranges::find(checkedMaterials, check) != checkedMaterials.end())
        {
            return true;
        }

        std::string ignored;

        if(!catalog.ValidateRetainedResidencyMaterial(reference, material, &ignored))
        {
            return false;
        }

        checkedMaterials.push_back(check);
        return true;
    };
    const auto entryHolds = [&](const MeshResidencyEntry& entry)
    {
        const SceneObjectMetadata& selection = entry.selection;
        const auto& slots = entry.candidate.mesh->GetMetadata().materialSlots;

        if((entry.candidate.sourceKind == MeshResidencyCandidate::SourceKind::Cooked && !m_cookedPublicationAuthorized) ||
            m_scene.GetSlots()[selection.runtimeIndex].GetMaterial() != entry.fallback ||
            selection.bindingRevision == (std::numeric_limits<std::uint64_t>::max)() ||
            entry.runtimeSlots.size() != slots.size() || !materialHolds(selection.materialReference, entry.fallback))
        {
            return false;
        }

        // Slots without an authored material hold the fallback, checked above.
        return std::ranges::all_of(selection.materialSlotBindings, [&](const auto& authored)
        {
            const auto staged = entry.runtimeSlots.find(authored.first);
            return staged != entry.runtimeSlots.end() && materialHolds(authored.second, staged->second);
        });
    };

    for(const auto& request : requests)
    {
        std::optional<MeshResidencySourceLock> pin;
        auto entry = PrepareMeshResidencyEntry(request, catalog, prepared.entries, error, proven ? &pin : nullptr);

        if(!entry)
        {
            if(failedObjectID)
            {
                *failedObjectID = request.selection.objectID;
            }

            return std::nullopt;
        }

        prepared.entries.push_back(std::move(*entry));
        proven = proven && pin && *pin && entryHolds(prepared.entries.back());

        if(proven && std::ranges::find(pinnedMeshes, request.candidate.mesh) == pinnedMeshes.end())
        {
            pinnedMeshes.push_back(request.candidate.mesh);
            held.locks.push_back(std::move(*pin));
        }
    }

    if(proven)
    {
        *pins = std::move(held);
    }

    metadataPass.reset();
    prepared.token = {m_instanceIdentity, m_nextMeshResidency, prepared.entries.size()};
    const auto token = prepared.token;
    m_meshResidency.emplace(std::move(prepared));
    ++m_nextMeshResidency;
    return token;
}

std::optional<MeshResidencyToken> FileSceneRuntime::PrepareMeshResidency(const SceneObjectMetadata& selection,
    FileSceneAssetCatalog& catalog, const MeshResidencyCandidate& candidate, std::string* error)
{
    const MeshResidencyRequest request{selection, candidate};
    return PrepareMeshResidencyBatch(std::span(&request, 1), catalog, error);
}

std::optional<FileSceneRuntime::MeshResidencyEntry> FileSceneRuntime::PrepareMeshResidencyEntry(
    const MeshResidencyRequest& request, FileSceneAssetCatalog& catalog, std::span<const MeshResidencyEntry> staged,
    std::string* error, std::optional<MeshResidencySourceLock>* pin) const
{
    const auto& selection = request.selection;
    const auto& candidate = request.candidate;
    // ECS phase 9 (9c-3): an authored object by its ID, a runtime slot by its slot and entity.
    const auto current = ResolveResidencySelection(selection, error);

    if(!current || current->runtimeIdentity != selection.runtimeIdentity || current->sceneID != selection.sceneID ||
        current->structureRevision != selection.structureRevision || current->runtimeIndex != selection.runtimeIndex ||
        current->meshReference != selection.meshReference || current->bindingRevision != selection.bindingRevision ||
        current->materialReference != selection.materialReference || current->materialSlotBindings != selection.materialSlotBindings)
    {
        Fail(error, "Residency object session, authored assignment or binding revision is stale.");
        return std::nullopt;
    }

    const bool repeated = std::any_of(staged.begin(), staged.end(), [&](const MeshResidencyEntry& entry)
    {
        return entry.selection.runtimeIndex == current->runtimeIndex;
    });

    if(repeated)
    {
        Fail(error, "Residency batch names the same object more than once: " + current->objectID);
        return std::nullopt;
    }

    const auto& object = m_scene.GetSlots()[current->runtimeIndex];

    if(object.AreMaterialsDeferred())
    {
        Fail(error,"Packaged material references are deferred; mesh publication cannot substitute loose/default materials.");
        return std::nullopt;
    }

    // UV tiling per object (SurfaceUVPresenter): a resident object may also swap between its authored mesh and a derived copy
    // of it (baked texture coordinates). The old mesh stays drawn until this publication replaces it.
    const bool replacement = current->GetMeshResidency(object) == SceneMeshResidency::Resident &&
        object.GetMesh() != candidate.mesh && catalog.AcceptsMeshFor(object.GetMesh(), current->meshReference);

    if(current->GetMeshResidency(object) != SceneMeshResidency::Pending && !replacement)
    {
        Fail(error, "Residency preparation requires a nonempty authored mesh assignment with no resident geometry.");
        return std::nullopt;
    }

    auto source = catalog.ValidateMeshResidencyCandidate(candidate, current->meshReference, error);

    if(!source)
    {
        return std::nullopt;
    }

    const auto& slots = candidate.mesh->GetMetadata().materialSlots;

    for(const auto& [slotID, reference] : current->materialSlotBindings)
    {
        const bool exists = std::any_of(slots.begin(), slots.end(), [&](const auto& slot) { return slot.id == slotID; });

        if(!exists)
        {
            Fail(error, "Authored material-slot override is unknown to the arriving mesh: " + slotID);
            return std::nullopt;
        }
    }

    MeshResidencyEntry prepared;
    prepared.selection = *current;
    prepared.candidate = candidate;
    prepared.originalMesh = replacement ? object.GetMesh() : nullptr;

    prepared.fallback = catalog.ResolveResidencyMaterial(current->materialReference, object.GetMaterial(), error);

    if(!prepared.fallback)
    {
        return std::nullopt;
    }

    for(const auto& slot : slots)
    {
        Material* material = prepared.fallback;
        const auto authored = current->materialSlotBindings.find(slot.id);

        if(authored != current->materialSlotBindings.end())
        {
            const auto retained = object.GetSlotMaterials().find(slot.id);
            material = catalog.ResolveResidencyMaterial(authored->second,
                retained == object.GetSlotMaterials().end() ? nullptr : retained->second, error);

            if(!material)
            {
                return std::nullopt;
            }
        }

        prepared.runtimeSlots.emplace(slot.id, material);
    }

    prepared.committedSlots = prepared.runtimeSlots;
    prepared.originalSlots = object.GetSlotMaterials();
    if(candidate.sourceKind == MeshResidencyCandidate::SourceKind::Cooked &&
        !catalog.ValidateMeshResidencyCandidate(candidate, current->meshReference, error))
    {
        // Recheck after fallible material work; never substitute a new mapping.
        return std::nullopt;
    }

    if(pin)
    {
        pin->emplace(std::move(source));
    }

    return prepared;
}

bool FileSceneRuntime::ValidatePreparedMeshResidencyTransaction(const MeshResidencyToken& token,
    const FileSceneAssetCatalog& catalog, std::string* error) const
{
    if(error)
    {
        error->clear();
    }

    if(!m_meshResidency || m_meshResidency->token != token || token.runtimeIdentity != m_instanceIdentity ||
        token.entryCount != m_meshResidency->entries.size() || m_materialAssignment || HasPreparedScene())
    {
        return Fail(error, "Residency commit token is stale or another scene transaction is outstanding.");
    }

    if(m_meshResidency->catalog != &catalog)
    {
        return Fail(error, "Residency object, catalog, authored reference or binding revision changed before publication.");
    }

    // One increment per batch: a single exhaustion check covers the commit.
    if(m_residencyRevision == (std::numeric_limits<std::uint64_t>::max)())
    {
        return Fail(error, "Residency pending bindings changed or revision identities are exhausted.");
    }

    return true;
}

std::optional<SceneObjectMetadata> FileSceneRuntime::ValidatePreparedMeshResidencyEntry(
    const MeshResidencyEntry& prepared, const FileSceneAssetCatalog& catalog, std::string* error) const
{
    const auto current = ResolveResidencySelection(prepared.selection, error);

    if(!current || m_meshResidency->catalog != &catalog || current->sceneID != prepared.selection.sceneID ||
        current->runtimeIdentity != prepared.selection.runtimeIdentity ||
        current->structureRevision != prepared.selection.structureRevision ||
        current->runtimeIndex != prepared.selection.runtimeIndex ||
        current->bindingRevision != prepared.selection.bindingRevision ||
        current->meshReference != prepared.selection.meshReference ||
        current->materialReference != prepared.selection.materialReference ||
        current->materialSlotBindings != prepared.selection.materialSlotBindings)
    {
        Fail(error, "Residency object, catalog, authored reference or binding revision changed before publication.");
        return {};
    }

    const auto& object = m_scene.GetSlots()[current->runtimeIndex];

    const bool unchangedMesh = prepared.originalMesh ? object.GetMesh() == prepared.originalMesh :
        current->GetMeshResidency(object) == SceneMeshResidency::Pending;

    if(!unchangedMesh || object.GetMaterial() != prepared.fallback ||
        object.GetSlotMaterials() != prepared.originalSlots ||
        current->bindingRevision == (std::numeric_limits<std::uint64_t>::max)())
    {
        Fail(error, "Residency pending bindings changed or revision identities are exhausted.");
        return {};
    }

    return current;
}

bool FileSceneRuntime::ValidatePreparedMeshResidencyIdentity(const MeshResidencyToken& token,
    const FileSceneAssetCatalog& catalog, std::string* error, std::string* failedObjectID) const
{
    if(!ValidatePreparedMeshResidencyTransaction(token, catalog, error))
    {
        return false;
    }

    for(const auto& prepared : m_meshResidency->entries)
    {
        if(!ValidatePreparedMeshResidencyEntry(prepared, catalog, error))
        {
            if(failedObjectID)
            {
                *failedObjectID = prepared.selection.objectID;
            }

            return false;
        }
    }

    return true;
}

MeshResidencySourceLock FileSceneRuntime::ValidatePreparedMeshResidencySources(const MeshResidencyEntry& prepared,
    const SceneObjectMetadata& current, FileSceneAssetCatalog& catalog, std::string* error) const
{
    if(prepared.candidate.sourceKind == MeshResidencyCandidate::SourceKind::Cooked && !m_cookedPublicationAuthorized)
    {
        Fail(error, "Cooked residency publication requires Engine archive bootstrap authorization.");
        return {};
    }

    auto source = catalog.ValidateMeshResidencyCandidate(prepared.candidate, current.meshReference, error);

    if(!source || !catalog.ValidateRetainedResidencyMaterial(current.materialReference, prepared.fallback, error))
    {
        return {};
    }

    const auto& slots = prepared.candidate.mesh->GetMetadata().materialSlots;

    if (prepared.runtimeSlots != prepared.committedSlots || prepared.runtimeSlots.size() != slots.size())
    {
        Fail(error, "Residency staged binding maps are incomplete or inconsistent.");
        return {};
    }

    for (const auto& slot : slots)
    {
        const auto staged = prepared.runtimeSlots.find(slot.id);
        const auto authored = current.materialSlotBindings.find(slot.id);
        const auto reference = authored == current.materialSlotBindings.end() ?
            std::string_view(current.materialReference) : std::string_view(authored->second);

        if (staged == prepared.runtimeSlots.end() ||
            !catalog.ValidateRetainedResidencyMaterial(reference, staged->second, error) ||
            (authored == current.materialSlotBindings.end() && staged->second != prepared.fallback))
        {
            Fail(error, "Residency effective slot binding is stale: " + slot.id);
            return {};
        }
    }

    return source;
}

MeshResidencySourcePins FileSceneRuntime::ValidatePreparedMeshResidency(const MeshResidencyToken& token,
    FileSceneAssetCatalog& catalog, std::string* error, std::string* failedObjectID) const
{
    if(!ValidatePreparedMeshResidencyTransaction(token, catalog, error))
    {
        return {};
    }

    const auto& entries = m_meshResidency->entries;
    MeshResidencySourcePins pins;
    std::vector<const Mesh*> pinnedMeshes;
    pins.locks.reserve(entries.size());
    pinnedMeshes.reserve(entries.size());

    for(const auto& prepared : entries)
    {
        const auto current = ValidatePreparedMeshResidencyEntry(prepared, catalog, error);
        auto source = current ? ValidatePreparedMeshResidencySources(prepared, *current, catalog, error) :
            MeshResidencySourceLock{};

        if(!source)
        {
            if(failedObjectID)
            {
                *failedObjectID = prepared.selection.objectID;
            }

            return {};
        }

        // Entries sharing a source mesh keep the first pin; it was acquired
        // before the later entries were validated, so exclusion is continuous.
        if(std::find(pinnedMeshes.begin(), pinnedMeshes.end(), prepared.candidate.mesh) == pinnedMeshes.end())
        {
            pinnedMeshes.push_back(prepared.candidate.mesh);
            pins.locks.push_back(std::move(source));
        }
    }

    return pins;
}

bool FileSceneRuntime::CommitMeshResidency(const MeshResidencyToken& token, FileSceneAssetCatalog& catalog, std::string* error)
{
    const EcsShadowScope ecsShadow(*this, "CommitMeshResidency");
    // ECS phase 6 (6f): whether the validated index and the retained hierarchy described the document before this commit. The
    // commit changes only the published objects' runtime bindings, which ValidatePreparedMeshResidency proves; the document,
    // its order and its metadata are unchanged, so both are kept under the new key instead of a whole revalidation.
    const auto storageBefore = CaptureMetadataFingerprint();
    const bool indexWasCurrent = m_validatedIndex && m_validatedIndex->valid && m_validatedIndex->storage == storageBefore &&
        m_validatedIndex->editRevision == m_fileScene.GetEditRevision() && m_validatedIndex->validityEpoch == m_validityEpoch;
    const bool hierarchyWasCurrent = indexWasCurrent && m_retainedHierarchy && m_retainedHierarchy->storage == storageBefore &&
        m_retainedHierarchy->editRevision == m_fileScene.GetEditRevision() && m_retainedHierarchy->validityEpoch == m_validityEpoch;

    InvalidateValidatedObjects(); // Revised S0.3: runtime bindings or presentation change here.

    if (m_scene.HasPhysicsPresentation())
        return Fail(error, "Active physics presentation requires coordinated renderer residency publication.");
    auto sources = ValidatePreparedMeshResidency(token, catalog, error);

    if (!sources)
    {
        return false;
    }

    ApplyPreparedMeshResidency();

    if(indexWasCurrent && LightExtractionEnabled())
    {
        m_validatedIndex->storage = CaptureMetadataFingerprint();
        m_validatedIndex->validityEpoch = m_validityEpoch;

        if(hierarchyWasCurrent)
        {
            m_retainedHierarchy->storage = m_validatedIndex->storage;
            m_retainedHierarchy->validityEpoch = m_validityEpoch;
        }

#ifndef NDEBUG
        // ECS phase 6 Debug compare: the kept index equals a whole validation.
        if(SceneEcsShadow::CheckEnabled())
        {
            std::vector<Ecs::Entity> fresh(m_scene.GetSlots().Count(), Ecs::NullEntity);
            Ecs::Entity unused = Ecs::NullEntity;
            std::string freshError;

            if(!ValidateObjectMetadataStateFully(std::nullopt, unused, &freshError, &fresh) || fresh != m_validatedIndex->byIndex)
            {
                SceneEcsShadow::ReportFailure("CommitMeshResidency", "the kept validated index differs from a whole validation");
                m_validatedIndex.reset();
                m_retainedHierarchy.reset();
            }
        }
#endif
    }

    return true;
}

void FileSceneRuntime::ApplyPreparedMeshResidency() noexcept
{
    // FINAL ACCEPTANCE: the coordinator has established matching renderer/DXR
    // readiness for every entry, outside recording, with every source pinned.
    // Only no-throw swaps, pointer assignments and counters follow; the entries
    // vector is iterated, never resized. Transforms, names and order are untouched.
    static_assert(std::is_nothrow_swappable_v<std::map<std::string, Material*>>);

    for(auto& prepared : m_meshResidency->entries)
    {
        const auto index = prepared.selection.runtimeIndex;
        auto& committed = m_scene.MutableCommittedBinding(index);

        m_scene.SwapSlotMaterials(index, prepared.runtimeSlots);
        committed.slotMaterials.swap(prepared.committedSlots);
        m_scene.SetSlotMesh(index, prepared.candidate.mesh);
        committed.mesh = prepared.candidate.mesh;
        ++m_scene.MutableBindingRevision(index);
    }

    // Consumers compare this revision for change, so one increment per batch
    // invalidates every outstanding snapshot.
    ++m_residencyRevision;
    m_meshResidency.reset();
}

void FileSceneRuntime::CancelMeshResidency() noexcept
{
    m_meshResidency.reset(); // Catalog ownership is unchanged; no GPU resource is released.
}

bool FileSceneAssetCatalog::ValidateRetainedResidencyMaterial(std::string_view reference,
    const Material* material, std::string* error) const
{
    const auto effective = reference.empty() ? std::string_view("builtin:default") : reference;
    if(m_archiveScene && effective != "builtin:default")
    {
        const auto id = AssetID::ParseReference(effective);
        const auto* entry = id ? m_archiveScene->provider->ArchiveEntry(*id) : nullptr;
        if(!entry || entry->type != EngineAssetPak::Type::Material || entry->payloadVersion != CookedSurface::Version || !material)
            return Fail(error,"Packaged material identity/admission missing.");
        const auto cached = m_projectMaterials.find({std::filesystem::path{},id->ToString()});
        const auto digest = m_admittedMaterialDigests.find(id->ToString());
        return (cached != m_projectMaterials.end() && &cached->second == material && digest != m_admittedMaterialDigests.end() &&
            digest->second == CookedSurface::Identity(*m_archiveScene->provider,*id)) || Fail(error,"Packaged material snapshot or ownership stale.");
    }

    if (!m_initialized || !material || !ValidateMetadataMaterialReference(effective, error))
    {
        Fail(error, "Residency material reference or retained binding is unavailable.");
        return false;
    }

    if (effective == "builtin:default")
    {
        if (material != &m_defaultMaterial)
        {
            return Fail(error, "Residency default material ownership changed.");
        }

        return true;
    }

    const auto id = AssetID::ParseReference(effective);
    // H1: the validation pass's canonical root when one is open (publication validates every staged entry in one pass),
    // else resolved now; a root that cannot be resolved fails as before.
    std::filesystem::path root;
    bool rootResolved = false;

    try
    {
        root = CanonicalProjectRoot();
        rootResolved = true;
    }
    catch(const std::exception&)
    {
    }

    if (!id || !rootResolved)
    {
        return Fail(error, "Residency material project identity is unavailable.");
    }

    const auto cached = m_projectMaterials.find({root, id->ToString()});

    if (cached != m_projectMaterials.end() && &cached->second == material)
    {
        return true;
    }

    for (const auto& version : m_materialVersions)
    {
        if (version->assetID == id && version->projectIdentity == root && &version->material == material)
        {
            return true;
        }
    }

    return Fail(error, "Residency material does not belong to its current authored reference.");
}
