#include "assets/CookedScene.h"
#include "Ecs/EditTransaction.h"
#include "Debug/MemoryRegistry.h"
#include "Debug/StreamingTelemetry.h"
#include "Scene/SceneMaterialBindingPublication.h"

#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/SceneDocumentAdapter.h"
#include "Renderer/Renderer.h"
#include "Renderer/ShaderData.h"

#include <algorithm>
#include <cstring>
#include <type_traits>

namespace
{
    constexpr std::size_t MaxBindingObjects = 16384;
    constexpr std::size_t MaxBindingMaterials = 262144;
    bool SameIdentity(const SceneObjectMetadata& a, const SceneObjectMetadata& b)
    {
        return a.sceneID == b.sceneID && a.objectID == b.objectID &&
            a.runtimeIdentity == b.runtimeIdentity && a.structureRevision == b.structureRevision &&
            a.bindingRevision == b.bindingRevision && a.meshReference == b.meshReference &&
            a.materialReference == b.materialReference && a.materialSlotBindings == b.materialSlotBindings;
    }
}

struct SceneMaterialBindingPublication::Prepared
{
    SceneObjectMetadata selection;
    // W6 finalization: the authored state preparation read (any document edit or reallocation changes it), the object's
    // document position, and its new authored fields, swapped into the document at acceptance. No document copies.
    FileSceneRuntime::AuthoredStamp stamp;
    std::filesystem::path scenePath;
    std::size_t documentIndex = 0;
    std::string authoredFallback;
    std::map<std::string, std::string> authoredOverrides;
    Mesh* mesh = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS vertexAddress = 0;
    D3D12_GPU_VIRTUAL_ADDRESS indexAddress = 0;
    std::size_t vertexCount = 0;
    std::size_t indexCount = 0;
    MeshMetadata layout;
    Material* fallback = nullptr;
    // W6 finalization: the new fallback and its authored reference, when the assignment changes it (null: unchanged).
    Material* replacementFallback = nullptr;
    std::string fallbackReference;
    std::map<std::string, Material*> runtimeSlots;
    std::map<std::string, Material*> committedSlots;
    // W6.2: copy-on-write copies of the active tables; only the target object's chunk is cloned.
    ChunkedTable<RenderSlotBinding> bindings;
    ChunkedTable<std::vector<unsigned int>> indices;
    std::vector<RayTracingInstanceData> records;
    // ECS phase 9 (9e-0): the membership's new chunked copies, built at preparation (acceptance only swaps them in).
    ChunkedTable<RayTracingInstanceData> recordTable;
    ChunkedTable<unsigned int> slotTable;
    // ECS phase 9 (9b-4): the slot-material table the membership keeps after publication (the CPU copy of the new GPU table)
    // and how many entries records reference; on the queued path, the GPU fill queued at acceptance.
    std::vector<unsigned int> materialTable;
    std::size_t materialLive = 0;
    std::unique_ptr<RayTracingSceneResources::TableCopyJob> job;
    StructuredBuffer instances;
    StructuredBuffer slots;
    std::unique_ptr<RayTracingSceneResources::RetiredMaterialBindings> retirement;
    std::uint64_t rendererLifetime = 0;
    std::uint64_t bindingEpoch = 0;
    const FileSceneAssetCatalog* catalog = nullptr;
    const ProjectAssetRegistry* registry = nullptr;
    std::filesystem::path project;
    const void* membership = nullptr;
    std::size_t materialCount = 0;
    bool noOp = false;
    bool deferred = false;
    std::shared_ptr<const CookedScene::ArchiveScene> archiveSource;

    ~Prepared() { instances.Shutdown(); slots.Shutdown(); }
};

SceneMaterialBindingPublication::SceneMaterialBindingPublication() : m_thread(std::this_thread::get_id()) {}
SceneMaterialBindingPublication::~SceneMaterialBindingPublication() = default;
void SceneMaterialBindingPublication::Cancel() noexcept { m_prepared.reset(); }

SceneMaterialBindingPublication::Result SceneMaterialBindingPublication::PrepareDeferred(Renderer& renderer,const FileSceneRuntime& runtime,
    FileSceneAssetCatalog& catalog,const SceneObjectMetadata& expected)
{
    Cancel();
    try
    {
        if(!catalog.IsArchiveActivation()) return {Status::Unsupported,"Deferred admission requires an archive catalog."};
        auto current=runtime.GetObjectMetadata(expected.objectID);
        if(!current || !SameIdentity(*current,expected)) return {Status::Stale,"Deferred target is stale."};
        auto stage=std::make_unique<Prepared>(); stage->deferred=true; stage->archiveSource=catalog.ArchiveSource();
        stage->selection=*current; stage->catalog=&catalog; stage->rendererLifetime=renderer.m_scene->sceneResourceLifetime;
        stage->fallback=catalog.FindPublishedMaterial(current->materialReference,renderer);
        if(!stage->fallback) return {Status::Retry,"Authored fallback material is not admitted."};
        for(const auto& [slot,ref]:current->materialSlotBindings)
        {
            auto* material=catalog.FindPublishedMaterial(ref,renderer);
            if(!material) return {Status::Retry,"Authored slot material is not admitted."};
            stage->runtimeSlots.emplace(slot,material);
        }
        stage->committedSlots=stage->runtimeSlots; m_prepared=std::move(stage);
        auto result=Validate(renderer,runtime,catalog); if(result.status!=Status::Ready) Cancel(); return result;
    }
    catch(const std::bad_alloc&) { Cancel(); return {Status::Retry,"Deferred binding allocation unavailable."}; }
    catch(const std::exception& e) { Cancel(); return {Status::Failed,e.what()}; }
}

SceneMaterialBindingPublication::Result SceneMaterialBindingPublication::PrepareAllSlots(
    Renderer& renderer, const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog,
    const SceneObjectMetadata& expected, const AssetID& material)
{
    if(std::this_thread::get_id() != m_thread)
        return {Status::Stale, "Material publication requires its Engine thread."};
    Cancel();
    try
    {
        const auto current = runtime.GetObjectMetadata(expected.objectID);
        if(!current || !SameIdentity(*current, expected))
            return {Status::Stale, "All-slot target identity changed."};
        const auto* mesh = runtime.GetScene().GetSlots().GetMesh(current->runtimeIndex);
        if(!mesh)
            return {Status::Unsupported, "All-slot assignment requires resident slot metadata."};
        std::map<std::string, std::string> overrides;
        const auto reference = material.ToReference();
        for(const auto& slot : mesh->GetMetadata().materialSlots)
            overrides.emplace(slot.id, reference);
        return Prepare(renderer, runtime, catalog, expected, overrides);
    }
    catch(const std::bad_alloc&) { return {Status::Retry, "All-slot preparation allocation failed."}; }
    catch(const std::exception& exception) { return {Status::Failed, exception.what()}; }
}

SceneMaterialBindingPublication::Result SceneMaterialBindingPublication::Validate(
    Renderer& renderer, const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog) const
{
    using enum Status;
    if(std::this_thread::get_id() != m_thread || !m_prepared)
        return {Stale, "No preparation on this Engine thread."};
    const auto& prepared = *m_prepared;
    if(prepared.deferred)
    {
        const auto current=runtime.GetObjectMetadata(prepared.selection.objectID);
        if(!current || !SameIdentity(*current,prepared.selection) || catalog.ArchiveSource()!=prepared.archiveSource ||
            prepared.catalog!=&catalog || prepared.rendererLifetime!=renderer.m_scene->sceneResourceLifetime || renderer.m_scene->sceneResourceIdentity!=runtime.GetScene().GetIdentity())
            return {Stale,"Deferred binding scene/archive/renderer identity changed."};
        if(!renderer.CanEditPendingMaterialBindings(runtime.GetScene()) || runtime.HasPreparedScene() || runtime.HasMaterialAssignment() ||
            runtime.m_meshResidency || renderer.m_scene->rayTracingScene.m_candidate) return {Retry,"Deferred binding boundary unavailable."};
        const auto& object=runtime.GetScene().GetSlots()[current->runtimeIndex];
        if(object.GetMesh() || !object.AreMaterialsDeferred() || object.GetMaterial() || current->bindingRevision==UINT64_MAX)
            return {Stale,"Deferred object readiness changed."};
        std::string error;
        if(!catalog.ValidateRetainedResidencyMaterial(current->materialReference,prepared.fallback,&error) || !renderer.HasPublishedMaterial(*prepared.fallback))
            return {Stale,"Deferred fallback ownership changed: "+error};
        for(const auto& [slot,ref]:current->materialSlotBindings)
        {
            const auto found=prepared.runtimeSlots.find(slot);
            if(found==prepared.runtimeSlots.end() || !found->second || !renderer.HasPublishedMaterial(*found->second) ||
                !catalog.ValidateRetainedResidencyMaterial(ref,found->second,&error)) return {Stale,"Deferred slot admission changed: "+error};
        }
        return {Ready,{}};
    }
    auto& resources = renderer.m_scene->rayTracingScene;
    const auto& membership = *resources.m_membership;
    std::error_code projectError;
    const auto project = std::filesystem::canonical(catalog.m_projectRoot, projectError);
    if(prepared.rendererLifetime != renderer.m_scene->sceneResourceLifetime ||
        renderer.m_scene->sceneResourceIdentity != runtime.GetScene().GetIdentity() || prepared.catalog != &catalog ||
        projectError || prepared.project != project || prepared.registry != catalog.m_registry ||
        prepared.membership != resources.m_membership.get() ||
        prepared.bindingEpoch != resources.m_materialBindingEpoch)
        return {Stale, "Scene, catalog, renderer lifetime or binding epoch changed."};
    if(!renderer.CanEditPendingMaterialBindings(runtime.GetScene()) || runtime.HasPreparedScene() ||
        runtime.HasMaterialAssignment() || runtime.m_meshResidency || resources.m_candidate ||
        membership.recordingGeneration || membership.submissionUncertain)
        return {Retry, "Another scene/renderer publication or recording is active."};
    if(prepared.materialCount != renderer.m_scene->materialPublication.desired.size() ||
        resources.m_materialBindingEpoch == UINT64_MAX)
        return {Stale, "Material-table layout changed or binding identities exhausted."};

    std::string error;
    const auto current = runtime.GetObjectMetadata(prepared.selection.objectID, &error);
    if(!current || !SameIdentity(*current, prepared.selection))
        return {Stale, "Object, scene structure, mesh residency or authored bindings changed."};
    const auto& object = runtime.GetScene().GetSlots()[current->runtimeIndex];
    if(object.GetMesh() != prepared.mesh || object.GetMaterial() != prepared.fallback || !object.GetMesh() ||
        object.GetMesh()->GetVertexBufferAddress() != prepared.vertexAddress ||
        object.GetMesh()->GetIndexBufferAddress() != prepared.indexAddress ||
        object.GetMesh()->GetVertexCount() != prepared.vertexCount || object.GetMesh()->GetIndexCount() != prepared.indexCount ||
        object.GetMesh()->GetMetadata().materialSlots != prepared.layout.materialSlots ||
        object.GetMesh()->GetMetadata().submeshes != prepared.layout.submeshes ||
        !resources.ValidateMaterialBindings(runtime.GetScene()))
        return {Stale, "Resident mesh layout or active renderer bindings changed."};
    if(runtime.m_scene.GetSlots().GetBindingRevision(current->runtimeIndex) == UINT64_MAX)
        return {Stale, "Object binding identities exhausted."};
    // With the document's objects released (ECS phase 8, 8k-3d) the authored stamp alone identifies the prepared state.
    const auto& document = runtime.m_fileScene.GetDocument();
    const bool released = runtime.m_fileScene.ObjectsReleased();
    if(runtime.m_fileScene.GetPath() != prepared.scenePath || runtime.GetAuthoredStamp() != prepared.stamp ||
        (!released && (prepared.documentIndex >= document.objects.size() ||
            document.objects[prepared.documentIndex].id != current->objectID)))
        return {Stale, "Scene/document changed after material-binding preparation."};

    if(!catalog.ValidateRetainedResidencyMaterial(current->materialReference, prepared.fallback, &error) ||
        !renderer.HasPublishedMaterial(*prepared.fallback))
        return {Stale, "Fallback material registration or renderer admission changed. " + error};
    if(prepared.replacementFallback && (!renderer.HasPublishedMaterial(*prepared.replacementFallback) ||
        !catalog.ValidateRetainedResidencyMaterial(prepared.fallbackReference, prepared.replacementFallback, &error)))
        return {Stale, "Replacement fallback material registration or renderer admission changed. " + error};
    for(std::size_t slotIndex = 0; slotIndex < prepared.layout.materialSlots.size(); ++slotIndex)
    {
        const auto& slot = prepared.layout.materialSlots[slotIndex];
        const auto override = prepared.authoredOverrides.find(slot.id);
        const auto& reference = override == prepared.authoredOverrides.end() ? prepared.authoredFallback : override->second;
        const auto material = prepared.runtimeSlots.at(slot.id);
        if(!catalog.ValidateRetainedResidencyMaterial(reference, material, &error) ||
            !renderer.HasPublishedMaterial(*material) ||
            (!prepared.indices.empty() && prepared.indices[current->runtimeIndex][slotIndex] != material->gpuIndex))
            return {Stale, "Material registration, ownership or table index changed. " + error};
    }
    return {Ready, {}};
}

SceneMaterialBindingPublication::Result SceneMaterialBindingPublication::Prepare(
    Renderer& renderer, const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog,
    const SceneObjectMetadata& expected, const std::map<std::string, std::string>& overrides)
{
    return PrepareBindings(renderer, runtime, catalog, expected, overrides, std::nullopt);
}

SceneMaterialBindingPublication::Result SceneMaterialBindingPublication::PrepareFallback(
    Renderer& renderer, const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog,
    const SceneObjectMetadata& expected, const std::string& reference)
{
    return PrepareBindings(renderer, runtime, catalog, expected, expected.materialSlotBindings, reference);
}

SceneMaterialBindingPublication::Result SceneMaterialBindingPublication::PrepareBindings(
    Renderer& renderer, const FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog,
    const SceneObjectMetadata& expected, const std::map<std::string, std::string>& overrides,
    const std::optional<std::string>& fallbackReference)
{
    const StreamingTelemetry::SampleScope phaseSample(StreamingTelemetry::Sample::BindingPrepare);
    using enum Status;
    if(std::this_thread::get_id() != m_thread)
        return {Stale, "Material publication requires its Engine thread."};
    Cancel();
    try
    {
        if(!runtime.GetReadOnlyReason().empty())
            return {Unsupported, runtime.GetReadOnlyReason()};
        if(!renderer.CanEditPendingMaterialBindings(runtime.GetScene()) || runtime.HasPreparedScene() ||
            runtime.HasMaterialAssignment() || runtime.m_meshResidency || renderer.m_scene->rayTracingScene.m_candidate)
            return {Retry, "Material preparation requires an idle active-scene boundary."};
        std::string error;
        const auto current = runtime.GetObjectMetadata(expected.objectID, &error);
        if(!current || !SameIdentity(*current, expected))
            return {Stale, "Material preparation target is stale."};
        const auto& objects = runtime.GetScene().GetSlots();
        const auto& object = objects[current->runtimeIndex];
        if(!object.GetMesh() || !object.GetMaterial())
            return {Unsupported, "Incremental GPU bindings require a resident mesh; pending authored overrides are unchanged."};
        if(objects.size() > MaxBindingObjects || !ValidateMeshMetadata(object.GetMesh()->GetMetadata(),
            object.GetMesh()->IsIndexed() ? object.GetMesh()->GetIndexCount() : object.GetMesh()->GetVertexCount(), error))
            return {Unsupported, "Invalid mesh-slot layout or publication work limit. " + error};
        auto prepared = std::make_unique<Prepared>();
        prepared->selection = *current;
        prepared->mesh = object.GetMesh();
        prepared->vertexAddress = object.GetMesh()->GetVertexBufferAddress();
        prepared->indexAddress = object.GetMesh()->GetIndexBufferAddress();
        prepared->vertexCount = object.GetMesh()->GetVertexCount();
        prepared->indexCount = object.GetMesh()->GetIndexCount();
        prepared->layout = object.GetMesh()->GetMetadata();
        prepared->fallback = object.GetMaterial();
        Material* fallback = object.GetMaterial();
        if(fallbackReference)
        {
            // An unchanged reference keeps the retained version; a new one must already be admitted to the table.
            fallback = *fallbackReference == current->materialReference ? object.GetMaterial() :
                catalog.FindPublishedMaterial(*fallbackReference, renderer);
            if(!fallback || !renderer.HasPublishedMaterial(*fallback))
                return {Unsupported, "Fallback material is not admitted to the active fixed renderer table."};
            prepared->replacementFallback = fallback;
            prepared->fallbackReference = *fallbackReference;
        }
        for(const auto& [id, reference] : overrides)
        {
            if(!AssetID::ParseReference(reference) || std::none_of(prepared->layout.materialSlots.begin(),
                prepared->layout.materialSlots.end(), [&](const auto& slot) { return slot.id == id; }))
                return {Unsupported, "Overrides require existing stable slot IDs and canonical material AssetIDs."};
        }
        for(const auto& slot : prepared->layout.materialSlots)
        {
            const auto found = overrides.find(slot.id);
            Material* material = fallback;
            if(found != overrides.end())
            {
                // Preserve a retained version when its authored ID is unchanged.
                const auto old = current->materialSlotBindings.find(slot.id);
                material = old != current->materialSlotBindings.end() && old->second == found->second ?
                    object.GetSlotMaterial(slot.id) : catalog.FindPublishedMaterial(found->second, renderer);
            }
            if(!material || !renderer.HasPublishedMaterial(*material))
                return {Unsupported, "Material is not admitted to the active fixed renderer table; no synchronous loading or table growth is performed."};
            prepared->runtimeSlots.emplace(slot.id, material);
        }
        prepared->committedSlots = prepared->runtimeSlots;
        // W6 finalization: staleness is the authored stamp (validated again at acceptance), not document snapshots. Only this
        // object's material fields change; they carry no ownership (a composite World projects them to the owning document,
        // and level nodes are never resident), so the composite rules are unaffected.
        prepared->stamp = runtime.GetAuthoredStamp();
        prepared->scenePath = runtime.m_fileScene.GetPath();
        if(!runtime.m_fileScene.ObjectsReleased())
        {
            const auto& authoredObjects = runtime.m_fileScene.GetDocument().objects;
            const auto authoredObject = std::find_if(authoredObjects.begin(), authoredObjects.end(),
                [&](const auto& entry) { return entry.id == current->objectID; });
            if(authoredObject == authoredObjects.end())
                return {Stale, "Object disappeared from the scene document."};
            prepared->documentIndex = static_cast<std::size_t>(authoredObject - authoredObjects.begin());
        }
        prepared->authoredOverrides = overrides;
        prepared->authoredFallback = fallbackReference ? *fallbackReference : current->materialReference;
        prepared->noOp = current->materialSlotBindings == overrides &&
            (!fallbackReference || *fallbackReference == current->materialReference);
        auto& resources = renderer.m_scene->rayTracingScene;
        prepared->rendererLifetime = renderer.m_scene->sceneResourceLifetime;
        prepared->bindingEpoch = resources.m_materialBindingEpoch;
        prepared->membership = resources.m_membership.get();
        prepared->catalog = &catalog;
        prepared->registry = catalog.m_registry;
        prepared->project = std::filesystem::canonical(catalog.m_projectRoot);
        prepared->materialCount = renderer.m_scene->materialPublication.desired.size();
        m_prepared = std::move(prepared);
        auto validation = Validate(renderer, runtime, catalog);
        if(validation.status != Ready) { Cancel(); return validation; }
        if(m_prepared->noOp)
            return {Ready, "Bindings are unchanged."};

        renderer.m_scene->rayTracingScene.CollectRetiredMemberships(renderer.m_commandContext);
        if(renderer.m_resourceDescriptorHeap.GetAvailableCount() < 2)
        { Cancel(); return {Retry, "Two lookup descriptors are unavailable."}; }
        // ECS phase 9 (9b-4 measurement): the lookup tables' copy, rebuild and upload (to the end of preparation).
        const StreamingTelemetry::Scope tableTiming(StreamingTelemetry::Metric::BindingTablesNs,
            StreamingTelemetry::Metric::BindingTablePublications);
        auto& stage = *m_prepared;
        const auto& membership = *resources.m_membership;
        if(membership.instanceRecords.size() != objects.size() || membership.slotMaterialIndices.size() != objects.size())
        { Cancel(); return {Unsupported, "Active lookup snapshot is incomplete."}; }
        // ECS phase 9 (9e-0): the records copy-on-write (the queued path changes only the target's); the dense path below takes a
        // plain copy.
        stage.recordTable = membership.instanceRecords;
        stage.indices = membership.slotMaterialIndices;
        stage.bindings = membership.materialBindings;
        stage.bindings.Mutable(current->runtimeIndex).slotMaterials = stage.runtimeSlots;
        if(stage.replacementFallback)
            stage.bindings.Mutable(current->runtimeIndex).material = stage.replacementFallback;
        auto& targetIndices = stage.indices.Mutable(current->runtimeIndex);
        if(targetIndices.size() != stage.layout.materialSlots.size())
        { Cancel(); return {Stale, "Active target slot count changed."}; }
        for(std::size_t slot = 0; slot < targetIndices.size(); ++slot)
            targetIndices[slot] = stage.runtimeSlots.at(stage.layout.materialSlots[slot].id)->gpuIndex;

        // ECS phase 9 (9b-4): the queued path. The kept table with the target's new range appended (every other record keeps its
        // offset); new default-heap tables filled on the GPU from the live ones at the next recording, only the target record and
        // its range uploaded. Above the waste fraction, without a kept table or without the fix-up pass, the dense path below.
        if(!membership.slotMaterialTable.empty() && membership.instanceDataBuffer.GetResource() &&
            membership.slotMaterials.GetResource() && renderer.m_resourceDescriptorHeap.GetAvailableCount() >= 3 &&
            resources.PrepareRecordFixup(renderer.GetDevice()))
        {
            const std::size_t target = current->runtimeIndex;
            // ECS phase 9 (9e-0): the kept table copy-on-write with the target's range appended.
            const unsigned int offset = static_cast<unsigned int>(membership.slotMaterialTable.size());
            const std::size_t tableSize = membership.slotMaterialTable.size() + targetIndices.size();
            const std::size_t live = membership.slotMaterialLive - membership.slotMaterialIndices[target].size() + targetIndices.size();
            const bool compact = static_cast<double>(tableSize - (std::min)(live, tableSize)) <=
                resources.m_slotMaterialWasteFractionForTesting * static_cast<double>(tableSize);

            if(compact && tableSize <= MaxBindingMaterials)
            {
                RayTracingInstanceData& targetRecord = stage.recordTable.Mutable(target);
                targetRecord.slotMaterialOffset = offset;
                targetRecord.materialIndex = targetIndices.front();

                // ECS phase 9 (9e-0): pooled tables (reused across publications; created with headroom when none fits).
                if(!resources.AcquireTable(renderer.GetDevice(), renderer.m_resourceDescriptorHeap, true, sizeof(RayTracingInstanceData),
                    static_cast<UINT>(stage.recordTable.size()), stage.instances) ||
                    !resources.AcquireTable(renderer.GetDevice(), renderer.m_resourceDescriptorHeap, false, sizeof(unsigned int),
                    static_cast<UINT>(tableSize), stage.slots))
                { Cancel(); return {Retry, "Material lookup allocation failed."}; }

                // ECS phase 9 (9e-0): the uploaded target record with the new tables' descriptors (the CPU copy's are not kept
                // current; see MembershipSnapshot::PatchedRecord). The fix-up pass patches every copied record.
                RayTracingInstanceData uploadedRecord = targetRecord;
                uploadedRecord.slotMaterialBufferIndex = stage.slots.GetDescriptorIndex();

                if(uploadedRecord.triangleSlotBufferIndex != UINT_MAX)
                {
                    uploadedRecord.triangleSlotBufferIndex = membership.triangleSlots.GetDescriptorIndex();
                }

                // Staging: the target record, then its range; the fix-up constants in their own 256-byte range. ECS phase 9
                // (9e-0): ranges of the staging ring (AllocateStaging).
                auto job = std::make_unique<RayTracingSceneResources::TableCopyJob>();
                const std::uint64_t tailBytes = targetIndices.size() * sizeof(unsigned int);
                void* staging = nullptr;
                void* constants = nullptr;
                StagingSpan stagingResource;

                if(!resources.AllocateStaging(renderer.GetDevice(), sizeof(RayTracingInstanceData) + tailBytes, stagingResource, &staging) ||
                    !resources.AllocateStaging(renderer.GetDevice(), 256, job->fixupConstants, &constants))
                { Cancel(); return {Retry, "Material lookup staging allocation failed."}; }

                std::memcpy(staging, &uploadedRecord, sizeof(RayTracingInstanceData));
                std::memcpy(static_cast<char*>(staging) + sizeof(RayTracingInstanceData), targetIndices.data(), tailBytes);
                const std::uint32_t fixup[4]{stage.instances.GetUAVDescriptorIndex(), static_cast<std::uint32_t>(stage.recordTable.size()),
                    membership.triangleSlots.GetDescriptorIndex(), stage.slots.GetDescriptorIndex()};
                std::memcpy(constants, fixup, sizeof(fixup));
                job->destinationRecords = stage.instances.GetResource();
                job->destinationSlots = stage.slots.GetResource();
                job->recordCount = static_cast<std::uint32_t>(stage.recordTable.size());

                // A previous publication's fill still unrecorded (its buffers are the live ones now, never used by the GPU):
                // merge with it, from its sources, its patches first.
                const auto& queue = resources.m_tableCopyJobs;
                const RayTracingSceneResources::TableCopyJob* previous = !queue.empty() && !queue.back()->recordedGeneration &&
                    !queue.back()->fence && queue.back()->destinationRecords.Get() == membership.instanceDataBuffer.GetResource() &&
                    queue.back()->destinationSlots.Get() == membership.slotMaterials.GetResource() ? queue.back().get() : nullptr;

                if(previous)
                {
                    job->sourceRecords = previous->sourceRecords;
                    job->sourceSlots = previous->sourceSlots;
                    job->recordPrefixBytes = previous->recordPrefixBytes;
                    job->slotPrefixBytes = previous->slotPrefixBytes;
                    job->staging = previous->staging;
                    job->recordPatches = previous->recordPatches;
                    job->slotTails = previous->slotTails;
                    job->mergedFrom = previous;
                }
                else
                {
                    // At most what the live buffers hold (appended empty slots grow the CPU records, not the live buffer).
                    job->sourceRecords = membership.instanceDataBuffer.GetResource();
                    job->sourceSlots = membership.slotMaterials.GetResource();
                    job->recordPrefixBytes = (std::min)(stage.recordTable.size() * sizeof(RayTracingInstanceData),
                        job->sourceRecords->GetDesc().Width);
                    job->slotPrefixBytes = (std::min)(static_cast<std::uint64_t>(offset) * sizeof(unsigned int),
                        job->sourceSlots->GetDesc().Width);
                }

                for(std::size_t record = job->recordPrefixBytes / sizeof(RayTracingInstanceData); record < stage.recordTable.size(); ++record)
                {
                    if(record != target)
                    {
                        Cancel(); return {Unsupported, "Active lookup records outgrow the live buffer."};
                    }
                }

                const std::size_t stagingIndex = job->staging.size();
                job->staging.push_back(stagingResource);
                job->recordPatches.push_back({target, stagingIndex, 0});
                job->slotTails.push_back({static_cast<std::uint64_t>(offset) * sizeof(unsigned int), stagingIndex,
                    sizeof(RayTracingInstanceData), tailBytes});
                resources.ReserveTableCopy();
                StreamingTelemetry::Add(StreamingTelemetry::Metric::BindingTableBytes, sizeof(RayTracingInstanceData) + tailBytes);
                stage.job = std::move(job);
                stage.slotTable = membership.slotMaterialTable;
                stage.slotTable.AppendValues(targetIndices.data(), targetIndices.size());
                stage.materialLive = live;
                stage.retirement = std::make_unique<RayTracingSceneResources::RetiredMaterialBindings>();
                return {Ready, {}};
            }
        }

        // The dense path: every record and the whole table uploaded. ECS phase 9 (9e-0): the resident slots' ranges only (a
        // slot without a mesh keeps indices from when it had one; nothing reads them), as a candidate builds it.
        stage.records = stage.recordTable.ToVector();
        std::vector<unsigned int> materials;
        for(std::size_t objectIndex = 0; objectIndex < stage.indices.size(); ++objectIndex)
        {
            const auto& indices = stage.indices[objectIndex];
            if(objectIndex >= membership.renderObjectToInstance.size() ||
                membership.renderObjectToInstance[objectIndex] == RayTracingSceneResources::InvalidInstanceIndex)
                continue;
            if(indices.size() > MaxBindingMaterials - materials.size())
            { Cancel(); return {Unsupported, "Material lookup work limit exceeded."}; }
            if(!indices.empty())
            {
                // ECS phase 9 (9b-4): the table is rebuilt densely here, so every record takes its dense offset (a residency
                // candidate's copy path may have appended ranges; this publication compacts them).
                stage.records[objectIndex].slotMaterialOffset = static_cast<unsigned int>(materials.size());
                stage.records[objectIndex].materialIndex = indices.front();
            }
            materials.insert(materials.end(), indices.begin(), indices.end());
        }
        if(!stage.slots.InitializeReadOnlyUpload(renderer.GetDevice(), materials.data(), sizeof(unsigned int),
            static_cast<UINT>(materials.size()), renderer.m_resourceDescriptorHeap))
        { Cancel(); return {Retry, "Material lookup allocation failed."}; }
        for(auto& instance : stage.records)
        {
            instance.slotMaterialBufferIndex = stage.slots.GetDescriptorIndex();
            // ECS phase 9 (9e-0): the triangle-slot descriptor too (the CPU copy's are not kept current).
            if(instance.triangleSlotBufferIndex != UINT_MAX)
                instance.triangleSlotBufferIndex = membership.triangleSlots.GetDescriptorIndex();
        }
        if(!stage.instances.InitializeReadOnlyUpload(renderer.GetDevice(), stage.records.data(), sizeof(RayTracingInstanceData),
            static_cast<UINT>(stage.records.size()), renderer.m_resourceDescriptorHeap))
        { Cancel(); return {Retry, "Instance lookup allocation failed."}; }
        StreamingTelemetry::Add(StreamingTelemetry::Metric::BindingTableBytes,
            stage.records.size() * sizeof(RayTracingInstanceData) + materials.size() * sizeof(unsigned int));
        stage.materialLive = materials.size();
        stage.materialTable = std::move(materials);
        stage.retirement = std::make_unique<RayTracingSceneResources::RetiredMaterialBindings>();
        stage.recordTable.Assign(stage.records); stage.slotTable.Assign(stage.materialTable); return {Ready, {}};
    }
    catch(const std::bad_alloc&)
    { Cancel(); return {Retry, "Material publication storage allocation failed."}; }
    catch(const std::exception& exception)
    { Cancel(); return {Failed, exception.what()}; }
}

SceneMaterialBindingPublication::Result SceneMaterialBindingPublication::PublishAtBoundary(
    Renderer& renderer, FileSceneRuntime& runtime, FileSceneAssetCatalog& catalog)
{
    const StreamingTelemetry::SampleScope phaseSample(StreamingTelemetry::Sample::BindingPublish);
    using enum Status;
    try
    {
        const auto validation = Validate(renderer, runtime, catalog);
        if(validation.status != Ready) return validation;
        auto& stage = *m_prepared;
        if(stage.deferred)
        {
            const auto index=runtime.m_objectMapping.idToRuntimeIndex.at(stage.selection.objectID);
            auto& committed=runtime.m_scene.MutableCommittedBinding(index);
            runtime.m_scene.EditSlotBinding(index, [&](RenderSlotBinding& object)
            {
                object.material=stage.fallback;
                object.slotMaterials.swap(stage.runtimeSlots);
                object.materialsDeferred=false;
            });
            committed.material=stage.fallback;
            committed.slotMaterials.swap(stage.committedSlots);
            committed.materialsDeferred=false;
            ++runtime.m_scene.MutableBindingRevision(index);
            runtime.RevalidatePhysicsPresentationBindings(renderer);
            Cancel(); return {Ready,{},true};
        }
        if(stage.noOp) { Cancel(); return {Ready, "Bindings are unchanged.", false}; }
        auto& resources = renderer.m_scene->rayTracingScene;
        resources.CollectRetiredMemberships(renderer.m_commandContext);
        const auto retired = std::find_if(resources.m_retiredMaterialBindings.begin(),
            resources.m_retiredMaterialBindings.end(), [](const auto& value) { return !value; });
        if(retired == resources.m_retiredMaterialBindings.end())
            return {Retry, "Material lookup retirement capacity is full."};
        const auto& membership = *resources.m_membership;
        if(membership.lastUseFence && membership.fenceLifetime != renderer.m_commandContext.GetSubmissionLifetime())
            return {Stale, "Active lookup fence belongs to another command-context lifetime."};
        if(renderer.m_commandContext.GetCompletedFenceValue() == UINT64_MAX)
            return {Failed, "Device loss prevents safe binding publication."};
        // ECS phase 8 (8k-3c): the authored bindings reach the registry first (prepared here: it may allocate).
        Ecs::EditTransaction registryEdit;
        const bool registryFirst = runtime.PrepareMeshRendererWrite(stage.selection.objectID, stage.authoredFallback,
            stage.authoredOverrides, registryEdit);
        // Re-resolve the stable ID at acceptance. All fallible validation and
        // allocations precede this point; the following ownership swaps cannot fail.
        const auto index = runtime.m_objectMapping.idToRuntimeIndex.at(stage.selection.objectID);
        stage.retirement->fence = membership.lastUseFence;
        stage.retirement->lifetime = renderer.m_commandContext.GetSubmissionLifetime();
        // ECS phase 9 (9b-4): retired tables a queued fill copies from stay until that fill's recording completes (its confirmed
        // submission gives them its fence). A merged fill copies from the previous fill's sources (already pinned); the buffers
        // retired here are that fill's destinations, which the GPU never used.
        if(stage.job)
        {
            const auto& queue = resources.m_tableCopyJobs;

            if(stage.job->mergedFrom && (queue.empty() || queue.back().get() != stage.job->mergedFrom ||
                queue.back()->recordedGeneration || queue.back()->fence))
            {
                return {Stale, "The queued table fill this publication merges with was recorded meanwhile."};
            }

            stage.job->retiredFence = stage.job->mergedFrom ? queue.back()->retiredFence : membership.lastUseFence;
            stage.retirement->fence = stage.job->mergedFrom ? membership.lastUseFence : UINT64_MAX;
        }
        // The object's authored fields (prepared strings and maps, swapped without allocation; marks the document dirty).
        if(runtime.m_fileScene.ObjectsReleased())
        {
            runtime.m_fileScene.MarkEdited();
        }
        else
        {
            auto& authoredObject = runtime.m_fileScene.EditDocument().objects[stage.documentIndex];
            authoredObject.materialSlotBindings.swap(stage.authoredOverrides);
            authoredObject.materialReference.swap(stage.authoredFallback);
        }
        runtime.m_scene.SwapSlotMaterials(index, stage.runtimeSlots);
        runtime.m_scene.MutableCommittedBinding(index).slotMaterials.swap(stage.committedSlots);
        if(stage.replacementFallback)
        {
            runtime.m_scene.SetSlotMaterial(index, stage.replacementFallback);
            runtime.m_scene.MutableCommittedBinding(index).material = stage.replacementFallback;
        }
        ++runtime.m_scene.MutableBindingRevision(index);
        runtime.InvalidateValidatedObjects();
        resources.m_membership->instanceDataBuffer.Swap(stage.retirement->instances);
        resources.m_membership->slotMaterials.Swap(stage.retirement->slots);
        resources.m_membership->instanceDataBuffer.Swap(stage.instances);
        resources.m_membership->slotMaterials.Swap(stage.slots);
        resources.m_membership->materialBindings.swap(stage.bindings);
        resources.m_membership->slotMaterialIndices.swap(stage.indices);
        resources.m_membership->instanceRecords.swap(stage.recordTable);
        resources.m_membership->slotMaterialTable.swap(stage.slotTable);
        resources.m_membership->slotMaterialLive = stage.materialLive;
        ++resources.m_materialBindingEpoch;
        runtime.RevalidatePhysicsPresentationBindings(renderer);
        *retired = std::move(stage.retirement);
        // ECS phase 9 (9b-4): the fill, recorded at the start of the next recording (room reserved at preparation).
        if(stage.job)
        {
            if(stage.job->mergedFrom)
            {
                stage.job->retired = resources.m_tableCopyJobs.back()->retired;
                stage.job->mergedFrom = nullptr;
                resources.m_tableCopyJobs.back() = std::move(stage.job);
            }
            else
            {
                stage.job->retired = retired->get();
                resources.m_tableCopyJobs.push_back(std::move(stage.job));
            }
        }
        // The registry's MeshRenderer, staged above (a mirror only when it could not be).
        runtime.CommitMeshRendererWrite(registryFirst, registryEdit, "SceneMaterialBindingPublication");
        Cancel();
        return {Ready, {}, true};
    }
    catch(const std::bad_alloc&) { return {Retry, "Acceptance validation allocation failed."}; }
    catch(const std::exception& exception) { return {Failed, exception.what()}; }
}
