#include "Scene/FileSceneRuntime.h"

#include "Core/Log.h"
#include "Project/ProjectPaths.h"
#include "Renderer/Material.h"
#include "Renderer/MaterialTextureInterpretations.h"
#include "Renderer/ProjectTextureLoader.h"
#include "Renderer/RenderSlotView.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "assets/ArchiveCookedMeshProvider.h"
#include "assets/AssetRecord.h"
#include "assets/CookedScene.h"
#include "assets/DecalMaterialAsset.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectAssetResolver.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iterator>
#include <limits>
#include <thread>
#include <unordered_set>

// Decal phase P0 (build/decals/Decal_System_Design.md §6, §8): the scene's decals for the renderer.

namespace
{
    constexpr RenderObjectID UnmappedSlot = (std::numeric_limits<RenderObjectID>::max)();

    // Decal phase P2: the decal groups of an object's materials (its own and its mesh slots'), for an attached decal's default
    // receivers (the parent only, as far as groups tell).
    std::uint8_t ObjectDecalGroups(const RenderSlotView& objects, RenderObjectID slot)
    {
        std::uint8_t groups = 0;

        if(const Material* material = objects.GetMaterial(slot))
        {
            groups |= material->ResolvedDecalGroups();
        }

        for(const auto& [name, material] : objects.GetSlotMaterials(slot))
        {
            if(material)
            {
                groups |= material->ResolvedDecalGroups();
            }
        }

        return groups;
    }

    // The decal material texture slots' sampling, in GPUDecalMaterial order (color, normal, ARM, emission): the regular
    // material slots' (MaterialTextureInterpretations.h).
    constexpr const std::array<ProjectTextureInterpretation, 4>& kDecalTextureInterpretations = MaterialTextureInterpretations::Decal;

    std::uint32_t& DecalTextureIndex(GPUDecalMaterial& material, std::size_t slot)
    {
        std::uint32_t* const indices[4] = {&material.colorTexture, &material.normalTexture, &material.maskTexture,
            &material.emissionTexture};
        return *indices[slot];
    }

}

bool FileSceneRuntime::ResolveDecalMaterial(std::string_view reference, FileSceneAssetCatalog& catalog,
    const std::filesystem::path& projectRoot, const ProjectAssetRegistry& registry, std::uint32_t& row, bool& loading,
    std::string& error) const
{
    DecalMaterialLibrary& library = m_decalMaterialLibrary;
    loading = false;

    if(library.failed.contains(reference))
    {
        error = "the decal material failed to load before";
        return false;
    }

    const auto found = library.rowByReference.find(reference);

    if(found != library.rowByReference.end())
    {
        row = found->second;
        loading = library.rowStates[row] == DecalMaterialLibrary::RowState::Loading;
        return library.rowStates[row] == DecalMaterialLibrary::RowState::Ready;
    }

    const auto fail = [&](std::string message)
    {
        library.failed.emplace(reference);
        error = std::move(message);
        return false;
    };

    if(library.rows.size() >= DecalLimits::MaterialCapacity)
    {
        return fail("the decal material table is full");
    }

    const auto id = AssetID::ParseReference(reference);
    DecalMaterialData data;

    if(!id)
    {
        return fail("not a canonical decal material reference");
    }

    if(const auto& archive = catalog.ArchiveSource())
    {
        // A packaged game: the cook stored the material as a Resource entry (CookedSurface::CookDependencies).
        try
        {
            const std::vector<std::byte> bytes = archive->provider->ReadEntry(*id, EngineAssetPak::Type::Resource,
                DecalMaterials::PackagedPayloadVersion, DecalMaterials::PackagedLimit);

            if(!DecalMaterials::DecodePackaged(bytes, data, &error))
            {
                return fail(error);
            }
        }
        catch(const std::exception& exception)
        {
            return fail(std::string("the packaged decal material cannot be read: ") + exception.what());
        }
    }
    else
    {
        const auto* record = registry.Find(*id);

        if(!record || record->type != AssetType::DecalMaterial)
        {
            return fail("not a registered decal material");
        }

        const ProjectPaths paths(projectRoot);
        const AssetResolution resolved = ProjectAssetResolver::Resolve(paths, registry, *id);

        if(resolved.status != AssetAvailability::Available || !DecalMaterials::LoadFromFile(resolved.resolvedPath, data, &error))
        {
            return fail(error.empty() ? "the decal material file is unavailable" : error);
        }
    }

    // Phase P3: the textures load asynchronously; the row is made now and turns ready once they are all resident.
    GPUDecalMaterial material;
    DecalMaterialLibrary::PendingRow pending;
    pending.reference = std::string(reference);
    pending.textures = {data.colorTexture, data.normalTexture, data.maskTexture, data.emissionTexture};

    for(int channel = 0; channel < 3; ++channel)
    {
        // Linear (DecalMaterials schema 2; older files are decoded when read).
        material.color[channel] = data.color[channel];
        material.emission[channel] = data.emissionColor[channel] * data.emissionLuminance;
    }

    // Working color space: the authored (Rec.709) colors in the renderer's space (unchanged in Rec.709 mode).
    ColorSpace::WorkingFromAsset(material.color);
    ColorSpace::WorkingFromAsset(material.emission);

    // CS10/CS10c: an emission color with another input mode or a purity.
    if(const ColorInput emissionInput = ColorSpace::WithTestPurity(data.emissionInput); !emissionInput.IsDefault())
    {
        float emission[3] = {data.emissionColor[0], data.emissionColor[1], data.emissionColor[2]};
        ColorSpace::WorkingFromAuthored(emission, emissionInput);

        for(int channel = 0; channel < 3; ++channel)
        {
            material.emission[channel] = emission[channel] * data.emissionLuminance;
        }
    }

    material.normalStrength = data.normalStrength;
    material.colorOpacity = data.colorOpacity;
    material.normalOpacity = data.normalOpacity;
    material.roughnessOpacity = data.roughnessOpacity;
    material.metalnessOpacity = data.metalnessOpacity;
    material.aoOpacity = data.aoOpacity;
    material.emissionOpacity = data.emissionOpacity;
    material.roughness = data.roughness;
    material.metalness = data.metalness;
    material.specular = data.specular;
    material.specularOpacity = data.specularOpacity;
    const bool changesSpecular = data.specularOpacity > 0.0f && data.specular < 1.0f;
    const bool emits = data.emissionLuminance > 0.0f && data.emissionOpacity > 0.0f;
    material.flags = (static_cast<std::uint32_t>(data.blendMode) & GpuDecalMaterialFlags::BlendModeMask) |
        (data.heightBlend ? GpuDecalMaterialFlags::HeightBlend : 0u) |
        (changesSpecular ? GpuDecalMaterialFlags::Specular : 0u) |
        (emits ? GpuDecalMaterialFlags::Emission : 0u) |
        (emits && data.castsLight ? GpuDecalMaterialFlags::CastsLight : 0u);
    material.accumulation[0] = data.grime;
    material.accumulation[1] = data.soot;
    material.accumulation[2] = data.dust;
    material.accumulation[3] = data.wet;
    material.heightBlendThreshold = data.heightBlendThreshold;
    material.heightBlendSoftness = data.heightBlendSoftness;

    row = static_cast<std::uint32_t>(library.rows.size());
    library.rows.push_back(material);
    library.blendModes.push_back(data.blendMode);
    library.saveRuntimeDecals.push_back(data.saveRuntimeDecals ? 1u : 0u);
    library.rowTextures.push_back({});
    library.rowStates.push_back(DecalMaterialLibrary::RowState::Loading);
    library.rowByReference.emplace(std::string(reference), row);
    pending.row = row;
    library.pending.push_back(std::move(pending));

    // Textures already resident (or a project that loads them here) make the row ready at once.
    AdvanceLoadingDecalMaterials(catalog, projectRoot, registry);
    loading = library.rowStates[row] == DecalMaterialLibrary::RowState::Loading;

    if(library.rowStates[row] == DecalMaterialLibrary::RowState::Failed)
    {
        error = "a texture of the decal material failed to load";
    }

    return library.rowStates[row] == DecalMaterialLibrary::RowState::Ready;
}

void FileSceneRuntime::AdvanceLoadingDecalMaterials(FileSceneAssetCatalog& catalog, const std::filesystem::path& projectRoot,
    const ProjectAssetRegistry& registry) const
{
    DecalMaterialLibrary& library = m_decalMaterialLibrary;

    if(library.pending.empty())
    {
        return;
    }

    const ProjectPaths paths(projectRoot);
    bool changed = false;

    // Bounded by the rows still loading (each asks for at most four textures).
    std::erase_if(library.pending, [&](const DecalMaterialLibrary::PendingRow& pending)
    {
        GPUDecalMaterial& material = library.rows[pending.row];
        std::array<Texture*, 4>& rowTextures = library.rowTextures[pending.row];
        bool resident = true;

        for(std::size_t slot = 0; slot < pending.textures.size(); ++slot)
        {
            if(!pending.textures[slot] || rowTextures[slot])
            {
                continue;
            }

            Texture* texture = nullptr;
            std::string error;
            const auto state = catalog.RequestDecalTexture(*pending.textures[slot], kDecalTextureInterpretations[slot], paths,
                registry, texture, error);

            if(state == FileSceneAssetCatalog::DecalTextureState::Failed)
            {
                Log::Warning("Decal material " + pending.reference + ": texture " + *pending.textures[slot] + ": " + error);
                library.rowStates[pending.row] = DecalMaterialLibrary::RowState::Failed;
                library.failed.emplace(pending.reference);
                changed = true;
                return true;
            }

            if(state == FileSceneAssetCatalog::DecalTextureState::Pending)
            {
                resident = false;
                continue;
            }

            rowTextures[slot] = texture;
            library.leaseByTexture.try_emplace(texture, texture->Retain());
        }

        if(!resident)
        {
            return false;
        }

        for(std::size_t slot = 0; slot < rowTextures.size(); ++slot)
        {
            if(rowTextures[slot])
            {
                DecalTextureIndex(material, slot) = rowTextures[slot]->GetDescriptorIndex();
                library.textures.push_back(rowTextures[slot]);
            }
        }

        library.rowStates[pending.row] = DecalMaterialLibrary::RowState::Ready;
        m_decalNewMaterialRows.push_back(pending.row);
        changed = true;
        return true;
    });

    if(changed)
    {
        ++library.readySerial;
        PublishDecalMipTextures(catalog);
    }
}

void FileSceneRuntime::PublishDecalMipTextures(FileSceneAssetCatalog& catalog) const
{
    // Phase P2: the decal feedback streams the rows' textures' mips (MipFeedback::DecalBase + row).
    const DecalMaterialLibrary& library = m_decalMaterialLibrary;
    std::vector<std::vector<const Texture*>> mipRows;
    mipRows.reserve(library.rowTextures.size());

    for(const std::array<Texture*, 4>& rowTextures : library.rowTextures)
    {
        std::vector<const Texture*>& mipRow = mipRows.emplace_back();

        for(const Texture* texture : rowTextures)
        {
            if(texture)
            {
                mipRow.push_back(texture);
            }
        }
    }

    catalog.SetDecalMipTextures(std::move(mipRows));
}

void FileSceneRuntime::RefreshDecalTextureDescriptors(FileSceneAssetCatalog& catalog) const
{
    // Leases a swap replaced stay held for a few captures (one per frame): the frames in flight read the old descriptors.
    constexpr std::uint64_t RetireCaptures = 8;
    DecalMaterialLibrary& library = m_decalMaterialLibrary;
    ++library.captures;

    while(!library.retiring.empty() && library.retiring.front().first + RetireCaptures <= library.captures)
    {
        library.retiring.pop_front();
    }

    if(catalog.GetDecalTextureSwapSerial() == library.swapSerial)
    {
        return;
    }

    library.swapSerial = catalog.GetDecalTextureSwapSerial();

    // Bounded by the decal material table (1,024 rows of four textures), and only after a swap.
    for(std::uint32_t row = 0; row < library.rowTextures.size(); ++row)
    {
        GPUDecalMaterial& material = library.rows[row];
        bool changed = false;

        for(std::size_t slot = 0; slot < 4; ++slot)
        {
            Texture* texture = library.rowTextures[row][slot];

            if(!texture || library.rowStates[row] != DecalMaterialLibrary::RowState::Ready ||
                DecalTextureIndex(material, slot) == texture->GetDescriptorIndex())
            {
                continue;
            }

            DecalTextureIndex(material, slot) = texture->GetDescriptorIndex();
            changed = true;
            // The old lease holds the replaced resource and descriptor.
            Texture::Dependency& lease = library.leaseByTexture[texture];
            library.retiring.emplace_back(library.captures, std::move(lease));
            lease = texture->Retain();
        }

        if(changed)
        {
            m_decalNewMaterialRows.push_back(row);
        }
    }
}

bool FileSceneRuntime::CaptureSceneDecals(DecalFrameInput& frame, FileSceneAssetCatalog& catalog,
    const std::filesystem::path& projectRoot, const ProjectAssetRegistry& registry, std::string& error) const
{
    frame = DecalFrameInput{};
    error.clear();

    if(std::this_thread::get_id() != m_ownerThread)
    {
        error = "Scene decals must be captured on the scene owner thread.";
        frame.kind = DecalFrameInput::Kind::Full;
        return false;
    }

    // A changed decal material reloads every material: the renderer gets the new table and every decal again.
    DecalMaterialLibrary& library = m_decalMaterialLibrary;

    if(library.revision != m_decalMaterialRevision)
    {
        // Frames in flight may still read the old rows' textures: their descriptors stay held until the next reload.
        std::vector<Texture::Dependency> previous = std::move(library.retained);

        for(auto& [texture, lease] : library.leaseByTexture)
        {
            previous.push_back(std::move(lease));
        }

        for(auto& [capture, lease] : library.retiring)
        {
            previous.push_back(std::move(lease));
        }

        library = DecalMaterialLibrary{};
        library.previousRetained = std::move(previous);
        catalog.SetDecalMipTextures({});
        library.revision = m_decalMaterialRevision;
        m_decalNewMaterialRows.clear();
        m_decalCache.reset();
    }

    RefreshDecalTextureDescriptors(catalog);
    AdvanceLoadingDecalMaterials(catalog, projectRoot, registry);

    const RenderSlotView objects(m_scene);
    const MetadataValidationPass::Fingerprint storage = CaptureMetadataFingerprint();
    const std::uint64_t editRevision = m_fileScene.GetEditRevision();
    const std::uint64_t hierarchyRevision = m_scene.GetHierarchyRevision();
    const bool sameStructure = m_decalCache && m_decalCache->storage == storage && m_decalCache->editRevision == editRevision &&
        m_decalCache->hierarchyRevision == hierarchyRevision && m_decalCache->entryBySlot.size() == objects.Count();
    const bool sameMaterials = m_decalCache && m_decalCache->materialRevision == m_decalMaterialRevision;
    DecalCaptureFailures failures;

    const auto handOverMaterials = [&]()
    {
        if(m_decalNewMaterialRows.empty())
        {
            return;
        }

        frame.materialsChanged = true;
        frame.materials = library.rows;
        frame.dirtyMaterialRows = std::move(m_decalNewMaterialRows);
        frame.textures = library.textures;
        m_decalNewMaterialRows.clear();
    };

    const auto logFailures = [&]()
    {
        if(failures.count != 0)
        {
            // Logged once per distinct first failure: a failing material stays failed until materials reload.
            Log::Warning("Decals: " + std::to_string(failures.count) + " decal(s) without a usable material; first: " +
                failures.first);
        }
    };

    // Phase P3: a level commit or unload batch (an in-place edit) patches the cache with that batch's decals only.
    bool patched = sameStructure;

    if(!sameStructure && sameMaterials)
    {
        patched = PatchDecalStructure(*m_decalCache, frame, catalog, projectRoot, registry, failures);
    }

    // Stage 1: an unchanged scene (or one patched above); revealed levels and moved decals patch only themselves.
    if(patched && sameMaterials)
    {
        DecalCache& cache = *m_decalCache;

        // Decals whose material turned ready (or failed) since: they join (or are dropped) now.
        if(cache.readySerial != library.readySerial)
        {
            cache.readySerial = library.readySerial;
            std::vector<DecalCache::Waiting> waiting = std::move(cache.waiting);
            cache.waiting.clear();

            for(const DecalCache::Waiting& decal : waiting)
            {
                if(decal.slot < objects.Count() && GetSlotEntity(decal.slot) == decal.entity)
                {
                    AddDecalEntry(cache, decal.objectID, decal.entity, decal.decal, decal.slot, nullptr, catalog, projectRoot,
                        registry, failures, frame.decals);
                }
            }
        }

        if(cache.levelRevealRevision != m_levelRevealRevision)
        {
            FlipRevealedDecals(cache, frame);
        }

        std::vector<RenderObjectID> movedSlots;
        const bool known = m_transformSystem && m_transformSystem->TakeDecalChanges(movedSlots);
        const auto consider = [&](std::size_t entry)
        {
            const RenderObjectID slot = cache.slots[entry];

            if(slot == UnmappedSlot || slot >= objects.Count())
            {
                return;
            }

            // An attached decal's own entity moving does not move it (its parent does, below).
            if(cache.instances[entry].dynamic)
            {
                return;
            }

            const Matrix4 current = objects.GetPresentationModel(slot);

            if(std::memcmp(&current, &cache.instances[entry].world, sizeof(Matrix4)) != 0)
            {
                cache.instances[entry].world = current;
                frame.decals.push_back(cache.instances[entry]);
            }
        };

        // Attached decals follow their parents (the transform system reports the decals' own moves only).
        for(const DecalCache::Attached& attached : cache.attached)
        {
            if(attached.parentSlot >= objects.Count() || cache.slots[attached.entry] == UnmappedSlot)
            {
                continue;
            }

            DecalInstance& instance = cache.instances[attached.entry];
            const Matrix4 current = objects.GetPresentationModel(attached.parentSlot) * attached.relative;

            if(std::memcmp(&current, &instance.world, sizeof(Matrix4)) != 0)
            {
                instance.world = current;
                frame.decals.push_back(instance);
            }
        }

        if(known)
        {
            for(const RenderObjectID slot : movedSlots)
            {
                if(slot < cache.entryBySlot.size() && cache.entryBySlot[slot] >= 0)
                {
                    consider(static_cast<std::size_t>(cache.entryBySlot[slot]));
                }
            }
        }
        else
        {
            for(std::size_t entry = 0; entry < cache.instances.size(); ++entry)
            {
                consider(entry);
            }
        }

        // Phase P3: runtime decals that spawned, faded or left.
        CaptureRuntimeDecals(frame, false, catalog, projectRoot, registry, failures);
        frame.kind = frame.decals.empty() && frame.removals.empty() ? DecalFrameInput::Kind::Unchanged :
            DecalFrameInput::Kind::Patch;
        handOverMaterials();
        logFailures();
        return true;
    }

    // Stage 2: the whole set, in document order.
    frame.decals.clear();
    frame.removals.clear();

    if(m_transformSystem)
    {
        std::vector<RenderObjectID> covered;
        m_transformSystem->TakeDecalChanges(covered);
    }

    DecalCache cache;
    cache.readySerial = library.readySerial;
    cache.storage = storage;
    cache.editRevision = editRevision;
    cache.hierarchyRevision = hierarchyRevision;
    cache.structureRevision = m_scene.GetStructureRevision();
    cache.levelRevealRevision = m_levelRevealRevision;
    cache.materialRevision = m_decalMaterialRevision;
    cache.entryBySlot.assign(objects.Count(), -1);
    frame.kind = DecalFrameInput::Kind::Full;
    DecalAuthoredWorlds authored;
    std::vector<DecalInstance> added;
    const auto& mapping = m_objectMapping.idToRuntimeIndex;
    const SceneEcsShadow* shadow = m_ecsShadow.get();

    ForEachAuthored(&SceneObjectDocument::decal, "decal capture", [&](const std::string& objectID, const DecalComponent& decal)
    {
        const auto found = mapping.find(objectID);

        if(found != mapping.end())
        {
            const Ecs::Entity entity = shadow ? shadow->FindEntity(objectID) : Ecs::NullEntity;
            AddDecalEntry(cache, objectID, entity, decal, found->second, &authored, catalog, projectRoot, registry, failures, added);
        }

        return true;
    });

    frame.decals = std::move(added);
    m_decalCache = std::move(cache);
    // Phase P3: the complete set holds the live runtime decals too.
    CaptureRuntimeDecals(frame, true, catalog, projectRoot, registry, failures);
    logFailures();
    handOverMaterials();
    return true;
}

void FileSceneRuntime::AddDecalEntry(DecalCache& cache, const std::string& objectID, Ecs::Entity entity,
    const DecalComponent& decal, RenderObjectID slot, DecalAuthoredWorlds* authored, FileSceneAssetCatalog& catalog,
    const std::filesystem::path& projectRoot, const ProjectAssetRegistry& registry, DecalCaptureFailures& failures,
    std::vector<DecalInstance>& added) const
{
    const RenderSlotView objects(m_scene);

    if(decal.material.empty() || slot >= objects.Count())
    {
        return;
    }

    const SceneEcsShadow* shadow = m_ecsShadow.get();
    const auto* owner = shadow && entity != Ecs::NullEntity ? shadow->Registry().TryGet<SceneEcs::LevelOwner>(entity) : nullptr;
    const std::uint32_t ownerLevel = owner ? static_cast<std::uint32_t>(owner->levelIndex) : 0u;
    std::uint32_t row = 0;
    bool loading = false;
    std::string materialError;

    if(!ResolveDecalMaterial(decal.material, catalog, projectRoot, registry, row, loading, materialError))
    {
        // Phase P3: its material's textures are still loading; it joins once they are resident.
        if(loading)
        {
            cache.waiting.push_back({objectID, entity, slot, ownerLevel, decal});
        }
        else if(failures.count++ == 0)
        {
            failures.first = "decal " + objectID + " material " + decal.material + ": " + materialError;
        }

        return;
    }

    const DecalMaterialLibrary& library = m_decalMaterialLibrary;
    DecalInstance instance;
    instance.key = DecalInstanceKey(objectID);
    instance.owner = ownerLevel;
    instance.world = objects.GetPresentationModel(slot);
    instance.priority = decal.priority;
    instance.receiverMask = static_cast<std::uint8_t>(decal.receiverMask & 0xFFu);
    instance.angleFadeStartDegrees = decal.angleFadeStartDegrees;
    instance.angleFadeEndDegrees = decal.angleFadeEndDegrees;
    instance.depthFade = decal.depthFade;
    instance.opacity = decal.opacity;
    instance.materialRow = row;
    instance.blendMode = library.blendModes[row];
    // Phase P3: a hidden level's decals are resident (listed in their cells) but not visible until its reveal.
    instance.visible = shadow && entity != Ecs::NullEntity ? IsLevelDrawn(entity) : IsLevelDrawn(objectID);

    // Phase P2: an attached decal follows its parent and lands only on the parent's decal groups by default.
    if(!decal.parent.id.empty() && shadow)
    {
        const Ecs::Entity parent = ResolveEntityRef(decal.parent, instance.owner);
        const auto* parentSlot = parent != Ecs::NullEntity ? shadow->Registry().TryGet<SceneEcs::RenderSlot>(parent) : nullptr;
        Matrix4 relative = Matrix4::Identity();
        bool placed = false;

        if(parentSlot && parentSlot->slot < objects.Count())
        {
            const RenderObjectID parentID = static_cast<RenderObjectID>(parentSlot->slot);

            if(authored)
            {
                if(!authored->computed)
                {
                    authored->computed = true;
                    authored->ready = m_scene.ComputeAuthoredWorlds(authored->worlds);
                }

                placed = authored->ready && parentID < authored->worlds.size() && slot < authored->worlds.size();
                relative = placed ? authored->worlds[parentID].Inverse() * authored->worlds[slot] : relative;
            }
            else
            {
                // An object just inserted presents its authored world, as its parent does.
                relative = objects.GetPresentationModel(parentID).Inverse() * instance.world;
                placed = true;
            }

            if(placed)
            {
                DecalCache::Attached attached;
                attached.entry = cache.instances.size();
                attached.parentSlot = parentID;
                attached.relative = relative;
                cache.attached.push_back(attached);
                instance.world = objects.GetPresentationModel(parentID) * relative;
                instance.dynamic = true;
                const std::uint8_t parentGroups = ObjectDecalGroups(objects, parentID);

                if(decal.receiverMask == DecalComponent{}.receiverMask && parentGroups != 0)
                {
                    instance.receiverMask = parentGroups;
                }
            }
        }
    }

    if(slot >= cache.entryBySlot.size())
    {
        cache.entryBySlot.resize(std::size_t{slot} + 1, -1);
    }

    const std::size_t entry = cache.instances.size();
    cache.entryBySlot[slot] = static_cast<std::int32_t>(entry);
    cache.slots.push_back(slot);
    cache.instances.push_back(instance);
    cache.entriesByOwner[instance.owner].push_back(entry);
    // The level's drawn state now (a level unloaded and loaded again starts from its new state).
    const SceneLevels::LevelRow* level = m_levelTable.Find(instance.owner);
    cache.ownerDrawn[instance.owner] = !level || level->Drawn();
    added.push_back(instance);
}

bool FileSceneRuntime::PatchDecalStructure(DecalCache& cache, DecalFrameInput& frame, FileSceneAssetCatalog& catalog,
    const std::filesystem::path& projectRoot, const ProjectAssetRegistry& registry, DecalCaptureFailures& failures) const
{
    const InPlaceStructureEdit& edit = m_lastInPlaceStructureEdit;
    const RenderSlotView objects(m_scene);
    const MetadataValidationPass::Fingerprint storage = CaptureMetadataFingerprint();
    const SceneEcsShadow* shadow = m_ecsShadow.get();
    const bool patchable = shadow && IsEcsRegistryCurrent() && cache.storage.document == storage.document &&
        cache.storage.archive == storage.archive && cache.structureRevision == edit.fromStructureRevision &&
        cache.editRevision == edit.fromEditRevision && m_scene.GetStructureRevision() == edit.toStructureRevision &&
        m_fileScene.GetEditRevision() == edit.toEditRevision && cache.entryBySlot.size() <= objects.Count();

    if(!patchable)
    {
        return false;
    }

    // Removed objects' decals leave (their slots are holes until the cache is compacted); attached decals on them stop following.
    for(const RenderObjectID slot : edit.removedSlots)
    {
        for(DecalCache::Attached& attached : cache.attached)
        {
            attached.parentSlot = attached.parentSlot == slot ? UnmappedSlot : attached.parentSlot;
        }

        if(slot >= cache.entryBySlot.size() || cache.entryBySlot[slot] < 0)
        {
            continue;
        }

        const std::size_t entry = static_cast<std::size_t>(cache.entryBySlot[slot]);
        frame.removals.push_back(cache.instances[entry].key);
        cache.slots[entry] = UnmappedSlot;
        cache.entryBySlot[slot] = -1;
        ++cache.holes;
    }

    cache.entryBySlot.resize(objects.Count(), -1);

    if(!cache.waiting.empty() && !edit.removedSlots.empty())
    {
        const std::unordered_set<RenderObjectID> removed(edit.removedSlots.begin(), edit.removedSlots.end());
        std::erase_if(cache.waiting, [&](const DecalCache::Waiting& decal) { return removed.contains(decal.slot); });
    }

    // Inserted objects' decals join (a committing level's hidden until its reveal).
    const Ecs::Registry& entities = shadow->Registry();
    const auto& mapping = m_objectMapping.idToRuntimeIndex;

    for(const RenderObjectID slot : edit.addedSlots)
    {
        const Ecs::Entity entity = GetSlotEntity(slot);
        const DecalComponent* decal = entity != Ecs::NullEntity ? entities.TryGet<DecalComponent>(entity) : nullptr;

        if(!decal || entities.Has<SceneEcs::RuntimeEntity>(entity))
        {
            continue;
        }

        const std::string& objectID = shadow->EntityRuntimeID(entity);
        const auto found = mapping.find(objectID);

        if(found == mapping.end() || found->second != slot)
        {
            continue;
        }

        if(cache.entryBySlot[slot] >= 0)
        {
            const std::size_t stale = static_cast<std::size_t>(cache.entryBySlot[slot]);
            frame.removals.push_back(cache.instances[stale].key);
            cache.slots[stale] = UnmappedSlot;
            cache.entryBySlot[slot] = -1;
            ++cache.holes;
        }

        AddDecalEntry(cache, objectID, entity, *decal, slot, nullptr, catalog, projectRoot, registry, failures, frame.decals);
    }

    cache.storage = storage;
    cache.editRevision = m_fileScene.GetEditRevision();
    cache.hierarchyRevision = m_scene.GetHierarchyRevision();
    cache.structureRevision = m_scene.GetStructureRevision();

    // A removal and an insertion of the same key in one batch: the insertion wins.
    if(!frame.removals.empty() && !frame.decals.empty())
    {
        std::unordered_set<std::uint64_t> inserted;

        for(const DecalInstance& instance : frame.decals)
        {
            inserted.insert(instance.key);
        }

        std::erase_if(frame.removals, [&](std::uint64_t key) { return inserted.contains(key); });
    }

    if(cache.holes > 64 && cache.holes > cache.instances.size() / 2)
    {
        CompactDecalCache(cache);
    }

    return true;
}

bool FileSceneRuntime::AreLevelDecalsReady(std::size_t levelRow) const
{
    if(!m_decalCache || m_decalCache->structureRevision != m_scene.GetStructureRevision())
    {
        return false;
    }

    return std::none_of(m_decalCache->waiting.begin(), m_decalCache->waiting.end(), [&](const DecalCache::Waiting& decal)
    {
        return decal.owner == levelRow;
    });
}

void FileSceneRuntime::FlipRevealedDecals(DecalCache& cache, DecalFrameInput& frame) const
{
    cache.levelRevealRevision = m_levelRevealRevision;

    // Bounded by the levels that hold decals; only a level whose drawn state changed touches its entries.
    for(auto& [owner, entries] : cache.entriesByOwner)
    {
        const SceneLevels::LevelRow* row = m_levelTable.Find(owner);
        const bool drawn = !row || row->Drawn();
        bool& was = cache.ownerDrawn[owner];

        if(drawn == was)
        {
            continue;
        }

        was = drawn;

        for(const std::size_t entry : entries)
        {
            const RenderObjectID slot = cache.slots[entry];

            if(slot == UnmappedSlot)
            {
                continue;
            }

            const Ecs::Entity entity = GetSlotEntity(slot);
            const bool visible = drawn && (entity == Ecs::NullEntity || !IsObjectRemoved(entity));

            if(cache.instances[entry].visible != visible)
            {
                cache.instances[entry].visible = visible;
                frame.decals.push_back(cache.instances[entry]);
            }
        }
    }
}

void FileSceneRuntime::CompactDecalCache(DecalCache& cache)
{
    std::vector<std::size_t> newEntry(cache.instances.size(), SIZE_MAX);
    std::vector<DecalInstance> instances;
    std::vector<RenderObjectID> slots;

    for(std::size_t entry = 0; entry < cache.instances.size(); ++entry)
    {
        if(cache.slots[entry] != UnmappedSlot)
        {
            newEntry[entry] = instances.size();
            instances.push_back(cache.instances[entry]);
            slots.push_back(cache.slots[entry]);
        }
    }

    std::fill(cache.entryBySlot.begin(), cache.entryBySlot.end(), -1);

    for(std::size_t entry = 0; entry < slots.size(); ++entry)
    {
        cache.entryBySlot[slots[entry]] = static_cast<std::int32_t>(entry);
    }

    std::erase_if(cache.attached, [&](const DecalCache::Attached& attached) { return newEntry[attached.entry] == SIZE_MAX; });

    for(DecalCache::Attached& attached : cache.attached)
    {
        attached.entry = newEntry[attached.entry];
    }

    for(auto& [owner, entries] : cache.entriesByOwner)
    {
        std::erase_if(entries, [&](std::size_t entry) { return newEntry[entry] == SIZE_MAX; });

        for(std::size_t& entry : entries)
        {
            entry = newEntry[entry];
        }
    }

    std::erase_if(cache.entriesByOwner, [](const auto& owner) { return owner.second.empty(); });
    cache.instances = std::move(instances);
    cache.slots = std::move(slots);
    cache.holes = 0;
}
