#pragma once

#include "Scene/SceneIdentity.h"
#include "Renderer/RayTracing/BottomLevelAccelerationStructure.h"
#include <wrl/client.h>
#include "Renderer/ComputePipeline.h"
#include "Renderer/RayTracing/TopLevelAccelerationStructure.h"
#include "Renderer/RayTracing/ChunkedTable.h"
#include "Renderer/RayTracing/StagingRing.h"
#include "Renderer/Mesh.h"
#include "Renderer/CommandContext.h"
#include "Renderer/StructuredBuffer.h"
#include "Scene/RenderSlotTable.h"
#include "Renderer/ShaderData.h"
#include "assets/MeshMetadata.h"
#include "Scene/MeshResidency.h"
#include "Ecs/Entity.h"

#include <d3d12.h>
#include <algorithm>
#include <array>
#include <climits>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>

class Mesh;
class Scene;
class RenderSlotView;
struct Material;
class ResourceUploader;
struct RayTracingInstanceData;
class DescriptorHeap;
class CommandContext;
class Renderer;
class ShaderLibrary;
class FileSceneRuntime;
class FileSceneAssetCatalog;
struct SceneObjectMetadata;
class BLASMemoryPool;
class UploadBuffer;
class OpacityMicromapCache;

struct SceneBLASRetirementBatchIdentity
{
    std::uint64_t sceneLifetime = 0;

    BLASRetirementBatchIdentity blas{};
};

// SetMaskedMaterials entries: 0 opaque, else traced non-opaque. F4 Cutout shadows (decision N4) tell the forward kinds apart.
inline constexpr std::uint8_t MaskedMaterialMasked = 1;
inline constexpr std::uint8_t MaskedMaterialForward = 2;
// A forward material with shadow mode Cutout: an instance whose slot materials are all forward, at least one of them
// Cutout, is traced by shadow rays only (RayTracingInstanceDescription::shadowRaysOnly).
inline constexpr std::uint8_t MaskedMaterialForwardCutout = 3;

class RayTracingSceneResources
{
    struct CandidateState;

    public:
    // ECS phase 6 (6b): the instance of a tombstoned render slot keeps its place and InstanceID but no ray sees it (mask 0); the
    // next TLAS update writes it (the slot is in the scene's changed transforms). No-op for a slot without an instance.
    void MaskInstance(std::size_t renderObjectID) noexcept;
    // ECS phase 6 (6f): `count` empty render slots appended to the active membership (no instance, no material binding), so it
    // matches a scene whose free slots grew; the GPU tables are unchanged (no instance reads the new slots' records). False when
    // there is no membership.
    bool AppendEmptySlots(std::size_t count);
    // Diagnostics: the TLAS instance mask of a render slot (-1 without an instance).
    int GetInstanceMask(std::size_t renderObjectID) const noexcept;

    // Diagnostics: the active membership's resident TLAS instances (placeholders not counted; 0 without one).
    std::size_t GetActiveInstanceCount() const noexcept
    {
        return m_membership ? ResidentInstanceCount(*m_membership) : 0;
    }

    // ECS phase 9 (9b-3): the TLAS instance array is indexed by render slot (instance i is slot i) and has headroom: slots
    // with nothing to draw, and the capacity beyond the last slot, are placeholder instances (PlaceholderBottomLevel, mask 0).
    // A membership change that keeps the live TLAS refits it; above this fraction of its instances having changed BLAS since
    // its last build (placeholder <-> mesh refits enlarge BVH nodes), the next membership builds a new TLAS instead. Planned
    // at 0.25; lowered to 0.15 because at 23% refits the ray-tracing passes measured about 10% slower than after a whole build
    // (ManyLight_1024), while 12-14% showed no difference within the noise (ECS_Phase9_Record.md, 9b-3b).
    static constexpr double TLASRefitRebuildFraction = 0.15;

    // Diagnostics (harness): the next residency candidate builds a whole TLAS instead of keeping the live one.
    bool m_forceTopLevelRebuildForTesting = false;

    // True while an adopted membership's changed instances still wait for the per-frame TLAS update.
    bool HasPendingInstanceChanges() const noexcept
    {
        return m_membership && !m_membership->pendingInstances.empty();
    }

    // True while the membership's instance opacity flags do not reflect the current masked materials (SetMaskedMaterials)
    // or (P-17) some meshes' micromap answers (NoteMicromapsChanged): the per-frame TLAS update applies them.
    bool HasPendingOpacityFlags() const noexcept
    {
        return m_membership && (m_membership->maskedMaterialRevision != m_maskedMaterialRevision ||
            !m_micromapChangedMeshes.empty() || !m_micromapChangedMaterials.empty() || !m_micromapChangedLevels.empty());
    }

    // Masked materials: which material table indices are masked (non-zero entries: MaskedMaterial*), and a revision that changes when that
    // set changes or (M5) when the opacity micromap cache may answer differently (0 while no material is masked). The
    // per-frame Update gives every instance whose slot materials include a masked one its opacity-micromap BLAS when one
    // is ready (OpacityMicromapCache::Acquire; flags none, the micromaps decide and unknown micro-triangles run the alpha
    // test), and otherwise D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE on its shared BLAS, so every candidate runs the
    // alpha test (MaterialAlphaTest.hlsli); all other instances stay opaque.
    void SetMaskedMaterials(std::vector<std::uint8_t> maskedMaterials, std::uint64_t revision)
    {
        m_maskedMaterials = std::move(maskedMaterials);
        m_maskedMaterialRevision = revision;
    }

    std::uint64_t GetMaskedMaterialRevision() const noexcept
    {
        return m_maskedMaterialRevision;
    }

    // P-17: only these meshes' and these materials' micromap answers changed (OpacityMicromapCache::TakeChangedMeshes,
    // TakeChangedMaterials) while the masked set did not: the next Update revisits only the instances whose mesh, or one of
    // its levels, is among them or is drawn by some instance with one of the materials (every instance of such a mesh, so
    // its registry and level BLAS donations are decided over all of them), instead of the whole membership. A full pass
    // covers them too.
    void NoteMicromapsChanged(const std::vector<const Mesh*>& meshes, const std::vector<unsigned int>& materials)
    {
        m_micromapChangedMeshes.insert(meshes.begin(), meshes.end());
        m_micromapChangedMaterials.insert(materials.begin(), materials.end());
    }

    // P-17 verification: a summary of every instance's opacity state (flags, mask, whether it reaches micromaps through its
    // own OMM BLAS or a donated registry or level BLAS), comparable between runs.
    std::string OpacityStateSummaryForTesting() const;

    // The capacity a membership of `slots` slots builds with.
    static std::size_t TLASInstanceCapacity(std::size_t slots) noexcept
    {
        return slots + (std::max)(std::size_t{64}, slots / 16);
    }

    // Diagnostics: the active TLAS's instance count, placeholders included.
    std::size_t GetTLASInstanceCapacity() const noexcept
    {
        return m_membership ? m_membership->instances.size() : 0;
    }

    // The placeholder BLAS every membership's TLAS (and the ReSTIR PT history TLAS) gives placeholder instances.
    const BottomLevelAccelerationStructure* GetPlaceholderBottomLevel() const noexcept
    {
        return m_placeholderBottomLevel.get();
    }

    struct ResidencyProposal
    {
        std::string objectID;
        // ECS phase 9 (9c-3): a runtime slot's proposal names its entity and slot (FileSceneRuntime::ResolveResidencyIdentity);
        // Null for an authored object.
        Ecs::Entity entity{};
        std::size_t slot = 0;
        // Catalog-owned, already uploaded geometry; no import/upload here.
        MeshResidencyCandidate mesh;
        // The object as the caller just checked it, with its mesh and materials, while the caller keeps the sources pinned; null:
        // checked here. Valid only while the candidate is prepared.
        const SceneObjectMetadata* checked = nullptr;
    };

    class ReplacementCandidate
    {
    public:
        ReplacementCandidate() = default;
        ReplacementCandidate(const ReplacementCandidate&) = delete;
        ReplacementCandidate& operator=(const ReplacementCandidate&) = delete;
        ReplacementCandidate(ReplacementCandidate&&) noexcept = default;
        ReplacementCandidate& operator=(ReplacementCandidate&&) noexcept = default;

    private:
        friend class RayTracingSceneResources;
        friend class Renderer;
        friend class SceneMembershipPublication;
        std::uint64_t m_rendererLifetime = 0;
        std::shared_ptr<CandidateState> m_state;
    };

    // ECS phase 9 (9c-6): no NeedsTransformRefresh; moved presentation is written by the adoption's first update (9c-2).
    enum class CandidateStatus { Pending, Ready, Stale, Failed };

    // Every scene object takes part in each candidate, so the candidate's dense per-object work is bounded by the largest
    // runtime the Engine admits (MaximumResidentEntities, 8c; asserted equal where both are visible). Content-dependent storage
    // stays bounded by the metadata, table and AS byte budgets below, which are limits, not allocations.
    static constexpr std::size_t MaxCandidateObjects = 65536;
    // Bounded batch target, not an architectural constant: every proposal is
    // charged against the metadata/table/AS budgets below, and a candidate
    // retires one membership whatever its size. W6.4: the Engine sizes batches
    // by a frame budget up to this bound.
    static constexpr std::size_t MaxCandidateProposals = 1024;
    // About 3 KiB of the conservative copy estimate per object with short identifiers and one sphere mesh (measured), more with
    // World identifiers and long names: 8 KiB per object at the object bound keeps headroom for both.
    static constexpr std::size_t MaxCandidateMetadataBytes = 8 * 1024 * MaxCandidateObjects;
    static constexpr std::size_t MaxCandidateTableBytes = 16 * 1024 * 1024;
    // Memory expansion phase B: what one candidate may build in new acceleration-structure memory comes from the budget
    // service's acceleration-structure category (MemoryBudget.h): its remaining budget, clamped between
    // MinimumCandidateASBytes (so any ordinary mesh can still become resident) and MaxCandidateASBytes, the per-candidate work
    // bound that keeps one candidate's builds within a frame (W6.4 batches by it). Without a budget, the work bound.
    static constexpr std::size_t MaxCandidateASBytes = 256 * 1024 * 1024;
    static constexpr std::size_t MinimumCandidateASBytes = 64 * 1024 * 1024;
    static std::size_t CandidateASByteLimit();

    bool Initialize(
      ID3D12Device5* device,
      ID3D12GraphicsCommandList4* commandList,
      ResourceUploader& uploader,
      DescriptorHeap& descriptorHeap,
      const Scene& scene);
    bool Update(
        ID3D12GraphicsCommandList4* commandList,
        unsigned int frameIndex,
        const Scene& scene);
    // UNUSED. Synchronizes every registered instance from the current scene
    // and refreshes all BLAS addresses with one TLAS Update/upload write.
    // Caller must fence-acquire frameIndex before invocation and keep its
    // instance upload untouched until GPU completion. Queue order alone
    // does not protect CPU writes. Failure after TLAS mutation is fail-closed,
    // like Update(); no rollback or submission is performed here.
    bool UpdateTransformsAndRefreshTLASReferences(
        ID3D12GraphicsCommandList4* commandList,
        unsigned int frameIndex,
        const Scene& scene);
    bool RebuildMeshBLAS(
        ID3D12Device5* device,
        ID3D12GraphicsCommandList4* commandList,
        const Mesh* mesh);
    // Provisional counts are validated by BLAS construction, never published to Mesh.
    bool RebuildMeshBLAS(
        ID3D12Device5* device,
        ID3D12GraphicsCommandList4* commandList,
        const Mesh* mesh,
        const RayTracingGeometryCounts& counts);

    bool RefreshTLASReferences(
        ID3D12GraphicsCommandList4* commandList,
        unsigned int frameIndex);

    void ReleaseRetiredBLASResources();
    // UNUSED selective ownership path. Requires exactly one retired batch
    // across this scene, belonging to the registered expected mesh. Invalid
    // on overlap, release-all, duplicate release, shutdown/reinitialization.
    // Caller separately proves GPU completion and absence of old references.
    SceneBLASRetirementBatchIdentity GetExclusiveRetirementBatch(const Mesh* mesh) const;
    bool ValidateRetirementBatch(
        const Mesh* mesh,
        SceneBLASRetirementBatchIdentity identity) const;
    bool ReleaseRetirementBatch(
        const Mesh* mesh,
        SceneBLASRetirementBatchIdentity identity,
        bool gpuCompletionConfirmed,
        bool referencesSafe);

    // Identity of the active TLAS's last successful build or update recording
    // (TopLevelAccelerationStructure::GetRecordingIdentity).
    std::uint64_t GetTLASRecordingIdentity() const
    {
        return m_membership->topLevel.GetRecordingIdentity();
    }

    // PT.2A: the active TLAS's geometry identity (TopLevelAccelerationStructure::GetGeometryIdentity).
    std::uint64_t GetTLASGeometryIdentity() const
    {
        return m_membership->topLevel.GetGeometryIdentity();
    }

    // ECS phase 9 (9b-2): the render slots whose ray-traced geometry (BLAS, mask, membership) changed between the geometry
    // identity `since` and the active one, appended to `slots` (unsorted, may repeat). False when the chain of logged changes
    // does not reach the active identity (an unlogged change: a whole scene build, a BLAS refresh, more than the log holds):
    // the caller must treat the change as global. True with nothing appended when the identity is unchanged.
    bool CollectGeometryChanges(std::uint64_t since, std::vector<std::uint32_t>& slots) const;

    // Threads phase 8: replaces BLASes built with ALLOW_COMPACTION (thread cells) by compacted copies, one step per frame,
    // recorded into the frame's command list before its TLAS update: read the compacted sizes of up to
    // CompactionBatchBytes of source BLASes, then copy them (once the sizes are back), then swap each BLAS to its copy
    // (once the copies completed) and queue its instances for the next TLAS update. Steps wait while a residency candidate
    // is outstanding (it validates the BLAS addresses it pinned). The old result stays pinned until the TLAS no longer
    // references it and a later fence completed. CommitBLASCompactionSubmission follows the frame's submission.
    static constexpr std::uint64_t CompactionBatchBytes = 64ull * 1024ull * 1024ull;
    static constexpr std::uint32_t CompactionSlots = 256;
    void AdvanceBLASCompaction(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList,
        std::uint64_t submissionLifetime, std::uint64_t lastSubmittedFence, std::uint64_t completedFence);
    void CommitBLASCompactionSubmission(bool executed, std::uint64_t submissionLifetime, std::uint64_t fence);

    // Every BLAS built from here on places its result in this pool (null: a committed buffer per BLAS). The pool must
    // outlive every BLAS, so its owner sets it once and shuts it down after this object's final Shutdown.
    void SetBLASMemoryPool(BLASMemoryPool* pool)
    {
        m_blasMemoryPool = pool;
    }

    // M5: the opacity micromap cache masked instances take their OMM BLASes from (null or disabled: the exact alpha test
    // only). Its owner sets it once; this object releases the cache's entries at Shutdown.
    void SetOpacityMicromaps(OpacityMicromapCache* cache)
    {
        m_opacityMicromaps = cache;
    }

    // ECS phase 9 (9b-4): the state the lookup tables rest in between uses: shader-readable and a copy source, so a residency
    // candidate copies them into its own tables on the GPU without a transition.
    static constexpr D3D12_RESOURCE_STATES TableReadState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE;

    // ECS phase 9 (9b-4): the shader library the record fix-up pass (RayTracingRecordFixup.hlsl) compiles from.
    void SetShaderLibrary(ShaderLibrary* shaderLibrary) noexcept
    {
        m_shaderLibrary = shaderLibrary;
    }

    // ECS phase 9 (9b-3): where the placeholder BLAS's mesh is uploaded (the renderer's synchronous uploader and its
    // resource heap). The placeholder is created with the first TLAS build, the scene's or a residency candidate's.
    void SetPlaceholderSources(ResourceUploader* uploader, DescriptorHeap* descriptorHeap) noexcept
    {
        m_placeholderUploader = uploader;
        m_placeholderDescriptorHeap = descriptorHeap;
    }

    void Shutdown();

    const TopLevelAccelerationStructure& GetTopLevel() const;

    // M5.5 Stage 1 (ReSTIR PT history scene): the active membership's TLAS instances and the BLAS view its builds and updates
    // index (bottomLevelIndex), as Update() passes them.
    const ChunkedTable<RayTracingInstanceDescription>& GetActiveInstances() const
    {
        return m_membership->instances;
    }

    const std::vector<const BottomLevelAccelerationStructure*>& GetBottomLevelPointers() const
    {
        return m_blasRegistry.bottomLevelPointers;
    }

    unsigned int GetInstanceDataDescriptorIndex() const;

    // Levels of detail (RayTracingLevels.cpp). Ray tracing follows the level the rasterizer draws: each used coarser level has
    // its own BLAS, and the instance records give shaders that level's buffers. Per frame, before the TLAS update and any
    // pass: BeginLevels, then SetInstanceLevel for every slot with levels, then RecordLevelRecords.
    void BeginLevels(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList);
    // Makes the slot's instance trace `level` (null: level 0). False when it cannot yet (its BLAS is not built: recorded now
    // within a per-frame budget, usable from the next frame; or the slot has no instance), and nothing changed.
    bool SetInstanceLevel(std::size_t slot, const Mesh* level);
    // Foliage wind: records the refit of a wind pose's BLAS (Mesh::IsWindPose: built with ALLOW_UPDATE, never compacted)
    // from the pose's current vertices, after BeginLevels and the pose's writes. False when it has no built BLAS yet.
    // Refits recorded without their own barrier (they overlap on the GPU); FinishRefits orders them all before their readers.
    bool RefitLevel(const Mesh& pose);
    void FinishRefits();
    // `leveledSlots`: every slot at a coarser level, ascending.
    bool RecordLevelRecords(DescriptorHeap& descriptorHeap, UploadBuffer& uploadBuffer,
        const std::vector<std::uint32_t>& leveledSlots);
#ifndef NDEBUG
    // M0c.4 diagnostics (Debug only, CPU only): the active membership's staged records, the ones uploaded for the GPU, against
    // the material table this recording published. For every TLAS instance: its instance record exists, its vertex and index
    // buffer descriptors are neither 0 nor the UINT_MAX sentinel, its slot buffers are the membership's own, and every slot
    // material resolves to a published record whose texture indices are UINT_MAX (absent) or a real descriptor (never 0,
    // which holds no 2D texture). Appends one line per finding (at most `limit`) and returns the number of findings. Repairs
    // nothing.
    std::size_t ValidateStagedRecords(const std::vector<GPUMaterial>& publishedMaterials, std::size_t limit,
        std::string& report) const;
#endif
    // Diagnostics (ENGINE_DIAG_TLAS_CHECK=1, CPU only), after a frame's TLAS update: every instance as written to the TLAS names
    // acceleration-structure memory that is still allocated, and the geometry its description resolves to; every visible
    // instance's record and materials name descriptors that are not released. Logs new findings and running totals.
    void CheckGPUReferences(const DescriptorHeap& heap, const std::vector<GPUMaterial>& materials);
    std::size_t GetInstanceCount() const;
    bool ValidateMaterialBindings(const Scene& scene) const;
    // ECS phase 9 (9e-8): BLAS registry compaction. A registry entry is dead when no slot of `scene` binds its mesh (an unloaded
    // level's meshes). Once the dead entries hold more than CompactionFraction of the registry's BLAS bytes (and at least
    // CompactionMinBytes), the next residency candidate is a whole build over a compacted registry: the live BLASes keep their
    // objects (new indices, the same GPU addresses), the dead ones retire with the replaced membership (released once its fence
    // completed). Returns whether a compaction is now requested.
    bool EvaluateRegistryCompaction(const Scene& scene);
    // Memory expansion phase C (warm cache eviction): whether ray tracing may still use `mesh` or `material`: a BLAS registry
    // entry, a binding record or slot geometry of the active membership, a compaction or pose step naming the mesh, or any
    // candidate or retired membership (conservatively: they go within a few frames). The scene catalog frees an asset only
    // when this is false, so no pointer-keyed entry can alias a later asset at the same address.
    bool ReferencesMesh(const Mesh* mesh) const;
    // What makes ReferencesMesh true (diagnostics); nullptr when nothing references the mesh.
    const char* DescribeMeshReference(const Mesh* mesh) const;
    bool ReferencesMaterial(const Material* material) const;
    // A registry entry of an evicting mesh holds its BLAS: the next residency candidate compacts the registry.
    void RequestRegistryCompaction() noexcept
    {
        m_compactRegistry = m_compactRegistry || !m_blasRegistry.bottomLevels.empty();
    }
    // Meshes of hidden levels still wait for their opaque BLAS (Update spreads them over frames): a level is revealed after them.
    bool AreOpaqueRebuildsWaiting() const noexcept
    {
        return m_opaqueRebuildsWaiting;
    }
    bool IsRegistryCompactionRequested() const noexcept
    {
        return m_compactRegistry;
    }
    std::size_t GetBLASRegistrySize() const noexcept
    {
        return m_blasRegistry.bottomLevels.size();
    }
    static constexpr double CompactionFraction = 0.25;
    static constexpr std::uint64_t CompactionMinBytes = 32ull << 20;
    // Harnesses: compact at the next candidate whatever the dead bytes.
    bool m_forceRegistryCompactionForTesting = false;
    // ECS phase 9 (9e-0): the renderer reassigned every material's table index (a material table rebuild): memberships whose
    // bindings were recorded before compare every slot again.
    void NoteMaterialIndicesReassigned() noexcept
    {
        ++m_materialIndexStamp;
    }

    private:
    friend class Renderer;
    friend class FileSceneRuntime;
    friend class MeshResidencyPublication;
    friend class SceneMembershipPublication;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class RenderingVerification;
    friend class SceneDuplicationVerification;
    friend class PresentationTransformVerification;
    friend class SceneMembershipVerification;
    friend class CompositePlacementStress;
    friend class SceneHierarchyVerification;
    friend class DescriptorRecoveryVerification;
    friend class ResidencyBatchVerification;
    // Memory expansion phase A census: the BLAS registry and the coarser levels' BLASes.
    friend class MemoryRegistryVerification;
#endif
    friend class SceneMaterialBindingPublication;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class SceneMaterialBindingVerification;
    friend class MaterialAdmissionVerification;
#endif

    // Renderer-only observations cover every tracked list conservatively,
    // including builds and later rendering uses of an unchanged snapshot.
    bool BeginMembershipRecording(std::uint64_t generation);
    bool AttemptMembershipSubmission(std::uint64_t generation);
    bool ConfirmMembershipSubmission(std::uint64_t generation, const CommandContext& context);
    void MembershipNotSubmitted(std::uint64_t generation);
    void DiscardMembershipRecording(std::uint64_t generation);
    void CollectRetiredMemberships(const CommandContext& context);

    bool HasReplacementCandidate() const noexcept
    {
        return m_candidate != nullptr;
    }

    // Why a candidate could not be prepared. Callers must not treat exhaustion as a
    // transient synchronization deferral: retrying it unchanged cannot succeed.
    enum class CandidateFailure
    {
        None,
        DescriptorExhausted,
        Other
    };

    // A candidate owns its triangle-slot, slot-material and instance-data SRVs while the
    // active membership keeps its own until fence retirement.
    static constexpr std::size_t CandidateDescriptorCount = 3;

    std::optional<ReplacementCandidate> PrepareReplacementCandidate(ID3D12Device5* device,
        DescriptorHeap& heap, const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog,
        const std::vector<ResidencyProposal>& proposals, std::size_t materialCount, std::string& error,
        const FileSceneRuntime* membershipSource = nullptr, CandidateFailure* failure = nullptr);
    bool RecordReplacementCandidate(ID3D12Device5* device, ID3D12GraphicsCommandList4* commands,
        std::uint64_t generation, std::string& error);
    CandidateStatus PollReplacementCandidate(const ReplacementCandidate& candidate, const CommandContext& context,
        const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog, std::string& error) const;
    void CollectReplacementCandidate(const CommandContext& context);
    bool AttemptCandidateSubmission(std::uint64_t generation);
    bool ConfirmCandidateSubmission(std::uint64_t generation, const CommandContext& context);
    void DiscardCandidateRecording(std::uint64_t generation);
    void CandidateNotSubmitted(std::uint64_t generation);

    enum class AdoptionReadiness { Ready, Stale, Unsupported };
    struct AdoptionEvidence
    {
        std::uint64_t fence = 0;
        std::uint64_t fenceLifetime = 0;
        std::size_t stableBLASCount = 0;
        std::size_t newBLASCount = 0;
        std::size_t retirementSlot = 0;
    };
    std::uint64_t ReserveBLASRegistryLifetime() const;
    // One staged scene-side batch entry, matched against the candidate proposal
    // at the same position.
    struct AdoptionEntry
    {
        std::string_view objectID;
        std::size_t objectIndex = 0;
        const MeshResidencyCandidate* mesh = nullptr;
        Material* fallback = nullptr;
        const std::map<std::string, Material*>* slots = nullptr;
    };
    AdoptionReadiness PrepareCandidateAdoption(const ReplacementCandidate& candidate,
        std::span<const AdoptionEntry> entries, std::size_t materialCount, AdoptionEvidence& evidence,
        std::string& error, std::string* failedObjectID = nullptr);

    // Coordinator only, immediately after fresh readiness with a retained source
    // pin and no intervening mutation/recording. All storage is already reserved.
    AdoptionReadiness PrepareRegistryAdoption(const ReplacementCandidate&, AdoptionEvidence&, std::string&);
    void AdoptPreparedCandidate(const ReplacementCandidate& candidate, const AdoptionEvidence& evidence) noexcept;

    bool InitializeMaterialSlots(ID3D12Device5* device, ResourceUploader& uploader,
        DescriptorHeap& heap, const Scene& scene, std::vector<RayTracingInstanceData>& instances);

    bool RebuildMeshBLASInternal(
      ID3D12Device5* device,
      ID3D12GraphicsCommandList4* commandList,
      const Mesh* mesh,
      const std::optional<RayTracingGeometryCounts>& countOverride);

    static constexpr std::size_t InvalidInstanceIndex = static_cast<std::size_t>(-1);
    // The published membership's native TLAS instance of a render object (its TLAS InstanceID is the render
    // object index), or InvalidInstanceIndex.
    std::size_t GetNativeInstance(std::size_t renderObject) const noexcept
    {
        return m_membership && renderObject < m_membership->renderObjectToInstance.size() ?
            m_membership->renderObjectToInstance[renderObject] : InvalidInstanceIndex;
    }

    // Scene-lifetime ownership, keyed by the existing Mesh identity. Mesh and
    // geometry ownership remain with the scene: checked renderer teardown must
    // complete before scene meshes or their descriptors are destroyed. Existing
    // geometry replacement keeps its separate GPU retirement protocol.
    struct StableBLASRegistry
    {
        void Shutdown();

        std::vector<std::unique_ptr<BottomLevelAccelerationStructure>> bottomLevels;
        std::unordered_map<const Mesh*, std::size_t> meshToBottomLevel;

        // Indexed view for TLAS builds/updates; pointees survive vector growth.
        std::vector<const BottomLevelAccelerationStructure*> bottomLevelPointers;
        std::uint64_t retirementLifetime = 0;
    };

    // All state tied to one resident-instance membership. InstanceID remains
    // the runtime object index, including holes for nonresident objects.
    // Never shallow-copy or move these raw GPU/descriptor owners. Future
    // candidates must allocate their own resources and borrow the registry
    // without moving resources out of this unit.
    struct MembershipSnapshot
    {
        MembershipSnapshot() = default;
        MembershipSnapshot(const MembershipSnapshot&) = delete;
        MembershipSnapshot& operator=(const MembershipSnapshot&) = delete;
        MembershipSnapshot(MembershipSnapshot&&) = delete;
        MembershipSnapshot& operator=(MembershipSnapshot&&) = delete;

        // Requires completion of all referencing work and abandonment of old
        // recordings. StructuredBuffer::Shutdown frees descriptors immediately;
        // this is not an independent in-flight snapshot retirement operation.
        void Shutdown();

        // Pending recordings prevent retirement even before submission.
        // Uncertainty is sticky until confirmation or checked drained teardown.
        std::uint64_t recordingGeneration = 0;
        std::uint64_t lastUseFence = 0;
        std::uint64_t fenceLifetime = 0;
        bool submissionUncertain = false;

        TopLevelAccelerationStructure topLevel;
        StructuredBuffer instanceDataBuffer;
        StructuredBuffer triangleSlots;
        StructuredBuffer slotMaterials;

        // Future adoption can retain the already allocated candidate control
        // block here after moving its snapshot/new BLAS out. This preserves
        // geometry/BLAS pins without allocating at the acceptance point.
        std::shared_ptr<const CandidateState> dependencyOwner;

        ChunkedTable<RayTracingInstanceDescription> instances;
        // ECS phase 9 (9e-0): copy-on-write (a changed-only candidate shares the live membership's).
        ChunkedTable<std::size_t> renderObjectToInstance;
        // ECS phase 9 (9b-3): instances this snapshot changed in the live TLAS it took over at adoption, applied by the next
        // per-frame update (Update).
        std::vector<std::size_t> pendingInstances;
        // Masked materials: the SetMaskedMaterials revision this membership's instance flags reflect (0: none masked, the
        // flags every new membership starts with until its first Update).
        std::uint64_t maskedMaterialRevision = 0;

        // W6.2: shared, immutable metadata copies (a candidate copies the map's pointers, never the metadata).
        std::unordered_map<const Mesh*, std::shared_ptr<const MeshMetadata>> slotGeometry;
        ChunkedTable<RenderSlotBinding> materialBindings;
        // ECS phase 6 (6b): slots masked out of the TLAS by an in-place deletion. Their binding records (and the BLAS pins) stay
        // until the next membership build; while such a slot presents no mesh (the tombstone, or a mesh-less object reusing it)
        // it is not compared with its record.
        std::vector<std::uint8_t> maskedSlots;
        ChunkedTable<std::vector<unsigned int>> slotMaterialIndices;
        // CPU copy of immutable lookup metadata, independent of TLAS transforms. ECS phase 9 (9e-0): copy-on-write chunks.
        ChunkedTable<RayTracingInstanceData> instanceRecords;
        // W6.2: CPU copies of the uploaded triangle-slot table and each multi-slot mesh's offset in it, so a later candidate
        // extends them instead of rebuilding. Empty for memberships that predate W6.2 tables (initial scene builds).
        ChunkedTable<unsigned int> triangleTable;
        std::unordered_map<const Mesh*, unsigned int> triangleOffsets;
        // ECS phase 9 (9b-4): the CPU copy of the uploaded slot-material table, and how many of its entries a resident slot's
        // record references (the rest is space a later candidate's appended ranges left behind). Empty for memberships whose
        // table was not kept (it is rebuilt densely then).
        ChunkedTable<unsigned int> slotMaterialTable;
        std::size_t slotMaterialLive = 0;
        // ECS phase 9 (9e-8): dead BLASes a registry compaction retired with this (replaced) membership: released with it.
        std::vector<std::unique_ptr<BottomLevelAccelerationStructure>> retiredBLAS;
        // ECS phase 9 (9e-0): the non-placeholder instances (unknown: counted on demand).
        std::size_t residentInstances = static_cast<std::size_t>(-1);
        // ECS phase 9 (9e-0): the scene binding sequence these bindings were taken at: every slot the scene's binding journal
        // has not written since holds the binding recorded here. Null scene: unknown (readers compare every slot).
        // ECS phase 9 (9h-2): the Scene identity (was its address); 0 for a membership-source candidate.
        SceneIdentity bindingScene = 0;
        std::uint64_t bindingSequence = 0;
        std::uint64_t materialIndexStamp = 0;

        // ECS phase 9 (9e-0): a record as uploaded. The CPU copy's table descriptors (slot materials, and triangle slots unless
        // the record has none) are not kept current (a candidate changes only the records that differ); these give this
        // snapshot's.
        RayTracingInstanceData PatchedRecord(std::size_t index) const
        {
            RayTracingInstanceData record = instanceRecords[index];
            record.slotMaterialBufferIndex = slotMaterials.GetDescriptorIndex();

            if(record.triangleSlotBufferIndex != UINT_MAX)
            {
                record.triangleSlotBufferIndex = triangleSlots.GetDescriptorIndex();
            }

            return record;
        }

        std::vector<RayTracingInstanceData> PatchedRecords() const
        {
            std::vector<RayTracingInstanceData> records;
            records.reserve(instanceRecords.size());

            for(std::size_t index = 0; index < instanceRecords.size(); ++index)
            {
                records.push_back(PatchedRecord(index));
            }

            return records;
        }
    };

    static bool BuildMaterialSlotData(MembershipSnapshot& snapshot, const RenderSlotView& objects,
        std::vector<RayTracingInstanceData>& instances, std::vector<unsigned int>& triangles,
        std::vector<unsigned int>& materials);
    // The vertex, index and attribute lookup of one resident object; table offsets and descriptors are set by the caller.
    static bool BuildInstanceRecord(const Mesh* mesh, const Material* material, RayTracingInstanceData& record);
    static bool BuildInstanceData(MembershipSnapshot& snapshot, const RenderSlotView& objects,
        const std::unordered_map<const Mesh*, std::size_t>& meshIndices,
        std::vector<RayTracingInstanceData>& instances, std::span<const std::uint8_t> hiddenSlots = {});
    static void PatchTableDescriptors(const MembershipSnapshot& snapshot, std::vector<RayTracingInstanceData>& instances);
    bool ValidateCandidateBindings(const CandidateState& candidate, const FileSceneRuntime& runtime,
        FileSceneAssetCatalog& catalog, std::string& error) const;
    bool HasMatchingCandidateSubmissionState(const ReplacementCandidate& handle) const noexcept;
    void ShutdownReplacementCandidate();
    // The active membership's staging, once the GPU finished the candidate that built it (published before that).
    void ReleaseAdoptedStaging(std::uint64_t lifetime, std::uint64_t completed);
    // One independently owned candidate; manager pin prevents destruction on
    // handle cancellation while recorded/submitted work still references it.
    std::shared_ptr<CandidateState> m_candidate;
    // The last recording begun (a frame's or a candidate's).
    std::uint64_t m_lastRecordingGeneration = 0;
#ifndef NDEBUG
    // The first per-frame update after an adoption checks every live instance's transform against its presentation.
    bool m_checkTransformsAfterAdoption = false;
#endif

    BLASMemoryPool* m_blasMemoryPool = nullptr;
    struct ReferenceCheck;
    std::shared_ptr<ReferenceCheck> m_referenceCheck;
    OpacityMicromapCache* m_opacityMicromaps = nullptr;

    // Threads phase 8 (AdvanceBLASCompaction).
    struct BLASCompaction
    {
        enum class Stage { Idle, SizesRecorded, SizesSubmitted, CopiesRecorded, CopiesSubmitted };

        struct Entry
        {
            const Mesh* mesh = nullptr;
            BottomLevelAccelerationStructure* blas = nullptr;
            // Pins the source result: its range (and so its address) stays allocated until the entry ends.
            std::shared_ptr<const BLASMemoryAllocation> source;
            std::shared_ptr<const BLASMemoryAllocation> compacted;
            // A coarser level's BLAS (Mesh::GetLevelID; 0: a registry BLAS).
            std::uint64_t level = 0;
        };

        // A replaced result: kept until the TLAS updates that drop it have been submitted and their fence completed.
        struct Retired
        {
            std::shared_ptr<const BLASMemoryAllocation> result;
            // M6: a donated result's opacity micromap array, and the builder (its scratch) of a result built this frame.
            std::shared_ptr<const BLASMemoryAllocation> micromapArray;
            std::shared_ptr<BottomLevelAccelerationStructure> builder;
            // Foliage wind: a wind pose's micromap index buffer (its builds and refits read it).
            Microsoft::WRL::ComPtr<ID3D12Resource> micromapIndices;
            bool stamped = false;
            std::uint64_t submissionLifetime = 0;
            std::uint64_t fence = 0;
        };

        Stage stage = Stage::Idle;
        std::vector<Entry> batch;
        std::uint64_t submissionLifetime = 0;
        std::uint64_t fence = 0;
        // Set when BLASes awaiting compaction may have joined the registry.
        bool scan = false;
        Microsoft::WRL::ComPtr<ID3D12Resource> sizes;
        Microsoft::WRL::ComPtr<ID3D12Resource> readback;
        std::vector<Retired> retired;
        // Pins of steps whose submission is uncertain: kept until the drained Shutdown.
        std::vector<std::shared_ptr<const BLASMemoryAllocation>> uncertain;
    };
    BLASCompaction m_compaction;
    // The registry entry of `entry` still holds its BLAS at the pinned source address.
    bool IsCompactionEntryCurrent(const BLASCompaction::Entry& entry) const;
    bool RecordCompactionSizes(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList);
    void RecordCompactionCopies(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList);
    void AdoptCompactionCopies();
    // The active membership's pin of `blas` (its adopted candidate's geometry dependency) follows its new result.
    void RepinActiveDependency(const BottomLevelAccelerationStructure* blas);

    // Levels of detail: the BLASes of the coarser levels, by Mesh::GetLevelID.
    struct LevelBLAS
    {
        std::unique_ptr<BottomLevelAccelerationStructure> blas;
        // The recording that builds it; 0 once that was submitted, when instances may reference it.
        std::uint64_t buildGeneration = 0;
        std::uint64_t lastUsedFrame = 0;
        // The micromap array of a donated result (MicromapDonation), kept alive with it.
        std::shared_ptr<const BLASMemoryAllocation> micromapArray;
        // Foliage wind: a wind pose's BLAS links its source's micromaps (micromapArray, and this index buffer). Built without
        // them first; `upgrade` is the build with them (UpgradePoseMicromaps), swapped in once its recording was submitted.
        Microsoft::WRL::ComPtr<ID3D12Resource> micromapIndices;
        std::unique_ptr<BottomLevelAccelerationStructure> upgrade;
        std::uint64_t upgradeGeneration = 0;
        std::shared_ptr<const BLASMemoryAllocation> upgradeArray;
        Microsoft::WRL::ComPtr<ID3D12Resource> upgradeIndices;
    };
    // Foliage wind: the wind poses whose BLAS should link their source's micromaps (found by the opacity pass).
    struct PoseMicromapRequest
    {
        const Mesh* pose = nullptr;
        RayTracingOpacityMicromapAttachment attachment;
        std::shared_ptr<const BLASMemoryAllocation> array;
        Microsoft::WRL::ComPtr<ID3D12Resource> indices;
    };
    std::vector<PoseMicromapRequest> m_poseMicromapRequests;
    void UpgradePoseMicromaps(ID3D12GraphicsCommandList4* commandList);

    public:
    // Foliage wind with Mega Geometry: records the cluster pose builds queued by this frame's level builds and refits
    // (BottomLevelAccelerationStructure::RecordClusterPoses). True when something was recorded.
    bool FlushClusterPoses();

    private:
    static constexpr std::size_t LevelTrianglesPerFrame = 1'000'000;
    static constexpr std::uint64_t UnusedLevelFrames = 600;
    std::unordered_map<std::uint64_t, LevelBLAS> m_levelBLAS;
    std::uint64_t m_levelFrame = 0;
    std::size_t m_levelTrianglesLeft = 0;
    ID3D12Device5* m_levelDevice = nullptr;
    ID3D12GraphicsCommandList4* m_levelCommands = nullptr;
    // Slots whose level changed since the last TLAS update.
    std::vector<std::uint32_t> m_levelSwaps;
    // The binding epoch the levels were last applied at: after another one (an adopted membership), the live TLAS may hold
    // other levels than the instances say.
    std::uint64_t m_levelEpoch = 0;
    bool m_levelResync = false;
    // The membership's instance records with the coarser levels' buffers.
    std::unique_ptr<StructuredBuffer> m_levelRecords;
    ID3D12Resource* m_levelRecordsSource = nullptr;
    std::uint64_t m_levelRecordsEpoch = 0;
    bool m_levelRecordsValid = false;
    bool m_levelRecordsActive = false;
    struct RetiredLevelRecords
    {
        std::unique_ptr<StructuredBuffer> records;
        std::uint64_t frame = 0;
    };
    std::vector<RetiredLevelRecords> m_retiredLevelRecords;
    // `use` keeps it from being released as unused.
    const BottomLevelAccelerationStructure* FindLevelBLAS(const Mesh& level, bool use = true);
    RayTracingInstanceData LevelRecord(std::size_t slot) const;
    void ConfirmLevels(std::uint64_t generation);
    void DiscardLevels(std::uint64_t generation);
    void ShutdownLevels();

    // M6 (opacity micromap donation): a registry BLAS whose mesh's instances in the active membership all use one ready
    // opacity-micromap BLAS adopts that BLAS's (compacted) result, so the mesh keeps one BLAS instead of its opaque one plus
    // the micromap one; its instances then reference the registry BLAS without flags. When that stops holding (another
    // signature, an unmasked or not-yet-ready instance), the registry BLAS is built opaque again in the same frame
    // (undonation), before the TLAS update. ENGINE_OMM_DONATE=0 turns donation off.
    struct MicromapDonation
    {
        // The cache entry's BLAS whose result the registry BLAS holds.
        const BottomLevelAccelerationStructure* source = nullptr;
        // Keeps the micromap array alive while the registry BLAS references it (the entry may retire first).
        std::shared_ptr<const BLASMemoryAllocation> array;
    };
    std::unordered_map<std::size_t, MicromapDonation> m_micromapDonations;
    // ApplyMicromapDonation for a level's BLAS: no source builds it opaque again.
    bool ApplyLevelDonation(ID3D12GraphicsCommandList4* commandList, const Mesh& mesh, LevelBLAS& level,
        const BottomLevelAccelerationStructure* source, std::shared_ptr<const BLASMemoryAllocation> array);
    // A mesh's opaque BLAS, built into this frame's list; null on failure.
    std::shared_ptr<BottomLevelAccelerationStructure> BuildOpaqueBLAS(ID3D12GraphicsCommandList4* commandList, const Mesh& mesh,
        float boundingRadius);
    // Donates `source` to registry BLAS `bottomLevelIndex`, or (source null) builds it opaque again. False: unchanged.
    bool ApplyMicromapDonation(ID3D12GraphicsCommandList4* commandList, std::size_t bottomLevelIndex,
        const BottomLevelAccelerationStructure* source, std::shared_ptr<const BLASMemoryAllocation> array);
    // Runs the opacity pass again at the next update: a BLAS that was waiting for its compaction may take a donation now.
    void RetryMicromapDonations();
    // Retires a donation's keep-alive with the fence-stamped compaction retirements (registry BLAS rebuilt or released).
    void DropMicromapDonation(std::size_t bottomLevelIndex);

    // ECS phase 9 (9b-3): the placeholder BLAS (one degenerate, finite triangle at the origin) and its mesh, created with the
    // first scene build and kept until Shutdown.
    std::unique_ptr<Mesh> m_placeholderMesh;
    std::unique_ptr<BottomLevelAccelerationStructure> m_placeholderBottomLevel;
    // ECS phase 9 (9b-4): the record fix-up pass, compiled on first use (a failure keeps every candidate on full uploads).
    ShaderLibrary* m_shaderLibrary = nullptr;
    ComputePipeline m_recordFixupPipeline;
    bool m_recordFixupReady = false;
    bool m_recordFixupFailed = false;
    bool EnsureRecordFixup(ID3D12Device* device);
    // A candidate's tables above this fraction of left-behind slot-material entries are rebuilt densely (compacted).
    static constexpr double SlotMaterialWasteFraction = 0.25;
    // Up to this many unused entries (256 KiB) stay whatever their share: a streamed-out level's are a large share of a small table,
    // and a whole pass over the World's slots to drop them takes milliseconds.
    static constexpr std::size_t SlotMaterialWasteFloor = 65536;
public:
    // Diagnostics (harness): the waste fraction candidates and publications use (a small fixture's table crosses 0.25 with
    // every append).
    double m_slotMaterialWasteFractionForTesting = SlotMaterialWasteFraction;
private:
    // A candidate changing more than this fraction of the records uploads them all (one copy, no per-record copies).
    static constexpr double RecordPatchFraction = 0.125;
    ResourceUploader* m_placeholderUploader = nullptr;
    DescriptorHeap* m_placeholderDescriptorHeap = nullptr;
    bool EnsurePlaceholder(ID3D12Device5* device, ID3D12GraphicsCommandList4* commandList);
    static std::size_t ResidentInstanceCount(const MembershipSnapshot& membership) noexcept
    {
        if(membership.residentInstances != static_cast<std::size_t>(-1))
        {
            return membership.residentInstances;
        }

        std::size_t resident = 0;

        for(const RayTracingInstanceDescription& instance : membership.instances)
        {
            resident += instance.IsPlaceholder() ? 0 : 1;
        }

        return resident;
    }

    // Explicit Shutdown releases membership before the registry. Keep the same
    // reverse declaration order for any future owning destructors as well.
    StableBLASRegistry m_blasRegistry;
    std::unique_ptr<MembershipSnapshot> m_membership = std::make_unique<MembershipSnapshot>();
    // ECS phase 9 (9b-2): the last geometry changes (CollectGeometryChanges), a ring of identity steps.
    struct GeometryChange
    {
        std::uint64_t from = 0;
        std::uint64_t to = 0;
        std::vector<std::uint32_t> slots;
    };
    static constexpr std::size_t GeometryChangeLogSize = 8;
    std::array<GeometryChange, GeometryChangeLogSize> m_geometryChanges;
    std::size_t m_nextGeometryChange = 0;
    // Records a step (no allocation: `slots` is moved in).
    void LogGeometryChange(std::uint64_t from, std::uint64_t to, std::vector<std::uint32_t>&& slots) noexcept;

    // Adoption moves the OLD snapshot here with its own last-use fence intact.
    // Checked collection releases its TLAS/tables/descriptors; the stable BLAS
    // registry remains owned by this scene resource set. Never evict to make room.
    static constexpr std::size_t MaxRetiredMemberships = 4;
    // Publication checks this at its exclusive pre-recording boundary, after
    // resolving the previous list. Single-threaded: no recording/submission
    // may intervene between this check and the ownership transfer.
    bool CanRetireActiveMembership() const;


    bool RetireMembership(std::unique_ptr<MembershipSnapshot>& snapshot);
    std::array<std::unique_ptr<MembershipSnapshot>, MaxRetiredMemberships> m_retiredMemberships;

    struct RetiredMaterialBindings
    {
        ~RetiredMaterialBindings() { instances.Shutdown(); slots.Shutdown(); }
        StructuredBuffer instances;
        StructuredBuffer slots;
        std::uint64_t fence = 0;
        std::uint64_t lifetime = 0;
    };
    // Separate from membership retirement: no TLAS, BLAS or geometry ownership changes.
    std::array<std::unique_ptr<RetiredMaterialBindings>, 4> m_retiredMaterialBindings;

    // ECS phase 9 (9b-4): a material-binding publication's GPU table fill, queued at the boundary (no recording is open there)
    // and recorded at the start of the next tracked recording (BeginMembershipRecording's caller), before anything reads the
    // tables: the live records and slot materials copied into the new buffers, the changed records and appended ranges from
    // staging, the record fix-up. A discarded recording records it again; a confirmed one gives it its fence, and the retired
    // tables it copies from (pinned until then) are released after that fence. A publication finding the previous fill still
    // unrecorded merges with it (the same sources, both publications' patches in order, the newest buffers), so a run of
    // publications on one boundary pins one retired table set.
    struct TableCopyJob
    {
        struct RecordPatch
        {
            std::size_t record = 0;
            std::size_t staging = 0;
            std::uint64_t offset = 0;
        };

        struct SlotTail
        {
            std::uint64_t destinationOffset = 0;
            std::size_t staging = 0;
            std::uint64_t offset = 0;
            std::uint64_t bytes = 0;
        };

        Microsoft::WRL::ComPtr<ID3D12Resource> destinationRecords;
        Microsoft::WRL::ComPtr<ID3D12Resource> destinationSlots;
        Microsoft::WRL::ComPtr<ID3D12Resource> sourceRecords;
        Microsoft::WRL::ComPtr<ID3D12Resource> sourceSlots;
        // ECS phase 9 (9e-0): staging ranges (AllocateStaging).
        std::vector<StagingSpan> staging;
        StagingSpan fixupConstants;
        std::uint64_t recordPrefixBytes = 0;
        std::uint64_t slotPrefixBytes = 0;
        std::vector<RecordPatch> recordPatches;
        std::vector<SlotTail> slotTails;
        std::uint32_t recordCount = 0;
        // The queued job this one replaces (merged at preparation; acceptance checks it is still the last, unrecorded).
        const TableCopyJob* mergedFrom = nullptr;
        RetiredMaterialBindings* retired = nullptr;
        // The retired tables' own fence (their last use as live tables), restored when the fill is dropped.
        std::uint64_t retiredFence = 0;
        std::uint64_t recordedGeneration = 0;
        std::uint64_t fence = 0;
        std::uint64_t lifetime = 0;
    };
    std::vector<std::unique_ptr<TableCopyJob>> m_tableCopyJobs;
    // Records every job not yet recorded on this recording (noexcept: every command is preallocated).
    void RecordTableCopies(ID3D12GraphicsCommandList4* commands, std::uint64_t generation) noexcept;
    bool HasTableCopies() const noexcept
    {
        return !m_tableCopyJobs.empty();
    }
    // ECS phase 9 (9e-0): pooled default-heap lookup tables. A material-binding publication's record table (with a UAV) and
    // slot-material table come from the pool when a retired one of the same kind holds at least `count` elements (and at most
    // twice as many); otherwise a new one is created with headroom (a quarter more, at least 64). Retired tables return to the
    // pool once their fence completed (CollectRetiredMemberships: replaced material bindings and memberships), at most
    // TablePoolDepth of each kind; the rest are released. Upload-heap tables are never pooled.
    bool AcquireTable(ID3D12Device* device, DescriptorHeap& heap, bool unordered, std::size_t elementSize, unsigned int count,
        StructuredBuffer& table);
    void ReturnTable(StructuredBuffer& table) noexcept;
    static constexpr std::size_t TablePoolDepth = 4;
    std::vector<std::unique_ptr<StructuredBuffer>> m_tablePool;
    // ECS phase 9 (9e-0): `bytes` of staging, mapped: a range of the staging ring, or (when the ring cannot hold them now) an
    // upload buffer of their own, as before. False when neither could be allocated.
    bool AllocateStaging(ID3D12Device* device, std::uint64_t bytes, StagingSpan& span, void** mapped);
    bool m_compactRegistry = false;
    bool m_opaqueRebuildsWaiting = false;
    // The ring's size: a candidate's changed records and tails, a publication's record and range, and a dense upload of the
    // tables of a scene of about 50k slots.
    static constexpr std::uint64_t StagingRingBytes = 8ull << 20;
    StagingRing m_stagingRing;
    // Room for one more queued job (publication readiness reserves it, so queuing at acceptance cannot allocate).
    void ReserveTableCopy()
    {
        m_tableCopyJobs.reserve(m_tableCopyJobs.size() + 1);
    }
    // The record fix-up pass, for a publication's queued copies (EnsureRecordFixup).
    bool PrepareRecordFixup(ID3D12Device* device)
    {
        return EnsureRecordFixup(device);
    }
    std::uint64_t m_materialBindingEpoch = 1;
    // ECS phase 9 (9e-0): advanced by NoteMaterialIndicesReassigned; a membership's bindings recorded at another stamp are
    // compared whole.
    std::uint64_t m_materialIndexStamp = 1;
    // Masked materials (SetMaskedMaterials).
    std::vector<std::uint8_t> m_maskedMaterials;
    std::uint64_t m_maskedMaterialRevision = 0;
    std::unordered_set<const Mesh*> m_micromapChangedMeshes;
    std::unordered_set<unsigned int> m_micromapChangedMaterials;
    // P-17: levels of detail whose BLAS became usable (ConfirmLevels): their meshes are revisited as changed meshes.
    std::unordered_set<std::uint64_t> m_micromapChangedLevels;
    // The binding journal's answer (reused storage).
    mutable std::vector<std::size_t> m_bindingWrites;

};
