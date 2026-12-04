#include "Engine/Engine.h"
#include "Engine/ArchiveSurfaceAdmission.h"
#include "DemoContent/FileBackedDemoScene.h"
#include "assets/CookedScene.h"
#include "Scene/SceneDocumentAdapter.h"
#include "Core/Log.h"
#include <chrono>
#include <deque>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_map>
namespace { void RequireScene(bool ok,const std::string& error) { if(!ok) throw std::runtime_error(error); } }

// C-10: packaged activation requests each unique cooked mesh once (pipelined on the mesh workers), uploads it once, and
// publishes objects in Editor-sized residency batches (up to FileSceneRuntime::MaxMeshResidencyBatch objects, the same
// new-geometry budget as the Editor's scheduler). The old loop requested every object's mesh twice, never released the
// geometry tickets, and published one object per whole-scene membership candidate, so large scenes (NeonCity 4,628
// objects, Foliage 5,506) never reached a first frame and per-publication buffers grew without bound.
void Engine::PopulateArchiveScene(std::shared_ptr<const CookedScene::ArchiveScene> source)
{
    using Status=ProjectMeshPreparationService::Status;
    using Clock=std::chrono::steady_clock;
    const auto started=Clock::now();
    const auto checkCancellation=[this]()
    {
        if(m_startup.mode==EngineStartup::Mode::PackagedRuntime)
        {
            m_window.ProcessMessages();
            if(m_window.ShouldClose()) throw std::runtime_error("Packaged scene activation canceled.");
        }
    };
    std::string error;
    auto* scene=dynamic_cast<FileBackedDemoScene*>(m_demoSceneManager.TryGetActiveScene());
    RequireScene(scene && scene->IsArchiveActivation() && scene->ArchiveSource()==source && scene->GetScenePath().empty() && scene->GetProjectRoot().empty(),
        "Archive-only activation did not retain the exact source or fabricated a development path.");
    RequireScene(SceneDocumentsEqual(scene->m_runtime->GetFileScene().GetDocument(),source->metadata.document),"Activated scene document differs.");
    scene->m_runtime->m_cookedPublicationAuthorized=true;
    if(!m_materialPreparation) m_materialPreparation=std::make_unique<ProjectMaterialPreparationService>(m_texturePreparation);
    if(m_startup.mode==EngineStartup::Mode::PackagedRuntime) m_materialPreparation->RestrictToArchive();
    ArchiveSurfaceAdmission::Admit(m_renderer,*m_materialPreparation,scene->m_assets,*scene->m_runtime,checkCancellation);
    const auto surfacesReady=Clock::now();

    // 1. Validate stable indices and group mesh objects by cooked mesh asset (first-appearance order).
    struct AssetWork
    {
        std::string reference;
        AssetID asset;
        std::vector<size_t> live;     // Objects to make resident.
        size_t deferred=0;            // Objects whose packaged materials stay deferred (metadata only).
        std::uint64_t ticket=0;       // Held until every live object of this asset is published (cooked evidence).
        std::optional<MeshResidencyCandidate> candidate;
        size_t added=0;               // Live objects already placed in a batch.
    };
    const auto& objects=source->metadata.document.objects;
    std::vector<AssetWork> assets;
    std::unordered_map<std::string,size_t> byReference;
    std::vector<std::optional<SceneObjectMetadata>> selections(objects.size());
    size_t deferred=0;
    for(size_t index=0;index<objects.size();++index)
    {
        if((index&255)==0) checkCancellation();
        const auto& authored=objects[index];
        auto selection=scene->GetObjectMetadata(index,&error);
        RequireScene(selection && selection->objectID==authored.id && selection->runtimeIndex==index && selection->materialReference==authored.materialReference &&
            selection->materialSlotBindings==authored.materialSlotBindings,"Stable object indices or authored material references differ.");
        if(authored.meshReference.empty()) continue;
        auto [found,inserted]=byReference.try_emplace(authored.meshReference,assets.size());
        if(inserted)
        {
            const auto asset=AssetID::ParseReference(authored.meshReference);
            RequireScene(bool(asset),"Archive object has an invalid mesh reference: "+authored.meshReference);
            assets.push_back({authored.meshReference,*asset});
        }
        auto& work=assets[found->second];
        if(scene->GetScene().GetSlots().AreMaterialsDeferred(index))
        {
            RequireScene(!scene->GetScene().GetSlots().GetMaterial(index) && !scene->GetScene().GetSlots().GetMesh(index),
                "Deferred packaged materials were substituted or rendered.");
            ++work.deferred; ++deferred;
            continue;
        }
        work.live.push_back(index);
        selections[index]=std::move(selection);
    }

    // 2. Pipelined cooked requests: one per unique mesh, a bounded window in flight. Geometry tickets stay held (their
    // cancellation evidence backs staged residency) until the asset's objects are published, so the held count is bounded
    // too and each batch closes before it would exceed the service's subscriber capacity.
    constexpr size_t RequestWindow=32;
    constexpr size_t HeldTicketBudget=256;
    std::deque<size_t> inflight;
    std::vector<size_t> openAssets; // Assets whose ticket is held.
    size_t nextRequest=0;
    const auto submit=[&]()
    {
        while(nextRequest<assets.size() && inflight.size()<RequestWindow && openAssets.size()+inflight.size()<HeldTicketBudget)
        {
            auto& work=assets[nextRequest];
            const auto mode=work.live.empty()?ProjectMeshPreparationService::PreparationMode::MetadataOnly:ProjectMeshPreparationService::PreparationMode::Geometry;
            auto request=m_meshPreparation.RequestCooked({source->provider,work.asset,m_meshPreparation.Generation(),mode},m_meshCPUCache);
            if(request.status==Status::Retry && !inflight.empty()) return; // Capacity: drain first.
            RequireScene(request.status==Status::Accepted,"Archive mesh request rejected: "+request.error);
            work.ticket=request.ticket;
            inflight.push_back(nextRequest++);
        }
    };
    const auto wait=[&](std::uint64_t ticket)
    {
        auto result=m_meshPreparation.PollCooked(ticket);
        const auto deadline=Clock::now()+std::chrono::seconds(60);
        while(result.status==Status::Pending && Clock::now()<deadline)
        { checkCancellation(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); result=m_meshPreparation.PollCooked(ticket); }
        RequireScene(result.status==Status::Available,"Archive scene mesh worker failed: "+result.error);
        return result;
    };

    // 3. Batched publication through the existing checked coordinator.
    std::vector<FileSceneRuntime::MeshResidencyRequest> batch;
    std::set<const Mesh*> newGeometry;
    size_t newGeometryIndices=0,published=0,batches=0,uniqueMeshes=0;
    double publishMilliseconds=0.0;
    const auto publish=[&]()
    {
        if(batch.empty()) return;
        checkCancellation();
        const auto begin=Clock::now();
        std::string failedObjectID;
        const auto token=scene->m_runtime->PrepareMeshResidencyBatch(batch,scene->m_assets,&error,&failedObjectID);
        RequireScene(bool(token),"Packaged residency batch rejected"+(failedObjectID.empty()?std::string():" at object "+failedObjectID)+": "+error);
        RequireScene(PrepareMeshResidencyAcceptance(*token,error),"Existing residency coordinator rejected archive batch: "+error);
        const auto deadline=Clock::now()+std::chrono::seconds(120);
        MeshResidencyPublication::AcceptanceResult result;
        do
        {
            checkCancellation();
            result=m_meshResidencyPublication.PublishAtBoundary(m_renderer,*scene->m_runtime,scene->m_assets);
            if(result.published || result.status!=MeshResidencyPublication::Status::Retry) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } while(Clock::now()<deadline);
        RequireScene(result.published,"Existing checked archive mesh publication failed: "+result.message);
        for(const auto& entry:batch)
        {
            const auto index=entry.selection.runtimeIndex;
            const auto& authored=objects[index];
            RequireScene(scene->GetScene().GetSlots().GetMesh(index) && scene->m_runtime->GetObjectMapping().idToRuntimeIndex.at(authored.id)==index,
                "Publication changed stable object indices or failed to adopt geometry.");
            const auto& resident=scene->GetScene().GetSlots()[index];
            RequireScene(resident.GetMaterial()==scene->m_assets.FindPublishedMaterial(authored.materialReference,m_renderer),"Published archive fallback differs from authored material identity.");
            for(const auto& slot:resident.GetMesh()->GetMetadata().materialSlots)
            {
                const auto override=authored.materialSlotBindings.find(slot.id);
                const auto& reference=override==authored.materialSlotBindings.end()?authored.materialReference:override->second;
                RequireScene(resident.GetSlotMaterial(slot.id)==scene->m_assets.FindPublishedMaterial(reference,m_renderer),"Published archive slot differs from authored material identity.");
            }
        }
        published+=batch.size();
        ++batches;
        CancelMeshResidencyAcceptance(); // Cancels authorization after adoption, not catalog/GPU ownership.
        batch.clear(); newGeometry.clear(); newGeometryIndices=0;
        // Release the tickets of assets whose objects are all published.
        std::erase_if(openAssets,[&](size_t a)
        {
            auto& work=assets[a];
            if(work.added<work.live.size()) return false;
            m_meshPreparation.Cancel(work.ticket); work.ticket=0; work.candidate.reset();
            return true;
        });
        publishMilliseconds+=std::chrono::duration<double,std::milli>(Clock::now()-begin).count();
    };

    for(size_t a=0;a<assets.size();++a)
    {
        submit();
        if(inflight.empty() || inflight.front()!=a) { publish(); submit(); } // Held-ticket budget reached: publish to release.
        RequireScene(!inflight.empty() && inflight.front()==a,"Archive mesh request pipeline lost its order.");
        inflight.pop_front();
        auto& work=assets[a];
        auto completion=wait(work.ticket);
        submit(); // Keep the workers busy while this mesh uploads and its objects stage.
        if(work.live.empty())
        {
            auto retained=scene->m_assets.RetainPreparedCookedMetadata(work.reference,completion,m_meshPreparation);
            RequireScene(retained.status==Status::Available && !completion.geometry,"Packaged metadata-only retention failed: "+retained.error);
            m_meshPreparation.Cancel(work.ticket); work.ticket=0;
            continue;
        }
        RequireScene(m_meshPreparation.IntegrateCache(completion,m_meshCPUCache,error),"Archive mesh cache integration failed: "+error);
        auto prepared=scene->m_assets.ResolvePreparedCookedMesh(work.reference,completion,m_meshPreparation,m_renderer,*scene->m_runtime);
        RequireScene(prepared.status==Status::Available && prepared.candidate,"Archive catalog geometry preparation failed: "+prepared.error);
        work.candidate=std::move(prepared.candidate);
        openAssets.push_back(a);
        ++uniqueMeshes;
        for(const auto index:work.live)
        {
            const auto* mesh=work.candidate->mesh;
            const bool firstUse=mesh && !m_renderer.HasStableBLAS(mesh) && !newGeometry.contains(mesh);
            if(batch.size()>=FileSceneRuntime::MaxMeshResidencyBatch ||
                (firstUse && !batch.empty() && newGeometryIndices+mesh->GetIndexCount()>ResidencyNewGeometryBudget()))
            {
                publish();
            }
            if(mesh && !m_renderer.HasStableBLAS(mesh) && newGeometry.insert(mesh).second) newGeometryIndices+=mesh->GetIndexCount();
            batch.push_back({*selections[index],*work.candidate});
            ++work.added;
        }
    }
    publish();
    RequireScene(openAssets.empty() && inflight.empty(),"Archive mesh tickets remained after activation.");

    const auto ms=[](Clock::time_point from,Clock::time_point to){ return std::to_string(std::chrono::duration<double,std::milli>(to-from).count()); };
    const auto finished=Clock::now();
    Log::Info("Packaged scene ready: "+std::to_string(published)+" resident objects, "+std::to_string(deferred)+" deferred objects; "+
        std::to_string(uniqueMeshes)+" unique meshes, "+std::to_string(batches)+" publication batches; surfaces "+ms(started,surfacesReady)+
        " ms, meshes+publication "+ms(surfacesReady,finished)+" ms (publication "+std::to_string(publishMilliseconds)+" ms), total "+ms(started,finished)+" ms.");
}
