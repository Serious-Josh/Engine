#include "Scene/FileSceneRuntime.h"

#include "Core/Log.h"
#include "Project/ProjectPaths.h"
#include "Renderer/ColorSpace.h"
#include "Renderer/Matter/MatterReference.h"
#include "Renderer/MaterialTextureInterpretations.h"
#include "Renderer/Mesh.h"
#include "Scene/FileSceneAssetCatalog.h"
#include "Scene/Matter/MatterSubstanceRows.h"
#include "Scene/SceneEcsComponents.h"
#include "Scene/SceneEcsShadow.h"
#include "assets/ArchiveCookedMeshProvider.h"
#include "assets/AssetRecord.h"
#include "assets/CookedScene.h"
#include "assets/ProjectAssetRegistry.h"
#include "assets/ProjectAssetResolver.h"
#include "assets/SubstanceAsset.h"

#include <algorithm>
#include <cmath>
#include <thread>
#include <unordered_map>
#include <unordered_set>

// Matter MP0 (build/matter/Matter_Design_MP0_Extract.md §7-§8): the scene's particle volumes and emitters for the renderer.

namespace
{
    Vector3 Column(const Matrix4& matrix, int column)
    {
        return {matrix.m[0][column], matrix.m[1][column], matrix.m[2][column]};
    }

    bool Finite(const Matrix4& matrix)
    {
        for(const auto& row : matrix.m)
        {
            for(const float value : row)
            {
                if(!std::isfinite(value))
                {
                    return false;
                }
            }
        }

        return true;
    }

    Vector3 TransformPoint(const Matrix4& model, float x, float y, float z)
    {
        return {model.m[0][0] * x + model.m[0][1] * y + model.m[0][2] * z + model.m[0][3],
            model.m[1][0] * x + model.m[1][1] * y + model.m[1][2] * z + model.m[1][3],
            model.m[2][0] * x + model.m[2][1] * y + model.m[2][2] * z + model.m[2][3]};
    }

    // The emitter's rigid pose: unit axes (scale removed), then its position.
    Matrix4 RigidPose(const Matrix4& world)
    {
        Matrix4 pose = world;

        for(int column = 0; column < 3; ++column)
        {
            const Vector3 axis = Column(world, column);
            const float length = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
            const float scale = length > 1.0e-8f ? 1.0f / length : 0.0f;

            for(int row = 0; row < 3; ++row)
            {
                pose.m[row][column] *= scale;
            }
        }

        pose.m[3][0] = pose.m[3][1] = pose.m[3][2] = 0.0f;
        pose.m[3][3] = 1.0f;
        return pose;
    }

    // The box's volume (the unit cube under `world`): |det| of its 3 x 3.
    float BoxVolume(const Matrix4& world)
    {
        const auto& m = world.m;
        return std::abs(m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
            m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]));
    }
}

bool FileSceneRuntime::ResolveSubstance(std::string_view reference, FileSceneAssetCatalog& catalog,
    const std::filesystem::path& projectRoot, const ProjectAssetRegistry& registry, std::uint32_t& row) const
{
    SubstanceLibrary& library = m_substanceLibrary;

    if(const auto found = library.rowByReference.find(reference); found != library.rowByReference.end())
    {
        row = found->second;
        return true;
    }

    if(library.failed.contains(reference))
    {
        return false;
    }

    std::string error;
    const auto fail = [&](std::string message)
    {
        Log::Warning("Matter: substance " + std::string(reference) + " cannot be used (" + message + "); its emitters emit nothing.");
        library.failed.emplace(reference);
        return false;
    };

    // The particles' substance index is 8 bits (MatterGpuTypes.h).
    if(library.rows.size() >= 256)
    {
        return fail("more than 256 substances in the scene");
    }

    const auto id = AssetID::ParseReference(reference);

    if(!id)
    {
        return fail("not a canonical substance reference");
    }

    SubstanceData data;

    if(const auto& archive = catalog.ArchiveSource())
    {
        // A packaged game: the cook stored the substance as a Resource entry (CookedSurface::CookDependencies).
        try
        {
            const std::vector<std::byte> bytes = archive->provider->ReadEntry(*id, EngineAssetPak::Type::Resource,
                Substances::PackagedPayloadVersion, Substances::PackagedLimit);

            if(!Substances::DecodePackaged(bytes, data, &error))
            {
                return fail(error);
            }
        }
        catch(const std::exception& exception)
        {
            return fail(std::string("the packaged substance cannot be read: ") + exception.what());
        }
    }
    else
    {
        const auto* record = registry.Find(*id);

        if(!record || record->type != AssetType::Substance)
        {
            return fail("not a registered substance");
        }

        const ProjectPaths paths(projectRoot);
        const AssetResolution resolved = ProjectAssetResolver::Resolve(paths, registry, *id);

        if(resolved.status != AssetAvailability::Available || !Substances::LoadFromFile(resolved.resolvedPath, data, &error))
        {
            return fail(error.empty() ? "the substance file is unavailable" : error);
        }
    }

    MatterSubstanceGpu gpu = MatterSubstanceRow(data);
    const bool aerosol = data.aerosolRadius > 0.0f && data.foldDensityPerKg > 0.0f;
    row = static_cast<std::uint32_t>(library.rows.size());
    library.rows.push_back(gpu);
    library.rowByReference.emplace(std::string(reference), row);
    // MP4: the impact mark (none without a decal material).
    library.marks.resize(library.rows.size());
    library.marks[row] = MatterSubstanceMark{data.impactDecal, data.markSize, data.markLifetime};

    // MP3a: an aerosol substance's glint motes, a row of their own right after it (MatterReference::GlintSubstance): massless, a
    // short life, a strong forward-scattering phase, the substance's look and readability.
    // (Without room for it, the substance makes no glints.)
    std::uint32_t glintRow = MatterGpu::NoRow;

    if(aerosol && library.rows.size() < 256)
    {
        glintRow = static_cast<std::uint32_t>(library.rows.size());
        library.rows[row].glintRow = glintRow;
        library.rows.push_back(MatterReference::GlintSubstance(gpu));
    }

    if(!data.appearance.spriteTexture.empty())
    {
        library.pendingSprites.emplace_back(row, data.appearance.spriteTexture);

        if(glintRow != MatterGpu::NoRow)
        {
            library.pendingSprites.emplace_back(glintRow, data.appearance.spriteTexture);
        }
    }

    // MP1: the substances it turns into (frozen, melted, burned to), resolved after its own row exists so that cycles (water <-> ice)
    // end; one that cannot be used leaves no row (the change does not happen).
    const auto linked = [&](const std::string& target)
    {
        std::uint32_t targetRow = MatterGpu::NoRow;

        if(!target.empty() && !ResolveSubstance(target, catalog, projectRoot, registry, targetRow))
        {
            targetRow = MatterGpu::NoRow;
        }

        return targetRow;
    };
    const std::uint32_t frozenRow = linked(data.frozenSubstance);
    const std::uint32_t meltedRow = linked(data.meltedSubstance);
    const std::uint32_t productRow = linked(data.productSubstance);
    library.rows[row].frozenRow = frozenRow;
    library.rows[row].meltedRow = meltedRow;
    library.rows[row].productRow = productRow;
    return true;
}

std::size_t FileSceneRuntime::MatterLevelRow(std::string_view id) const
{
    if(!m_ecsShadow)
    {
        return 0;
    }

    const Ecs::Entity entity = m_ecsShadow->FindEntityOrSpawned(id);
    const auto* owner = entity == Ecs::NullEntity ? nullptr : m_ecsShadow->Registry().TryGet<SceneEcs::LevelOwner>(entity);
    return owner ? owner->levelIndex : 0;
}

bool FileSceneRuntime::MatterLevelRevealed(std::size_t row) const
{
    const SceneLevels::LevelRow* level = row != 0 ? m_levelTable.Find(row) : nullptr;
    return !level || level->revealed;
}

std::string FileSceneRuntime::MatterSubstanceReference(std::uint32_t row) const
{
    for(const auto& [reference, index] : m_substanceLibrary.rowByReference)
    {
        if(index == row)
        {
            return reference;
        }
    }

    return {};
}

std::optional<std::uint32_t> FileSceneRuntime::MatterSubstanceRowOf(std::string_view reference) const
{
    const auto found = m_substanceLibrary.rowByReference.find(reference);
    return found != m_substanceLibrary.rowByReference.end() ? std::optional<std::uint32_t>(found->second) : std::nullopt;
}

bool FileSceneRuntime::IsLevelMatterReady(std::size_t levelRow) const
{
    if(!m_matterCaptured)
    {
        return true;
    }

    const auto found = m_matterUnrevealedRows.find(levelRow);

    if(found == m_matterUnrevealedRows.end())
    {
        return true;
    }

    return std::none_of(m_substanceLibrary.pendingSprites.begin(), m_substanceLibrary.pendingSprites.end(),
        [&](const std::pair<std::uint32_t, std::string>& pending)
    {
        return std::find(found->second.begin(), found->second.end(), pending.first) != found->second.end();
    });
}

void FileSceneRuntime::CaptureMatter(MatterFrameInput& frame, FileSceneAssetCatalog& catalog, const std::filesystem::path& projectRoot,
    const ProjectAssetRegistry& registry) const
{
    frame.volumes.clear();
    frame.emitters.clear();
    frame.substances.clear();
    m_matterOrphanEmitters.clear();

    if(std::this_thread::get_id() != m_ownerThread)
    {
        return;
    }

    m_matterCaptured = true;
    m_matterUnrevealedRows.clear();

    if(m_substanceLibrary.revision != m_substanceRevision)
    {
        m_substanceLibrary = SubstanceLibrary{};
        m_substanceLibrary.revision = m_substanceRevision;
    }

    // MP6: substances scripts asked for (Matter::SpawnBurst), loaded once.
    for(const std::string& reference : m_matterRequestedSubstances)
    {
        std::uint32_t row = MatterGpu::NoRow;
        ResolveSubstance(reference, catalog, projectRoot, registry, row);
    }

    m_matterRequestedSubstances.clear();

    // AIR humidity H2: the Mist Emitters' substances, resolved here (where the catalog and registry are) for CaptureMistEmitters.
    {
        std::vector<ComponentSource<MistEmitterComponent>> mistSources;
        CollectSources(&SceneObjectDocument::mistEmitter, mistSources);
        m_mistSubstanceKinds.clear();

        for(const ComponentSource<MistEmitterComponent>& source : mistSources)
        {
            const std::string& reference = source.component->substance;
            std::uint32_t row = MatterGpu::NoRow;

            if(reference.empty() || m_mistSubstanceKinds.contains(reference) ||
                !ResolveSubstance(reference, catalog, projectRoot, registry, row) || row >= m_substanceLibrary.rows.size())
            {
                continue;
            }

            const MatterSubstanceGpu& gpu = m_substanceLibrary.rows[row];
            MistSubstanceKind kind;
            kind.water = gpu.liquid != 0u;
            kind.color[0] = gpu.foldColor[0];
            kind.color[1] = gpu.foldColor[1];
            kind.color[2] = gpu.foldColor[2];
            m_mistSubstanceKinds.emplace(reference, kind);
        }
    }

    if(m_substanceLibrary.revision != m_substanceRevision)
    {
        m_substanceLibrary = SubstanceLibrary{};
        m_substanceLibrary.revision = m_substanceRevision;
    }

    std::vector<ComponentSource<MatterVolumeComponent>> volumeSources;
    CollectSources(&SceneObjectDocument::matterVolume, volumeSources);
    // MP1: a volume of a loaded but inactive level is kept, frozen (its particles wait; nothing runs).
    std::vector<ComponentSource<MatterVolumeComponent>> activeVolumeSources = volumeSources;
    DropInactiveLevels(activeVolumeSources);
    std::unordered_set<std::string_view> activeVolumeIds;

    for(const ComponentSource<MatterVolumeComponent>& source : activeVolumeSources)
    {
        activeVolumeIds.emplace(source.id);
    }

    if(volumeSources.empty())
    {
        // No volume: Matter costs nothing (the emitters are not even collected; none could emit).
        return;
    }

    std::unordered_map<std::string_view, std::size_t> volumeById;

    for(const ComponentSource<MatterVolumeComponent>& source : volumeSources)
    {
        const MatterVolumeComponent& component = *source.component;

        if(!component.enabled || !ValidateMatterVolume(component) || !Finite(source.current) || BoxVolume(source.current) <= 1.0e-9f)
        {
            continue;
        }

        // MP6 (design 12.2): a level not revealed yet runs no Matter; its substances load now so that its reveal finds them ready.
        if(const std::size_t levelRow = MatterLevelRow(source.id); !MatterLevelRevealed(levelRow))
        {
            for(const std::string* reference : {&component.unfoldSubstance, &component.mistDepositSubstance})
            {
                std::uint32_t row = MatterGpu::NoRow;

                if(!reference->empty() && ResolveSubstance(*reference, catalog, projectRoot, registry, row))
                {
                    m_matterUnrevealedRows[levelRow].push_back(row);
                }
            }

            continue;
        }

        MatterVolumeInput volume;
        volume.key = MatterObjectKey(source.id);
        volume.world = source.current;
        volume.edge = static_cast<std::uint32_t>(component.edge);
        volume.capacity = component.capacity;
        volume.importanceBias = component.importanceBias;
        volume.tier = static_cast<std::uint32_t>(component.tier);
        volume.airCoupling = component.airCoupling;
        volume.halfResolution = component.halfResolution;
        volume.frozen = !activeVolumeIds.contains(source.id);
        // MP6 (design §11): one weather volume (the first; it follows the camera), and Save State.
        volume.save = component.save;

        if(component.weather)
        {
            if(std::any_of(frame.volumes.begin(), frame.volumes.end(), [](const MatterVolumeInput& other) { return other.weather; }))
            {
                continue;
            }

            volume.weather = true;
            volume.edge = MatterGpu::EdgeWrap;
            volume.weatherPrecipitation = static_cast<std::uint32_t>(component.weatherPrecipitation);
            volume.weatherRate = component.weatherRate;
        }

        // MP3 (design 8.2): an Unfold volume's substance row (resolved like an emitter's).
        if(component.unfold && !component.unfoldSubstance.empty())
        {
            std::uint32_t row = 0;

            if(ResolveSubstance(component.unfoldSubstance, catalog, projectRoot, registry, row))
            {
                volume.unfoldRow = row;
                volume.unfoldThreshold = component.unfoldThreshold;
            }
        }

        // MP4 (MD17, MD21): the mist settles and condenses, beading into drops of this substance.
        if(component.mistDeposit && !component.mistDepositSubstance.empty())
        {
            std::uint32_t row = MatterGpu::NoRow;

            if(ResolveSubstance(component.mistDepositSubstance, catalog, projectRoot, registry, row))
            {
                volume.mistDepositRow = row;
            }
        }

        volumeById.emplace(source.id, frame.volumes.size());
        frame.volumes.push_back(volume);
    }

    // No volume running, or every volume frozen: nothing runs (frozen ranges are kept); no emitter is captured.
    const bool runs = !frame.volumes.empty() &&
        !std::all_of(frame.volumes.begin(), frame.volumes.end(), [](const MatterVolumeInput& volume) { return volume.frozen; });

    if(!runs && m_matterUnrevealedRows.empty() && m_substanceLibrary.pendingSprites.empty())
    {
        return;
    }

    std::vector<ComponentSource<MatterEmitterComponent>> emitterSources;
    CollectSources(&SceneObjectDocument::matterEmitter, emitterSources);
    DropInactiveLevels(emitterSources);
    // MP6 (design 12.2): an unrevealed level's emitters emit nothing yet; their substances load for its reveal.
    std::erase_if(emitterSources, [&](const ComponentSource<MatterEmitterComponent>& source)
    {
        const std::size_t levelRow = MatterLevelRow(source.id);

        if(MatterLevelRevealed(levelRow))
        {
            return false;
        }

        std::uint32_t row = MatterGpu::NoRow;

        if(source.component->enabled && !source.component->substance.empty() &&
            ResolveSubstance(source.component->substance, catalog, projectRoot, registry, row))
        {
            m_matterUnrevealedRows[levelRow].push_back(row);
        }

        return true;
    });

    if(!runs)
    {
        emitterSources.clear();
    }

    // The volume boxes' inverses, for the containment fallback.
    std::vector<Matrix4> inverses;
    inverses.reserve(frame.volumes.size());

    for(const MatterVolumeInput& volume : frame.volumes)
    {
        inverses.push_back(volume.world.Inverse());
    }

    for(const ComponentSource<MatterEmitterComponent>& source : emitterSources)
    {
        const MatterEmitterComponent& component = *source.component;

        if(!component.enabled || !ValidateMatterEmitter(component) || !Finite(source.current))
        {
            continue;
        }

        // Its own volume, or its nearest ancestor's (the ECS hierarchy).
        std::optional<std::size_t> volumeIndex;

        if(const auto own = volumeById.find(source.id); own != volumeById.end())
        {
            volumeIndex = own->second;
        }
        else if(m_ecsShadow)
        {
            const Ecs::Registry& ecs = m_ecsShadow->Registry();
            Ecs::Entity entity = m_ecsShadow->FindEntityOrSpawned(source.id);

            for(int depth = 0; entity != Ecs::NullEntity && depth < 256 && !volumeIndex; ++depth)
            {
                const auto* parent = ecs.TryGet<SceneEcs::Parent>(entity);

                if(!parent || parent->levelNode || parent->entity == Ecs::NullEntity)
                {
                    break;
                }

                entity = parent->entity;

                if(const auto found = volumeById.find(m_ecsShadow->EntityRuntimeID(entity)); found != volumeById.end())
                {
                    volumeIndex = found->second;
                }
            }
        }

        // Else the smallest enabled volume containing its position.
        const Vector3 position = Column(source.current, 3);

        if(!volumeIndex)
        {
            float smallest = 0.0f;

            for(std::size_t index = 0; index < frame.volumes.size(); ++index)
            {
                const Matrix4& inverse = inverses[index];
                // A weather volume follows the camera: no emitter falls into it by containment.
                bool inside = !frame.volumes[index].weather;

                for(int axis = 0; axis < 3 && inside; ++axis)
                {
                    const float local = inverse.m[axis][0] * position.x + inverse.m[axis][1] * position.y + inverse.m[axis][2] * position.z +
                        inverse.m[axis][3];
                    inside = std::abs(local) <= 0.5f;
                }

                const float size = BoxVolume(frame.volumes[index].world);

                if(inside && (!volumeIndex || size < smallest))
                {
                    volumeIndex = index;
                    smallest = size;
                }
            }
        }

        if(!volumeIndex)
        {
            m_matterOrphanEmitters.push_back(source.id);
            continue;
        }

        std::uint32_t substance = 0;

        if(component.substance.empty() || !ResolveSubstance(component.substance, catalog, projectRoot, registry, substance))
        {
            continue;
        }

        MatterEmitterInput emitter;
        emitter.key = MatterObjectKey(source.id);
        emitter.volumeKey = frame.volumes[*volumeIndex].key;
        emitter.pose = RigidPose(source.current);
        emitter.substance = substance;
        emitter.shape = static_cast<std::uint32_t>(component.shape);
        emitter.halfExtents = component.halfExtents;
        emitter.radius = component.radius;
        emitter.rate = component.rate;
        emitter.burstCount = component.burstCount;
        emitter.burstInterval = component.burstInterval;
        emitter.capacity = component.capacity;
        emitter.evictOldestAtCap = component.evictOldestAtCap;
        emitter.rateCap = component.rateCap;
        emitter.direction = component.direction;
        emitter.speedMinimum = component.speedMinimum;
        emitter.speedMaximum = component.speedMaximum;
        emitter.spreadDegrees = component.spreadDegrees;
        emitter.temperatureMinimum = component.temperatureMinimum;
        emitter.temperatureMaximum = component.temperatureMaximum;
        emitter.radiusMinimum = component.radiusMinimum;
        emitter.radiusMaximum = component.radiusMaximum;
        emitter.aerosolMassRate = component.aerosolMassRate;
        emitter.aerosolDensityLimit = component.aerosolDensityLimit;
        emitter.twoWay = component.twoWay;
        emitter.airHeating = component.airHeating;
        emitter.foldDistance = component.foldDistance;
        emitter.fadeDistance = component.fadeDistance;
        emitter.parcelFoldSpeed = component.parcelFoldSpeed;
        emitter.liftFromSurfaces = component.liftFromSurfaces;
        frame.emitters.push_back(emitter);
    }

    // MP4 (MD17): Matter Surfaces' world boxes (the mesh's bounds; the object's unit box without a mesh) and temperatures.
    frame.temperatureBoxes.clear();
    std::vector<ComponentSource<MatterSurfaceComponent>> surfaceSources;
    CollectSources(&SceneObjectDocument::matterSurface, surfaceSources);
    const auto& slots = m_scene.GetSlots();

    for(const ComponentSource<MatterSurfaceComponent>& source : surfaceSources)
    {
        if(!source.component->enabled || !Finite(source.current) ||
            frame.temperatureBoxes.size() >= MatterReference::TemperatureBoxes)
        {
            continue;
        }

        Vector3 localMinimum{-0.5f, -0.5f, -0.5f};
        Vector3 localMaximum{0.5f, 0.5f, 0.5f};

        if(const auto slot = m_objectMapping.idToRuntimeIndex.find(source.id); slot != m_objectMapping.idToRuntimeIndex.end())
        {
            const Mesh* mesh = slots[slot->second].GetMesh();

            if(mesh && mesh->GetBounds().valid)
            {
                const MeshBounds local = mesh->GetRenderBounds();
                localMinimum = {local.min.x, local.min.y, local.min.z};
                localMaximum = {local.max.x, local.max.y, local.max.z};
            }
        }

        MatterTemperatureBox box;
        box.minimum = {1.0e30f, 1.0e30f, 1.0e30f};
        box.maximum = {-1.0e30f, -1.0e30f, -1.0e30f};

        for(int corner = 0; corner < 8; ++corner)
        {
            const Vector3 point = TransformPoint(source.current, (corner & 1) ? localMaximum.x : localMinimum.x,
                (corner & 2) ? localMaximum.y : localMinimum.y, (corner & 4) ? localMaximum.z : localMinimum.z);
            box.minimum = {(std::min)(box.minimum.x, point.x), (std::min)(box.minimum.y, point.y), (std::min)(box.minimum.z, point.z)};
            box.maximum = {(std::max)(box.maximum.x, point.x), (std::max)(box.maximum.y, point.y), (std::max)(box.maximum.z, point.z)};
        }

        box.kelvin = source.component->temperature + 273.15f;
        // AIR humidity H3: the surface skin's thermal mass (AirHumidity::ThermalMasses).
        static constexpr float ThermalMasses[4] = {4000.0f, 8000.0f, 30000.0f, 200000.0f};
        box.thermalMass = ThermalMasses[(std::min)(static_cast<std::uint32_t>(source.component->thermalMass), 3u)];
        frame.temperatureBoxes.push_back(box);
    }

    std::sort(m_matterOrphanEmitters.begin(), m_matterOrphanEmitters.end());

    // MP2: sprite atlases. A row draws its procedural shape until its texture is resident; a texture that fails keeps it so (logged).
    if(!m_substanceLibrary.pendingSprites.empty())
    {
        const ProjectPaths paths(projectRoot);

        std::erase_if(m_substanceLibrary.pendingSprites, [&](const std::pair<std::uint32_t, std::string>& pending)
        {
            Texture* texture = nullptr;
            std::string error;
            const auto state = catalog.RequestDecalTexture(pending.second, MaterialTextureInterpretations::Decal[0], paths, registry,
                texture, error);

            if(state == FileSceneAssetCatalog::DecalTextureState::Pending)
            {
                return false;
            }

            if(state == FileSceneAssetCatalog::DecalTextureState::Failed || !texture)
            {
                Log::Warning("Matter: sprite texture " + pending.second + ": " + error + " (the procedural shape is drawn).");
                return true;
            }

            m_substanceLibrary.leaseByTexture.try_emplace(texture, texture->Retain());
            m_substanceLibrary.rows[pending.first].spriteTexture = texture->GetDescriptorIndex();

            if(std::find(m_substanceLibrary.spriteTextures.begin(), m_substanceLibrary.spriteTextures.end(), texture) ==
                m_substanceLibrary.spriteTextures.end())
            {
                m_substanceLibrary.spriteTextures.push_back(texture);
            }

            return true;
        });
    }

    frame.substances = m_substanceLibrary.rows;
    frame.spriteTextures = m_substanceLibrary.spriteTextures;
    frame.marks = m_substanceLibrary.marks;
    frame.marks.resize(frame.substances.size());
}
