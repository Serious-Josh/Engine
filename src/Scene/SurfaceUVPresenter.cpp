#include "Scene/SurfaceUVPresenter.h"

#include "Core/Log.h"
#include "Ecs/Registry.h"
#include "Renderer/Material.h"
#include "Renderer/Mesh.h"
#include "Renderer/Renderer.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"
#include "Scene/SurfaceUVComponent.h"
#include "assets/AssetID.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/SurfaceUV.h"

#include <algorithm>
#include <cmath>
#include <exception>

namespace
{
    // The object's size along its local axes in metres: the mesh's bounds extent times the presented world's column lengths.
    std::array<float, 3> WorldSize(const Matrix4& world, const Mesh& mesh) noexcept
    {
        std::array<float, 3> size{1.0f, 1.0f, 1.0f};
        const MeshBounds& bounds = mesh.GetBounds();
        const float extent[3] = {bounds.max.x - bounds.min.x, bounds.max.y - bounds.min.y, bounds.max.z - bounds.min.z};

        for(int column = 0; column < 3; ++column)
        {
            const float x = world.m[0][column];
            const float y = world.m[1][column];
            const float z = world.m[2][column];
            const float length = std::sqrt(x * x + y * y + z * z);
            const float local = bounds.valid && std::isfinite(extent[column]) && extent[column] > 0.0f ? extent[column] : 1.0f;
            size[column] = std::isfinite(length) && length > 0.0f ? length * local : local;
        }

        return size;
    }
}

std::vector<FileSceneRuntime::MeshResidencyRequest> SurfaceUVPresenter::Advance(FileSceneRuntime& runtime,
    FileSceneAssetCatalog& catalog, const ProjectAssetRegistry* registry, Renderer& renderer, bool mayStage,
    std::size_t batchLimit)
{
    std::vector<FileSceneRuntime::MeshResidencyRequest> swaps;
    m_lastBatch.clear();
    SceneEcsShadow* shadow = runtime.GetEcsShadow();

    if(!shadow || catalog.IsArchiveActivation())
    {
        Reset();
        return swaps;
    }

    if(runtime.GetRuntimeIdentity() != m_runtimeIdentity || shadow->Generation() != m_shadowGeneration)
    {
        m_objects.clear();
        m_runtimeIdentity = runtime.GetRuntimeIdentity();
        m_shadowGeneration = shadow->Generation();
        m_lastScan = {};
        m_keep.clear();
    }

    Ecs::Registry& ecs = shadow->MutableRegistry();
    const auto* renderers = ecs.Pool<SceneEcs::MeshRenderer>();
    const Scene& scene = runtime.GetScene();
    const auto now = std::chrono::steady_clock::now();

    // A scan looks at every authored mesh object; it runs when something it reads may have changed (the document, a binding,
    // the asset registry), while an object waits for its copy or swap, and every frame while a primitive follows its size.
    const ScanStamp stamp{runtime.GetAuthoredStamp(), scene.GetBindingSequence(), runtime.GetResidencyRevision(),
        registry ? registry->GetRevision() : 0};

    if(stamp == m_lastScan && !m_waiting && !m_followers)
    {
        catalog.AdvanceDerivedMeshes(renderer, scene, m_keep, mayStage);
        m_statistics.copies = catalog.GetDerivedMeshCount();
        return swaps;
    }

    m_lastScan = stamp;
    m_waiting = false;
    m_followers = false;
    const auto copyStart = now;
    bool copied = false;
    std::set<std::string, std::less<>> keep;

    for(auto& [objectID, state] : m_objects)
    {
        state.seen = false;
    }

    m_statistics.objectsWithCopies = 0;
    m_statistics.swapsWaiting = 0;
    m_statistics.objectsWaiting = 0;

    if(renderers)
    {
        const auto entities = renderers->Entities();
        const auto values = renderers->Values();

        for(std::size_t i = 0; i < entities.size(); ++i)
        {
            const Ecs::Entity entity = entities[i];
            const SceneEcs::MeshRenderer& meshRenderer = values[i];

            if(shadow->IsRuntimeEntity(entity) || meshRenderer.meshReference.empty() ||
                FileSceneAssetCatalog::IsGeneratedMeshReference(meshRenderer.meshReference))
            {
                continue;
            }

            const auto* guid = ecs.TryGet<SceneEcs::EntityGuid>(entity);
            const auto* held = ecs.TryGet<SceneEcs::RenderSlot>(entity);

            if(!guid || !held || held->slot >= scene.GetSlots().Count() || !scene.IsSlotLive(held->slot))
            {
                continue;
            }

            const RenderSlotBinding& binding = scene.GetSlots().GetBinding(held->slot);

            // Pending objects become resident with their authored mesh first (the ordinary residency path).
            if(!binding.mesh || !catalog.AcceptsMeshFor(binding.mesh, meshRenderer.meshReference))
            {
                continue;
            }

            // What the object wants now.
            const AssetRecord* record = nullptr;

            if(registry)
            {
                if(const auto id = AssetID::ParseReference(meshRenderer.meshReference))
                {
                    record = registry->Find(*id);
                    record = record && record->type == AssetType::Mesh ? record : nullptr;
                }
            }

            const auto* component = ecs.TryGet<SurfaceUVComponent>(entity);
            const PrimitiveUVShape primitive = record ? SurfaceUV::PrimitiveShapeForPath(record->relativePath.generic_string()) :
                PrimitiveUVShape::None;

            // Most objects: no override, no mesh default, no primitive. They draw their authored mesh.
            if(!component && primitive == PrimitiveUVShape::None && (!record || record->defaultUVTransforms.empty()) &&
                binding.mesh == catalog.FindRetainedMesh(meshRenderer.meshReference))
            {
                m_objects.erase(guid->id);
                continue;
            }

            SurfaceUV::ResolveInput input;
            input.overrides = component ? &component->slots : nullptr;
            input.meshDefaults = record ? &record->defaultUVTransforms : nullptr;
            input.primitive = primitive;
            input.followObjectSize = component ? component->followObjectSize : true;
            input.textureSize = component ? component->textureSize : 1.0f;

            if(input.primitive != PrimitiveUVShape::None && input.followObjectSize)
            {
                input.worldSize = WorldSize(scene.GetSlots().GetUnswayedPresentationModel(held->slot), *binding.mesh);
            }

            for(const auto& slot : binding.mesh->GetMetadata().materialSlots)
            {
                UVTransform legacy;
                const auto material = binding.slotMaterials.find(slot.id);
                const Material* applied = material != binding.slotMaterials.end() && material->second ? material->second :
                    binding.material;

                if(applied)
                {
                    legacy.tiling = {applied->uvTiling[0], applied->uvTiling[1]};
                    legacy.offset = {applied->uvOffset[0], applied->uvOffset[1]};
                }

                input.slots.emplace_back(slot.id, legacy);
            }

            const SurfaceUV::BakeSpec spec = SurfaceUV::ResolveBake(input);
            const std::string key = spec.Empty() ? std::string() : spec.Key();
            ObjectState& state = m_objects[guid->id];
            state.seen = true;
            state.primitiveFollower = input.primitive != PrimitiveUVShape::None && input.followObjectSize;
            m_followers = m_followers || state.primitiveFollower;

            if(state.bakeKey != key || state.baseReference != meshRenderer.meshReference || state.changed ==
                std::chrono::steady_clock::time_point{})
            {
                state.bakeKey = key;
                state.baseReference = meshRenderer.meshReference;
                state.wantedReference = key.empty() ? std::string() :
                    FileSceneAssetCatalog::DerivedMeshReference(meshRenderer.meshReference, key);
                state.changed = now;
                state.attempts = 0;
                state.failed = false;
            }

            if(!state.wantedReference.empty())
            {
                keep.insert(state.wantedReference);
            }

            const std::string& wantedReference = state.wantedReference.empty() ? meshRenderer.meshReference :
                state.wantedReference;
            Mesh* wanted = catalog.FindRetainedMesh(wantedReference);

            if(wanted && wanted == binding.mesh)
            {
                state.attempts = 0;
                m_statistics.objectsWithCopies += state.wantedReference.empty() ? 0 : 1;
                continue;
            }

            if(state.failed || state.attempts >= MaximumAttempts)
            {
                continue;
            }

            m_waiting = true;
            ++m_statistics.objectsWaiting;

            if(now - state.changed < SettleTime)
            {
                continue;
            }

            // The copy: baked from the authored mesh's geometry, within the frame's budget (at least one a frame).
            if(!wanted && !state.wantedReference.empty())
            {
                const double spent = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - copyStart).count();

                if(copied && spent >= CopyBudgetMs)
                {
                    ++m_statistics.swapsWaiting;
                    continue;
                }

                const auto started = std::chrono::steady_clock::now();
                const auto base = catalog.ShareMeshGeometry(meshRenderer.meshReference);
                std::string error;

                if(!base)
                {
                    continue; // The catalog does not hold the authored geometry yet.
                }

                try
                {
                    ImportedMesh geometry = *base;

                    if(!SurfaceUV::Bake(geometry, spec, &error) ||
                        !catalog.RegisterDerivedMesh(meshRenderer.meshReference, key, std::move(geometry), &error))
                    {
                        state.failed = true;
                    }
                }
                catch(const std::exception& exception)
                {
                    error = exception.what();
                    state.failed = true;
                }

                copied = true;
                m_statistics.lastCopyMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();

                if(state.failed)
                {
                    Log::Warning("UV tiling: no mesh copy for object " + guid->id + ": " + error);
                    continue;
                }

                wanted = catalog.FindRetainedMesh(wantedReference);

                if(!wanted)
                {
                    state.failed = true;
                    continue;
                }
            }

            if(!wanted)
            {
                continue; // The authored mesh is not retained (it went pending in the meantime).
            }

            ++m_statistics.swapsWaiting;

            if(!mayStage || swaps.size() >= batchLimit)
            {
                continue;
            }

            std::string error;
            const auto selection = runtime.GetObjectMetadata(held->slot, &error);
            const auto candidate = selection ? catalog.DescribeMeshResidencyCandidate(wantedReference, *wanted, &error) :
                std::nullopt;

            if(!selection || selection->objectID != guid->id || !candidate)
            {
                ++state.attempts;
                continue;
            }

            ++state.attempts;
            swaps.push_back({*selection, *candidate});
            m_lastBatch.push_back(guid->id);
        }
    }

    // Objects that are gone, or no longer have a mesh.
    std::erase_if(m_objects, [](const auto& entry) { return !entry.second.seen; });

    // A copy another frame's batch is about to bind is kept by its object's wanted reference above; anything else nobody
    // binds is released once its frames completed.
    m_keep = std::move(keep);
    catalog.AdvanceDerivedMeshes(renderer, scene, m_keep, mayStage && swaps.empty());
    m_statistics.copies = catalog.GetDerivedMeshCount();
    return swaps;
}

void SurfaceUVPresenter::NoteRefused(std::string_view objectID)
{
    // Staging counted an attempt for each object of the batch already; a refusal naming one object stops that object only.
    if(const auto found = m_objects.find(std::string(objectID)); found != m_objects.end())
    {
        found->second.attempts = MaximumAttempts;
        Log::Warning("UV tiling: the mesh swap of object " + found->first + " was refused; it keeps its current mesh until "
            "its tiling changes.");
    }
}

void SurfaceUVPresenter::Reset() noexcept
{
    m_objects.clear();
    m_runtimeIdentity = 0;
    m_shadowGeneration = 0;
    m_statistics = {};
    m_lastBatch.clear();
    m_keep.clear();
    m_lastScan = {};
    m_waiting = false;
    m_followers = false;
}
