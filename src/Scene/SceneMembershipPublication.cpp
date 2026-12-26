#include "SceneMembershipPublication.h"
#include "Scene/FileSceneRuntime.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/SceneDocumentAdapter.h"
#include "Renderer/Renderer.h"
#include "Scene/SceneHierarchy.h"
#include <algorithm>
#include <new>
#include <stdexcept>

// Every scene the Engine admits must fit one renderer membership candidate; otherwise a valid scene could load and render nothing.
static_assert(RayTracingSceneResources::MaxCandidateObjects == MaximumResidentEntities &&
    SceneHierarchy::Policy{}.maxObjects == MaximumSceneObjects,
    "Renderer membership candidates must admit exactly the largest permitted scene");

struct SceneMembershipPublication::Prepared
{
    const FileSceneRuntime* source=nullptr;
    const FileSceneAssetCatalog* catalog=nullptr;
    std::uint64_t runtime=0, structure=0, residency=0, renderer=0, bindings=0;
    // Edge/order changes keep the structure revision; the hierarchy revision detects them.
    std::uint64_t hierarchy=0;
    SceneDocument document;
    // ECS phase 9 (9h-5): the source slots' bindings when the candidate was prepared (only bindings are compared).
    std::vector<RenderSlotBinding> objects;
    std::vector<std::uint64_t> bindingRevisions;
    std::unique_ptr<FileSceneRuntime> target;
    RayTracingSceneResources::ReplacementCandidate gpu;
};
SceneMembershipPublication::SceneMembershipPublication():m_thread(std::this_thread::get_id()) {}
SceneMembershipPublication::~SceneMembershipPublication()=default;
std::optional<SceneObjectMetadata> SceneMembershipPublication::GetPreparedSelection(std::string_view id) const
{ return m_prepared ? m_prepared->target->GetObjectMetadata(id) : std::nullopt; }
void SceneMembershipPublication::Cancel() noexcept { m_prepared.reset(); }
SceneMembershipPublication::Result SceneMembershipPublication::PrepareInsertion(Renderer& r,const FileSceneRuntime& s,
    FileSceneAssetCatalog& c,const SceneObjectDocument& object,std::size_t index,unsigned int slot,std::string_view bindingSourceID)
{ return Prepare(r,s,c,&object,{},index,slot,bindingSourceID); }
SceneMembershipPublication::Result SceneMembershipPublication::PrepareRemoval(Renderer& r,const FileSceneRuntime& s,
    FileSceneAssetCatalog& c,std::string_view id,unsigned int slot)
{ return Prepare(r,s,c,nullptr,id,0,slot); }
SceneMembershipPublication::Result SceneMembershipPublication::PrepareDocument(Renderer& renderer,
    const FileSceneRuntime& source, FileSceneAssetCatalog& catalog, const SceneDocument& document, unsigned int slot, const std::map<std::string, std::string>& bindingSources)
{
    return Prepare(renderer, source, catalog, nullptr, {}, 0, slot, {}, &document, &bindingSources);
}
SceneMembershipPublication::Result SceneMembershipPublication::Prepare(Renderer& r,const FileSceneRuntime& source,
    FileSceneAssetCatalog& catalog,const SceneObjectDocument* insertion,std::string_view removal,std::size_t index,unsigned int slot,std::string_view bindingSourceID,const SceneDocument* document, const std::map<std::string, std::string>* bindingSources)
{
    if(std::this_thread::get_id()!=m_thread) return {Status::Failed,"Membership transactions require the owning main thread."};
    if(m_prepared) return {Status::Retry,"Cancel or publish the outstanding membership transaction first."};
    if(catalog.IsArchiveActivation()) return {Status::Unsupported,"Dynamic membership is editor file-scene infrastructure."};
    if(!r.m_scene->sceneResourceLifetime || r.m_scene->sceneResourceIdentity!=source.GetScene().GetIdentity()) return {Status::Stale,"Active renderer scene changed."};
    if(source.HasPreparedScene() || source.HasMaterialAssignment() ||
        r.m_commandRecordingGeneration || r.m_activeRecordingGeneration || r.m_scene->sceneInitializationAttempt.candidate)
        return {Status::Retry,"Finish conflicting scene preparation or recording before preparing membership."};
    if(r.m_commandSubmissionAttempted || r.m_resizeFailed || r.m_scene->geometryUpdateFailed || r.m_scene->sceneInitializationAttempt.failed)
        return {Status::Failed,"Renderer requires checked recovery."};
    if(source.GetScene().GetSlots().Count()+(insertion?1:0)>RayTracingSceneResources::MaxCandidateObjects)
        return {Status::Unsupported,"Membership exceeds the bounded object limit."};
    try
    {
        auto p=std::make_unique<Prepared>();
        std::string error;
        if(!source.CaptureLiveDocument(p->document,&error))
            return {Status::Stale,error};
        if(insertion && !document)
        {
            if(index>p->document.objects.size() || source.GetObjectMapping().idToRuntimeIndex.contains(insertion->id))
                return {Status::Stale,"Insertion requires an unused stable object ID and valid index."};
            // Validate the inserted object in place, so its parent edge is checked against the
            // real graph rather than dangling in a single-object document.
            auto validation=p->document;
            validation.objects.insert(validation.objects.begin()+static_cast<std::ptrdiff_t>(index),*insertion);
            if(!ValidateSceneDocument(validation,&error)) return {Status::Unsupported,error};
            if(!catalog.ValidateMetadataMaterialReference(insertion->materialReference.empty()?"builtin:default":insertion->materialReference,&error))
                return {Status::Unsupported,error};
            for(const auto& [slotID,ref]:insertion->materialSlotBindings)
                if(!catalog.ValidateMetadataMaterialReference(ref,&error)) return {Status::Unsupported,error};
            const auto admitted=[&](const std::string& ref) { return catalog.FindPublishedMaterial(ref.empty()?"builtin:default":ref,r)!=nullptr; };
            if(!admitted(insertion->materialReference)) return {Status::Retry,"Inserted fallback material admission is pending."};
            for(const auto& [slotID,ref]:insertion->materialSlotBindings)
                if(!admitted(ref)) return {Status::Retry,"Inserted slot material admission is pending."};
        }
        SceneDocument proposed=p->document;
        if(document) proposed = *document;
        else if(insertion) proposed.objects.insert(proposed.objects.begin()+index,*insertion);
        else
        {
            const auto found=std::find_if(proposed.objects.begin(),proposed.objects.end(),[&](const auto& o) { return o.id==removal; });
            if(found==proposed.objects.end()) return {Status::Stale,"Removal stable object ID is absent."};
            proposed.objects.erase(found);
        }
        if(!ValidateSceneDocument(proposed, &error) || proposed.id != p->document.id ||
            proposed.objects.size() > RayTracingSceneResources::MaxCandidateObjects)
        {
            return {Status::Unsupported, "Invalid hierarchy membership candidate: " + error};
        }

        for(const auto& authored : proposed.objects)
        {
            if(source.GetObjectMapping().idToRuntimeIndex.contains(authored.id) ||
                (bindingSources && bindingSources->contains(authored.id)))
            {
                continue;
            }

            if(!catalog.ValidateMetadataMeshReference(authored.meshReference, &error) ||
                !catalog.ValidateMetadataMaterialReference(authored.materialReference.empty() ? "builtin:default" : authored.materialReference, &error))
            {
                return {Status::Unsupported, error};
            }

            if(!catalog.FindPublishedMaterial(authored.materialReference.empty() ? "builtin:default" : authored.materialReference, r))
            {
                return {Status::Unsupported, "History asset is unavailable; admit the material before retrying."};
            }

            for(const auto& [materialSlot, reference] : authored.materialSlotBindings)
            {
                if(!catalog.ValidateMetadataMaterialReference(reference, &error) || !catalog.FindPublishedMaterial(reference, r))
                {
                    return {Status::Unsupported, "History slot material is unavailable: " + error};
                }
            }
        }

        PreparedScene prepared;
        prepared.environmentReference=proposed.environmentReference;
        prepared.camera=proposed.camera; prepared.lightingSettings=proposed.lightingSettings;
        prepared.objects.reserve(proposed.objects.size());
        for(const auto& authored:proposed.objects)
        {
            RenderSlotValue object;
            const auto old=source.GetObjectMapping().idToRuntimeIndex.find(authored.id);
            if(old!=source.GetObjectMapping().idToRuntimeIndex.end()) object=source.GetScene().GetSlots().GetValue(old->second);
            else
            {
                const auto sourceID = bindingSources && bindingSources->contains(authored.id) ?
                    std::string_view(bindingSources->at(authored.id)) : bindingSourceID;

                if(!sourceID.empty())
                {
                    const auto donor=source.GetObjectMapping().idToRuntimeIndex.find(std::string(sourceID));
                    const auto metadata=source.GetObjectMetadata(sourceID);
                    if(donor==source.GetObjectMapping().idToRuntimeIndex.end() || !metadata ||
                        metadata->meshReference!=authored.meshReference || metadata->materialReference!=authored.materialReference ||
                        metadata->materialSlotBindings!=authored.materialSlotBindings)
                        return {Status::Stale,"Duplicate source binding identity changed."};
                    object=source.GetScene().GetSlots().GetValue(donor->second);
                    object.transform=authored.transform; object.previousTransform=authored.transform;
                    prepared.objects.push_back({authored.id,authored.name,std::move(object),authored.meshReference.empty()});
                    continue;
                }
                // Only catalog-approved, already-published borrows. Never call a
                // synchronous asset resolver, even for fresh Inspector versions.
                RenderSlotBinding binding;
                for(const auto& original:p->document.objects)
                    if(original.meshReference==authored.meshReference)
                    {
                        binding.mesh=source.GetScene().GetSlots().GetMesh(source.GetObjectMapping().idToRuntimeIndex.at(original.id));
                        // UV tiling per object: another object's derived copy carries its tiling, not this one's.
                        if(binding.mesh && catalog.FindDerivedMeshBase(binding.mesh)) binding.mesh=nullptr;
                        if(binding.mesh) break;
                    }
                if(!binding.mesh)
                {
                    if(!catalog.ValidateMetadataMeshReference(authored.meshReference,&error)) return {Status::Unsupported,error};
                    binding.mesh=catalog.FindRetainedMesh(authored.meshReference);
                }
                binding.material=catalog.FindPublishedMaterial(authored.materialReference.empty()?"builtin:default":authored.materialReference,r);
                if(binding.mesh)
                    for(const auto& slot:binding.mesh->GetMetadata().materialSlots) binding.slotMaterials.emplace(slot.id,binding.material);
                for(const auto& [slot,ref]:authored.materialSlotBindings)
                {
                    if(binding.mesh && !binding.slotMaterials.contains(slot)) return {Status::Unsupported,"Inserted material slot does not exist in mesh metadata."};
                    binding.slotMaterials.insert_or_assign(slot,catalog.FindPublishedMaterial(ref,r));
                }
                object=RenderSlotValue(std::move(binding),authored.transform);
            }
            object.transform = authored.transform;
            prepared.objects.push_back({authored.id,authored.name,std::move(object),authored.meshReference.empty()});
        }
        p->target=std::make_unique<FileSceneRuntime>();
        p->target->m_fileScene=source.GetFileScene();
        // The target replaces the source runtime, so it keeps the session's policies (W5 composite hooks, read-only state).
        p->target->m_candidateValidator=source.m_candidateValidator;
        p->target->m_newEntityPolicy=source.m_newEntityPolicy;
        p->target->m_readOnlyReason=source.m_readOnlyReason;
        p->target->CopyEcsShadowSession(source);
        p->target->m_fileScene.ReplaceDocument(std::move(proposed));

        // The target continues the source's hierarchy revision sequence and installs the
        // proposed forest in the same replacement as its new runtime slots.
        p->target->m_hierarchy=source.m_hierarchy;
        SceneHierarchyTopology topology;
        std::vector<std::string_view> slotIDs;
        slotIDs.reserve(prepared.objects.size());

        for(const auto& object : prepared.objects)
        {
            slotIDs.push_back(object.id);
        }

        if(!FileSceneRuntime::PrepareCommitHierarchy(p->target->m_hierarchy, p->target->m_fileScene.GetDocument().objects,
            slotIDs, topology, &error))
        {
            return {Status::Unsupported,error};
        }

        if(!CommitPreparedEditorScene(prepared,p->target->m_fileScene.GetDocument(),p->target->m_scene,p->target->m_viewSettings,p->target->m_objectMapping,&error,
            std::move(topology)))
            return {Status::Unsupported,error};
        // Published geometry can be shared only through the stable BLAS registry.
        // Retained but not registered geometry stays pending for normal residency.
        const auto& targetObjects=p->target->GetScene().GetSlots();
        for(std::size_t i=0;i<targetObjects.Count();++i)
        {
            const auto object=targetObjects[i];
            const auto& authored=p->target->GetFileScene().GetDocument().objects[i];
            const auto survivor=source.GetObjectMapping().idToRuntimeIndex.find(authored.id);
            if(survivor!=source.GetObjectMapping().idToRuntimeIndex.end())
            {
                const auto& old=source.GetScene().GetSlots()[survivor->second];
                if(old.GetMesh()!=object.GetMesh() || old.GetMaterial()!=object.GetMaterial() || old.GetSlotMaterials()!=object.GetSlotMaterials())
                    return {Status::Unsupported,"Membership preparation changed a surviving asset binding."};
            }
            if(object.GetMesh() && !r.m_scene->rayTracingScene.m_blasRegistry.meshToBottomLevel.contains(object.GetMesh()))
            {
                p->target->m_scene.SetSlotMesh(i,nullptr);
                p->target->m_scene.MutableCommittedBinding(i).mesh=nullptr;
            }
            if(object.GetMesh() && (!r.m_selectionMaskPass.IsInitialized() || !r.m_selectionMaskPass.IsCompatible(object.GetMesh()->GetVertexLayout())))
                return {Status::Unsupported,"Resident membership requires the existing compatible selection-mask pipeline."};
        }
        p->source=&source; p->catalog=&catalog; p->runtime=source.GetRuntimeIdentity();
        p->structure=source.GetScene().GetStructureRevision(); p->residency=source.GetResidencyRevision();
        p->hierarchy=source.GetHierarchyRevision();
        p->renderer=r.m_scene->sceneResourceLifetime; p->bindings=r.m_scene->rayTracingScene.m_materialBindingEpoch;
        p->objects.assign(source.GetScene().GetSlots().GetBindings().begin(),source.GetScene().GetSlots().GetBindings().end());
        p->bindingRevisions.assign(source.GetScene().GetSlots().GetBindingRevisions().begin(),source.GetScene().GetSlots().GetBindingRevisions().end());
        auto failure=RayTracingSceneResources::CandidateFailure::None;
        auto gpu=r.PrepareDXRMembershipCandidate(*p->target,catalog,{},slot,error,&source,&failure);
        if(!gpu)
        {
            // Submission uncertainty dominates; exhaustion is never reported as a deferral.
            if(r.m_commandSubmissionAttempted) return {Status::Failed,error};
            if(failure==RayTracingSceneResources::CandidateFailure::DescriptorExhausted) return {Status::ResourceExhausted,error};
            return {Status::Retry,error};
        }
        p->gpu=std::move(*gpu); m_prepared=std::move(p);
        return {Status::Ready,"Membership prepared; await candidate fence before publication."};
    }
    catch(const std::bad_alloc&) { return {Status::Retry,"Membership allocation unavailable; active state unchanged."}; }
    catch(const std::exception& e) { return {Status::Failed,e.what()}; }
}
SceneMembershipPublication::Result SceneMembershipPublication::PublishAtBoundary(Renderer& r,
    std::unique_ptr<FileSceneRuntime>& active,FileSceneAssetCatalog& catalog,
    std::optional<std::string_view> selectionID,std::optional<std::size_t>& selectionIndex)
{
    if(std::this_thread::get_id()!=m_thread) return {Status::Failed,"Membership publication requires the owning main thread."};
    if(!m_prepared || !active) return {Status::Stale,"No active membership transaction."};
    auto& p=*m_prepared;
    if(p.source!=active.get() || p.catalog!=&catalog || p.runtime!=active->GetRuntimeIdentity() ||
        p.structure!=active->GetScene().GetStructureRevision() || p.residency!=active->GetResidencyRevision() ||
        p.hierarchy!=active->GetHierarchyRevision() || !active->ValidateHierarchyAssociation() ||
        p.renderer!=r.m_scene->sceneResourceLifetime || r.m_scene->sceneResourceIdentity!=active->GetScene().GetIdentity() ||
        p.bindings!=r.m_scene->rayTracingScene.m_materialBindingEpoch || p.gpu.m_rendererLifetime!=p.renderer ||
        !std::ranges::equal(p.bindingRevisions,active->GetScene().GetSlots().GetBindingRevisions()))
        return {Status::Stale,"Membership scene, renderer, revision or binding epoch changed."};
    if(r.m_commandSubmissionAttempted || r.m_resizeFailed || r.m_scene->geometryUpdateFailed || r.m_scene->sceneInitializationAttempt.failed)
        return {Status::Failed,"Renderer requires checked recovery."};
    if(active->HasPreparedScene() || active->HasMaterialAssignment() ||
        r.m_commandRecordingGeneration || r.m_activeRecordingGeneration || !r.m_scene->rayTracingScene.CanRetireActiveMembership())
        return {Status::Retry,"Recording, conflicting preparation or retirement capacity is not ready."};
    if(r.m_scene->rayTracingScene.m_membership->lastUseFence &&
        r.m_scene->rayTracingScene.m_membership->fenceLifetime!=r.m_commandContext.GetSubmissionLifetime())
        return {Status::Failed,"Active membership fence provenance changed."};
    try
    {
        std::string error;
        SceneDocument current;
        if(!active->CaptureLiveDocument(current,&error))
            return {Status::Stale,error};
        // Camera/light motion does not alter membership. Copy their live state at commit.
        current.camera=p.document.camera; current.lightingSettings=p.document.lightingSettings;
        if(!SceneDocumentsEqual(current,p.document)) return {Status::Stale,"Authoritative object ordering, references or transforms changed."};
        const auto& objects=active->GetScene().GetSlots();
        if(objects.Count()!=p.objects.size()) return {Status::Stale,"Object count changed."};
        for(std::size_t i=0;i<objects.Count();++i)
            if(objects[i].GetMesh()!=p.objects[i].mesh || objects[i].GetMaterial()!=p.objects[i].material ||
                objects[i].GetSlotMaterials()!=p.objects[i].slotMaterials || objects[i].AreMaterialsDeferred()!=p.objects[i].materialsDeferred)
                return {Status::Stale,"Live mesh/material binding generation changed."};
        const auto status=r.m_scene->rayTracingScene.PollReplacementCandidate(p.gpu,r.m_commandContext,*p.target,catalog,error);
        if(status==RayTracingSceneResources::CandidateStatus::Pending) return {Status::Retry,"Await candidate GPU fence."};
        if(status==RayTracingSceneResources::CandidateStatus::Failed) return {Status::Failed,error};
        if(status!=RayTracingSceneResources::CandidateStatus::Ready) return {Status::Stale,error};
        RayTracingSceneResources::AdoptionEvidence evidence;
        if(r.m_scene->rayTracingScene.PrepareRegistryAdoption(p.gpu,evidence,error)!=RayTracingSceneResources::AdoptionReadiness::Ready)
            return {Status::Stale,error};
        std::optional<std::size_t> mapped;
        if(selectionID)
        {
            const auto found=p.target->GetObjectMapping().idToRuntimeIndex.find(std::string(*selectionID));
            if(found!=p.target->GetObjectMapping().idToRuntimeIndex.end()) mapped=found->second;
        }
        p.target->GetViewSettings().GetCamera()=active->GetViewSettings().GetCamera();
        // Live viewport exposure, like the camera: an exposure edit while this transaction was pending must survive.
        p.target->GetViewSettings().SetViewportExposure(active->GetViewSettings().GetViewportExposure());
        p.target->GetViewSettings().SetLightingSettings(active->GetViewSettings().GetLightingSettings());
        Result success{Status::Ready,"Membership published."};
        // All final validation has passed. Allocation-free exclusive commit: no frame observes mixed CPU/GPU order.
        r.m_scene->rayTracingScene.AdoptPreparedCandidate(p.gpu,evidence);
        active.swap(p.target);
        r.m_scene->sceneResourceScene=&active->GetScene(); r.m_scene->sceneResourceIdentity=active->GetScene().GetIdentity();
        selectionIndex=mapped;
        r.InvalidateSceneLighting(SceneLightingInvalidation::Membership);
        r.ResetSceneHistory();
        // ECS phase 2 (Debug only, after the allocation-free commit): the published runtime's document is the new one.
        active->MirrorEcsShadow("SceneMembershipPublication");
        m_prepared.reset();
        return success;
    }
    catch(const std::bad_alloc&) { return {Status::Retry,"Publication allocation unavailable; active state unchanged."}; }
    catch(const std::exception& e) { return {Status::Stale,e.what()}; }
}
