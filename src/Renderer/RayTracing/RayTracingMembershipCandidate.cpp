#include <cassert>
#include "Debug/MemoryRegistry.h"
#include "Debug/MeshLoadTiming.h"
#include "Debug/StreamingTelemetry.h"
#include "Core/Log.h"
#include <optional>
#include "RayTracingSceneResources.h"
#include "Renderer/RenderSlotView.h"
#include "BLASMemoryPool.h"
#include "OpacityMicromapCache.h"

#include "Renderer/CommandContext.h"
#include "Renderer/DescriptorHeap.h"
#include "Renderer/Material.h"
#include "Renderer/MemoryBudget.h"
#include "Renderer/Mesh.h"
#include "Renderer/ShaderData.h"
#include "Scene/FileSceneRuntime.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/ResidencyPacing.h"

#include <wrl/client.h>
#include <algorithm>
#include <string>
#include <cstring>
#include <set>
#include <unordered_set>
#include <type_traits>

using Microsoft::WRL::ComPtr;

namespace
{
    bool Fail(std::string& error, const char* message)
    {
        error = message;
        return false;
    }

    bool Charge(std::size_t bytes, std::size_t limit, std::size_t& total)
    {
        if (bytes > limit || total > limit - bytes)
        {
            return false;
        }

        total += bytes;
        return true;
    }

    bool ChargeText(const std::string& text, std::size_t& total)
    {
        // Multiple copied identities/bindings plus allocator/node overhead.
        return text.size() <= RayTracingSceneResources::MaxCandidateMetadataBytes / 8 &&
            Charge(text.size() * 8 + 128, RayTracingSceneResources::MaxCandidateMetadataBytes, total);
    }

    bool ChargeMetadata(const MeshMetadata& metadata, std::size_t& total)
    {
        for (const auto& slot : metadata.materialSlots)
        {
            if (!ChargeText(slot.id, total) || !ChargeText(slot.name, total))
            {
                return false;
            }
        }

        for (const auto& submesh : metadata.submeshes)
        {
            if (!ChargeText(submesh.name, total))
            {
                return false;
            }
        }

        return true;
    }

    // limit: RayTracingSceneResources::CandidateASByteLimit, taken once per candidate.
    bool ChargeGPUAllocation(std::size_t bytes, std::size_t limit, std::size_t& total)
    {
        if (!bytes || bytes > limit)
        {
            return false;
        }

        constexpr auto alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        const auto aligned = (bytes + alignment - 1) & ~(alignment - 1);
        return Charge(aligned, limit, total);
    }

    bool ChargeAS(ID3D12Device5* device, const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS& inputs,
        std::size_t limit, std::size_t& total)
    {
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
        device->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
        const auto scratch = (std::max)(info.ScratchDataSizeInBytes, info.UpdateScratchDataSizeInBytes);

        return ChargeGPUAllocation(info.ResultDataMaxSizeInBytes, limit, total) && ChargeGPUAllocation(scratch, limit, total);
    }

    // ENGINE_W6_FULL_CANDIDATES=1 builds every residency candidate from the whole scene (the pre-W6.2 path), for comparison.
    bool FullCandidatesForced()
    {
        static const bool forced = std::getenv("ENGINE_W6_FULL_CANDIDATES") != nullptr;
        return forced;
    }

    // ECS phase 9 (9e-0) A/B switches: ENGINE_9E0_NO_CHANGED_ONLY=1 takes the whole passes for every incremental candidate;
    // ENGINE_9E0_NO_TLAS_KEEP=1 gives every candidate its own TLAS build (never the live TLAS refit).
    bool ChangedOnlyDisabled()
    {
        static const bool disabled = std::getenv("ENGINE_9E0_NO_CHANGED_ONLY") != nullptr;
        return disabled;
    }

    bool TopLevelKeepDisabled()
    {
        static const bool disabled = std::getenv("ENGINE_9E0_NO_TLAS_KEEP") != nullptr;
        return disabled;
    }

    // ECS phase 9 (final review, D5): ENGINE_ECS0_REFIT_FRACTION=<f> replaces TLASRefitRebuildFraction for the refit timing
    // diagnostic (a refitted TLAS measured beyond the threshold); unset, the threshold is the constant.
    double RefitRebuildFraction()
    {
        static const double fraction = []
        {
            const char* value = std::getenv("ENGINE_ECS0_REFIT_FRACTION");
            const double parsed = value ? std::atof(value) : 0.0;
            return parsed > 0.0 ? parsed : RayTracingSceneResources::TLASRefitRebuildFraction;
        }();
        return fraction;
    }

    std::shared_ptr<const std::vector<std::string>> CollectMaterialReferences(const FileSceneRuntime& runtime)
    {
        // H1: from the registry when it is current (a whole live-document extraction and validation per publication was a
        // large share of each publication on big scenes); the same sorted unique set.
        std::set<std::string> fromRegistry;

        const bool registry = runtime.CollectAuthoredMaterialReferences(fromRegistry);
#ifdef NDEBUG
        if (registry)
        {
            return std::make_shared<const std::vector<std::string>>(fromRegistry.begin(), fromRegistry.end());
        }
#endif

        std::set<std::string_view> unique;
        // ECS phase 8 (8i-1): a candidate build, from the live document (registry).
        const auto liveDocument = runtime.GetLiveDocument();

        for (const auto& authored : liveDocument->objects)
        {
            unique.insert(authored.materialReference);

            for (const auto& [slot, reference] : authored.materialSlotBindings)
            {
                unique.insert(reference);
            }
        }

#ifndef NDEBUG
        // Debug: the registry's set is the live document's.
        if (registry && !std::ranges::equal(fromRegistry, unique))
        {
            Log::Error("H1: registry material references (" + std::to_string(fromRegistry.size()) +
                ") differ from the live document's (" + std::to_string(unique.size()) + ").");
        }

        if (registry)
        {
            return std::make_shared<const std::vector<std::string>>(fromRegistry.begin(), fromRegistry.end());
        }
#endif

        return std::make_shared<const std::vector<std::string>>(unique.begin(), unique.end());
    }

}

std::size_t RayTracingSceneResources::CandidateASByteLimit()
{
    const std::uint64_t headroom = MemoryBudget::GetCategoryHeadroomBytes(MemoryBudget::Category::AccelerationStructures);
    const std::uint64_t limit = (std::min)(headroom, static_cast<std::uint64_t>(MaxCandidateASBytes));
    return static_cast<std::size_t>((std::max)(limit, static_cast<std::uint64_t>(MinimumCandidateASBytes)));
}

// These fields record separate facts, not one exclusive phase. Preparation owns
// private resources; recording sets generation, an attempted submission arms
// uncertain, and confirmation records fence/lifetime and clears generation.
// A nonzero fence alone does not prove completion. Failed/uncertain candidates
// retain the manager pin until checked collection or drained teardown.
struct RayTracingSceneResources::CandidateState
{
    struct GeometryDependency
    {
        const Mesh* mesh = nullptr;
        const BottomLevelAccelerationStructure* blas = nullptr;
        ComPtr<ID3D12Resource> vertices;
        ComPtr<ID3D12Resource> indices;
        Mesh::GeometryLease lease;
        // Pins the BLAS result: its pool range or committed buffer stays allocated while the candidate holds it.
        std::shared_ptr<const BLASMemoryAllocation> blasMemory;
        D3D12_GPU_VIRTUAL_ADDRESS blasAddress = 0;
        unsigned int vertexDescriptor = UINT_MAX;
        unsigned int indexDescriptor = UINT_MAX;
        std::size_t vertexCount = 0;
        std::size_t indexCount = 0;
    };

    std::unique_ptr<MembershipSnapshot> snapshot = std::make_unique<MembershipSnapshot>();
    std::vector<std::unique_ptr<BottomLevelAccelerationStructure>> newBLAS;
    std::vector<const Mesh*> newMeshes;
    std::vector<const BottomLevelAccelerationStructure*> blasPointers;
    // Sorted by mesh (W6.2): an incremental candidate copies and extends its base's set.
    std::vector<GeometryDependency> dependencies;
    // Complete prospective index registry. Readiness stages it; adoption will
    // swap it, avoiding unordered_map node allocation during atomic acceptance.
    std::unordered_map<const Mesh*, std::size_t> adoptionIndices;
    std::size_t stableBLASCount = 0;
    std::size_t materialCount = 0;
    std::uint64_t adoptionLifetime = 0;
    // ECS phase 9 (9e-0): staging ranges (AllocateStaging), released with the candidate's uploads.
    std::array<StagingSpan, 3> uploads;
    std::array<std::size_t, 3> uploadBytes{};

    // W6.1: what preparation read, revalidated by each poll without per-object metadata copies. The authored stamp proves
    // every persistent ID, reference and override unchanged; the binding revisions and live render-object bindings cover
    // runtime changes. Every object except a proposal equals its snapshot binding, so only proposals keep their
    // pre-residency bindings (sorted by object index).
    FileSceneRuntime::AuthoredStamp authoredStamp;
    std::vector<std::uint64_t> bindingRevisions;
    // Unique authored material references (fallbacks and slot overrides), shared with later candidates of the same stamp.
    std::shared_ptr<const std::vector<std::string>> materialReferences;
    std::vector<std::pair<std::size_t, RenderSlotBinding>> proposalOriginals;
    std::vector<ResidencyProposal> proposals;
    // ECS phase 9 (9b-2): the adoption's geometry step (slots whose visible mesh differs), sized by readiness.
    std::vector<std::uint32_t> geometrySlots;
    // ECS phase 9 (9b-4): the table copy path. The candidate's tables are new buffers filled on the GPU from the live membership's
    // (pinned here until the candidate's recording completes): the records copied whole and fixed up by the record fix-up pass,
    // the triangle and slot-material tables copied as a prefix; only the changed records and the tables' appended tails are
    // uploaded (uploads[0..2] then hold just those).
    struct TableCopy
    {
        bool enabled = false;
        ComPtr<ID3D12Resource> records;
        ComPtr<ID3D12Resource> triangles;
        ComPtr<ID3D12Resource> materials;
        std::uint64_t recordBytes = 0;
        std::uint64_t triangleBytes = 0;
        std::uint64_t materialBytes = 0;
        std::vector<std::size_t> changedRecords;
        StagingSpan fixupConstants;
    };
    TableCopy tableCopy;
    // ECS phase 9 (9b-3): the candidate keeps the live TLAS (no TLAS of its own): adoption moves it into the snapshot and the
    // instances that differ (sized by readiness) are refit by the next per-frame update.
    bool sharesTopLevel = false;
    std::vector<std::size_t> changedInstances;
    // ECS phase 9 (9c-2): a candidate with its own TLAS, the instances whose presentation moved since the candidate took their
    // transforms (found by each poll): adoption hands them to the next per-frame update, which writes the current transforms.
    std::vector<std::size_t> movedInstances;
    // ECS phase 9 (9c-4): runtime slots whose binding changed after the candidate's snapshot without a mesh appearing (a spawn
    // presented pending, a spawn destroyed): they do not make the candidate stale (continuous spawning would keep every
    // candidate stale). Those the snapshot still draws (destroyed since) are masked at adoption; found by each validation.
    mutable std::vector<std::size_t> lateMasks;
    // ECS phase 9 (9h-2): the Scene identity (was its address).
    SceneIdentity scene = 0;
    const FileSceneAssetCatalog* catalog = nullptr;
    const MembershipSnapshot* originalMembership = nullptr;
    std::uint64_t runtimeIdentity = 0;
    std::uint64_t residencyRevision = 0;
    std::uint64_t structureRevision = 0;
    // ECS phase 9 (9e-8): a whole build over a compacted registry. `keptBLAS` lists the old registry indices it keeps (in their
    // new order, index i becoming i); `compactIndices` maps their meshes to the new indices; the registry's size when prepared.
    // Readiness stages the new registry vectors (adoption only moves).
    struct Compaction
    {
        bool enabled = false;
        std::size_t originalCount = 0;
        std::vector<std::size_t> keptBLAS;
        std::unordered_map<const Mesh*, std::size_t> compactIndices;
        std::vector<std::unique_ptr<BottomLevelAccelerationStructure>> bottomLevels;
        std::vector<const BottomLevelAccelerationStructure*> bottomLevelPointers;
    };
    Compaction compaction;
    // ECS phase 9 (9e-0): the scene binding sequence and material index stamp preparation read; the adopted membership keeps them
    // (null scene: a membership-source candidate, whose bindings come from another scene).
    SceneIdentity bindingScene = 0;
    std::uint64_t bindingSequence = 0;
    std::uint64_t materialIndexStamp = 0;

    std::uint64_t generation = 0;
    std::uint64_t fence = 0;
    std::uint64_t fenceLifetime = 0;
    // May be adopted once submitted: its GPU work runs on the frame queue ahead of every frame that uses it, so nothing needs
    // to wait for it on the CPU. Only a candidate that keeps the live TLAS (the frame's refit would overwrite the instances a new
    // TLAS still has to read). Its staging then stays until the fence (ReleaseAdoptedStaging); the replaced membership it copies
    // from does too, as this submission is among its uses.
    bool adoptableOnSubmission = false;
    // Its own recording: while that is the last one begun, no frame ran since preparation.
    std::uint64_t recordedGeneration = 0;
    bool uncertain = false;
    bool failed = false;
    bool valid = true;

    void Shutdown()
    {
        valid = false;
        if (snapshot)
        {
            snapshot->Shutdown();
        }

        for (auto& blas : newBLAS)
        {
            if (blas)
            {
                blas->Shutdown();
            }
        }

        newBLAS.clear();
        blasPointers.clear();
        dependencies.clear();
        ReleaseStaging();
    }

    void ReleaseStaging()
    {
        for (auto& upload : uploads)
        {
            upload.Reset();
        }

        tableCopy = {};
    }
};

std::optional<RayTracingSceneResources::ReplacementCandidate> RayTracingSceneResources::PrepareReplacementCandidate(
    ID3D12Device5* device, DescriptorHeap& heap, const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog,
    const std::vector<ResidencyProposal>& proposals, std::size_t materialCount, std::string& error,
    const FileSceneRuntime* membershipSource, CandidateFailure* failure)
{
    const MemoryCategoryScope memoryScope(MemoryCategory::AccelerationStructures);

    error.clear();

    // CPU-only preparation: recording and submission happen after this returns,
    // so the pass's source pins never span GPU work.
    const FileSceneAssetCatalog::ValidationPass validationPass(catalog);
    // S0.3: the per-object lookups below share one whole-scene validation (read-only; see MetadataValidationPass).
    const FileSceneRuntime::MetadataValidationPass metadataPass(runtime);

    // Every early return below is an ordinary failure unless marked as exhaustion.
    if (failure)
    {
        *failure = CandidateFailure::Other;
    }

    const auto& scene = runtime.GetScene();
    // ECS phase 9 (9a): the candidate copies the slots' bindings through the view (9a-2 narrows the copies to bindings; 9h-5 copies
    // only the bindings).
    const RenderSlotView sceneSlots(scene);
    const std::span<const RenderSlotBinding> objects = sceneSlots.GetBindings();
    // ECS phase 9 (9e-0): the preparation's phases, one sample each per candidate.
    StreamingTelemetry::PhaseClock phases;

    if (!device || m_candidate || (!membershipSource && proposals.empty()) ||
        (membershipSource && !proposals.empty()) || proposals.size() > MaxCandidateProposals ||
        (!membershipSource && objects.empty()) || objects.size() > MaxCandidateObjects ||
        m_blasRegistry.bottomLevels.size() > MaxCandidateObjects || !ValidateMaterialBindings(membershipSource ? membershipSource->GetScene() : scene))
    {
        Fail(error, "Candidate admission failed: outstanding candidate, invalid membership or work limit.");
        return std::nullopt;
    }

    // W6.2: a residency batch extends the active membership when it carries complete W6.2 tables and the adopted candidate
    // that built it (its sorted geometry dependencies). Otherwise, and for every membership change, the full build runs.
    const auto* previous = m_membership->dependencyOwner.get();
    const auto& active = *m_membership;
    const bool incremental = !membershipSource && !FullCandidatesForced() && !m_compactRegistry && previous &&
        active.materialBindings.size() == objects.size() && active.slotMaterialIndices.size() == objects.size() &&
        active.instanceRecords.size() == objects.size() && active.renderObjectToInstance.size() == objects.size() &&
        !active.triangleTable.empty();

    // The full build copies every object's metadata, so its budget is charged over the scene; an incremental candidate
    // copies only the arriving objects' (charged below with each proposal).
    std::size_t metadataBytes = incremental ? 0 : objects.size() * (sizeof(RenderSlotValue) * 3 + sizeof(SceneObjectMetadata));

    // ECS phase 8 (8i-1): a full candidate build, from the live document (registry). Not for a compaction of the registry while
    // levels stream: each of its objects was charged when it arrived, and the document is a copy of the whole scene.
    const bool chargeDocument = !incremental &&
        !(m_compactRegistry && !membershipSource && previous && ResidencyPacing::PreparedRecordsEnabled());
    const auto liveDocument = chargeDocument ? runtime.GetLiveDocument() : nullptr;

    static const std::vector<SceneObjectDocument> none;
    const std::vector<SceneObjectDocument>& authoredObjects = liveDocument ? liveDocument->objects : none;

    for (const auto& authored : authoredObjects)
    {
        if (incremental)
        {
            break;
        }

        if (!ChargeText(authored.id, metadataBytes) || !ChargeText(authored.name, metadataBytes) ||
            !ChargeText(authored.meshReference, metadataBytes) || !ChargeText(authored.materialReference, metadataBytes))
        {
            Fail(error, "Candidate authored metadata exceeds its memory budget.");
            return std::nullopt;
        }

        for (const auto& [slot, reference] : authored.materialSlotBindings)
        {
            if (!ChargeText(slot, metadataBytes) || !ChargeText(reference, metadataBytes))
            {
                Fail(error, "Candidate authored overrides exceed their memory budget.");
                return std::nullopt;
            }
        }
    }

    for (const auto& object : objects)
    {
        if (incremental)
        {
            break;
        }

        if (object.mesh && !ChargeMetadata(object.mesh->GetMetadata(), metadataBytes))
        {
            Fail(error, "Candidate resident mesh metadata exceeds its memory budget.");
            return std::nullopt;
        }

        for (const auto& [slot, material] : object.slotMaterials)
        {
            if (!ChargeText(slot, metadataBytes))
            {
                Fail(error, "Candidate runtime bindings exceed their memory budget.");
                return std::nullopt;
            }
        }
    }

    // Check descriptor capacity before pinning or allocating anything, so exhaustion is
    // reported without a partial candidate and without a failed-allocation log per attempt.
    if (!heap.CanAllocate(CandidateDescriptorCount))
    {
        if (failure)
        {
            *failure = CandidateFailure::DescriptorExhausted;
        }

        error = "Descriptor heap exhausted: the membership candidate needs " +
            std::to_string(CandidateDescriptorCount) + " SRVs, " + std::to_string(heap.GetAvailableCount()) +
            " available of " + std::to_string(heap.GetCapacity()) + ".";
        return std::nullopt;
    }

    // Establish the manager pin before fallible allocation. Even a later failure
    // retains every resource until successful command discard or GPU completion.
    m_candidate = std::make_shared<CandidateState>();
    auto& state = *m_candidate;
    state.failed = true;
    state.scene = scene.GetIdentity();
    phases.Mark(StreamingTelemetry::Sample::CandidateObjects);
    state.catalog = &catalog;
    state.originalMembership = m_membership.get();

    state.runtimeIdentity = runtime.GetRuntimeIdentity();
    state.residencyRevision = runtime.GetResidencyRevision();
    state.structureRevision = scene.GetStructureRevision();
    state.bindingScene = membershipSource ? 0 : scene.GetIdentity();
    state.bindingSequence = scene.GetBindingSequence();
    state.materialIndexStamp = m_materialIndexStamp;
    state.stableBLASCount = m_blasRegistry.bottomLevels.size();
    state.materialCount = materialCount;

    // W6.1: one whole-scene mapping validation (reused by the runtime while unchanged) instead of a metadata copy per object.
    if (!runtime.ValidateObjectMapping(&error) || runtime.GetScene().GetSlots().GetBindingRevisions().size() != objects.size())
    {
        Fail(error, "Candidate object identity mapping is incomplete.");
        return std::nullopt;
    }

    state.authoredStamp = runtime.GetAuthoredStamp();
    state.bindingRevisions.assign(runtime.GetScene().GetSlots().GetBindingRevisions().begin(),
        runtime.GetScene().GetSlots().GetBindingRevisions().end());
    // Unique authored references: the adopted previous candidate's set while the authored stamp is unchanged.
    state.materialReferences = previous && previous->materialReferences && previous->authoredStamp == state.authoredStamp ?
        previous->materialReferences : CollectMaterialReferences(runtime);

    // Each proposal with the binding it will have once resident, in object order.
    std::vector<std::pair<std::size_t, RenderSlotBinding>> arriving;
    arriving.reserve(proposals.size());
    const std::uint64_t sourcesBefore = StreamingTelemetry::Read(StreamingTelemetry::Metric::MeshSourceFirstUseNs);
    std::set<std::size_t> proposedIndices;
    std::vector<MeshResidencySourceLock> sourceLocks;

    for (const auto& proposal : proposals)
    {
        std::optional<SceneObjectMetadata> resolved;
        std::optional<MeshResidencySourceLock> source;

        if (!proposal.checked)
        {
            resolved = runtime.ResolveResidencyIdentity(proposal.objectID, proposal.entity, proposal.slot, &error);
            source.emplace(catalog.ValidateMeshResidencyCandidate(proposal.mesh,
                resolved ? std::string_view(resolved->meshReference) : std::string_view{}, &error));
        }

        const SceneObjectMetadata* const metadata = proposal.checked ? proposal.checked : resolved ? &*resolved : nullptr;

        // UV tiling per object: a resident object may swap between its authored mesh and a derived copy of it (the binding it
        // holds stays drawn until the candidate is adopted).
        const bool replacement = metadata && metadata->GetMeshResidency(objects[metadata->runtimeIndex]) == SceneMeshResidency::Resident &&
            objects[metadata->runtimeIndex].mesh != proposal.mesh.mesh &&
            catalog.AcceptsMeshFor(objects[metadata->runtimeIndex].mesh, metadata->meshReference);

        if (!metadata || (!proposal.checked && !*source) ||
            (metadata->GetMeshResidency(objects[metadata->runtimeIndex]) != SceneMeshResidency::Pending && !replacement) ||
            !proposedIndices.insert(metadata->runtimeIndex).second)
        {
            if (error.empty())
            {
                Fail(error, "Candidate proposal must identify a distinct pending object.");
            }

            return std::nullopt;
        }

        if (!ChargeMetadata(proposal.mesh.mesh->GetMetadata(), metadataBytes))
        {
            Fail(error, "Candidate arriving mesh metadata exceeds its memory budget.");
            return std::nullopt;
        }

        if (!proposal.checked)
        {
            sourceLocks.push_back(std::move(*source));
        }

        state.proposalOriginals.emplace_back(metadata->runtimeIndex, objects[metadata->runtimeIndex]);
        arriving.emplace_back(metadata->runtimeIndex, objects[metadata->runtimeIndex]);
        auto& object = arriving.back().second;
        const auto& slots = proposal.mesh.mesh->GetMetadata().materialSlots;

        for (const auto& [slotID, reference] : metadata->materialSlotBindings)
        {
            if (std::none_of(slots.begin(), slots.end(), [&](const auto& slot) { return slot.id == slotID; }))
            {
                Fail(error, "Candidate mesh has an unknown authored material-slot override.");
                return std::nullopt;
            }
        }

        RenderSlotBinding binding = object;
        binding.mesh = proposal.mesh.mesh;
        // Metadata preparation already resolved these current bindings using
        // the catalog fallback policy. Reuse them without synchronous asset loads.
        if ((!proposal.checked && !catalog.ValidateMetadataMaterialReference(metadata->materialReference, &error)) || !binding.material)
        {
            return std::nullopt;
        }

        auto retainedSlots = std::move(binding.slotMaterials);
        binding.slotMaterials.clear();

        for (const auto& slot : slots)
        {
            Material* material = binding.material;
            const auto authored = metadata->materialSlotBindings.find(slot.id);

            if (authored != metadata->materialSlotBindings.end())
            {
                const auto retained = retainedSlots.find(slot.id);
                if ((!proposal.checked && !catalog.ValidateMetadataMaterialReference(authored->second, &error)) ||
                    retained == retainedSlots.end())
                {
                    Fail(error, "Candidate override has no validated retained material.");
                    return std::nullopt;
                }

                material = retained->second;
            }

            if (!material)
            {
                return std::nullopt;
            }

            binding.slotMaterials.emplace(slot.id, material);
        }

        object = std::move(binding);
    }

    std::sort(arriving.begin(), arriving.end(), [](const auto& left, const auto& right) { return left.first < right.first; });

    // Preflight before constructing tables, AS or staging buffers.
    std::size_t tableBytes = objects.size() * sizeof(RayTracingInstanceData) + sizeof(unsigned int);
    std::size_t asBytes = 0;
    const std::size_t asByteLimit = CandidateASByteLimit();
    state.blasPointers = m_blasRegistry.bottomLevelPointers;

    // ECS phase 9 (9e-8): a requested compaction keeps the BLASes of the meshes the candidate's slots bind (old order), and only
    // those; the registry the candidate indexes is that compacted one.
    if (m_compactRegistry && !incremental && !membershipSource)
    {
        auto& compaction = state.compaction;
        compaction.enabled = true;
        compaction.originalCount = m_blasRegistry.bottomLevels.size();
        std::unordered_set<const Mesh*> bound;
        // UV tiling per object: a resident object swapping meshes binds only its arriving mesh in this candidate, so the mesh
        // it leaves is not kept for it (its BLAS retires with the replaced membership; the binding stays drawn until adoption).
        std::unordered_set<std::size_t> arrivingIndices;

        for (const auto& [index, object] : arriving)
        {
            arrivingIndices.insert(index);
        }

        for (std::size_t index = 0; index < objects.size(); ++index)
        {
            if (objects[index].mesh && !arrivingIndices.contains(index))
            {
                bound.insert(objects[index].mesh);
            }
        }

        for (const auto& [index, object] : arriving)
        {
            bound.insert(object.mesh);
        }

        std::vector<std::pair<std::size_t, const Mesh*>> kept;

        for (const auto& [mesh, index] : m_blasRegistry.meshToBottomLevel)
        {
            if (bound.contains(mesh))
            {
                kept.emplace_back(index, mesh);
            }
        }

        std::sort(kept.begin(), kept.end());
        state.blasPointers.clear();

        for (const auto& [index, mesh] : kept)
        {
            compaction.compactIndices.emplace(mesh, compaction.keptBLAS.size());
            compaction.keptBLAS.push_back(index);
            state.blasPointers.push_back(m_blasRegistry.bottomLevelPointers[index]);
        }

        state.stableBLASCount = compaction.keptBLAS.size();
    }

    // The registry this candidate indexes: the stable one, or its compaction.
    const auto& registryIndices = state.compaction.enabled ? state.compaction.compactIndices : m_blasRegistry.meshToBottomLevel;
    // Registry index of each BLAS this candidate builds.
    std::unordered_map<const Mesh*, std::size_t> newMeshIndices;
    // Collected when first asked: a batch whose caller checked its materials does not need it.
    std::unordered_set<const Material*> ownedMaterials;
    const auto ownsMaterial = [&](const Material* material)
    {
        if (ownedMaterials.empty())
        {
            const auto catalogMaterials = catalog.GetMaterials();
            ownedMaterials.insert(catalogMaterials.begin(), catalogMaterials.end());
        }

        return ownedMaterials.contains(material);
    };
    const bool materialsChecked = std::ranges::all_of(proposals, [](const ResidencyProposal& proposal) { return proposal.checked; });

    // A resident object's geometry, slot metadata and slot materials (the candidate's admission rules).
    const auto validateResident = [&](const RenderSlotBinding& object, bool ownershipChecked = false)
    {
        const auto& mesh = *object.mesh;
        const auto& metadata = mesh.GetMetadata();

        if (!mesh.IsIndexed() || !mesh.GetVertexBufferResource() || !mesh.GetIndexBufferResource() ||
            !mesh.GetVertexBufferAddress() || !mesh.GetIndexBufferAddress() || !mesh.GetVertexCount() ||
            mesh.GetVertexCount() > UINT_MAX || mesh.GetIndexCount() > UINT_MAX ||
            mesh.GetVertexStride() < sizeof(float) * 3 ||
            mesh.GetVertexBufferResource()->GetDesc().Width < mesh.GetVertexCount() * mesh.GetVertexStride() ||
            mesh.GetIndexBufferResource()->GetDesc().Width < mesh.GetIndexCount() * sizeof(unsigned int) ||
            mesh.GetIndexFormat() != DXGI_FORMAT_R32_UINT || mesh.GetVertexBufferDescriptorIndex() == UINT_MAX ||
            mesh.GetIndexBufferDescriptorIndex() == UINT_MAX || !mesh.GetBounds().valid ||
            !ValidateMeshMetadata(metadata, mesh.GetIndexCount(), error) ||
            !Charge(metadata.materialSlots.size() * sizeof(unsigned int), MaxCandidateTableBytes, tableBytes))
        {
            return Fail(error, "Candidate geometry is incomplete or exceeds the lookup-table budget.");
        }

        for (const auto& slot : metadata.materialSlots)
        {
            const auto* material = object.GetSlotMaterial(slot.id);

            if (!material || material->gpuIndex >= materialCount ||
                (!ownershipChecked && !ownsMaterial(material)))
            {
                return Fail(error, "Candidate slot material is absent from the retained scene material table.");
            }
        }

        return true;
    };

    // One resident mesh's geometry pins, and a new BLAS when the stable registry has none (only an arriving mesh may lack one).
    const auto addDependency = [&](const Mesh& mesh, bool arrivingMesh)
    {
        const auto& metadata = mesh.GetMetadata();

        if (metadata.materialSlots.size() > 1 &&
            !Charge(mesh.GetIndexCount() / 3 * sizeof(unsigned int), MaxCandidateTableBytes, tableBytes))
        {
            return Fail(error, "Candidate triangle lookup exceeds its budget.");
        }

        CandidateState::GeometryDependency dependency;
        dependency.mesh = &mesh;
        dependency.vertices = mesh.GetVertexBufferResource();
        dependency.indices = mesh.GetIndexBufferResource();
        dependency.lease = mesh.GetGeometryLease();
        dependency.vertexDescriptor = mesh.GetVertexBufferDescriptorIndex();
        dependency.indexDescriptor = mesh.GetIndexBufferDescriptorIndex();
        dependency.vertexCount = mesh.GetVertexCount();
        dependency.indexCount = mesh.GetIndexCount();
        const auto registered = registryIndices.find(&mesh);

        if (registered != registryIndices.end())
        {
            dependency.blas = state.blasPointers[registered->second];
            dependency.blasMemory = dependency.blas->GetResultAllocation();
            dependency.blasAddress = dependency.blas->GetGPUAddress();
        }
        else
        {
            if (!arrivingMesh)
            {
                return Fail(error, "Existing resident mesh is missing its stable BLAS registration.");
            }

            D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
            geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
            geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
            geometry.Triangles.VertexBuffer = {mesh.GetVertexBufferAddress(), mesh.GetVertexStride()};
            geometry.Triangles.VertexCount = static_cast<UINT>(mesh.GetVertexCount());
            geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
            geometry.Triangles.IndexBuffer = mesh.GetIndexBufferAddress();
            geometry.Triangles.IndexCount = static_cast<UINT>(mesh.GetIndexCount());
            geometry.Triangles.IndexFormat = mesh.GetIndexFormat();

            D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
            inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
            inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
            inputs.NumDescs = 1;
            inputs.pGeometryDescs = &geometry;
            inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;

            if (!ChargeAS(device, inputs, asByteLimit, asBytes) || state.newMeshes.size() >= MaxCandidateProposals)
            {
                return Fail(error, "Candidate new-BLAS build exceeds its work budget.");
            }

            newMeshIndices.emplace(&mesh, state.blasPointers.size());
            state.newMeshes.push_back(&mesh);
            state.newBLAS.push_back(std::make_unique<BottomLevelAccelerationStructure>());
            dependency.blas = state.newBLAS.back().get();
            state.blasPointers.push_back(dependency.blas);
        }

        // Appended here; sorted by mesh once complete (below), so a later incremental candidate searches and extends them.
        state.dependencies.push_back(std::move(dependency));
        return true;
    };
    const auto byMesh = [](const CandidateState::GeometryDependency& left, const CandidateState::GeometryDependency& right)
    {
        return std::less<const Mesh*>{}(left.mesh, right.mesh);
    };

    const auto chargeTopLevel = [&](std::size_t residents)
    {
        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlas{};
        tlas.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
        tlas.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        tlas.NumDescs = static_cast<UINT>(residents);
        tlas.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;

        if ((!membershipSource && !residents) || (residents && (!ChargeAS(device, tlas, asByteLimit, asBytes) ||
            !ChargeGPUAllocation(residents * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), asByteLimit, asBytes) ||
            !ChargeGPUAllocation(residents * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), asByteLimit, asBytes))))
        {
            return Fail(error, "Candidate TLAS build exceeds its work budget.");
        }

        return true;
    };

    phases.Mark(StreamingTelemetry::Sample::CandidateProposals);
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::CandidateProposalCount, proposals.size());
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::CandidateProposalSources,
        StreamingTelemetry::Read(StreamingTelemetry::Metric::MeshSourceFirstUseNs) - sourcesBefore);
    std::vector<RayTracingInstanceData> gpuInstances;
    // ECS phase 9 (9e-0): an incremental candidate's records, copy-on-write from the active membership's; the changed-only path
    // keeps its tables copy-on-write throughout.
    ChunkedTable<RayTracingInstanceData> records;
    bool changedOnly = false;
    std::vector<unsigned int> triangles;
    std::vector<unsigned int> materials;
    auto& snapshot = *state.snapshot;
    bool tablesBuilt = false;

    if (!incremental)
    {
        std::vector<RenderSlotBinding> effective(objects.begin(), objects.end());

        for (auto& [index, object] : arriving)
        {
            effective[index] = object;
        }

        std::set<const Mesh*> meshes;
        std::size_t residents = 0;

        for (const auto& object : effective)
        {
            if (!object.mesh)
            {
                continue;
            }

            ++residents;

            if (!validateResident(object))
            {
                return std::nullopt;
            }

            if (meshes.insert(object.mesh).second)
            {
                const bool arrivingMesh = std::any_of(proposals.begin(), proposals.end(),
                    [&](const auto& proposal) { return proposal.mesh.mesh == object.mesh; });

                if (!addDependency(*object.mesh, arrivingMesh))
                {
                    return std::nullopt;
                }
            }
        }

        std::sort(state.dependencies.begin(), state.dependencies.end(), byMesh);

        if (!chargeTopLevel(residents))
        {
            return std::nullopt;
        }

        auto meshIndices = registryIndices;
        meshIndices.insert(newMeshIndices.begin(), newMeshIndices.end());
        gpuInstances.resize(objects.size());
        triangles = {0};
        const RenderSlotView effectiveSlots(runtime.GetScene(), effective);
        const bool slotsBuilt = BuildMaterialSlotData(snapshot, effectiveSlots, gpuInstances, triangles, materials);

        if (membershipSource && !residents)
        {
            materials.push_back(0);
        }

        tablesBuilt = (slotsBuilt || (membershipSource && !residents)) && BuildInstanceData(snapshot, effectiveSlots, meshIndices, gpuInstances,
            effectiveSlots.GetHiddenSlots());
    }
    else
    {
        // W6.2: start from the active membership's tables (shared chunks and plain copies) and change only what differs.
        snapshot.materialBindings = active.materialBindings;
        snapshot.slotMaterialIndices = active.slotMaterialIndices;
        snapshot.slotGeometry = active.slotGeometry;
        snapshot.triangleTable = active.triangleTable;
        snapshot.triangleOffsets = active.triangleOffsets;
        records = active.instanceRecords;
        state.dependencies = previous->dependencies;

        // ECS phase 9 (9e-0): the slots the scene's binding journal wrote since the active membership's bindings were taken; every
        // other slot holds the active binding. Unknown (the journal reset or overflowed, another scene, the material indices
        // reassigned): every slot is compared.
        std::vector<RenderObjectID> written;
        const bool journaled = active.bindingScene == scene.GetIdentity() && active.materialIndexStamp == m_materialIndexStamp &&
            scene.CollectBindingWrites(active.bindingSequence, written);
        StreamingTelemetry::Add(StreamingTelemetry::Metric::CandidateJournalMisses, journaled ? 0 : 1);
        const auto isArriving = [&](std::size_t index)
        {
            const auto found = std::lower_bound(arriving.begin(), arriving.end(), index,
                [](const auto& entry, std::size_t key) { return entry.first < key; });
            return found != arriving.end() && found->first == index;
        };

        // Objects not arriving: a resident binding equals the active membership's (admission checked it); a pending one may
        // have been rebound since, and is carried as the full build would copy it.
        const auto carry = [&](std::size_t index)
        {
            const auto& current = objects[index];

            if (current == snapshot.materialBindings[index])
            {
                return true;
            }

            if (current.mesh)
            {
                return Fail(error, "Candidate base membership differs from a resident binding.");
            }

            snapshot.materialBindings.Mutable(index) = current;
            return true;
        };

        if (journaled)
        {
            for (const RenderObjectID index : written)
            {
                if (index < objects.size() && !isArriving(index) && !carry(index))
                {
                    return std::nullopt;
                }
            }

#ifndef NDEBUG
            // Debug compare (ECS check on): every other slot holds its active binding, as the whole compare finds.
            if (SceneEcsShadow::CheckEnabled())
            {
                for (std::size_t index = 0; index < objects.size(); ++index)
                {
                    if (!isArriving(index) && !(objects[index] == snapshot.materialBindings[index]))
                    {
                        Log::Error("ECS phase 9 (9e-0): the binding journal missed slot " + std::to_string(index) +
                            " (a residency candidate's base bindings).");

                        if (!carry(index))
                        {
                            return std::nullopt;
                        }
                    }
                }
            }
#endif
        }
        else
        {
            for (std::size_t index = 0; index < objects.size(); ++index)
            {
                if (!isArriving(index) && !carry(index))
                {
                    return std::nullopt;
                }
            }
        }

        // Arriving objects: their geometry, metadata, slot materials, instance record and triangle lookup. A mesh already
        // resident has its dependency in the base set (sorted); one added by this batch is remembered.
        const std::size_t baseDependencies = state.dependencies.size();
        std::set<const Mesh*> addedMeshes;

        for (auto& [index, object] : arriving)
        {
            const auto& mesh = *object.mesh;
            const auto& metadata = mesh.GetMetadata();
            const auto baseEnd = state.dependencies.begin() + static_cast<std::ptrdiff_t>(baseDependencies);
            const auto found = std::lower_bound(state.dependencies.begin(), baseEnd, &mesh,
                [](const CandidateState::GeometryDependency& existing, const Mesh* key) { return std::less<const Mesh*>{}(existing.mesh, key); });
            const bool known = (found != baseEnd && found->mesh == &mesh) || addedMeshes.contains(&mesh);

            if (!validateResident(object, materialsChecked))
            {
                return std::nullopt;
            }

            if (!known)
            {
                if (!addDependency(mesh, true))
                {
                    return std::nullopt;
                }

                addedMeshes.insert(&mesh);
            }

            if (!snapshot.slotGeometry.contains(&mesh))
            {
                snapshot.slotGeometry.emplace(&mesh, std::make_shared<const MeshMetadata>(metadata));
            }

            auto& slotIndices = snapshot.slotMaterialIndices.Mutable(index);
            slotIndices.clear();

            for (const auto& slot : metadata.materialSlots)
            {
                slotIndices.push_back(object.GetSlotMaterial(slot.id)->gpuIndex);
            }

            auto& record = records.Mutable(index);
            record = {};

            if (!BuildInstanceRecord(object.mesh, object.material, record))
            {
                Fail(error, "Candidate arriving mesh lacks the ray-tracing vertex attributes.");
                return std::nullopt;
            }

            record.triangleSlotBufferIndex = UINT_MAX;

            if (metadata.materialSlots.size() > 1)
            {
                auto offset = snapshot.triangleOffsets.find(&mesh);

                if (offset == snapshot.triangleOffsets.end())
                {
                    const auto first = static_cast<unsigned int>(snapshot.triangleTable.size());
                    snapshot.triangleTable.Append(mesh.GetIndexCount() / 3);

                    for (const auto& submesh : metadata.submeshes)
                    {
                        for (std::size_t entry = 0; entry < submesh.indexCount / 3; ++entry)
                        {
                            snapshot.triangleTable.Mutable(first + submesh.firstIndex / 3 + entry) = submesh.materialSlot;
                        }
                    }

                    offset = snapshot.triangleOffsets.emplace(&mesh, first).first;
                }

                record.triangleSlotOffset = offset->second;
                record.triangleSlotBufferIndex = 0; // Patched after successful GPU allocation.
            }

            snapshot.materialBindings.Mutable(index) = object;
        }

        std::sort(state.dependencies.begin() + static_cast<std::ptrdiff_t>(baseDependencies), state.dependencies.end(), byMesh);
        std::inplace_merge(state.dependencies.begin(), state.dependencies.begin() + static_cast<std::ptrdiff_t>(baseDependencies),
            state.dependencies.end(), byMesh);

        // Object-order passes over plain data: each resident object's slot-material offset is the running total (material
        // publication requires that layout). ECS phase 9 (9b-3): the TLAS instance i is slot i (current presentation
        // transforms); slots without a mesh and the headroom are placeholders (mask 0).
        phases.Mark(StreamingTelemetry::Sample::CandidateInstances);
        // ECS phase 9 (9b-3): the live TLAS's capacity while the slots fit in it (the candidate may then keep it).
        const bool fitsLiveTopLevel = !m_forceTopLevelRebuildForTesting && !active.instances.empty() &&
            active.topLevel.GetGPUAddress() != 0 &&
            active.topLevel.GetInstanceCount() == active.instances.size() && objects.size() <= active.instances.size();
        // ECS phase 9 (9b-4): the copy path (below) needs the live tables. Not while a publication's table fill is queued: the
        // live tables may not be filled before the candidate's copy.
        const bool copyEligible = m_tableCopyJobs.empty() && !active.slotMaterialTable.empty() &&
            active.instanceDataBuffer.GetResource() &&
            active.slotMaterials.GetResource() && active.triangleSlots.GetResource() &&
            active.instanceRecords.size() == objects.size() && active.triangleTable.size() <= snapshot.triangleTable.size() &&
            EnsureRecordFixup(device);
        // The copy path taken: the candidate's tables are new buffers filled on the GPU from the live ones; only the `changed`
        // records and the tables' appended tails are uploaded.
        const auto enableTableCopy = [&](std::vector<std::size_t>& changed)
        {
            StreamingTelemetry::Add(StreamingTelemetry::Metric::CandidatesCopied, 1);
            state.tableCopy.enabled = true;
            state.tableCopy.changedRecords.swap(changed);
            state.tableCopy.records = active.instanceDataBuffer.GetResource();
            state.tableCopy.triangles = active.triangleSlots.GetResource();
            state.tableCopy.materials = active.slotMaterials.GetResource();
            // At most what the live buffers hold: appended empty slots (in-place create) grow the CPU record table, not the
            // live GPU buffer; their records are uploaded when resident (changed) and never read otherwise.
            const auto width = [](ID3D12Resource* resource) { return resource->GetDesc().Width; };
            state.tableCopy.recordBytes = (std::min)(active.instanceRecords.size() * sizeof(RayTracingInstanceData),
                width(state.tableCopy.records.Get()));
            state.tableCopy.triangleBytes = (std::min)(active.triangleTable.size() * sizeof(unsigned int),
                width(state.tableCopy.triangles.Get()));
            state.tableCopy.materialBytes = (std::min)(active.slotMaterialTable.size() * sizeof(unsigned int),
                width(state.tableCopy.materials.Get()));
            const std::size_t copiedRecords = state.tableCopy.recordBytes / sizeof(RayTracingInstanceData);
            auto& changedRecords = state.tableCopy.changedRecords;

            // Every record past the copied prefix (new slots) is uploaded, resident or not, so the table equals the CPU copy.
            for (std::size_t index = copiedRecords; index < objects.size(); ++index)
            {
                if (!std::binary_search(changedRecords.begin(), changedRecords.end(), index))
                {
                    changedRecords.insert(std::lower_bound(changedRecords.begin(), changedRecords.end(), index), index);
                }
            }
        };
        // ECS phase 9 (9e-0): the slots the changed-only path changed.
        std::vector<std::size_t> changedSlots;

        if (journaled && fitsLiveTopLevel && copyEligible && !ChangedOnlyDisabled())
        {
            // ECS phase 9 (9e-0): the changed-only path. The candidate shares the active membership's instances, records and
            // slot-material table and changes only the slots written since its bindings were taken and the arriving ones: each
            // becomes a placeholder, or the resident instance, record offset and slot-material range the whole passes below give
            // it (a range kept where the live table holds it, appended otherwise). Over the waste or patch fraction the whole
            // passes run instead.
            changedSlots.assign(written.begin(), written.end());

            for (const auto& entry : arriving)
            {
                changedSlots.push_back(entry.first);
            }

            std::sort(changedSlots.begin(), changedSlots.end());
            changedSlots.erase(std::unique(changedSlots.begin(), changedSlots.end()), changedSlots.end());

            while (!changedSlots.empty() && changedSlots.back() >= objects.size())
            {
                changedSlots.pop_back();
            }

            struct SlotChange
            {
                std::size_t bottomLevel = PlaceholderBottomLevel;
                unsigned int offset = 0;
                bool resident = false;
            };
            std::vector<SlotChange> slotChanges(changedSlots.size());
            std::vector<unsigned int> tail;
            std::vector<std::size_t> changed;
            const std::size_t tableSize = active.slotMaterialTable.size();
            std::size_t live = active.slotMaterialLive;
            std::size_t residents = ResidentInstanceCount(active);
            bool consistent = true;

            for (std::size_t entry = 0; entry < changedSlots.size() && consistent; ++entry)
            {
                const std::size_t index = changedSlots[entry];
                SlotChange& change = slotChanges[entry];

                // What the active membership counts for the slot leaves the counts first.
                if (active.renderObjectToInstance[index] != InvalidInstanceIndex)
                {
                    live -= (std::min)(live, active.slotMaterialIndices[index].size());
                    residents -= (std::min)(residents, std::size_t{1});
                }

                const auto* mesh = snapshot.materialBindings[index].mesh;

                if (!mesh)
                {
                    continue;
                }

                const auto& indices = snapshot.slotMaterialIndices[index];
                const auto registered = m_blasRegistry.meshToBottomLevel.find(mesh);
                const auto created = newMeshIndices.find(mesh);
                consistent = !indices.empty() && (registered != m_blasRegistry.meshToBottomLevel.end() || created != newMeshIndices.end()) &&
                    std::all_of(indices.begin(), indices.end(), [&](unsigned int material) { return material < materialCount; });

                if (!consistent)
                {
                    break;
                }

                change.resident = true;
                change.bottomLevel = registered != m_blasRegistry.meshToBottomLevel.end() ? registered->second : created->second;
                const unsigned int offset = active.instanceRecords[index].slotMaterialOffset;
                bool kept = offset <= tableSize && indices.size() <= tableSize - offset;

                for (std::size_t slot = 0; kept && slot < indices.size(); ++slot)
                {
                    kept = active.slotMaterialTable[offset + slot] == indices[slot];
                }

                change.offset = kept ? offset : static_cast<unsigned int>(tableSize + tail.size());

                if (!kept)
                {
                    tail.insert(tail.end(), indices.begin(), indices.end());
                }

                RayTracingInstanceData record = records[index];
                record.slotMaterialOffset = change.offset;
                record.materialIndex = indices.front();

                if (!kept || std::memcmp(&record, &active.instanceRecords[index], sizeof(RayTracingInstanceData)) != 0)
                {
                    changed.push_back(index);
                }

                live += indices.size();
                ++residents;
            }

            if (!consistent)
            {
                Fail(error, "Candidate incremental tables are inconsistent with the active membership.");
                return std::nullopt;
            }

            const std::size_t appendedSize = tableSize + tail.size();
            const std::size_t waste = appendedSize - (std::min)(live, appendedSize);
            const bool compact = waste <= SlotMaterialWasteFloor || static_cast<double>(waste) <= m_slotMaterialWasteFractionForTesting * static_cast<double>(appendedSize);
            const bool few = static_cast<double>(changed.size()) <= RecordPatchFraction * static_cast<double>(objects.size());
            changedOnly = compact && few;

            if (changedOnly)
            {
                snapshot.instances = active.instances;
                snapshot.renderObjectToInstance = active.renderObjectToInstance;

                for (std::size_t entry = 0; entry < changedSlots.size(); ++entry)
                {
                    const std::size_t index = changedSlots[entry];
                    const SlotChange& change = slotChanges[entry];
                    // A slot whose instance (or record) is already what it becomes is not written: its chunk stays shared.
                    const Matrix4 transform = sceneSlots.GetPresentationModel(index);
                    const std::uint8_t mask = change.resident && runtime.GetScene().IsSlotRendered(index) ? 0xFF : 0;
                    const auto& current = snapshot.instances[index];

                    if (std::memcmp(current.transform.m, transform.m, sizeof(transform.m)) != 0 || current.instanceID != index ||
                        current.mask != mask || current.bottomLevelIndex != change.bottomLevel)
                    {
                        RayTracingInstanceDescription& instance = snapshot.instances.Mutable(index);
                        instance.transform = transform;
                        instance.instanceID = static_cast<unsigned int>(index);
                        instance.mask = mask;

                        // M5: an opacity-micromap BLAS belongs to the slot's previous mesh; the adopted membership's first
                        // update assigns the new one's.
                        if (instance.bottomLevelIndex != change.bottomLevel)
                        {
                            instance.opacityMicromapBottomLevel = nullptr;
                            instance.levelMesh = nullptr;
                            instance.levelBottomLevel = nullptr;
                        }

                        instance.bottomLevelIndex = change.bottomLevel;
                    }

                    const std::size_t instanceIndex = change.resident ? index : InvalidInstanceIndex;

                    if (snapshot.renderObjectToInstance[index] != instanceIndex)
                    {
                        snapshot.renderObjectToInstance.Mutable(index) = instanceIndex;
                    }
                    const unsigned int materialIndex = change.resident ? snapshot.slotMaterialIndices[index].front() : 0u;

                    if (change.resident && (records[index].slotMaterialOffset != change.offset ||
                        records[index].materialIndex != materialIndex))
                    {
                        RayTracingInstanceData& record = records.Mutable(index);
                        record.slotMaterialOffset = change.offset;
                        record.materialIndex = materialIndex;
                    }
                }

                StreamingTelemetry::Add(StreamingTelemetry::Metric::CandidatesChangedOnly, 1);
                snapshot.residentInstances = residents;
                snapshot.slotMaterialTable = active.slotMaterialTable;
                snapshot.slotMaterialTable.AppendValues(tail.data(), tail.size());
                snapshot.slotMaterialLive = live;
                enableTableCopy(changed);

#ifndef NDEBUG
                // Debug compare (ECS check on): every slot as the whole passes give it (its residency, instance, record offset
                // and slot-material range), the live and resident counts, and every record that differs from the live one
                // uploaded. (Masks follow the per-frame update; a poll finds those that differ.)
                if (SceneEcsShadow::CheckEnabled())
                {
                    std::size_t expectedLive = 0;
                    std::size_t expectedResidents = 0;
                    std::size_t placed = 0;
                    const auto& uploaded = state.tableCopy.changedRecords;
                    const auto& table = snapshot.slotMaterialTable;

                    for (const RayTracingInstanceDescription& instance : snapshot.instances)
                    {
                        placed += instance.IsPlaceholder() ? 0 : 1;
                    }

                    for (std::size_t index = 0; index < objects.size(); ++index)
                    {
                        const auto* mesh = snapshot.materialBindings[index].mesh;
                        const auto& instance = snapshot.instances[index];
                        const bool resident = snapshot.renderObjectToInstance[index] != InvalidInstanceIndex;
                        bool same = resident == (mesh != nullptr) && instance.IsPlaceholder() != resident && instance.instanceID == index;

                        if (same && resident)
                        {
                            const auto registered = m_blasRegistry.meshToBottomLevel.find(mesh);
                            const auto created = newMeshIndices.find(mesh);
                            const std::size_t bottomLevel = registered != m_blasRegistry.meshToBottomLevel.end() ? registered->second :
                                created != newMeshIndices.end() ? created->second : PlaceholderBottomLevel;
                            const auto& indices = snapshot.slotMaterialIndices[index];
                            const auto& record = records[index];
                            same = instance.bottomLevelIndex == bottomLevel && !indices.empty() && record.materialIndex == indices.front() &&
                                record.slotMaterialOffset <= table.size() && indices.size() <= table.size() - record.slotMaterialOffset;

                            for (std::size_t slot = 0; same && slot < indices.size(); ++slot)
                            {
                                same = table[record.slotMaterialOffset + slot] == indices[slot];
                            }

                            same = same && (std::memcmp(&record, &active.instanceRecords[index], sizeof(RayTracingInstanceData)) == 0 ||
                                std::binary_search(uploaded.begin(), uploaded.end(), index));
                            expectedLive += indices.size();
                            ++expectedResidents;
                        }

                        if (!same)
                        {
                            Log::Error("ECS phase 9 (9e-0): a changed-only candidate differs from the whole passes at slot " +
                                std::to_string(index) + ".");
                        }
                    }

                    if (expectedLive != live || expectedResidents != residents || placed != residents)
                    {
                        Log::Error("ECS phase 9 (9e-0): a changed-only candidate's counts differ from the whole passes (live " +
                            std::to_string(live) + " of " + std::to_string(expectedLive) + ", residents " + std::to_string(residents) +
                            " of " + std::to_string(expectedResidents) + ", " + std::to_string(placed) + " placed).");
                    }
                }
#endif
            }
        }

        if (!changedOnly)
        {
            gpuInstances = records.ToVector();
            const bool outgrown = ResidencyPacing::KeepTopLevelEnabled() && !active.instances.empty() &&
                objects.size() > active.instances.size();
            const std::size_t newCapacity = outgrown ? ResidencyPacing::GrownInstanceCapacity(objects.size()) :
                TLASInstanceCapacity(objects.size());
            snapshot.instances.Assign(fitsLiveTopLevel ? active.instances.size() : newCapacity,
                RayTracingInstanceDescription{});
            snapshot.renderObjectToInstance.Assign(objects.size(), InvalidInstanceIndex);
            bool consistent = true;

            for (std::size_t index = 0; index < snapshot.instances.size(); ++index)
            {
                RayTracingInstanceDescription& placeholder = snapshot.instances.Mutable(index);
                placeholder.transform = index < objects.size() ? sceneSlots.GetPresentationTransform(index).currentModel :
                    Matrix4::Identity();
                placeholder.instanceID = static_cast<unsigned int>(index);
                placeholder.mask = 0;
                placeholder.bottomLevelIndex = PlaceholderBottomLevel;
            }

            for (std::size_t index = 0; index < objects.size() && consistent; ++index)
            {
                const auto* mesh = snapshot.materialBindings[index].mesh;

                if (!mesh)
                {
                    continue;
                }

                const auto& indices = snapshot.slotMaterialIndices[index];
                const auto registered = m_blasRegistry.meshToBottomLevel.find(mesh);
                const auto created = newMeshIndices.find(mesh);
                consistent = !indices.empty() && (registered != m_blasRegistry.meshToBottomLevel.end() || created != newMeshIndices.end()) &&
                    std::all_of(indices.begin(), indices.end(), [&](unsigned int material) { return material < materialCount; });

                if (!consistent)
                {
                    break;
                }

                auto& record = gpuInstances[index];
                record.slotMaterialOffset = static_cast<unsigned int>(materials.size());
                record.materialIndex = indices.front();
                materials.insert(materials.end(), indices.begin(), indices.end());

                RayTracingInstanceDescription& description = snapshot.instances.Mutable(index);
                description.mask = runtime.GetScene().IsSlotRendered(index) ? 0xFF : 0;
                description.bottomLevelIndex = registered != m_blasRegistry.meshToBottomLevel.end() ? registered->second : created->second;
                snapshot.renderObjectToInstance.Mutable(index) = index;
            }

            if (!consistent || materials.empty())
            {
                Fail(error, "Candidate incremental tables are inconsistent with the active membership.");
                return std::nullopt;
            }

            // ECS phase 9 (9b-4): the copy path's slot-material layout: the live table as it is, with the ranges of slots whose
            // materials differ (arrivals) appended, so every other record keeps its offset. More left-behind entries than the
            // waste fraction, or more changed records than the patch fraction, keep the dense layout (whole uploads).
            if (copyEligible)
            {
                std::vector<unsigned int> appended = active.slotMaterialTable.ToVector();
                std::vector<std::size_t> changed;
                std::vector<unsigned int> offsets(objects.size(), 0u);
                std::size_t live = 0;

                for (std::size_t index = 0; index < objects.size(); ++index)
                {
                    if (snapshot.renderObjectToInstance[index] == InvalidInstanceIndex)
                    {
                        continue;
                    }

                    const auto& indices = snapshot.slotMaterialIndices[index];
                    const unsigned int offset = active.instanceRecords[index].slotMaterialOffset;
                    bool kept = offset <= active.slotMaterialTable.size() && indices.size() <= active.slotMaterialTable.size() - offset;

                    for (std::size_t entry = 0; kept && entry < indices.size(); ++entry)
                    {
                        kept = active.slotMaterialTable[offset + entry] == indices[entry];
                    }

                    if (kept)
                    {
                        offsets[index] = offset;
                    }
                    else
                    {
                        offsets[index] = static_cast<unsigned int>(appended.size());
                        appended.insert(appended.end(), indices.begin(), indices.end());
                    }

                    // ECS phase 9 (9e-0): compared with the offset the record takes, not its dense one (which moves every record
                    // after an arrival and made nearly every record "changed").
                    RayTracingInstanceData record = gpuInstances[index];
                    record.slotMaterialOffset = offsets[index];

                    if (!kept || std::memcmp(&record, &active.instanceRecords[index], sizeof(RayTracingInstanceData)) != 0)
                    {
                        changed.push_back(index);
                    }

                    live += indices.size();
                }

                const bool compact = static_cast<double>(appended.size() - live) <=
                    m_slotMaterialWasteFractionForTesting * static_cast<double>(appended.size());
                const bool few = static_cast<double>(changed.size()) <= RecordPatchFraction * static_cast<double>(objects.size());

                if (compact && few)
                {
                    for (std::size_t index = 0; index < objects.size(); ++index)
                    {
                        if (snapshot.renderObjectToInstance[index] != InvalidInstanceIndex)
                        {
                            gpuInstances[index].slotMaterialOffset = offsets[index];
                        }
                    }

                    materials.swap(appended);
                    snapshot.slotMaterialLive = live;
                    enableTableCopy(changed);
                }
            }
        }

        // ECS phase 9 (9b-3): keep the live TLAS (a refit at the next frame) while its refits stay within the rebuild budget.
        if (fitsLiveTopLevel)
        {
            std::size_t blasChanges = 0;

            if (changedOnly)
            {
                // ECS phase 9 (9e-0): only the changed slots' instances differ from the live ones.
                for (const std::size_t index : changedSlots)
                {
                    blasChanges += snapshot.instances[index].bottomLevelIndex != active.instances[index].bottomLevelIndex ? 1 : 0;
                }
            }
            else
            {
                for (std::size_t index = 0; index < snapshot.instances.size(); ++index)
                {
                    blasChanges += snapshot.instances[index].bottomLevelIndex != active.instances[index].bottomLevelIndex ? 1 : 0;
                }
            }

            // The update after the adoption builds the kept structure again in place, so changes before it do not add up.
            const bool rebuiltInPlace = blasChanges != 0 && ResidencyPacing::KeepTopLevelEnabled() &&
                TopLevelAccelerationStructure::RebuildsInPlace();
            state.sharesTopLevel = !TopLevelKeepDisabled() && (rebuiltInPlace ||
                static_cast<double>(active.topLevel.GetRefitBLASChanges() + blasChanges) <=
                RefitRebuildFraction() * static_cast<double>(snapshot.instances.size()));
        }

        if (!state.sharesTopLevel && StreamingTelemetry::Enabled())
        {
            Log::Info("Candidate with its own top level: " + std::string(fitsLiveTopLevel ? "refit limit" : "does not fit the live one") +
                ", incremental " + std::to_string(incremental) + ", slots " + std::to_string(objects.size()) + ", live instances " +
                std::to_string(active.instances.size()) + ", live count " + std::to_string(active.topLevel.GetInstanceCount()) +
                ", refit changes " + std::to_string(active.topLevel.GetRefitBLASChanges()) + ".");
        }

        m_forceTopLevelRebuildForTesting = false;

        if (!changedOnly)
        {
            triangles = snapshot.triangleTable.ToVector();
        }

        if (!chargeTopLevel(ResidentInstanceCount(snapshot)))
        {
            return std::nullopt;
        }

        const std::size_t chargedMaterials = changedOnly ? snapshot.slotMaterialTable.size() : materials.size();

        if (!Charge((snapshot.triangleTable.size() + chargedMaterials) * sizeof(unsigned int), MaxCandidateTableBytes, tableBytes))
        {
            Fail(error, "Candidate lookup tables exceed their budget.");
            return std::nullopt;
        }

        tablesBuilt = true;
    }

    phases.Mark(StreamingTelemetry::Sample::CandidateSnapshot);

    if (MeshLoadTiming::Enabled() && !changedOnly)
    {
        MeshLoadTiming::Log("wholecandidate|incremental=" + std::to_string(incremental) + "|compactRegistry=" +
            std::to_string(m_compactRegistry) + "|slots=" + std::to_string(objects.size()) + "|activeSlots=" +
            std::to_string(active.materialBindings.size()) + "|instances=" + std::to_string(active.instances.size()) +
            "|tableCopyJobs=" + std::to_string(m_tableCopyJobs.size()) + "|materialTable=" +
            std::to_string(active.slotMaterialTable.size()) + "|materialLive=" + std::to_string(active.slotMaterialLive));
    }

    // ECS phase 9 (9b-4 measurement): the tables' allocations and staging fill.
    std::optional<StreamingTelemetry::Scope> tableTiming(std::in_place, StreamingTelemetry::Metric::CandidateTableAllocNs);

    // ECS phase 9 (9e-0): the changed-only path's tables stay copy-on-write (no plain copies).
    const std::size_t triangleEntries = changedOnly ? snapshot.triangleTable.size() : triangles.size();
    const std::size_t materialEntries = changedOnly ? snapshot.slotMaterialTable.size() : materials.size();

    if (!tablesBuilt ||
        !snapshot.triangleSlots.InitializeStorage(device, sizeof(unsigned int), static_cast<UINT>(triangleEntries), heap) ||
        !snapshot.slotMaterials.InitializeStorage(device, sizeof(unsigned int), static_cast<UINT>(materialEntries), heap) ||
        !(state.tableCopy.enabled ?
            snapshot.instanceDataBuffer.InitializeUnorderedStorage(device, sizeof(RayTracingInstanceData),
                static_cast<UINT>((std::max)(objects.size(), std::size_t{1})), heap) :
            snapshot.instanceDataBuffer.InitializeStorage(device, sizeof(RayTracingInstanceData),
                static_cast<UINT>((std::max)(objects.size(), std::size_t{1})), heap)))
    {
        // The capacity check above makes this unlikely, but a storage failure with an
        // empty heap is still exhaustion. The pinned candidate releases what it allocated.
        if (failure && heap.GetAvailableCount() == 0)
        {
            *failure = CandidateFailure::DescriptorExhausted;
        }

        if (error.empty() || tablesBuilt)
        {
            Fail(error, "Candidate membership/table allocation failed.");
        }

        return std::nullopt;
    }

    // The GPU storage above; the staging allocations and their fill below.
    tableTiming.emplace(StreamingTelemetry::Metric::CandidateTableStagingNs);
    // ECS phase 9 (9e-0): staging from the ring (AllocateStaging).
    const auto createUpload = [&](const void* data, std::size_t bytes, StagingSpan& upload)
    {
        void* mapped = nullptr;

        if (!AllocateStaging(device, bytes, upload, &mapped))
        {
            return false;
        }

        std::memcpy(mapped, data, bytes);
        return true;
    };
    if (changedOnly)
    {
        // ECS phase 9 (9e-0): the records stay shared with the live membership's; their descriptors are patched where uploaded
        // (PatchedRecord).
        snapshot.instanceRecords = std::move(records);
    }
    else
    {
        PatchTableDescriptors(snapshot, gpuInstances);
        snapshot.instanceRecords.Assign(gpuInstances);
        // ECS phase 9 (9b-4): the table the next candidate copies (dense here unless the copy path appended to it).
        snapshot.slotMaterialTable.Assign(materials);
        snapshot.slotMaterialLive = state.tableCopy.enabled ? snapshot.slotMaterialLive : materials.size();

        if (gpuInstances.empty())
        {
            gpuInstances.resize(1);
        }
    }

    if (state.tableCopy.enabled)
    {
        // The changed records packed (their descriptors already patched), then each table's appended tail; an empty upload
        // keeps one word so every staging buffer exists.
        std::vector<RayTracingInstanceData> changedRecords;
        changedRecords.reserve((std::max)(state.tableCopy.changedRecords.size(), std::size_t{1}));

        for (const std::size_t index : state.tableCopy.changedRecords)
        {
            changedRecords.push_back(snapshot.PatchedRecord(index));
        }

        if (changedRecords.empty())
        {
            changedRecords.push_back({});
        }

        const std::size_t triangleTail = snapshot.triangleTable.size() - state.tableCopy.triangleBytes / sizeof(unsigned int);
        const std::size_t materialTail = snapshot.slotMaterialTable.size() - state.tableCopy.materialBytes / sizeof(unsigned int);
        const std::vector<unsigned int> triangleTailValues = snapshot.triangleTable.CopyRange(
            snapshot.triangleTable.size() - triangleTail, triangleTail);
        const std::vector<unsigned int> materialTailValues = snapshot.slotMaterialTable.CopyRange(
            snapshot.slotMaterialTable.size() - materialTail, materialTail);
        const unsigned int empty = 0;
        state.uploadBytes = {changedRecords.size() * sizeof(RayTracingInstanceData),
            (std::max)(triangleTail, std::size_t{1}) * sizeof(unsigned int), (std::max)(materialTail, std::size_t{1}) * sizeof(unsigned int)};
        const std::uint32_t fixup[64]{snapshot.instanceDataBuffer.GetUAVDescriptorIndex(),
            static_cast<std::uint32_t>((std::max)(snapshot.instanceRecords.size(), std::size_t{1})),
            snapshot.triangleSlots.GetDescriptorIndex(), snapshot.slotMaterials.GetDescriptorIndex()};

        if (!createUpload(changedRecords.data(), state.uploadBytes[0], state.uploads[0]) ||
            !createUpload(triangleTail ? triangleTailValues.data() : &empty, state.uploadBytes[1], state.uploads[1]) ||
            !createUpload(materialTail ? materialTailValues.data() : &empty, state.uploadBytes[2], state.uploads[2]) ||
            !createUpload(fixup, sizeof(fixup), state.tableCopy.fixupConstants))
        {
            Fail(error, "Candidate staging allocation failed.");
            return std::nullopt;
        }

#ifndef NDEBUG
        // Debug compare (ECS check on): every resident slot's range in the appended table holds its material indices, as
        // the dense table would.
        if (SceneEcsShadow::CheckEnabled())
        {
            for (std::size_t index = 0; index < objects.size(); ++index)
            {
                if (snapshot.renderObjectToInstance[index] == InvalidInstanceIndex)
                {
                    continue;
                }

                const auto& indices = snapshot.slotMaterialIndices[index];
                const auto& table = snapshot.slotMaterialTable;
                const auto& record = snapshot.instanceRecords[index];
                const unsigned int offset = record.slotMaterialOffset;
                bool same = offset <= table.size() && indices.size() <= table.size() - offset && record.materialIndex == indices.front();

                for (std::size_t slot = 0; same && slot < indices.size(); ++slot)
                {
                    same = table[offset + slot] == indices[slot];
                }

                if (!same)
                {
                    Log::Error("ECS phase 9 (9b-4): a copied candidate's slot-material range differs from its bindings at slot " +
                        std::to_string(index) + ".");
                }
            }
        }
#endif
    }
    else
    {
        state.uploadBytes = {gpuInstances.size() * sizeof(RayTracingInstanceData),
            triangles.size() * sizeof(unsigned int), materials.size() * sizeof(unsigned int)};

        if (!createUpload(gpuInstances.data(), state.uploadBytes[0], state.uploads[0]) ||
            !createUpload(triangles.data(), state.uploadBytes[1], state.uploads[1]) ||
            !createUpload(materials.data(), state.uploadBytes[2], state.uploads[2]))
        {
            Fail(error, "Candidate staging allocation failed.");
            return std::nullopt;
        }
    }

    tableTiming.reset();
    StreamingTelemetry::Add(StreamingTelemetry::Metric::CandidateTableBytes,
        state.uploadBytes[0] + state.uploadBytes[1] + state.uploadBytes[2]);

    std::sort(state.proposalOriginals.begin(), state.proposalOriginals.end(),
        [](const auto& left, const auto& right) { return left.first < right.first; });
    state.proposals = proposals;

    for (auto& proposal : state.proposals)
    {
        proposal.checked = nullptr; // The caller's, for this preparation only.
    }

    state.adoptableOnSubmission = state.sharesTopLevel && ResidencyPacing::OverlapEnabled();
    state.failed = false;

    if (failure)
    {
        *failure = CandidateFailure::None;
    }

    phases.Mark(StreamingTelemetry::Sample::CandidateTables);
    phases.Total(StreamingTelemetry::Sample::CandidateTotal);
    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::CandidateSlots, objects.size());
    ReplacementCandidate result;
    result.m_state = m_candidate;
    std::uint64_t newTriangles = 0;

    for (const Mesh* mesh : state.newMeshes)
    {
        newTriangles += mesh->GetIndexCount() / 3;
    }

    StreamingTelemetry::AddSample(StreamingTelemetry::Sample::CandidateNewTriangles, newTriangles);
    return result;
}

bool RayTracingSceneResources::RecordReplacementCandidate(ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commands, std::uint64_t generation, std::string& error)
{
    if (!m_candidate || m_candidate->failed || !commands || !generation || m_candidate->generation || m_candidate->fence)
    {
        return Fail(error, "Candidate recording state is invalid.");
    }

    auto& state = *m_candidate;
    state.generation = generation; // Pin before the first build/copy command.
    state.recordedGeneration = generation;
    state.failed = true;

    for (std::size_t index = 0; index < state.newMeshes.size(); ++index)
    {
        RayTracingBottomLevelDescription description;
        description.geometries.push_back({state.newMeshes[index], true});
        description.buildPreference = RayTracingAccelerationStructureBuildPreference::FastTrace;
        description.memoryPool = m_blasMemoryPool;
        // A BLAS is never refit, so it is compacted after the build.
        description.allowCompaction = true;

        // RT perf round 9: the object-space bounding radius (small-prop culling).
        if (const MeshBounds& bounds = state.newMeshes[index]->GetBounds(); bounds.valid)
        {
            const Vector3 extent = bounds.max - bounds.min;
            description.boundingRadius = 0.5f * std::sqrt(extent.x * extent.x + extent.y * extent.y + extent.z * extent.z);
        }


        auto& bottomLevel = *state.newBLAS[index];

        if (!bottomLevel.Initialize(device, commands, description))
        {
            return Fail(error, "Candidate BLAS recording failed.");
        }
    }

    for (auto& dependency : state.dependencies)
    {
        dependency.blasMemory = dependency.blas->GetResultAllocation();
        dependency.blasAddress = dependency.blas->GetGPUAddress();
    }

    auto& snapshot = *state.snapshot;
    const std::array<ID3D12Resource*, 3> destinations{snapshot.instanceDataBuffer.GetResource(),
        snapshot.triangleSlots.GetResource(), snapshot.slotMaterials.GetResource()};
    const auto transition = [&](ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        commands->ResourceBarrier(1, &barrier);
    };

    if (state.tableCopy.enabled)
    {
        // ECS phase 9 (9b-4): the live tables (resting in TableReadState, a copy source) copied as prefixes, then the changed
        // records and the tables' appended tails from staging; the record fix-up pass gives every record the new tables'
        // descriptors (the changed records already carry them).
        const auto& copy = state.tableCopy;
        const std::array<std::uint64_t, 3> prefixes{copy.recordBytes, copy.triangleBytes, copy.materialBytes};
        const std::array<ID3D12Resource*, 3> sources{copy.records.Get(), copy.triangles.Get(), copy.materials.Get()};

        for (std::size_t index = 0; index < destinations.size(); ++index)
        {
            if (prefixes[index] != 0)
            {
                commands->CopyBufferRegion(destinations[index], 0, sources[index], 0, prefixes[index]);
            }
        }

        for (std::size_t record = 0; record < copy.changedRecords.size(); ++record)
        {
            commands->CopyBufferRegion(destinations[0], copy.changedRecords[record] * sizeof(RayTracingInstanceData),
                state.uploads[0].Get(), state.uploads[0].offset + record * sizeof(RayTracingInstanceData), sizeof(RayTracingInstanceData));
        }

        for (std::size_t index = 1; index < destinations.size(); ++index)
        {
            const std::uint64_t tail = (index == 1 ? snapshot.triangleTable.size() : snapshot.slotMaterialTable.size()) *
                sizeof(unsigned int) - prefixes[index];

            if (tail != 0)
            {
                commands->CopyBufferRegion(destinations[index], prefixes[index], state.uploads[index].Get(), state.uploads[index].offset,
                    tail);
            }

            transition(destinations[index], D3D12_RESOURCE_STATE_COPY_DEST, TableReadState);
        }

        transition(destinations[0], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12DescriptorHeap* const heaps[] = {m_placeholderDescriptorHeap->GetHeap()};
        commands->SetDescriptorHeaps(1, heaps);
        m_recordFixupPipeline.Bind(commands);
        commands->SetComputeRootConstantBufferView(0, copy.fixupConstants.GetGPUAddress());
        commands->Dispatch(static_cast<UINT>((snapshot.instanceRecords.size() + 63) / 64), 1, 1);
        transition(destinations[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, TableReadState);
    }
    else
    {
        for (std::size_t index = 0; index < destinations.size(); ++index)
        {
            commands->CopyBufferRegion(destinations[index], 0, state.uploads[index].Get(), state.uploads[index].offset,
                state.uploadBytes[index]);
            transition(destinations[index], D3D12_RESOURCE_STATE_COPY_DEST, TableReadState);
        }
    }

    RayTracingTopLevelDescription description;
    description.instances = snapshot.instances;
    description.buildPreference = RayTracingAccelerationStructureBuildPreference::FastTrace;

    // ECS phase 9 (9b-3): a candidate keeping the live TLAS records no TLAS work.
    if (state.sharesTopLevel)
    {
        state.failed = false;
        return true;
    }

    // ECS phase 9 (9b-3): placeholder instances reference the placeholder BLAS (created with the first TLAS build).
    if (!snapshot.instances.empty() && !EnsurePlaceholder(device, commands))
    {
        return Fail(error, "Candidate placeholder BLAS could not be created.");
    }

    snapshot.topLevel.SetPlaceholder(m_placeholderBottomLevel.get());

    const StreamingTelemetry::SampleScope topLevelSample(StreamingTelemetry::Sample::CandidateTopLevel);

    if (!snapshot.instances.empty() && !snapshot.topLevel.Initialize(device, commands, description, state.blasPointers))
    {
        return Fail(error, "Candidate TLAS recording failed.");
    }

    state.failed = false;
    return true;
}

bool RayTracingSceneResources::ValidateCandidateBindings(const CandidateState& state, const FileSceneRuntime& runtime,
    FileSceneAssetCatalog& catalog, std::string& error) const
{
    const StreamingTelemetry::SampleScope sample(StreamingTelemetry::Sample::CandidateValidate);
    // ECS phase 9 (9e-0): the part spent on mesh sources' first use in the pass, one sample per validation (as the whole).
    struct SourcesSample
    {
        std::uint64_t before = StreamingTelemetry::Read(StreamingTelemetry::Metric::MeshSourceFirstUseNs);

        ~SourcesSample()
        {
            StreamingTelemetry::AddSample(StreamingTelemetry::Sample::CandidateValidateSources,
                StreamingTelemetry::Read(StreamingTelemetry::Metric::MeshSourceFirstUseNs) - before);
        }
    } const sourcesSample;
    // Whole-scene revalidation: shared materials and sources are checked once per call, and so is the scene metadata
    // (S0.3: one validation for the per-object lookups below).
    const FileSceneAssetCatalog::ValidationPass validationPass(catalog);
    const FileSceneRuntime::MetadataValidationPass metadataPass(runtime);
    const RenderSlotView slots(runtime.GetScene());

    if (!state.valid || state.scene != runtime.GetScene().GetIdentity() || state.catalog != &catalog ||
        state.originalMembership != m_membership.get() || state.runtimeIdentity != runtime.GetRuntimeIdentity() ||
        state.residencyRevision != runtime.GetResidencyRevision() ||
        state.structureRevision != slots.GetStructureRevision() || slots.Count() != state.bindingRevisions.size())
    {
        return Fail(error, "Candidate belongs to an obsolete scene session or membership.");
    }

    // W6.1: an unchanged authored stamp means every persistent ID, reference and override is the one preparation read; any
    // document edit makes the candidate stale (it is prepared again). Runtime binding changes advance binding revisions.
    if (runtime.GetAuthoredStamp() != state.authoredStamp)
    {
        return Fail(error, "Candidate scene document changed after preparation.");
    }

    // ECS phase 9 (9c-4): a runtime slot that is not a proposal and presents no mesh now (pending, tombstoned or free) may have
    // changed since the snapshot: its slot has no ray hits either way (a placeholder, or masked at adoption when the snapshot
    // still draws it). Any other change makes the candidate stale.
    const auto isProposal = [&](std::size_t index)
    {
        return std::any_of(state.proposalOriginals.begin(), state.proposalOriginals.end(),
            [&](const auto& proposal) { return proposal.first == index; });
    };
    // A slot that is no longer live with the structure revision unchanged (checked above) was a runtime slot: an authored
    // deletion advances the structure revision.
    const auto runtimeOrReleased = [&](std::size_t index)
    {
        return runtime.GetScene().IsRuntimeSlot(index) || !runtime.GetScene().IsSlotLive(index);
    };
    const auto inertRuntimeChange = [&](std::size_t index)
    {
        return runtimeOrReleased(index) && !slots.GetMesh(index) && !isProposal(index);
    };
    const auto& currentRevisions = runtime.GetScene().GetSlots().GetBindingRevisions();
    state.lateMasks.clear();

    if (currentRevisions.size() != state.bindingRevisions.size() || !runtime.ValidateObjectMapping(&error))
    {
        return Fail(error, "Candidate object identity or material binding changed.");
    }

#ifdef NDEBUG
    // Adopted in the frame that prepared it: nothing was recorded, bound or indexed since, so preparation's own checks still stand.
    // Debug repeats them below.
    if (ResidencyPacing::PreparedRecordsEnabled() && state.adoptableOnSubmission &&
        state.recordedGeneration == m_lastRecordingGeneration && state.bindingScene == runtime.GetScene().GetIdentity() &&
        state.bindingSequence == runtime.GetScene().GetBindingSequence() && state.materialIndexStamp == m_materialIndexStamp)
    {
        return true;
    }
#endif

    // ECS phase 9 (9e-0): the slots the scene's binding journal wrote since preparation; every other slot keeps its binding and
    // revision (every revision advance writes the binding, and so does a tombstone). Unknown: every slot.
    std::vector<RenderObjectID> written;
    const bool journaled = state.bindingScene == runtime.GetScene().GetIdentity() &&
        runtime.GetScene().CollectBindingWrites(state.bindingSequence, written);
    const auto checkRevision = [&](std::size_t index)
    {
        // (A destroyed runtime slot keeps its binding revision: a snapshot that still draws it is a change too. A proposal's
        // snapshot binding is its arriving one; proposals are compared with their originals below.)
        if (currentRevisions[index] == state.bindingRevisions[index] &&
            !(slots.GetMesh(index) == nullptr && state.snapshot->materialBindings[index].mesh != nullptr &&
            runtimeOrReleased(index) && !isProposal(index)))
        {
            return true;
        }

        if (!inertRuntimeChange(index))
        {
            return Fail(error, "Candidate object identity or material binding changed.");
        }

        if (state.snapshot->materialBindings[index].mesh)
        {
            state.lateMasks.push_back(index);
        }

        return true;
    };

    if (journaled)
    {
        for (const RenderObjectID index : written)
        {
            if (index < currentRevisions.size() && !checkRevision(index))
            {
                return false;
            }
        }

#ifndef NDEBUG
        // Debug compare (ECS check on): no slot the journal did not list changed its revision or presents another mesh.
        if (SceneEcsShadow::CheckEnabled())
        {
            for (std::size_t index = 0; index < currentRevisions.size(); ++index)
            {
                if (!std::binary_search(written.begin(), written.end(), index) &&
                    (currentRevisions[index] != state.bindingRevisions[index] ||
                    (slots.GetMesh(index) == nullptr && state.snapshot->materialBindings[index].mesh != nullptr &&
                    runtimeOrReleased(index) && !isProposal(index))))
                {
                    Log::Error("ECS phase 9 (9e-0): the binding journal missed slot " + std::to_string(index) +
                        " (a candidate's validation).");
                    return Fail(error, "Candidate object identity or material binding changed.");
                }
            }
        }
#endif
    }
    else
    {
        for (std::size_t index = 0; index < currentRevisions.size(); ++index)
        {
            if (!checkRevision(index))
            {
                return false;
            }
        }
    }

    // ECS phase 6 (6f): the proposals' material references (their bindings are the new ones); every other object keeps the
    // retained materials the active membership already uses. Every reference with ENGINE_ECS_EXTRACTION=0 and in the Debug
    // compare (ECS check on).
    bool everyReference = !LightExtractionEnabled();
#ifndef NDEBUG
    everyReference = everyReference || SceneEcsShadow::CheckEnabled();
#endif
    std::set<std::string> proposalReferences;
    // ECS phase 9 (9c-3): a runtime slot's references are not in the authored list (CollectMaterialReferences); validated here.
    std::set<std::string> runtimeReferences;

    for (const auto& proposal : state.proposals)
    {
        if (const auto metadata = runtime.ResolveResidencyIdentity(proposal.objectID, proposal.entity, proposal.slot, &error))
        {
            auto& references = proposal.entity == Ecs::NullEntity ? proposalReferences : runtimeReferences;
            references.insert(metadata->materialReference.empty() ? "builtin:default" : metadata->materialReference);

            for (const auto& [slot, reference] : metadata->materialSlotBindings)
            {
                references.insert(reference);
            }
        }
    }

    for (const auto& reference : runtimeReferences)
    {
        if (!catalog.ValidateMetadataMaterialReference(reference == "builtin:default" ? std::string() : reference, &error))
        {
            return false;
        }
    }

    for (const auto& reference : *state.materialReferences)
    {
        if ((everyReference || proposalReferences.contains(reference) ||
            (reference.empty() && proposalReferences.contains("builtin:default"))) &&
            !catalog.ValidateMetadataMaterialReference(reference, &error))
        {
            return false;
        }
    }

    // Live bindings: every object still holds what preparation copied (a proposal its pre-residency binding). ECS phase 6 (6f):
    // the binding revisions compared above advance with every binding change, so only the proposals are compared here; the
    // whole loop runs with ENGINE_ECS_EXTRACTION=0 and as the Debug compare (ECS check on).
    bool everyObject = !LightExtractionEnabled();
#ifndef NDEBUG
    everyObject = everyObject || SceneEcsShadow::CheckEnabled();
#endif
    const auto sameBinding = [&](std::size_t index, const RenderSlotBinding& original)
    {
        return slots.GetMesh(index) == original.mesh && slots.GetMaterial(index) == original.material &&
            slots.GetSlotMaterials(index) == original.slotMaterials;
    };
    auto proposal = state.proposalOriginals.begin();

    for (std::size_t index = 0; everyObject && index < slots.Count(); ++index)
    {
        const RenderSlotBinding* original = &state.snapshot->materialBindings[index];

        if (proposal != state.proposalOriginals.end() && proposal->first == index)
        {
            original = &proposal->second;
            ++proposal;
        }

        if (!sameBinding(index, *original) && !inertRuntimeChange(index))
        {
            return Fail(error, "Candidate object identity or material binding changed.");
        }
    }

    for (const auto& [index, original] : state.proposalOriginals)
    {
        if (!everyObject && (index >= slots.Count() || !sameBinding(index, original)))
        {
            return Fail(error, "Candidate object identity or material binding changed.");
        }
    }

    for (const auto& proposal : state.proposals)
    {
        const auto identity = runtime.ResolveResidencyIdentity(proposal.objectID, proposal.entity, proposal.slot, &error);

        if (!identity || !catalog.ValidateMeshResidencyCandidate(proposal.mesh, identity->meshReference, &error))
        {
            return false;
        }
    }

    // Geometry and BLASes change in frames: none ran since a candidate that is adopted as it is submitted was prepared, so the
    // walk over every resident mesh of the World is left to the others (and to Debug).
    bool checkGeometry = state.recordedGeneration != m_lastRecordingGeneration;
#ifndef NDEBUG
    checkGeometry = true;
#endif

    for (std::size_t index = 0; checkGeometry && index < state.dependencies.size(); ++index)
    {
        const auto& dependency = state.dependencies[index];
        const auto& mesh = *dependency.mesh; // Scene/session checked before any asset borrow.

        if (mesh.GetVertexBufferResource() != dependency.vertices.Get() ||
            mesh.GetIndexBufferResource() != dependency.indices.Get() ||
            mesh.GetVertexBufferDescriptorIndex() != dependency.vertexDescriptor ||
            mesh.GetIndexBufferDescriptorIndex() != dependency.indexDescriptor ||
            mesh.GetVertexCount() != dependency.vertexCount || mesh.GetIndexCount() != dependency.indexCount ||
            mesh.GetMetadata() != *state.snapshot->slotGeometry.at(&mesh) ||
            dependency.blas->GetGPUAddress() != dependency.blasAddress)
        {
            return Fail(error, "Candidate geometry or stable BLAS changed.");
        }
    }

    const auto materialsValid = [&](std::size_t index)
    {
        const auto& effective = state.snapshot->materialBindings[index];

        if (!effective.mesh)
        {
            return true;
        }

        const auto& materialSlots = effective.mesh->GetMetadata().materialSlots;

        for (std::size_t slot = 0; slot < materialSlots.size(); ++slot)
        {
            const auto* material = effective.GetSlotMaterial(materialSlots[slot].id);

            if (!material || !material->pipeline || !material->texture ||
                material->gpuIndex != state.snapshot->slotMaterialIndices[index][slot])
            {
                return false;
            }
        }

        return true;
    };

    // ECS phase 9 (9e-0): with the material indices as preparation read them (the stamp) and the journal answering, only the
    // slots written since and the proposals (their materials are new to the snapshot); every other slot was checked when its
    // binding was taken.
    if (journaled && state.materialIndexStamp == m_materialIndexStamp)
    {
        for (const RenderObjectID index : written)
        {
            if (index < slots.Count() && !materialsValid(index))
            {
                return Fail(error, "Candidate material table indices changed.");
            }
        }

        for (const auto& [index, original] : state.proposalOriginals)
        {
            if (index < slots.Count() && !materialsValid(index))
            {
                return Fail(error, "Candidate material table indices changed.");
            }
        }

#ifndef NDEBUG
        // Debug compare (ECS check on): every slot.
        if (SceneEcsShadow::CheckEnabled())
        {
            for (std::size_t index = 0; index < slots.Count(); ++index)
            {
                if (!materialsValid(index))
                {
                    Log::Error("ECS phase 9 (9e-0): a candidate's material indices changed at slot " + std::to_string(index) +
                        ", which the binding journal did not list.");
                    return Fail(error, "Candidate material table indices changed.");
                }
            }
        }
#endif
    }
    else
    {
        for (std::size_t index = 0; index < slots.Count(); ++index)
        {
            if (!materialsValid(index))
            {
                return Fail(error, "Candidate material table indices changed.");
            }
        }
    }

    return true;
}

RayTracingSceneResources::CandidateStatus RayTracingSceneResources::PollReplacementCandidate(
    const ReplacementCandidate& handle, const CommandContext& context, const FileSceneRuntime& runtime,
    FileSceneAssetCatalog& catalog, std::string& error) const
{
    const StreamingTelemetry::SampleScope sample(StreamingTelemetry::Sample::CandidatePoll);
    error.clear();

    if (!handle.m_state || handle.m_state != m_candidate || !handle.m_state->valid || handle.m_state->failed ||
        handle.m_state->uncertain)
    {
        Fail(error, "Candidate failed, was canceled, or has uncertain GPU submission.");
        return CandidateStatus::Failed;
    }

    const auto& state = *handle.m_state;

    if (state.generation || !state.fence)
    {
        return CandidateStatus::Pending;
    }

    const auto completed = context.GetCompletedFenceValue();

    if (completed == UINT64_MAX || state.fenceLifetime != context.GetSubmissionLifetime())
    {
        Fail(error, "Candidate GPU fence provenance is unavailable.");
        return CandidateStatus::Failed;
    }

    if (completed < state.fence && !state.adoptableOnSubmission)
    {
        return CandidateStatus::Pending;
    }

    if (!ValidateCandidateBindings(state, runtime, catalog, error))
    {
        return CandidateStatus::Stale;
    }

    const RenderSlotView slots(runtime.GetScene());
    // ECS phase 9 (9c-2): presentation that moved since the candidate took its transforms does not hold the candidate back
    // (moving bodies would otherwise keep it refreshing for as long as they move). The moved instances go to the next per-frame
    // TLAS update with the adoption, which writes the transforms of the frame it adopts on (as it does for a candidate keeping
    // the live TLAS, 9b-3). Found on each poll: the poll the adoption follows is the one that counts.
    auto& moved = handle.m_state->movedInstances;
    moved.clear();

    // ECS phase 9 (9c-4): a candidate keeping the live TLAS too: an instance whose snapshot transform differs from the
    // presentation without its slot being marked changed (the snapshot taken before a physics presentation recomposed the same
    // pose) would otherwise keep the snapshot's bits.
    {
        const auto& instances = state.snapshot->instances;
        moved.reserve(instances.size());

        for (std::size_t index = 0; index < instances.size(); ++index)
        {
            // Instances still shared with the live membership are kept current by its own updates.
            if (index % ChunkedTable<RayTracingInstanceDescription>::ChunkSize == 0 && state.adoptableOnSubmission &&
                instances.SharesChunk(m_membership->instances, index))
            {
                index += ChunkedTable<RayTracingInstanceDescription>::ChunkSize - 1;
                continue;
            }

            const auto& instance = instances[index];

            if (instance.IsPlaceholder())
            {
                continue;
            }

            const auto current = slots.GetPresentationModel(instance.instanceID);
            // ECS phase 9 (9e-0): the mask too (a slot hidden or shown after its instance was taken; the per-frame update writes
            // both from the scene).
            const auto& maskedSlots = state.snapshot->maskedSlots;
            const bool masked = !slots.IsRendered(instance.instanceID) ||
                (instance.instanceID < maskedSlots.size() && maskedSlots[instance.instanceID] != 0);

            // Visible or hidden only: the check does not depend on which nonzero mask a visible instance carries.
            if (std::memcmp(current.m, instance.transform.m, sizeof(current.m)) != 0 || (instance.mask == 0) != masked)
            {
                moved.push_back(index);
            }
        }
    }

    return CandidateStatus::Ready;
}

bool RayTracingSceneResources::AttemptCandidateSubmission(std::uint64_t generation)
{
    if (!m_candidate || m_candidate->generation != generation)
    {
        return true;
    }

    if (m_candidate->uncertain)
    {
        return false;
    }

    m_candidate->uncertain = true;
    return true;
}

bool RayTracingSceneResources::ConfirmCandidateSubmission(std::uint64_t generation, const CommandContext& context)
{
    if (!m_candidate || m_candidate->generation != generation)
    {
        return true;
    }

    if (!m_candidate->uncertain || !context.GetLastSubmissionFenceValue() ||
        !context.GetSubmissionLifetime())
    {
        return false;
    }

    m_candidate->fence = context.GetLastSubmissionFenceValue();
    m_candidate->fenceLifetime = context.GetSubmissionLifetime();
    m_candidate->generation = 0;
    m_candidate->uncertain = false;
    return true;
}

void RayTracingSceneResources::CandidateNotSubmitted(std::uint64_t generation)
{
    if (m_candidate && m_candidate->generation == generation)
    {
        m_candidate->uncertain = false;
    }
}

void RayTracingSceneResources::DiscardCandidateRecording(std::uint64_t generation)
{
    if (m_candidate && m_candidate->generation == generation && !m_candidate->uncertain)
    {
        m_candidate->generation = 0;
        m_candidate->failed = true;
    }
}

void RayTracingSceneResources::CollectReplacementCandidate(const CommandContext& context)
{
    if (!m_candidate || m_candidate.use_count() != 1 || m_candidate->generation || m_candidate->uncertain)
    {
        return;
    }

    if (m_candidate->fence)
    {
        const auto completed = context.GetCompletedFenceValue();

        if (!completed || completed == UINT64_MAX || m_candidate->fenceLifetime != context.GetSubmissionLifetime() ||
            completed < m_candidate->fence)
        {
            return;
        }
    }

    m_candidate->Shutdown();
    m_candidate.reset();
}

void RayTracingSceneResources::ShutdownReplacementCandidate()
{
    if (m_candidate)
    {
        // Existing checked scene teardown has drained GPU work and discarded
        // old recordings. Handles become invalid without touching scene geometry.
        m_candidate->Shutdown();
        m_candidate.reset();
    }
}

bool RayTracingSceneResources::HasMatchingCandidateSubmissionState(const ReplacementCandidate& handle) const noexcept
{
    // Submission bookkeeping only: callers must separately prove fence completion,
    // current bindings/source ownership and storage prerequisites before adoption.
    return handle.m_state && handle.m_state == m_candidate && m_candidate->valid && !m_candidate->failed &&
        !m_candidate->generation && !m_candidate->uncertain && m_candidate->fence;
}

RayTracingSceneResources::AdoptionReadiness RayTracingSceneResources::PrepareCandidateAdoption(
    const ReplacementCandidate& handle, std::span<const AdoptionEntry> entries, std::size_t materialCount,
    AdoptionEvidence& evidence, std::string& error, std::string* failedObjectID)
{
    const StreamingTelemetry::SampleScope phaseSample(StreamingTelemetry::Sample::CandidateAdoptionPrepare);
    if (!HasMatchingCandidateSubmissionState(handle))
    {
        Fail(error, "Candidate GPU preparation is not ready for adoption validation.");
        return AdoptionReadiness::Stale;
    }

    auto& state = *m_candidate;

    if (m_materialBindingEpoch == UINT64_MAX)
    {
        Fail(error, "Renderer binding identities are exhausted.");
        return AdoptionReadiness::Unsupported;
    }

    if (entries.empty() || state.proposals.size() != entries.size())
    {
        Fail(error, "Scene transaction and DXR candidate propose different object/mesh identities.");
        return AdoptionReadiness::Stale;
    }

    if (materialCount != state.materialCount)
    {
        Fail(error, "Scene staged bindings or material-table index layout differs from the DXR candidate.");
        return AdoptionReadiness::Stale;
    }

    // Every entry must match the proposal recorded at the same position; one
    // mismatch rejects the whole batch before any registry staging.
    for (std::size_t index = 0; index < entries.size(); ++index)
    {
        const auto& proposal = state.proposals[index];
        const auto& entry = entries[index];
        const auto& mesh = *entry.mesh;
        const auto reject = [&](const char* message)
        {
            Fail(error, message);

            if (failedObjectID)
            {
                *failedObjectID = std::string(entry.objectID);
            }

            return AdoptionReadiness::Stale;
        };

        if (proposal.objectID != entry.objectID || proposal.mesh.key != mesh.key || proposal.mesh.mesh != mesh.mesh ||
            proposal.mesh.sourceKind != mesh.sourceKind || proposal.mesh.builtinReference != mesh.builtinReference ||
            proposal.mesh.cooked != mesh.cooked ||
            proposal.mesh.catalogIdentity != mesh.catalogIdentity || proposal.mesh.vertexAddress != mesh.vertexAddress ||
            proposal.mesh.indexAddress != mesh.indexAddress || entry.objectIndex >= state.snapshot->materialBindings.size())
        {
            return reject("Scene transaction and DXR candidate propose different object/mesh identities.");
        }

        const auto& binding = state.snapshot->materialBindings[entry.objectIndex];

        if (binding.mesh != mesh.mesh || binding.material != entry.fallback || binding.slotMaterials != *entry.slots)
        {
            return reject("Scene staged bindings or material-table index layout differs from the DXR candidate.");
        }
    }

    return PrepareRegistryAdoption(handle, evidence, error);
}

RayTracingSceneResources::AdoptionReadiness RayTracingSceneResources::PrepareRegistryAdoption(
    const ReplacementCandidate& handle, AdoptionEvidence& evidence, std::string& error)
{
    // Keep epoch exhaustion and retirement availability local: this gate reports
    // Stale, whereas the scene-side adoption gate reports epoch exhaustion as Unsupported.
    if (!HasMatchingCandidateSubmissionState(handle) ||
        m_materialBindingEpoch == UINT64_MAX || !CanRetireActiveMembership())
    {
        Fail(error, "Candidate registry adoption is not ready.");
        return AdoptionReadiness::Stale;
    }

    auto& state = *m_candidate;
    const auto base = state.stableBLASCount;
    const auto added = state.newBLAS.size();
    const auto needed = base + added;

    if (needed > MaxCandidateObjects)
    {
        Fail(error, "Stable BLAS adoption exceeds the scene registry work bound.");
        return AdoptionReadiness::Unsupported;
    }

    const std::size_t registryCount = state.compaction.enabled ? state.compaction.originalCount : base;

    if (m_blasRegistry.bottomLevels.size() != registryCount || m_blasRegistry.meshToBottomLevel.size() != registryCount ||
        m_blasRegistry.bottomLevelPointers.size() != registryCount || state.blasPointers.size() != needed ||
        state.newMeshes.size() != added)
    {
        Fail(error, "Stable BLAS registry membership changed after candidate preparation.");
        return AdoptionReadiness::Stale;
    }

    for (std::size_t index = 0; index < base; ++index)
    {
        // ECS phase 9 (9e-8): a compaction's index i is the kept old index keptBLAS[i].
        const std::size_t old = state.compaction.enabled ? state.compaction.keptBLAS[index] : index;

        if (old >= registryCount || !m_blasRegistry.bottomLevels[old] ||
            m_blasRegistry.bottomLevels[old].get() != state.blasPointers[index] ||
            m_blasRegistry.bottomLevelPointers[old] != state.blasPointers[index])
        {
            Fail(error, "Stable BLAS ownership or registry indexing changed.");
            return AdoptionReadiness::Stale;
        }
    }

    // Stage the prospective registry without changing existing BLAS ownership.
    auto indices = state.compaction.enabled ? state.compaction.compactIndices : m_blasRegistry.meshToBottomLevel;
    indices.reserve(needed);

    for (std::size_t index = 0; index < added; ++index)
    {
        const auto* blas = state.newBLAS[index].get();

        if (!blas || !blas->GetResource() || !blas->GetGPUAddress() ||
            state.blasPointers[base + index] != blas || !indices.emplace(state.newMeshes[index], base + index).second)
        {
            Fail(error, "Candidate new BLAS is incomplete, already adopted or inconsistently indexed.");
            return AdoptionReadiness::Stale;
        }
    }

    const auto& candidateInstances = state.snapshot->instances;
    constexpr std::size_t instanceChunk = ChunkedTable<RayTracingInstanceDescription>::ChunkSize;

    for (std::size_t first = 0; first < candidateInstances.size(); first += instanceChunk)
    {
        // ECS phase 9 (9e-0): a chunk the candidate shares with the live membership holds the live instances, checked against
        // the registry when that membership was adopted (the registry's stable entries are unchanged, checked above).
        if (candidateInstances.SharesChunk(m_membership->instances, first))
        {
            continue;
        }

        for (std::size_t index = first; index < (std::min)(first + instanceChunk, candidateInstances.size()); ++index)
        {
            const auto& instance = candidateInstances[index];

            if (instance.IsPlaceholder())
            {
                continue;
            }

            const auto* residentMesh = state.snapshot->materialBindings[instance.instanceID].mesh;
            const auto registered = indices.find(residentMesh);

            if (registered == indices.end() || registered->second != instance.bottomLevelIndex)
            {
                Fail(error, "Candidate TLAS indices do not match the prospective BLAS registry.");
                return AdoptionReadiness::Stale;
            }
        }
    }

    if (!state.adoptionLifetime)
    {
        state.adoptionLifetime = ReserveBLASRegistryLifetime();
    }

    if (!state.adoptionLifetime)
    {
        Fail(error, "Stable BLAS registry lifetime identities are exhausted.");
        return AdoptionReadiness::Unsupported;
    }

    if (m_blasRegistry.retirementLifetime && state.adoptionLifetime != m_blasRegistry.retirementLifetime)
    {
        Fail(error, "Stable BLAS registry lifetime changed.");
        return AdoptionReadiness::Stale;
    }

    // Capacity-only changes preserve registry elements, indices and pointees.
    // Every fallible allocation belongs to readiness, before final acceptance.
    m_blasRegistry.bottomLevels.reserve(needed);
    m_blasRegistry.bottomLevelPointers.reserve(needed);

    // ECS phase 9 (9e-8): a compaction's new registry vectors and the retired list are sized here (adoption only moves).
    if (state.compaction.enabled)
    {
        state.compaction.bottomLevels.clear();
        state.compaction.bottomLevels.reserve(needed);
        state.compaction.bottomLevelPointers.clear();
        state.compaction.bottomLevelPointers.reserve(needed);
        m_membership->retiredBLAS.reserve(m_membership->retiredBLAS.size() + registryCount - base);
    }
    // ECS phase 9 (9b-2): room for every slot in the adoption's geometry step (adoption itself allocates nothing).
    state.geometrySlots.clear();
    state.geometrySlots.reserve((std::max)(m_membership->renderObjectToInstance.size(),
        state.snapshot->renderObjectToInstance.size()));
    state.changedInstances.clear();

    if (state.sharesTopLevel)
    {
        if (state.snapshot->instances.size() != m_membership->instances.size() ||
            m_membership->topLevel.GetInstanceCount() != m_membership->instances.size())
        {
            Fail(error, "The live TLAS changed size after the candidate chose to keep it.");
            return AdoptionReadiness::Stale;
        }

        // The differences, plus a previous adoption's instances still waiting for an update, plus the moved ones (9c-4).
        state.changedInstances.reserve(state.snapshot->instances.size() + m_membership->pendingInstances.size() +
            state.movedInstances.size());
    }

    // ECS phase 9 (9c-4): room for the late masks (adoption masks without allocating): the mask table and the pending updates.
    state.snapshot->maskedSlots.resize((std::max)(state.snapshot->maskedSlots.size(), state.snapshot->renderObjectToInstance.size()), 0);
    state.movedInstances.reserve(state.movedInstances.size() + state.lateMasks.size());
    state.changedInstances.reserve(state.changedInstances.size() + state.lateMasks.size());
    static_assert(std::is_nothrow_swappable_v<decltype(state.adoptionIndices)>);
    static_assert(std::is_nothrow_move_constructible_v<std::unique_ptr<BottomLevelAccelerationStructure>>);
    static_assert(std::is_nothrow_copy_assignable_v<std::shared_ptr<const CandidateState>>);
    state.adoptionIndices.swap(indices);

    std::size_t retirementSlot = 0;

    while (retirementSlot < m_retiredMemberships.size() && m_retiredMemberships[retirementSlot])
    {
        ++retirementSlot;
    }

    // Check() established capacity on this same exclusive main-thread boundary.
    assert(retirementSlot < m_retiredMemberships.size());
    evidence = {state.fence, state.fenceLifetime, base, added, retirementSlot};
    return AdoptionReadiness::Ready;
}

void RayTracingSceneResources::AdoptPreparedCandidate(
    const ReplacementCandidate& candidate, const AdoptionEvidence& evidence) noexcept
{
    const StreamingTelemetry::SampleScope phaseSample(StreamingTelemetry::Sample::CandidateAdopt);
    assert(candidate.m_state && candidate.m_state == m_candidate);
    auto& state = *m_candidate;
    const auto needed = evidence.stableBLASCount + evidence.newBLASCount;

    assert(state.valid && !state.failed && !state.uncertain && !state.generation);
    assert(state.fence == evidence.fence && state.fenceLifetime == evidence.fenceLifetime);
    assert(state.snapshot && state.originalMembership == m_membership.get());
    assert(CanRetireActiveMembership() && evidence.retirementSlot < m_retiredMemberships.size());
    assert(!m_retiredMemberships[evidence.retirementSlot]);

    assert(m_blasRegistry.bottomLevels.size() ==
        (state.compaction.enabled ? state.compaction.originalCount : evidence.stableBLASCount));
    assert(m_blasRegistry.bottomLevels.capacity() >= needed);
    assert(m_blasRegistry.bottomLevelPointers.capacity() >= needed);
    assert(state.newBLAS.size() == evidence.newBLASCount);

    // No node insertion or vector growth: pointees and existing BLAS indices
    // remain stable. The full prospective registry map was built by readiness.
    m_blasRegistry.meshToBottomLevel.swap(state.adoptionIndices);

    if (state.compaction.enabled)
    {
        // ECS phase 9 (9e-8): the kept BLASes move to their new indices (the same objects and GPU addresses); the dead ones go to the
        // replaced membership, released with it once its fence completed. Every vector was sized at readiness.
        auto& compaction = state.compaction;

        for (const std::size_t old : compaction.keptBLAS)
        {
            compaction.bottomLevelPointers.push_back(m_blasRegistry.bottomLevels[old].get());
            compaction.bottomLevels.push_back(std::move(m_blasRegistry.bottomLevels[old]));
        }

        for (auto& dead : m_blasRegistry.bottomLevels)
        {
            if (dead)
            {
                m_membership->retiredBLAS.push_back(std::move(dead));
            }
        }

        m_blasRegistry.bottomLevels.swap(compaction.bottomLevels);
        m_blasRegistry.bottomLevelPointers.swap(compaction.bottomLevelPointers);
        compaction.bottomLevels.clear();
        compaction.bottomLevelPointers.clear();
        m_compactRegistry = false;
        m_forceRegistryCompactionForTesting = false;
        StreamingTelemetry::Add(StreamingTelemetry::Metric::RegistryCompactions, 1);
    }

    for (auto& blas : state.newBLAS)
    {
        m_compaction.scan = m_compaction.scan || blas->IsAwaitingCompaction();
        m_blasRegistry.bottomLevelPointers.push_back(blas.get());
        m_blasRegistry.bottomLevels.push_back(std::move(blas));
    }

    m_blasRegistry.retirementLifetime = state.adoptionLifetime;

    // Moving the snapshot out breaks the candidate -> snapshot -> candidate
    // cycle before it can escape. Pins remain owned by the active snapshot.
    state.snapshot->dependencyOwner = m_candidate;
    state.snapshot->lastUseFence = evidence.fence;
    state.snapshot->fenceLifetime = evidence.fenceLifetime;

    // ECS phase 9 (9b-2): the adoption as a logged geometry step, from the old TLAS to the new one: every slot whose visible
    // mesh (resident, unmasked) differs. Readiness reserved the room, so nothing here allocates.
    {
        const auto visibleMesh = [](const MembershipSnapshot& membership, std::size_t slot) noexcept -> const Mesh*
        {
            if (slot >= membership.renderObjectToInstance.size() || slot >= membership.materialBindings.size())
            {
                return nullptr;
            }

            const std::size_t instance = membership.renderObjectToInstance[slot];

            if (instance == InvalidInstanceIndex || instance >= membership.instances.size() ||
                membership.instances[instance].mask == 0)
            {
                return nullptr;
            }

            return membership.materialBindings[slot].mesh;
        };
        const std::uint64_t from = m_membership->topLevel.GetGeometryIdentity();
        const std::uint64_t to = state.snapshot->topLevel.GetGeometryIdentity();
        const std::size_t slots = (std::max)(m_membership->renderObjectToInstance.size(),
            state.snapshot->renderObjectToInstance.size());

        if (from != 0 && to != 0 && from != to && state.geometrySlots.capacity() >= slots)
        {
            state.geometrySlots.clear();

            for (std::size_t slot = 0; slot < slots; ++slot)
            {
                if (visibleMesh(*m_membership, slot) != visibleMesh(*state.snapshot, slot))
                {
                    state.geometrySlots.push_back(static_cast<std::uint32_t>(slot));
                }
            }

            LogGeometryChange(from, to, std::move(state.geometrySlots));
        }
    }

    // ECS phase 9 (9b-3): a candidate that kept the live TLAS takes it over; the instances that differ wait for the next
    // per-frame update (readiness reserved their room and checked the sizes).
    if (state.sharesTopLevel)
    {
        const auto& before = m_membership->instances;
        const auto& after = state.snapshot->instances;
        const std::size_t count = (std::min)(after.size(), before.size());
        constexpr std::size_t chunk = ChunkedTable<RayTracingInstanceDescription>::ChunkSize;
        const bool compareAddresses = ResidencyPacing::CompareInstanceAddresses();
        const bool countStale = StreamingTelemetry::Enabled();
        std::size_t stale = 0;
        std::size_t stalePlain = 0;

        for (std::size_t first = 0; first < count; first += chunk)
        {
            // ECS phase 9 (9e-0): a chunk the candidate still shares with the live instances holds no difference.
            if (after.SharesChunk(before, first))
            {
                continue;
            }

            for (std::size_t index = first; index < (std::min)(first + chunk, count); ++index)
            {
                if (after[index].bottomLevelIndex != before[index].bottomLevelIndex || after[index].mask != before[index].mask)
                {
                    state.changedInstances.push_back(index);
                }
                // The registry is the new one already. Equal numbers may still be other geometry (a compaction renumbers it).
                else if ((compareAddresses || countStale) &&
                    !m_membership->topLevel.HoldsGeometryOf(index, after[index], m_blasRegistry.bottomLevelPointers))
                {
                    ++stale;
                    stalePlain += before[index].levelBottomLevel || before[index].opacityMicromapBottomLevel ? 0 : 1;

                    if (compareAddresses)
                    {
                        state.changedInstances.push_back(index);
                    }
                }
            }
        }

        if (countStale && stale != 0)
        {
            Log::Info("Adopted top level: " + std::to_string(stale) + " instance(s) with the same number and mask name other geometry, " +
                std::to_string(stalePlain) + " of them at full detail; registry compacted " +
                std::to_string(state.compaction.enabled) + (compareAddresses ? ", updated." : ", left as they are."));
        }

        state.changedInstances.insert(state.changedInstances.end(), m_membership->pendingInstances.begin(),
            m_membership->pendingInstances.end());
        // ECS phase 9 (9c-4): the instances whose snapshot transform differs from the presentation (the poll found them).
        state.changedInstances.insert(state.changedInstances.end(), state.movedInstances.begin(), state.movedInstances.end());
        state.snapshot->topLevel.TakeFrom(m_membership->topLevel);
        state.snapshot->pendingInstances.swap(state.changedInstances);
    }
    else
    {
        // ECS phase 9 (9c-2): the instances whose presentation moved since the candidate's build (the poll found them).
        state.snapshot->pendingInstances.swap(state.movedInstances);
    }

    // ECS phase 9 (9c-4): spawns destroyed after the snapshot give no ray hits (their records stay until the next build, as for
    // an in-place deletion); the next per-frame update writes their masks. Room was reserved at readiness.
    for (const std::size_t slot : state.lateMasks)
    {
        if (slot < state.snapshot->maskedSlots.size() && slot < state.snapshot->renderObjectToInstance.size())
        {
            state.snapshot->maskedSlots[slot] = 1;
            const std::size_t instance = state.snapshot->renderObjectToInstance[slot];

            if (instance != InvalidInstanceIndex && instance < state.snapshot->instances.size())
            {
                state.snapshot->instances.Mutable(instance).mask = 0;

                if (state.snapshot->pendingInstances.size() < state.snapshot->pendingInstances.capacity())
                {
                    state.snapshot->pendingInstances.push_back(instance);
                }
            }
        }
    }

#ifndef NDEBUG
    m_checkTransformsAfterAdoption = true;
#endif

    // ECS phase 9 (9e-0): the bindings as of preparation's binding sequence (a later write, a proposal's residency included, is
    // in the journal after it).
    state.snapshot->bindingScene = state.bindingScene;
    state.snapshot->bindingSequence = state.bindingSequence;
    state.snapshot->materialIndexStamp = state.materialIndexStamp;

    // Preserve the OLD snapshot's recording/fence provenance verbatim. No
    // descriptor destruction occurs here; normal checked collection retires it.
    m_retiredMemberships[evidence.retirementSlot] = std::move(m_membership);
    m_membership = std::move(state.snapshot);

#ifndef NDEBUG
    // ECS phase 9 (9b-3): a TLAS resource has one owner. A retired snapshot keeps its own TLAS (a whole build replaced it) or
    // none (it handed the live one over); it never shares the active TLAS, whose buffers a later resize replaces.
    for (const auto& retired : m_retiredMemberships)
    {
        assert(!retired || retired->topLevel.GetGPUAddress() == 0 ||
            retired->topLevel.GetGPUAddress() != m_membership->topLevel.GetGPUAddress());
    }
#endif
    ++m_materialBindingEpoch; // Invalidate prepared binding tables across membership replacement (including ABA).

    // M5: meshes may have left with the old membership; the micromap cache records nothing for an entry until the new
    // membership's first opacity pass asks for it again.
    if (m_opacityMicromaps)
    {
        m_opacityMicromaps->NoteMembershipReplaced();
    }

    // Unless adopted on submission, the candidate's copies and builds completed before: staging (the upload buffers, and 9b-4's
    // copied tables and fix-up constants) is no longer a GPU dependency. Geometry and BLAS pins remain retained.
    if (!state.adoptableOnSubmission)
    {
        state.ReleaseStaging();
    }

    state.valid = false;
    m_candidate.reset(); // Active snapshot now retains the candidate dependency owner.
}

void RayTracingSceneResources::ReleaseAdoptedStaging(std::uint64_t lifetime, std::uint64_t completed)
{
    if (!m_membership || !m_membership->dependencyOwner)
    {
        return;
    }

    // Created non-const (the active snapshot holds it const).
    auto& owner = const_cast<CandidateState&>(*m_membership->dependencyOwner);

    if (owner.adoptableOnSubmission && owner.fenceLifetime == lifetime && completed >= owner.fence)
    {
        owner.ReleaseStaging();
        owner.adoptableOnSubmission = false;
    }
}

void RayTracingSceneResources::RepinActiveDependency(const BottomLevelAccelerationStructure* blas)
{
    if (!m_membership || !m_membership->dependencyOwner)
    {
        return;
    }

    // The adopted state was created non-const (the active snapshot holds it const), and no candidate is outstanding, so a
    // later incremental candidate copies these pins and addresses.
    auto& owner = const_cast<CandidateState&>(*m_membership->dependencyOwner);

    for (auto& dependency : owner.dependencies)
    {
        if (dependency.blas == blas)
        {
            dependency.blasMemory = blas->GetResultAllocation();
            dependency.blasAddress = blas->GetGPUAddress();
        }
    }
}
