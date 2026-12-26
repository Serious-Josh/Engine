#pragma once

#include "Scene/LevelStaging.h"
#include "Core/JobPool.h"
#include "Scene/FileScene.h"
#include "Scene/SceneDocumentAdapter.h"
#include "Renderer/EditorColliderOverlay.h"
#include "Scene/Scene.h"
#include "Scene/SceneViewSettings.h"
#include "Scene/SceneCommit.h"
#include "Scene/PreparedScene.h"
#include "Scene/SceneHierarchySnapshot.h"
#include "Scene/SceneStructureDelta.h"
#include "Scene/SceneHierarchy.h"
#include "Scene/MeshResidency.h"
#include "Scene/SceneLighting.h"

#include "Scene/SceneEcsShadow.h"
#include "Scene/SceneLevelTable.h"
#include "Ecs/EntityRef.h"
#include "Scene/SceneTransformSystem.h"
#include "Renderer/Decals/DecalScene.h"
#include "Renderer/Matter/MatterFrame.h"
#include "Scene/DecalComponent.h"
#include "Scene/Accumulation/AccumulationBricks.h"
#include "Scene/Accumulation/PaintCanvas.h"
#include "Renderer/Texture.h"

#include <array>
#include <deque>
#include <optional>
#include <memory>
#include <span>
#include <algorithm>
#include <atomic>
#include <functional>
#include <future>
#include <chrono>
#include <string>
#include <map>
#include <set>
#include <unordered_map>
#include <thread>
#include <vector>
#include "assets/AssetID.h"

// Copied document metadata. Identity fields are internal selection checks, not UI labels.
struct SceneObjectMetadata
{
    std::string name;
    std::string meshReference;
    std::string materialReference;
    std::string objectID;
    std::string sceneID;

    RenderObjectID runtimeIndex = 0;

    std::uint64_t runtimeIdentity = 0;
    std::uint64_t structureRevision = 0;

    // Copied presentation metadata; never borrows scene-owned material state.
    std::map<std::string, std::string> materialSlotBindings;

    std::uint64_t bindingRevision = 0;

    // ECS phase 9 (9c-3): a runtime render slot's metadata (FileSceneRuntime::GetRuntimeSlotMetadata) names the spawned entity
    // presenting in it (its handle, with its generation); objectID is then the entity's runtime ID. Null for authored objects.
    Ecs::Entity entity{};

    // Derived from an already validated object mapping; no mutable residency field. ECS phase 9 (9h-5): from the slot's
    // resident binding (a table row, or a candidate's proposed binding).
    std::optional<SceneMeshResidency> GetMeshResidency(const RenderSlotBinding& runtime) const noexcept
    {
        return GetSceneMeshResidency(meshReference, runtime.mesh);
    }

    std::optional<SceneMeshResidency> GetMeshResidency(const RenderSlotRow& runtime) const noexcept
    {
        return GetSceneMeshResidency(meshReference, runtime.GetMesh());
    }
};

// One object's checked Camera replacement inside an atomic multi-object Camera edit.
struct SceneCameraChange
{
    SceneObjectMetadata selection;
    std::optional<CameraComponent> expected;
    std::optional<CameraComponent> replacement;
};

// History restores the exact saved value, including legacy untrimmed names.
enum class SceneObjectNamePolicy { TrimmedInput, ExactHistory };
bool NormalizeSceneObjectName(std::string& name, std::string* errorMessage = nullptr);

struct SceneObjectOrderIdentity
{
    std::string sceneID;
    std::uint64_t runtimeIdentity = 0;
    std::uint64_t structureRevision = 0;
};

struct MaterialAssignmentToken
{
    std::uint64_t runtimeIdentity = 0;
    std::uint64_t transaction = 0;

    bool noOp = false;
    bool operator==(const MaterialAssignmentToken&) const = default;
};

namespace CookedScene { struct ArchiveScene; }
class Renderer;
struct LevelContents;
struct AirMotorInstance;
struct MistEmitterInstance;

// A streaming component with its object's presented world transform.
template<typename Component>
struct StreamingInstance
{
    std::string objectID;
    Component component;
    Matrix4 world;
};

enum class PhysicsPresentationReadiness { Ready, Retry, Stale, Failed };

// Identifies one accepted presentation, rather than just a compatible scene.
// Replacements issue a new revision, so an old owner cannot clear newer poses.
class PhysicsPresentationLease
{
    friend class FileSceneRuntime;
    std::uint64_t runtimeIdentity = 0;
    std::uint64_t rendererLifetime = 0;
    std::uint64_t revision = 0;
};

// Opaque, value-owned registration evidence. Capture with the exact document
// used to create a session; matching stable-ID strings alone are insufficient.
class PhysicsPresentationAssociation
{
    friend class FileSceneRuntime;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class PresentationTransformVerification;
#endif
public:
    // ECS phase 9 (9c-1): the simulation owner keeps only this serial (the runtime keeps the one accepted association).
    std::uint64_t GetSerial() const noexcept
    {
        return serial;
    }

private:
    std::uint64_t runtimeIdentity = 0;
    std::uint64_t structureRevision = 0;
    std::uint64_t rendererLifetime = 0;
    std::uint64_t materialBindingEpoch = 0;
    // ECS phase 9 (9c-1): no material-table revision. Table publications (texture streaming, parameter and saved revisions,
    // admission) rewrite or append GPU material records under unchanged indices and change no slot binding; binding changes are
    // covered by the binding epoch and each object's binding revision. Debug: the guard below proves it during Play.
#ifndef NDEBUG
    struct MaterialIndexGuard
    {
        std::uint64_t tableRevision = 0;
        // Per slot: the fallback material's GPU index, then each slot material's (in slot-name order), and its binding revision.
        std::vector<std::vector<unsigned int>> indices;
        std::vector<std::uint64_t> bindingRevisions;
    };
    mutable std::optional<MaterialIndexGuard> materialIndexGuard;
#endif
    std::vector<SceneObjectMetadata> objects;
    std::vector<std::optional<Physics::PhysicsComponent>> components;
    std::vector<std::optional<Physics::TriggerColliderComponent>> triggerComponents;
    std::vector<std::optional<Physics::CharacterControllerComponent>> controllerComponents;
    // ECS phase 7 (7a-1): a process-unique serial (an accepted copy of the same association need not be copied again), the pose
    // owners (Physics or Character Controller objects, sorted by object ID, with their slots), and the inputs under which the
    // whole per-object check last passed: while they are unchanged the check's result cannot differ.
    std::uint64_t serial = 0;
    std::vector<std::pair<std::string, RenderObjectID>> poseOwners;
    struct VerifiedInputs
    {
        // ECS phase 8 (8k-3c): the registry's identity and authored count (the document is no longer the key).
        const void* registry = nullptr;
        std::uint64_t registryGeneration = 0;
        std::size_t authoredCount = 0;
        std::uint64_t editRevision = 0;
        std::uint64_t structureRevision = 0;
        std::uint64_t mappingStructureRevision = 0;
        std::vector<std::uint64_t> bindingRevisions;
        // The association the check passed for: a copy (whose contents may differ) is checked again.
        const void* association = nullptr;
        bool operator==(const VerifiedInputs&) const = default;
    };
    mutable std::optional<VerifiedInputs> verified;
};

class FileSceneRuntime
{
public:
    // S0.3: one logically read-only operation (a residency candidate build, poll, handoff or scheduler scan) validates the whole
    // committed scene once, then resolves every GetObjectMetadata lookup inside it from the validated runtime-index table instead
    // of revalidating the scene per call. Owner thread only; nests (an inner pass defers to the active one).
    //
    // A pass must not span a mutation of this runtime. Each lookup checks a structural fingerprint (document and object storage,
    // structure revisions, mapping storage, archive, thread) and falls back to the full per-call validation when it differs, so a
    // pass can only skip repetition, never a check. Debug builds revalidate fully when the pass ends and assert the same outcome.
    class MetadataValidationPass
    {
    public:
        explicit MetadataValidationPass(const FileSceneRuntime& runtime);
        ~MetadataValidationPass();
        MetadataValidationPass(const MetadataValidationPass&) = delete;
        MetadataValidationPass& operator=(const MetadataValidationPass&) = delete;

    private:
        friend class FileSceneRuntime;

        struct Fingerprint
        {
            const void* document = nullptr;
            const void* documentObjects = nullptr;
            std::size_t documentObjectCount = 0;
            std::uint64_t sceneStructureRevision = 0;
            std::size_t renderObjectCount = 0;
            std::uint64_t mappingStructureRevision = 0;
            const void* committedObjects = nullptr;
            const void* archive = nullptr;
            bool operator==(const Fingerprint&) const = default;
        };

        bool Matches(const FileSceneRuntime& runtime) const;
        bool Resolve(std::optional<RenderObjectID> selectedIndex, Ecs::Entity& selected,
            std::string* errorMessage) const;

        const FileSceneRuntime& m_runtime;
        const MetadataValidationPass* m_previous = nullptr;
        bool m_owner = false; // False when an equivalent pass was already active.
        std::thread::id m_thread;
        Fingerprint m_fingerprint;
        std::uint64_t m_editRevision = 0;
        std::uint64_t m_validityEpoch = 0;
        bool m_valid = false;
        std::string m_error;
        mutable std::vector<Ecs::Entity> m_byIndex;
    };

    FileSceneRuntime();
    // T-15: frees its documents (the scene's objects, the live document cache) on a worker; the rest as before.
    ~FileSceneRuntime();
    std::optional<PhysicsPresentationAssociation> AssociatePhysicsPresentation(
        Renderer& renderer, const SceneDocument& registeredDocument, std::string& error) const;
    // World streaming: the accepted association itself after a batch of authored objects joined the scene (`placed`, at their final
    // document positions) or left it (`removed`), under a new serial: the rest of the scene is not captured again. False, with the
    // association unchanged, when it does not describe the scene apart from these objects (the caller associates it whole).
    // Debug compares the result with a whole association.
    bool UpdatePhysicsPresentationMembership(Renderer& renderer, const SceneDocument& registeredDocument,
        std::span<const SceneStructureDelta::PlacedObject> placed, std::span<const std::string> removed, std::string& error);
    // The registry describes the scene as it is now.
    bool IsRegistryCurrent() const noexcept
    {
        return m_ecsShadow && IsEcsRegistryCurrent();
    }
    // Synchronous prepare/accept at the owning main-thread idle boundary.
    // Repeated apply replaces the complete snapshot. Failure preserves active state.
    bool ApplyPhysicsPresentation(Renderer& renderer, const PhysicsPresentationAssociation& association,
        const Physics::RuntimePoseSnapshot& snapshot, std::string& error,
        PhysicsPresentationLease* acceptedLease = nullptr);
    // ECS phase 9 (9c-1): the same against the association this runtime accepted, named by its serial (the simulation owner keeps
    // no copy, so publications that refresh it keep the session). No accepted association or another serial: Stale / false.
    bool ApplyPhysicsPresentation(Renderer& renderer, std::uint64_t associationSerial,
        const Physics::RuntimePoseSnapshot& snapshot, std::string& error,
        PhysicsPresentationLease* acceptedLease = nullptr);
    bool ClearPhysicsPresentation(Renderer& renderer, std::string& error);
    PhysicsPresentationReadiness CheckPhysicsPresentation(Renderer& renderer,
        const PhysicsPresentationAssociation& association, const PhysicsPresentationLease& lease, std::string& error) const;
    PhysicsPresentationReadiness CheckPhysicsPresentation(Renderer& renderer, std::uint64_t associationSerial,
        const PhysicsPresentationLease& lease, std::string& error) const;
    // The serial of the accepted association (0 without one).
    std::uint64_t GetPhysicsPresentationSerial() const noexcept
    {
        return m_activePresentationAssociation ? m_activePresentationAssociation->serial : 0;
    }
    PhysicsPresentationReadiness ClearOwnedPhysicsPresentation(Renderer& renderer,
        const PhysicsPresentationLease& lease, std::string& error);
    bool HasMaterialAssignment() const noexcept
    {
        return m_materialAssignment.has_value();
    }

    std::uint64_t GetRuntimeIdentity() const noexcept
    {
        return m_instanceIdentity;
    }

    std::uint64_t GetHierarchyRevision() const noexcept
    {
        return m_hierarchy.GetRevision();
    }

    // Graph-dependent consumers call this before publishing hierarchy worlds. Fails when the
    // Scene's installed topology no longer matches this runtime's validated hierarchy state or
    // the current document's IDs/parents (for example after a raw EditDocument change).
    bool ValidateHierarchyAssociation(std::string* errorMessage = nullptr) const;
    // What that check last passed for: the registry, the hierarchy's and each level's revision.
    std::vector<std::uint64_t> HierarchyAssociationKey() const;

    FileSceneRuntime(const FileSceneRuntime&) = delete;
    FileSceneRuntime& operator=(const FileSceneRuntime&) = delete;

    // Builds an inactive candidate without changing this runtime. Existing live
    // asset borrows are preserved; caller retains their catalog through GPU cleanup.
    // Asset editor tabs AE6: defaultSlotMaterials (the mesh's default materials, slot id -> material reference) become the
    // new object's slot bindings, for the slots the mesh has.
    std::unique_ptr<FileSceneRuntime> PrepareObjectCreation(
        SceneAssetResolver& resolver, std::string meshReference, const Transform& transform,
        std::string materialReference, std::string name, std::string& objectID,
        std::string* errorMessage = nullptr, const std::map<std::string, std::string>& defaultSlotMaterials = {}) const;

    // Removes one instance from an inactive captured document; surviving asset borrows
    // and live transforms are copied without reloading or destroying catalog assets.
    // Character Controller diagnostics (CM.9) add ground/contact markers only when a snapshot
    // describes exactly the pose currently presented for that object; otherwise only capsules.
    bool CaptureEditorColliderOverlay(const Renderer&, EditorColliderOverlay&, std::string& error,
        std::span<const Physics::CharacterControllerDiagnostics> controllerDiagnostics = {}) const;
    // CAM.5: appends one frustum per Camera object, from this frame's accepted presentation worlds,
    // to an overlay that is empty or already captured for this scene and renderer. Selected runtime
    // indices get the selected style; disabled Cameras the subdued one. A Camera whose world cannot
    // form a view basis is omitted and named in `rejected`; others still draw.
    bool CaptureEditorCameraFrusta(const Renderer&, EditorColliderOverlay&, std::uint32_t viewportWidth,
        std::uint32_t viewportHeight, std::span<const size_t> selectedRuntimeIndices,
        std::vector<std::string>& rejected, std::string& error) const;
    // LIGHT.1: the whole lighting snapshot of the committed scene (editable or archive), from its
    // document and this frame's accepted presentation worlds, resolved by stable object ID. Owner
    // thread only. Nothing is retained; the snapshot holds values only.
    bool CaptureSceneLighting(SceneLightingSnapshot& snapshot, std::string& error) const;
    // M3.5: the same snapshot, shared and rebuilt only when an input changed. It is reused while the document storage and
    // content (the S0.3 storage fingerprint and the edit revision), the hierarchy revision, the scene's lighting settings and
    // every Light's presentation world (compared exactly each call) are unchanged. A rebuilt snapshot carries a new,
    // process-unique `revision`; a reused one keeps its revision, so consumers can skip their own rebuilds. Null (with
    // `error`) where CaptureSceneLighting fails. Owner thread only.
    std::shared_ptr<const SceneLightingSnapshot> CaptureSceneLightingShared(std::string& error) const;

    // Decal phase P0: the frame's decal change for Renderer::SetSceneDecals. An unchanged scene costs a few comparisons; moved
    // decals (the transform system's feed) are a patch of only those; edits, hierarchy and level reveals rebuild the set (the
    // renderer then diffs it, so its GPU work still follows the change). Decal materials load on first use (synchronously,
    // through the asset catalog's texture cache). False on a failure the caller reports; `frame` then removes every decal.
    bool CaptureSceneDecals(DecalFrameInput& frame, FileSceneAssetCatalog& catalog, const std::filesystem::path& projectRoot,
        const ProjectAssetRegistry& registry, std::string& error) const;
    // Post processing: the scene's enabled Post Volumes at their presentation worlds (ScenePostVolumes.cpp). The list of volume
    // objects is cached until an edit, hierarchy or structure change; each call reads their current worlds. Owner thread only.
    void CapturePostVolumes(std::vector<PostProcessSettings::VolumeInstance>& volumes) const;
    // PP3: the render slots of objects whose Render Options turn motion blur off (sorted; cached like the Post Volumes).
    const std::vector<std::uint32_t>& CaptureMotionBlurExclusions() const;
    // A .decalmaterial changed on disk: every decal material reloads at the next capture.
    void InvalidateDecalMaterials() noexcept
    {
        ++m_decalMaterialRevision;
    }

    // Matter MP0 (SceneMatterCapture.cpp): the frame's particle volumes and emitters for Renderer::SetSceneMatter, of the levels
    // shown, at their presented worlds, with the substance rows the emitters name (loaded on first use; a substance that fails is
    // logged once and its emitters emit nothing). An emitter belongs to the volume on its own object or its nearest ancestor's,
    // else to the smallest enabled volume containing it; one outside every volume emits nothing and is listed in
    // GetMatterOrphanEmitters. Cost follows the Matter components in the shown levels. Owner thread only.
    void CaptureMatter(MatterFrameInput& frame, FileSceneAssetCatalog& catalog, const std::filesystem::path& projectRoot,
        const ProjectAssetRegistry& registry) const;
    // The runtime ids of the enabled emitters the last CaptureMatter found outside every volume (sorted).
    const std::vector<std::string>& GetMatterOrphanEmitters() const noexcept
    {
        return m_matterOrphanEmitters;
    }
    // A .substance changed on disk, or the working color space: every substance reloads at the next capture.
    void InvalidateSubstances() noexcept
    {
        ++m_substanceRevision;
    }

    // Decal phase P3 (DC9, SceneRuntimeDecals.cpp): decals a running game spawns (impacts, splats, footprints). A fixed ring of
    // RuntimeDecalCapacity slots, oldest first: when it is full the oldest fade out to make room. Each decal belongs to the Local
    // Level it landed in: it shows while that level is drawn and leaves when the level unloads. The renderer gets only the
    // decals that changed (spawned, fading, removed); they never reset lighting history.
    static constexpr std::uint32_t RuntimeDecalCapacity = 4096;

    struct RuntimeDecalSpawn
    {
        // A decal material: an asset reference (asset:<id>) or its project path (Decals/Splat.decalmaterial).
        std::string material;
        // The decal's box: its unit cube ([-0.5, 0.5]^3) projects along local -Z.
        Matrix4 world = Matrix4::Identity();
        // The owning level's row (0: the World).
        std::uint32_t owner = 0;
        float opacity = 1.0f;
        std::int32_t priority = 0;
        std::uint8_t receiverMask = MaterialDecalGroup::Default;
        // Seconds it lasts before it fades out (0: until something removes it), and how long that fade takes.
        float lifetime = 0.0f;
        float fadeSeconds = 1.0f;
    };

    // The decal's handle; 0 when refused (no material, or its level is not loaded).
    std::uint64_t SpawnRuntimeDecal(const RuntimeDecalSpawn& spawn);
    // A spawned decal's box: `size` metres across, centred on `position`, projecting along -normal (local +Y upright on walls,
    // along world +Z on floors, then turned `rotation` radians about the normal), as deep as half its size (at least 10 cm).
    // False for a zero normal, a size not above 0 or a non-finite position.
    static bool RuntimeDecalWorld(const Vector3& position, const Vector3& normal, float size, float rotation, Matrix4& world);
    // Fades a runtime decal out over `seconds` (0: gone at the next capture); false for a handle that is no longer alive.
    bool FadeRuntimeDecal(std::uint64_t handle, float seconds);
    bool IsRuntimeDecalAlive(std::uint64_t handle) const;
    // Game time: lifetimes run out and fades advance (only the decals that change are visited).
    void AdvanceRuntimeDecals(double deltaSeconds);
    // Every runtime decal leaves (the game stopped).
    void ClearRuntimeDecals();

    std::uint32_t GetRuntimeDecalCount() const noexcept
    {
        return m_runtimeDecals.live;
    }

    bool HasRuntimeDecals(std::uint32_t owner) const
    {
        return m_runtimeDecals.byOwner.contains(owner);
    }

    // A level's runtime decals whose material keeps them in saved games (DecalMaterialData::saveRuntimeDecals); `lifetime` is
    // what is left of it.
    void CollectSavedRuntimeDecals(std::uint32_t owner, std::vector<RuntimeDecalSpawn>& decals) const;
    // Decal phase P4 (SceneAccumulation.cpp): the accumulation volume (grime, soot, dust, wetness, snow and ice in 6.25 cm
    // voxels). Its bricks belong to levels: a level's bricks arrive when it loads (from the loader, its saved file) and leave
    // when it unloads (the unloading hook may keep them first). Splats change it at once; CaptureAccumulation hands the renderer
    // this frame's changes. During Play the bricks are snapshot at the start and restored at the end.
    // Paint canvases (2026-12-23, PaintCanvas.h): a level's canvas tiles travel with its bricks (the loader gives both).
    using AccumulationLoader = std::function<bool(std::uint32_t owner, const std::string& levelID, Accumulation::BrickSet&,
        Accumulation::CanvasLevel&)>;
    using AccumulationUnloading = std::function<void(std::uint32_t owner, const std::string& levelID)>;

    Accumulation::Store& GetAccumulation() noexcept
    {
        return m_accumulation.store;
    }

    const Accumulation::Store& GetAccumulation() const noexcept
    {
        return m_accumulation.store;
    }

    // Who owns a new brick (the level holding its centre); unset: the scene's own row 0.
    void SetAccumulationOwnerLookup(Accumulation::Store::OwnerOf lookup)
    {
        m_accumulation.ownerOf = std::move(lookup);
    }

    // Splats from any writer (brush, scripts, particles, weather); at most Accumulation::SplatsPerFrame a frame are kept.
    void SplatAccumulation(std::span<const Accumulation::Splat> splats);

    // Paint canvases: the store, and dabs from the brush (tiles are owned as bricks are; `snapshot` takes the brush's undo).
    Accumulation::CanvasStore& GetCanvases() noexcept
    {
        return m_accumulation.canvases;
    }

    const Accumulation::CanvasStore& GetCanvases() const noexcept
    {
        return m_accumulation.canvases;
    }

    void PaintCanvases(std::span<const Accumulation::CanvasDab> dabs, Accumulation::CanvasSnapshot* snapshot);
    // Levels that loaded or unloaded since the last call take or give their bricks; then this frame's changes.
    void CaptureAccumulation(Accumulation::FrameInput& frame, const AccumulationLoader& loader,
        const AccumulationUnloading& unloading);
    // The levels whose bricks are in the store (loaded through CaptureAccumulation).
    bool IsAccumulationLoaded(std::uint32_t owner) const
    {
        return m_accumulation.loaded.contains(owner);
    }

    // Every brick leaves and loads again from the loader at the next capture (a new scene, or the files changed).
    void ReloadAccumulation();
    // Play: the bricks as they were at the start come back at the end.
    void BeginAccumulationSession();
    void EndAccumulationSession();
    // Matter MP4: a session is running (Play, or a packaged game): particles may change the accumulation and the paint.
    bool HasAccumulationSession() const noexcept
    {
        return m_accumulation.session.has_value();
    }

    // LIGHT.1: appends one wireframe set per Light (selected Lights last) to an overlay that is
    // empty or already captured for this scene and renderer, like CaptureEditorCameraFrusta.
    // Editable scenes only. A Light whose world is invalid is omitted and named in `rejected`.
    // ECS phase 6 (6c): kept per Light between frames (its world, validity and wireframe models); only Lights whose presented
    // world changed (the transform system's feed) are rebuilt, a document edit (a Light property among them) rebuilds them all,
    // and an in-place structural edit drops the removed Lights. ENGINE_ECS_EXTRACTION=0 builds all of them every frame as
    // before; Debug (ECS check on) compares the result with that whole build every frame.
    bool CaptureEditorLightWireframes(const Renderer&, EditorColliderOverlay&,
        std::span<const size_t> selectedRuntimeIndices, std::vector<std::string>& rejected,
        std::string& error) const;
    // AIR.3 (AirMotorCapture.cpp): the enabled Air Motors of the committed scene (editable or archive) for this frame, from each
    // object's accepted presentation pose; a Moving motor's velocity is its presented motion over `frameSeconds`, and zero for a
    // jump faster than AirMotorTeleportSpeed. Owner thread only.
    static constexpr float AirMotorTeleportSpeed = 60.0f;
    // `activeLevelsOnly`: without those of levels that do not simulate (Play in a World).
    void CaptureAirMotors(double frameSeconds, std::vector<AirMotorInstance>& motors, bool activeLevelsOnly = false) const;
    // AIR.4F F2 (AirMotorCapture.cpp): the enabled Mist Emitters of the committed scene for this frame, from each object's accepted
    // presentation pose, in document order. Owner thread only.
    void CaptureMistEmitters(std::vector<MistEmitterInstance>& emitters, bool activeLevelsOnly = false) const;
    // World streaming: the enabled Streaming Sources and Crossings of the loaded levels. Owner thread only.
    void CaptureStreamingSources(std::vector<StreamingInstance<StreamingSourceComponent>>& sources) const;
    // The enabled ones. Their components are read in place: the pointers last until the scene changes.
    void CaptureStreamingCrossings(std::vector<StreamingInstance<const StreamingCrossingComponent*>>& crossings) const;
    // AIR.3: appends one wireframe set per Air Motor (selected motors last), like CaptureEditorLightWireframes. AIR.4F F2: and per
    // Mist Emitter, its shape and origin.
    bool CaptureEditorAirMotorWireframes(const Renderer&, EditorColliderOverlay&,
        std::span<const size_t> selectedRuntimeIndices, std::vector<std::string>& rejected,
        std::string& error) const;
    bool CaptureObjectDeletionSnapshot(std::string_view objectID, SceneObjectDocument& object,
        size_t& documentIndex, std::string* errorMessage = nullptr) const;
    // Inspector reads: the object CaptureObjectDeletionSnapshot would return, with the same success or failure,
    // without copying the scene document. Hierarchy documents use the full capture.
    bool CaptureObjectInspection(std::string_view objectID, SceneObjectDocument& object) const;
    // One component section's read: succeeds exactly when GetObjectMetadata(runtimeIndex) and then
    // CaptureObjectInspection for its object both would, returning both results. Flat scenes validate once.
    bool InspectSelectedObject(RenderObjectID runtimeIndex, SceneObjectMetadata& metadata,
        SceneObjectDocument& object) const;
    std::unique_ptr<FileSceneRuntime> PrepareObjectDeletion(std::string_view objectID,
        std::string* errorMessage = nullptr, FileSceneAssetCatalog* catalog = nullptr) const;

    std::unique_ptr<FileSceneRuntime> PrepareObjectRestoration(SceneAssetResolver& resolver,
        const SceneObjectDocument& restored, size_t insertionIndex, std::string* errorMessage = nullptr) const;

    const FileScene& GetFileScene() noexcept
    {
        return m_fileScene;
    }

    const FileScene& GetFileScene() const noexcept
    {
        return m_fileScene;
    }

    Scene& GetScene() noexcept
    {
        return m_scene;
    }

    const Scene& GetScene() const noexcept
    {
        return m_scene;
    }

    // ECS phase 9 (9h-3): the scene's camera, viewport exposure, lighting settings and environment reference (were Scene's).
    SceneViewSettings& GetViewSettings() noexcept
    {
        return m_viewSettings;
    }

    const SceneViewSettings& GetViewSettings() const noexcept
    {
        return m_viewSettings;
    }

    const SceneObjectMapping& GetObjectMapping() const noexcept
    {
        return m_objectMapping;
    }

    std::optional<SceneObjectMetadata> GetObjectMetadata(
        RenderObjectID runtimeIndex,
        std::string* errorMessage = nullptr) const;
    std::optional<SceneObjectMetadata> GetObjectMetadata(
        std::string_view objectID, std::string* errorMessage = nullptr) const;

    // ECS phase 6 (6c): the latest in-place structural edit, for readers that keep per-slot data derived from the document
    // (viewport icons): the structure and edit revisions it went from and to, and the slots it removed or added. A reader keyed
    // on exactly the `from` revisions patches those slots instead of rebuilding.
    struct InPlaceStructureEdit
    {
        std::uint64_t fromStructureRevision = 0;
        std::uint64_t toStructureRevision = 0;
        std::uint64_t fromEditRevision = 0;
        std::uint64_t toEditRevision = 0;
        std::vector<RenderObjectID> removedSlots;
        std::vector<RenderObjectID> addedSlots;
    };

    const InPlaceStructureEdit& GetLastInPlaceStructureEdit() const noexcept
    {
        return m_lastInPlaceStructureEdit;
    }

    // ECS phase 6 (6b): deletes `objectIDs` (a parent-closed set: every child of a deleted object is deleted too) in place on the
    // stable slots: the document loses them, their slots become tombstones (inert, TLAS instance masked) retired after their GPU
    // fence, the mapping, hierarchy and registry lose them; no other slot, instance or history changes. False with `error` (and
    // nothing changed) when the edit is not eligible (a composite World, a pending transaction or recording): the caller then uses
    // the membership publication path. The Engine must adopt the new structure revision as rendered.
    bool DeleteObjectsInPlace(Renderer& renderer, std::span<const std::string> objectIDs, std::string& error);
    // ECS phase 6 (6b): appends `object` (a root without mesh, material, slot bindings or Light: an Empty, Camera or Probe Volume
    // object) to the document in place, presented by a retired slot (lowest first). False with `error` and nothing changed when
    // not eligible (no retired slot, a composite World, a pending transaction): the caller then uses the membership path.
    // The presented object is the catalog's prepared Empty (default material, no mesh), as the membership path resolves it.
    bool CreateObjectInPlace(Renderer& renderer, const SceneObjectDocument& object, const RenderSlotValue& prepared, std::string& error);

    // ECS phase 8 (8j): render slots for gameplay-spawned runtime entities. `RuntimeSlotCapacity` retires the slots whose GPU use
    // completed and counts the free ones; `TakeRuntimeSlot` makes the lowest free slot the entity's (an inert root presented at
    // `transform`: no mesh until phase 9 draws spawned meshes) and gives the entity its RenderSlot; `ReleaseRuntimeSlot`
    // tombstones it until `fence` completes. None of them changes the structure revision, the authored mapping or the authored
    // caches (Debug-checked); the scene's runtime-slot revision advances instead.
    std::size_t RuntimeSlotCapacity(Renderer& renderer) noexcept;
    // ... and at Game Play start (a structural change, before the session's physics association): at least `count` free slots,
    // growing the scene and the renderer's membership when fewer are free (slots never grow during Play). False when the
    // scene cannot grow (no membership, a pending transaction); slot-holding spawns are then refused.
    bool ReserveRuntimeSlots(Renderer& renderer, std::size_t count, std::string& error);
    // How many times the slots grew in place (ReserveRuntimeSlots and in-place insertion).
    std::uint64_t GetSlotGrowthCount() const noexcept
    {
        return m_lastSlotGrowth;
    }
    // The renderer's last submitted frame fence (a released runtime slot rests until it completes).
    static std::uint64_t LastSubmissionFence(const Renderer& renderer) noexcept;
    std::optional<RenderObjectID> TakeRuntimeSlot(Ecs::Entity entity, const Transform& transform);
    // ECS phase 9 (9c-3): a slot that presents a mesh also has its TLAS instance masked in `renderer`'s membership, as an
    // in-place deletion does (the binding records stay until the next membership build). Null only for a slot that never had one.
    void ReleaseRuntimeSlot(RenderObjectID slot, std::uint64_t fence, Renderer* renderer) noexcept;
    // ECS phase 9 (9c-3): a live runtime slot's metadata, from its entity's components (MeshRenderer, Name): the slot, the entity,
    // its mesh and material references, the slot's binding revision. None for an authored, free or tombstoned slot, or one whose
    // entity no longer holds it.
    std::optional<SceneObjectMetadata> GetRuntimeSlotMetadata(RenderObjectID slot, std::string* error = nullptr) const;
    // ECS phase 9 (9c-3): presents a live runtime slot pending, as an authored object with a mesh is before residency (6f): its
    // entity's MeshRenderer materials bound (resolved by the catalog: admitted materials only), no mesh, so raster draws nothing
    // and the TLAS keeps the placeholder until a slot-keyed residency publishes the mesh. False (nothing changed) when the slot or
    // entity does not qualify or a material is not admitted.
    bool PresentRuntimeSlotPending(RenderObjectID slot, FileSceneAssetCatalog& catalog, std::string& error);
    // ECS phase 9 (9c-4): the runtime slots presented pending and not yet drawn (the Engine's spawn residency serves them), with
    // when they were presented and how often a publication of them did not draw them. Entries whose slot was released, reused or
    // drawn are dropped by PruneRuntimeSlotsAwaitingMesh (a drawn one is reported to `drawn`).
    struct RuntimeSlotAwaitingMesh
    {
        RenderObjectID slot = 0;
        Ecs::Entity entity{};
        std::chrono::steady_clock::time_point since;
        std::uint64_t sinceFrame = 0;
        int attempts = 0;
        // ECS phase 9 (9c-5): false while a material is still being admitted (the slot is inert, no binding yet); the spawn
        // residency presents it pending (PresentRuntimeSlotPending) once every material is admitted.
        bool bound = true;
    };
    // ECS phase 9 (9c-5): a live runtime slot whose entity's materials are not admitted yet awaits its binding (and its mesh).
    bool AwaitRuntimeSlotBinding(RenderObjectID slot, std::string& error);
    std::vector<RuntimeSlotAwaitingMesh>& GetRuntimeSlotsAwaitingMesh() noexcept
    {
        return m_runtimeSlotsAwaitingMesh;
    }
    // A residency transaction is staged (PrepareMeshResidency*), by any requester.
    bool HasStagedMeshResidency() const noexcept
    {
        return m_meshResidency.has_value();
    }
    void PruneRuntimeSlotsAwaitingMesh(const std::function<void(const RuntimeSlotAwaitingMesh&)>& drawn);
    // The frame serial PresentRuntimeSlotPending stamps entries with (the Engine sets it each frame).
    std::uint64_t m_runtimeSlotFrame = 0;
    // Residency's identity check: an authored selection by its object ID (GetObjectMetadata), a runtime slot's by its slot and
    // entity (the same entity, with the same generation, still holding the same live runtime slot).
    std::optional<SceneObjectMetadata> ResolveResidencySelection(const SceneObjectMetadata& expected, std::string* error = nullptr) const;
    std::optional<SceneObjectMetadata> ResolveResidencyIdentity(std::string_view objectID, Ecs::Entity entity, RenderObjectID slot,
        std::string* error = nullptr) const;
    // The slot's presented pose this frame (a spawned body's), or none (its transform).
    void PresentRuntimeSlot(RenderObjectID slot, const std::optional<Physics::Pose>& pose) noexcept;
    // ECS phase 6 (6f): inserts new root objects (`arriving`: positions in the document after the insertion, ascending) in place:
    // free slots (grown by AppendFreeSlots with headroom when none is left), the document, mapping, forest, registry, transform
    // system and the readers' patches. An object with a mesh is presented pending (no mesh yet); its slot is in `pendingMeshSlots`
    // for the mesh residency path to make resident. False with `error` and nothing changed when not eligible (a parented object,
    // a composite World, an unresolvable material, a pending transaction).
    bool InsertObjectsInPlace(Renderer& renderer, FileSceneAssetCatalog& catalog,
        std::span<const SceneStructureDelta::PlacedObject> arriving, std::vector<RenderObjectID>& pendingMeshSlots,
        std::string& error);
    // ECS phase 9 (9d-3): a composite World's whole-level commit, unbatched (P7 adds the frame budget). `slice` is the level's root
    // and entities as an all-at-once build composes them (ComposeLevelSlice: already validated as a whole); they are inserted in
    // place after the objects of the World and of every loaded level before it (composite order), with the level's row moved
    // Loading -> Committing -> Resident -> Revealed -> Active and its double placement set first. Meshes go pending to the
    // residency path. Refused during Play and when the level is loaded; false with `error` and nothing changed otherwise.
    bool CommitLevel(Renderer& renderer, FileSceneAssetCatalog& catalog, std::size_t levelRow, const PlacementTranslation& placement,
        std::span<const SceneObjectDocument> slice, std::vector<RenderObjectID>& pendingMeshSlots, std::string& error);
    // ECS phase 9 (9e-7, P7): the same commit in batches over frames. BeginLevelCommit takes the slice and moves the row to
    // Committing (nothing is inserted yet); each AdvanceLevelCommit inserts the next batch in document order (parents first) and
    // sizes the following one to the frame budget (`budgetNs`, 0: everything left); the last one moves the row to Active. A
    // committing level is hidden, and while it commits the scene refuses saves, other level loads and unloads, Play, material
    // assignments and membership preparation. A failed batch unloads what was inserted. CancelLevelCommit removes the inserted
    // objects (the row Unloaded). Both call `beforeDelete` with those objects' ids first, as AdvanceLevelUnload does, and leave the
    // deleted ones in GetLastLevelUnloadBatch (empty: nothing had been inserted): a Play session holds them already.
    enum class LevelCommitStep
    {
        Progress,
        Done,
        Failed
    };
    // `componentsValidated`: every object of the slice already passed ValidateSceneObjectComponents.
    bool BeginLevelCommit(std::size_t levelRow, const PlacementTranslation& placement, std::vector<SceneObjectDocument>&& slice,
        std::string& error, bool componentsValidated = false);
    // `reveal`: the last batch also reveals the level (else it stays Resident for RevealLevel, ECS phase 9 9e-9).
    LevelCommitStep AdvanceLevelCommit(Renderer& renderer, FileSceneAssetCatalog& catalog, std::uint64_t budgetNs,
        std::vector<RenderObjectID>& pendingMeshSlots, std::string& error, bool reveal = true,
        const std::function<bool(std::span<const std::string>)>& beforeDelete = {});
    // ECS phase 9 (9e-9): a Resident level revealed (Revealed -> Active, drawn unless eye-hidden); false when not Resident.
    bool RevealLevel(std::size_t levelRow, bool activate = true);
    // Every object of the level with a mesh reference presents its mesh (the residency path landed them).
    bool AreLevelMeshesResident(std::size_t levelRow) const;
    // Decal phase P3: the level's decals are in the decal set (the last decal capture saw the level's objects) and none waits
    // for its decal material's textures. Part of the reveal gate.
    bool AreLevelDecalsReady(std::size_t levelRow) const;
    // Matter MP6 (design 12.2): the level's Matter is ready to reveal: the substances its volumes and emitters name are loaded and
    // their sprite atlases resident (an unrevealed level's Matter does not run; CaptureMatter prepares it). True when Matter has not
    // captured (it is off).
    bool IsLevelMatterReady(std::size_t levelRow) const;
    // Matter MP6 (design 12.2, Save State): a substance row's reference (empty: none, such as a glint row) and a loaded reference's
    // row (nullopt: not loaded by a capture yet), of the last capture's library.
    std::string MatterSubstanceReference(std::uint32_t row) const;
    std::optional<std::uint32_t> MatterSubstanceRowOf(std::string_view reference) const;
    // A script's burst names a substance no capture loaded yet: the next capture loads it.
    void RequestMatterSubstance(const std::string& reference) const
    {
        m_matterRequestedSubstances.insert(reference);
    }
    // The level's references as its registry entities hold them now (the manifest audit's recount).
    LevelManifest CountLevelReferences(std::size_t levelRow) const;
    bool CancelLevelCommit(Renderer& renderer, std::string& error,
        const std::function<bool(std::span<const std::string>)>& beforeDelete = {});
    bool IsLevelCommitting() const noexcept
    {
        return m_levelCommit.has_value();
    }
    // The committing level's row and progress (inserted, total), for the Editor and harnesses.
    std::optional<std::size_t> GetCommittingLevel() const noexcept
    {
        return m_levelCommit ? std::optional<std::size_t>(m_levelCommit->levelRow) : std::nullopt;
    }
    std::pair<std::size_t, std::size_t> GetLevelCommitProgress() const noexcept
    {
        return m_levelCommit ? std::pair<std::size_t, std::size_t>{m_levelCommit->next, m_levelCommit->slice.size()} :
            std::pair<std::size_t, std::size_t>{0, 0};
    }
    // Batch sizes (the adaptive bounds; harnesses force a size with the first and the cap).
    static constexpr std::size_t LevelCommitFirstBatch = 64;
    static constexpr std::size_t LevelCommitMinBatch = 16;
    static constexpr std::size_t LevelCommitMaxBatch = 4096;
    std::size_t m_levelCommitBatchForTesting = 0;
    // The time per object of the last level's first batch, which sizes the next level's (0 before any). A first batch costs more
    // per object than the ones after it.
    double m_firstCommitNsPerObject = 0.0;
    double m_firstUnloadNsPerObject = 0.0;
    // A level's batch size for the budget: the first from the last level's first batch.
    static std::size_t LevelBatchSize(std::uint64_t budgetNs, double nsPerObject)
    {
        return std::clamp(static_cast<std::size_t>(static_cast<double>(budgetNs) / nsPerObject), LevelCommitMinBatch, LevelCommitMaxBatch);
    }
    // ECS phase 9 (9d-3): the level's root and entities deleted in place (tombstones, masked instances), its shadow level removed
    // (GUID table and caches; index and id kept), its row Unloading -> Unloaded. Dirty edits are the caller's to refuse (the dirty
    // pin: FileBackedDemoScene::UnloadCompositeLevel). Refused during Play.
    bool UnloadLevel(Renderer& renderer, std::size_t levelRow, std::string& error,
        const std::function<bool(std::span<const std::string>)>& beforeDelete = {});
    // ECS phase 9 (9e-8, P8): the same unload in batches over frames. BeginLevelUnload moves the row to Unloading (nothing is
    // removed yet) and takes the level's objects in reverse document order (children before their parents); each
    // AdvanceLevelUnload deletes the next batch in place, sized to the frame budget (0: everything left); the last one removes
    // the shadow level and moves the row to Unloaded. While a level unloads, the same refusals as for a commit apply.
    bool BeginLevelUnload(std::size_t levelRow, std::string& error);
    // `beforeDelete`: called with the batch's ids before they are deleted (9f: a Play session removes their scripts and bodies);
    // false fails the batch with nothing deleted.
    LevelCommitStep AdvanceLevelUnload(Renderer& renderer, std::uint64_t budgetNs, std::string& error,
        const std::function<bool(std::span<const std::string>)>& beforeDelete = {});
    // ECS phase 9 (9f): level commits and unloads while a Game Play session presents physics (the runtime streaming path only:
    // every other structural edit stays refused during Play). The last commit batch's objects (positions and documents) and the
    // last unload batch's ids, for the session to follow.
    // `slotReserve`: the render slots a level joining during Play leaves free for what scripts spawn.
    void SetPlayLevelStreaming(bool enabled, std::size_t slotReserve = 0) noexcept
    {
        m_playLevelStreaming = enabled;
        m_playSlotReserve = enabled ? slotReserve : 0;
    }
    bool IsPlayLevelStreaming() const noexcept
    {
        return m_playLevelStreaming;
    }
    // Play: the last batch also cost its session (bodies, scripts) this much; the next batch is sized for both.
    void CountLevelCommitSession(std::uint64_t budgetNs, std::uint64_t sessionNs);
    const std::vector<SceneStructureDelta::PlacedObject>& GetLastLevelCommitBatch() const noexcept
    {
        return m_lastLevelCommitBatch;
    }
    const std::vector<std::string>& GetLastLevelUnloadBatch() const noexcept
    {
        return m_lastLevelUnloadBatch;
    }
    bool IsLevelUnloading() const noexcept
    {
        return m_levelUnload.has_value();
    }
    std::optional<std::size_t> GetUnloadingLevel() const noexcept
    {
        return m_levelUnload ? std::optional<std::size_t>(m_levelUnload->levelRow) : std::nullopt;
    }
    std::pair<std::size_t, std::size_t> GetLevelUnloadProgress() const noexcept
    {
        return m_levelUnload ? std::pair<std::size_t, std::size_t>{m_levelUnload->next, m_levelUnload->ids.size()} :
            std::pair<std::size_t, std::size_t>{0, 0};
    }
    // A level commit or unload under way (the scene's structural refusals).
    bool IsLevelStreaming() const noexcept
    {
        return m_levelCommit.has_value() || m_levelUnload.has_value();
    }
    void MarkInsertedLevelNodeChildren(std::span<const SceneStructureDelta::PlacedObject> arriving,
        std::span<const RenderObjectID> slots) noexcept;
    // ECS phase 7 (7g-3): installs the scene topology with the inserted objects' edges (their slots already present them);
    // false (the scene unchanged) when an edge or world is invalid.
    bool InstallInsertedEdges(std::span<const SceneStructureDelta::PlacedObject> arriving, std::span<const RenderObjectID> slots,
        std::string& error);

    // Its lighting part: the cached snapshot without the deleted Point and Spot Lights (a patch), so the next capture does not
    // rebuild every Light; drops the cache when a Directional or the sun owner goes.
    void RemoveLightsFromCache(std::span<const RenderObjectID> slots) noexcept;
    // Its validated-index part: a parent-closed deletion keeps the scene valid, so only the index's pointers are rebuilt.
    void RebuildValidatedIndexAfterDeletion(bool wasValid) noexcept;
    // The same for a batch: only its slots change.
    void PatchValidatedIndex(bool wasValid, std::span<const RenderObjectID> removed, std::span<const RenderObjectID> added,
        std::span<const Ecs::Entity> addedEntities) noexcept;

    // ECS phase 5 registry reads for transform consumers (null when the registry does not hold the object): its live authored
    // local (LocalTransform: Editor edits reach it at once, the document when captured) and its Character Controller.
    const Transform* GetRegistryLocalTransform(std::string_view objectID) const noexcept;
    const Physics::CharacterControllerComponent* GetRegistryCharacterController(std::string_view objectID) const noexcept;

    // Stable-ID presentation read using the existing selection/binding identity.
    // Rejects stale reload, membership, index, and binding associations.
    std::optional<PresentationTransform> GetObjectPresentation(const SceneObjectMetadata& identity,
        std::string* errorMessage = nullptr) const;

    // Authored topology/order/local-only commit: preserves all runtime slots and GPU bindings.
    bool CommitHierarchyEdit(const SceneDocument& expected, SceneDocument replacement,
        std::string* errorMessage);
    // ECS phase 8 (incremental reorder): `objectID` moved from after `expectedPredecessor` to after `newPredecessor` (empty: the
    // front). In place for a standalone scene: the entity takes a DocumentOrder key between its new neighbours', the hierarchy
    // state and the retained Hierarchy rows are patched (no whole rebuild); otherwise (a World, no key gap left, no current
    // hierarchy) the whole reorder. False with a message, nothing changed, when the move no longer matches the scene.
    bool MoveObjectInOrder(const SceneObjectOrderIdentity& identity, const std::string& objectID,
        const std::string& expectedPredecessor, const std::string& newPredecessor, std::string* errorMessage = nullptr);
    // Verifiers: the moves committed in place and those that took the whole reorder.
    std::uint64_t GetInPlaceReorderCount() const noexcept { return m_inPlaceReorders; }
    std::uint64_t GetWholeReorderCount() const noexcept { return m_wholeReorders; }
    bool ReorderObjects(const SceneObjectOrderIdentity& identity,
        const std::vector<std::string>& expectedOrder, const std::vector<std::string>& replacementOrder,
        std::string* errorMessage = nullptr);
    // The authored component edits of the Inspector (add, replace or remove one component of one object, from its complete
    // expected and replacement values). Each is EditObjectComponents (below) under RulesFor its component: the selection
    // identity and expected value are checked, the edited object is validated alone (with the cross-entity rules through the
    // registry), and the registry and the document object change together. A no-op never dirties. No renderer, physics or
    // audio state changes here: those systems read the document (lights and AIR every frame, gameplay at Play).
    bool SetObjectPhysics(const SceneObjectMetadata& selection,
        const std::optional<Physics::PhysicsComponent>& expected,
        const std::optional<Physics::PhysicsComponent>& replacement, std::string* errorMessage = nullptr);
    bool SetObjectCamera(const SceneObjectMetadata& selection,
        const std::optional<CameraComponent>& expected,
        const std::optional<CameraComponent>& replacement, std::string* errorMessage = nullptr);
    // Every change is checked before any is applied, and the one-Main rule is checked with all of them in place, so a Main
    // transfer is never observable as a two-Main or partially applied state.
    bool SetObjectCameras(std::span<const SceneCameraChange> changes, std::string* errorMessage = nullptr);
    bool SetObjectLight(const SceneObjectMetadata& selection,
        const std::optional<LightComponent>& expected,
        const std::optional<LightComponent>& replacement, std::string* errorMessage = nullptr);
    bool SetObjectAirMotor(const SceneObjectMetadata& selection,
        const std::optional<AirMotorComponent>& expected,
        const std::optional<AirMotorComponent>& replacement, std::string* errorMessage = nullptr);
    bool SetObjectMistEmitter(const SceneObjectMetadata& selection,
        const std::optional<MistEmitterComponent>& expected,
        const std::optional<MistEmitterComponent>& replacement, std::string* errorMessage = nullptr);
    // `expected` and `replacement` hold the same component, a Streaming Source or a Streaming Crossing.
    bool SetObjectStreaming(const SceneObjectMetadata& selection, const SceneEcs::ComponentValue& expected,
        const SceneEcs::ComponentValue& replacement, std::string* errorMessage = nullptr);
    bool SetObjectDecal(const SceneObjectMetadata& selection, const std::optional<DecalComponent>& expected,
        const std::optional<DecalComponent>& replacement, std::string* errorMessage = nullptr);
    // Matter MP0: `expected` and `replacement` hold the same component, a Matter Volume or a Matter Emitter.
    bool SetObjectMatter(const SceneObjectMetadata& selection, const SceneEcs::ComponentValue& expected,
        const SceneEcs::ComponentValue& replacement, std::string* errorMessage = nullptr);
    bool SetObjectPostVolume(const SceneObjectMetadata& selection, const std::optional<PostVolumeComponent>& expected,
        const std::optional<PostVolumeComponent>& replacement, std::string* errorMessage = nullptr);
    bool SetObjectThreadSet(const SceneObjectMetadata& selection,
        const std::optional<ThreadSetComponent>& expected,
        const std::optional<ThreadSetComponent>& replacement, std::string* errorMessage = nullptr);
    bool SetObjectScript(const SceneObjectMetadata& selection,
        const std::optional<ScriptComponent>& expected,
        const std::optional<ScriptComponent>& replacement, std::string* errorMessage = nullptr);
    bool SetObjectAcoustics(const SceneObjectMetadata& selection, const std::optional<AcousticSettings>& expected,
        const std::optional<AcousticSettings>& replacement, std::string* errorMessage = nullptr);
    bool SetObjectProbeVolume(const SceneObjectMetadata& selection, const std::optional<ProbeVolumeComponent>& expected,
        const std::optional<ProbeVolumeComponent>& replacement, std::string* errorMessage = nullptr);
    // VX.4C.1: voxel settings of several objects as one edit, found by id. Every object must exist and still hold its expected
    // value, and every replacement must be valid, or nothing changes.
    struct VoxelSettingsChange
    {
        std::string objectID;
        std::optional<VoxelSettings> expected;
        std::optional<VoxelSettings> replacement;
    };
    bool SetObjectsVoxelSettings(const std::vector<VoxelSettingsChange>& changes, std::string* errorMessage = nullptr);
    // VX.4C.1: the scene's voxel bake settings and manifest reference, replaced only if they still equal `expected`.
    bool SetSceneVoxelBake(const std::optional<VoxelBakeSettings>& expected, const std::optional<VoxelBakeSettings>& replacement,
        std::string* errorMessage = nullptr);
    // AIR.4F F4.4.1: the scene's mist appearance, replaced only if it still equals `expected`; only sanitized settings are accepted.
    // AIR.4F F4.5.1b: the scene's air environment, read by the Engine each frame.
    // AIR.4F.2d.3: the scene's environmental haze, as SetSceneAirEnvironment.
    bool SetSceneEnvironmentalHaze(const std::optional<EnvironmentalHazeSettings>& expected,
        const std::optional<EnvironmentalHazeSettings>& replacement, std::string* errorMessage = nullptr);
    // Post processing: the scene's own Look, as SetSceneEnvironmentalHaze.
    bool SetScenePostLook(const std::optional<PostLook>& expected, const std::optional<PostLook>& replacement,
        std::string* errorMessage = nullptr);
    // Physical sky S1: the scene's sky type and physical sky, as SetSceneEnvironmentalHaze. The Engine reads them each frame through the
    // effective environment, so nothing else changes here.
    bool SetSceneSky(const SceneSky& expected, const SceneSky& replacement, std::string* errorMessage = nullptr);
    bool SetSceneAirEnvironment(const std::optional<AirEnvironmentSettings>& expected, const std::optional<AirEnvironmentSettings>& replacement,
        std::string* errorMessage = nullptr);
    // R1.1: the scene's AIR simulation configuration, as SetSceneAirEnvironment; read by the Engine each frame through ResolveAirSimulation.
    bool SetSceneAirSimulation(const std::optional<AirSimulationSettings>& expected, const std::optional<AirSimulationSettings>& replacement,
        std::string* errorMessage = nullptr);
    bool SetSceneMistRendering(const std::optional<MistRenderSettings>& expected, const std::optional<MistRenderSettings>& replacement,
        std::string* errorMessage = nullptr);
    // Atmosphere A5: the scene's Weather block (the Editor's Sky window > Weather), as SetSceneAirSimulation; absent removes it.
    bool SetSceneWeather(const std::optional<WeatherSettings>& expected, const std::optional<WeatherSettings>& replacement,
        std::string* errorMessage = nullptr);
    // Audio.2B: Audio Source and Audio Listener as one edit (two components of one object).
    bool SetObjectAudio(const SceneObjectMetadata& selection, const AudioComponentState& expected,
        const AudioComponentState& replacement, std::string* errorMessage = nullptr);
    bool SetObjectCharacterController(const SceneObjectMetadata& selection,
        const std::optional<Physics::CharacterControllerComponent>& expected,
        const std::optional<Physics::CharacterControllerComponent>& replacement, std::string* errorMessage = nullptr);
    bool SetObjectTriggerCollider(const SceneObjectMetadata& selection,
        const std::optional<Physics::TriggerColliderComponent>& expected,
        const std::optional<Physics::TriggerColliderComponent>& replacement, std::string* errorMessage = nullptr);
    // ECS phase 4: the one path every authored component edit takes. The registry is authoritative: each edit is staged into
    // an Ecs::EditTransaction on the object's entity and committed together with the patch of that document object, in one
    // noexcept step; nothing else is copied, validated or republished. Checks, in order: read-only, `idleMessage`, then per
    // request the selection (`staleMessage`, or `identityMessage` for the identity-only form; requests without a selection
    // are found by id, `missingMessage`), the expected value (`changedMessage`) and repeats (`duplicateMessage`); then the
    // edited object alone (`validate`, with the live transform when `liveTransform`), the Main Camera uniqueness through the
    // registry's cameras, and the composite World's per-entity rules (`compositeRules`). A request whose replacement equals
    // its expected value changes nothing; a set of such requests succeeds without dirtying.
    struct ComponentEditRequest
    {
        // Null for an edit by object id alone (the voxel settings edit).
        const SceneObjectMetadata* selection = nullptr;
        std::string_view objectID;
        SceneEcs::ComponentValue expected;
        SceneEcs::ComponentValue replacement;
    };

    struct ComponentEditRules
    {
        // Names the edit in ECS shadow messages.
        const char* operation = "EditObjectComponents";
        // Refusal texts; a null text skips that check.
        const char* idleMessage = nullptr;
        const char* staleMessage = nullptr;
        const char* identityMessage = nullptr;
        const char* changedMessage = "The component changed since inspection; edit rejected.";
        const char* missingMessage = nullptr;
        const char* duplicateMessage = nullptr;
        const char* emptyMessage = nullptr;
        // FileBackedDemoScene's refusal while the scene is not initialized or a structure change is pending, and the Editor's
        // name for the edit in history messages ("<label> replay belongs to a stale scene session.").
        const char* sceneMessage = "The scene is not ready for component edits.";
        const char* historyLabel = "Component";
        // Checks each replacement value on its own before anything else (Trigger Collider, Character Controller).
        bool (*validateReplacement)(const SceneEcs::ComponentValue& replacement, std::string* error) = nullptr;
        // Validates the edited object; null means ValidateSceneObjectComponents.
        bool (*validate)(const SceneObjectDocument& candidate, std::string* error) = nullptr;
        // Validate each request as soon as it is checked (the voxel edit's order) instead of after every request.
        bool validateEachRequest = false;
        bool liveTransform = false;
        bool compositeRules = false;

        // The Inspector setters' form: idle scene, full selection identity, expected value.
        static ComponentEditRules Inspector(const char* operation, const char* idleMessage, const char* staleMessage,
            const char* changedMessage, bool liveTransform, bool compositeRules);
    };

    bool EditObjectComponents(std::span<const ComponentEditRequest> edits, const ComponentEditRules& rules,
        std::string* errorMessage = nullptr);

    // The rules of the component kind `kind` holds (the same for Audio Source and Audio Listener, which are edited together).
    static const ComponentEditRules& RulesFor(const SceneEcs::ComponentValue& kind) noexcept;
    // Whether edits of this kind identify their object by a selection (all but the voxel settings edit).
    static bool UsesSelection(const ComponentEditRules& rules) noexcept
    {
        return rules.staleMessage != nullptr || rules.identityMessage != nullptr;
    }

    // Edits of one kind (an undo or redo of a generic history record) under RulesFor that kind.
    bool EditObjectComponents(std::span<const ComponentEditRequest> edits, std::string* errorMessage = nullptr);

    // ECS phase 4 per-level dirty state. Per level (SetEcsShadowLevels order; one for a standalone scene): whether it may differ
    // from its saved document, from the registry's change sets plus the live transforms not yet captured into the document. A
    // level reported false cannot have changed since it was last cleared; a true one is confirmed by comparing documents. Empty
    // when there is no registry (every level must then be compared).
    std::vector<bool> GetChangedLevels() const;
    // After a comparison found the level equal to its saved document. Bookkeeping only, hence const.
    void ClearChangedLevel(std::size_t level) const noexcept;

    bool RenameObject(const SceneObjectMetadata& selection, std::string_view expectedName,
        std::string name, std::string* errorMessage = nullptr,
        SceneObjectNamePolicy policy = SceneObjectNamePolicy::TrimmedInput);

    // Ordered, copied metadata; a copy of the retained snapshot below.
    bool BuildHierarchySnapshot(SceneHierarchySnapshot& snapshot, std::string* errorMessage = nullptr) const;
    // The retained hierarchy snapshot, in document order; null with the validation error when the scene state is invalid. It
    // is derived from the validated object index and rebuilt only when that index is (storage, document edit or validity
    // change), so an unchanged scene returns the same immutable snapshot every call. Owner thread only.
    std::shared_ptr<const SceneHierarchySnapshot> GetHierarchySnapshot(std::string* errorMessage = nullptr) const;

    // CPU preparation only; one outstanding assignment per runtime.
    std::optional<MaterialAssignmentToken> PrepareMaterialAssignment(
        const SceneObjectMetadata& selection, std::string materialReference,
        std::string* errorMessage = nullptr);
    // CPU staging only. Caller resolves/retains effectiveMaterial before preparing.
    // No material ID clears the explicit override and must use the existing fallback pointer.
    std::optional<MaterialAssignmentToken> PrepareMaterialSlotAssignment(
        const SceneObjectMetadata& selection, std::string slotID, const std::optional<AssetID>& materialID,
        Material& effectiveMaterial, std::string* errorMessage = nullptr, FileSceneAssetCatalog* catalog = nullptr);
    Material* GetPreparedMaterialAssignmentMaterial(const MaterialAssignmentToken& token) const noexcept;
    // Resident targets require checked renderer release. Pending targets may
    // commit at the exclusive pre-recording boundary with already-published
    // material identities; they never mutate shader-visible tables.
    // Caller owns and retains BOTH materials through cleanup, rollback and GPU completion.
    bool CommitMaterialAssignment(const MaterialAssignmentToken& token, Material& retainedSceneMaterial,
        std::string* errorMessage = nullptr);
    // Same Renderer/GPU safety precondition as commit; never destroys either material.
    // Rejects intervening edits rather than overwriting them. Finish only after Renderer success.
    bool RollbackMaterialAssignment(const MaterialAssignmentToken& token, std::string* errorMessage = nullptr);
    bool FinishMaterialAssignment(const MaterialAssignmentToken& token, std::string* errorMessage = nullptr);
    bool CancelMaterialAssignment(const MaterialAssignmentToken& token, std::string* errorMessage = nullptr);

    bool Prepare(
        SceneAssetResolver& resolver,
        std::string* errorMessage = nullptr);

    bool Commit(std::string* errorMessage = nullptr);

    // Explicit inactive-runtime path. Requires the catalog's fallback texture
    // policy; FileBackedDemoScene configures it for this mode.
    bool LoadArchive(std::shared_ptr<const CookedScene::ArchiveScene> source, std::string* errorMessage = nullptr);
    bool IsArchiveActivation() const noexcept { return bool(m_archiveScene); }
    // W4: a non-empty reason makes the runtime read-only (composite World preview). Document mutations, material assignment
    // and every save path then fail with this reason. Residency and presentation are unaffected.
    void SetReadOnly(std::string reason);
    const std::string& GetReadOnlyReason() const noexcept { return m_readOnlyReason; }

    // Forces the next metadata read to revalidate the whole scene (revised S0.3). Called by every funnel that changes runtime
    // bindings or presentation without a document edit; callers that change render-object bindings directly must call it too.
    void InvalidateValidatedObjects() noexcept
    {
        ++m_validityEpoch;
    }
    // Changes whenever InvalidateValidatedObjects() is called. With the structure, edit and residency revisions it tells a
    // reader whether any runtime object's metadata or binding may have changed since it last looked.
    std::uint64_t GetValidityEpoch() const noexcept { return m_validityEpoch; }

    // W6.1: the authored state a renderer candidate was prepared against. While it compares equal (same runtime, document
    // storage and edit revision, scene and mapping structure, archive), every object's persistent ID, references and
    // overrides are unchanged. Runtime binding changes advance the per-object binding revisions, compared separately.
    struct AuthoredStamp
    {
        std::uint64_t runtimeIdentity = 0;
        const void* document = nullptr;
        const void* documentObjects = nullptr;
        std::size_t documentObjectCount = 0;
        std::uint64_t editRevision = 0;
        std::uint64_t sceneStructureRevision = 0;
        std::size_t renderObjectCount = 0;
        std::uint64_t mappingStructureRevision = 0;
        const void* committedObjects = nullptr;
        const void* archive = nullptr;

        bool operator==(const AuthoredStamp&) const = default;
    };

    AuthoredStamp GetAuthoredStamp() const;

    // Whether every runtime object maps to exactly one document object: the whole-scene metadata validation, reused while
    // the validated index is current.
    bool ValidateObjectMapping(std::string* errorMessage = nullptr) const;
    // W5: a composite World session validates every edited candidate document against its ownership rules, and gives new
    // entities their level namespace (and default parent) before their identity is reported. Empty for ordinary scenes.
    using CandidateValidator = std::function<bool(const SceneDocument& candidate, std::string& error)>;
    using NewEntityPolicy = std::function<void(SceneObjectDocument& object)>;
    // ECS phase 4: the same ownership rules for one edited entity (EditObjectComponents), without a candidate document.
    using ObjectValidator = std::function<bool(const SceneObjectDocument& candidate, std::string& error)>;
    void SetCompositeHooks(CandidateValidator validator, NewEntityPolicy newEntity, ObjectValidator objectValidator = {});
    void ApplyNewEntityPolicy(SceneObjectDocument& object) const
    {
        if(m_newEntityPolicy)
        {
            m_newEntityPolicy(object);
        }
    }

    // A composite World's level asset ids for the registry's LevelOwner, the World first and then CompositeWorld::levels in
    // order; empty for a standalone scene. Mirrors again.
    // 8b: `placements` (aligned with levelIDs, or empty) are the levels' double placement translations for the level table.
    void SetEcsShadowLevels(std::vector<std::string> levelIDs, const std::vector<PlacementTranslation>& placements = {});
    // The archive this packaged runtime scene was loaded from; null for editable project scenes.
    const std::shared_ptr<const CookedScene::ArchiveScene>& GetArchiveScene() const noexcept { return m_archiveScene; }
    bool PrepareMetadata(FileSceneAssetCatalog& catalog, std::string* errorMessage = nullptr);
    bool CommitMetadata(FileSceneAssetCatalog& catalog, std::string* errorMessage = nullptr);

    struct MeshResidencyRequest
    {
        SceneObjectMetadata selection;
        MeshResidencyCandidate candidate;
    };

    // Matches RayTracingSceneResources::MaxCandidateProposals; one renderer
    // candidate carries every entry of a batch. W6.4: the bound of the Engine's
    // frame-budgeted batch size, not a typical batch.
    static constexpr size_t MaxMeshResidencyBatch = 1024;

    // All-or-nothing: stages every request as one transaction, or none. On
    // failure, failedObjectID names the request responsible. pins: filled when staging proved all that
    // ValidatePreparedMeshResidency would prove now, else left empty.
    std::optional<MeshResidencyToken> PrepareMeshResidencyBatch(std::span<const MeshResidencyRequest> requests,
        FileSceneAssetCatalog& catalog, std::string* errorMessage = nullptr, std::string* failedObjectID = nullptr,
        MeshResidencySourcePins* pins = nullptr);
    // One-entry batch.
    std::optional<MeshResidencyToken> PrepareMeshResidency(const SceneObjectMetadata& selection,
        FileSceneAssetCatalog& catalog, const MeshResidencyCandidate& candidate, std::string* errorMessage = nullptr);
    void CancelMeshResidency() noexcept;
    std::uint64_t GetResidencyRevision() const noexcept { return m_residencyRevision; }

    bool HasPreparedScene() const noexcept
    {
        return m_preparedScene.has_value() || m_preparedMetadata.has_value();
    }

    void DiscardPreparedScene() noexcept
    {
        DropPreparedHierarchy();
        CancelMeshResidency();
        m_preparedScene.reset();

        // T-15: the prepared document (a whole scene's objects) is freed on a worker.
        if(m_preparedMetadata)
        {
            FreeSceneDocumentOnWorker(std::move(m_preparedMetadata->document));
            FreeResolvedObjectsOnWorker(std::move(m_preparedMetadata->objects));
        }

        m_preparedMetadata.reset();
    }

    bool New(
        std::string sceneID,
        std::string sceneName = "Untitled Scene");

    bool Open(
        const std::filesystem::path& path,
        std::string* errorMessage = nullptr);

    // Loose, editable document that has never been saved: no disk read and no path. Save
    // fails until SaveAs supplies a path; SaveAs then makes it an ordinary file scene.
    bool LoadUnsavedDocument(
        SceneDocument document,
        std::string* errorMessage = nullptr);

    SceneDocument& EditDocument();

    // ECS phase 8 (8g-2): the scene-level settings (the document's header), read from the registry's LevelSettings; the document's
    // own when the registry is not current (counted). Shared, so a caller may keep it across an edit that replaces it.
    std::shared_ptr<const SceneDocument> GetSceneSettings() const;
    // 8g-2: a scene-level settings edit, registry first: `edit` is applied to a copy of the LevelSettings header, which replaces it
    // (a new level-0 revision), and to the document, which the registry then adopts as current (no mirror pass). Without a
    // current registry, the document alone (counted). `discardPrepared`: the edit also invalidates a prepared scene.
    void EditSceneSettings(const char* operation, const std::function<void(SceneDocument& header)>& edit, bool discardPrepared);

    // Returns false when live state cannot be represented safely.
    // On failure, dirty is unchanged.
    bool CheckUnsavedChanges(
        bool& dirty,
        std::string* errorMessage = nullptr) const;

    // T-15: the first full dirty check of a clean released document, prepared at a quiet moment (the caller's): the objects
    // are extracted here, then serialized and compared with the saved bytes on a worker. A result counts only when the
    // registry's revision and the saved bytes did not move meanwhile; then CheckUnsavedChanges takes the header-only path
    // instead of serializing a large scene on the frame that leaves it. Waits until the revision was stable for a second.
    // ENGINE_DIRTY_CHECK_PREPARE=0: off (the first check serializes on the main thread, as before).
    void PrepareDirtyCheck();
    // T-15: after Open ran on a worker (a staged scene), hands what it built to the calling thread.
    void AdoptWorkerOpen() noexcept
    {
        if(m_ecsShadow)
        {
            m_ecsShadow->AdoptOwnerThread();
        }
    }
    // T-15: after a staged commit, fills one of the caches the scene's first frames read (each was a 30-60 ms step of the
    // frame that first needed it, for a large scene): 0 the transform system's slot table, 1 the hierarchy snapshot,
    // 2 the live document. False when `step` is past the last. The same values, computed earlier.
    // ENGINE_LOAD_WARM_STEPS=0: no warm steps (the caches fill when first read, as before).
    static bool WarmAfterCommitEnabled();
    bool WarmAfterCommit(std::size_t step);

    bool Save(std::string* errorMessage = nullptr);

    bool SaveAs(
        const std::filesystem::path& path,
        std::string* errorMessage = nullptr,
        bool replaceExisting = true);

    // W2: exactly the document Save would write now (live runtime state captured into the open document), under the same
    // preconditions, without writing anything. Save As of a saved scene copies this into a new asset.
    bool CaptureDocumentForSave(SceneDocument& captured, std::string* errorMessage = nullptr) const;
    // ECS phase 8 (8i): the live document (what CaptureSceneDocument gave from the document and the runtime Scene), extracted from
    // the registry: for bakes, Play, hierarchy and membership edits and every other reader of the live document. The document
    // capture only when the registry is not current (counted).
    bool CaptureLiveDocument(SceneDocument& captured, std::string* errorMessage = nullptr) const;

    // ECS phase 8 (8i-2): an authored entity with collider components (Physics, Trigger Collider, Character Controller), in
    // document order; the pointers are the registry's values, valid until its next structural change.
    struct ColliderEntity
    {
        std::string id;
        const Physics::PhysicsComponent* physics = nullptr;
        const Physics::TriggerColliderComponent* triggerCollider = nullptr;
        const Physics::CharacterControllerComponent* characterController = nullptr;
    };

    // From the registry's component pools (the document's objects when the registry is not current, counted); Debug compares
    // the registry's list with the document's.
    std::vector<ColliderEntity> CollectColliderEntities() const;

    // ECS phase 8 (8i-1): the live document for on-demand readers (bake fingerprints and bake inputs, Play-start probe loading),
    // extracted from the registry and shared: one extraction per change of the levels' revisions (the live camera and lighting
    // are those of that extraction). The document itself, aliased and counted, when the registry is not current. Never per frame.
    std::shared_ptr<const SceneDocument> GetLiveDocument() const;

    // ECS phase 8 (8i-2): an authored entity's name, from the registry (the document's when it is not current, counted); empty
    // when no such entity.
    std::string GetAuthoredName(const std::string& runtimeID) const;

    // ECS phase 8 (8k-3a): the authored entity presented by a slot (NullEntity when none or the registry is not current), and an
    // authored entity as its document object, from the registry.
    Ecs::Entity GetSlotEntity(RenderObjectID slot) const;
    std::optional<SceneObjectDocument> ExtractAuthoredObject(Ecs::Entity entity) const;

#if defined(ENGINE_HAS_VERIFICATION)
    // ECS phase 8 (8k-1): verifiers' out-of-band edit (a value the Inspector would refuse, a change behind a running session's
    // back): the component is written to the registry first, unvalidated, then to the document, which the registry adopts. It
    // replaces raw document edits, which the registry would not see.
    bool WriteComponentForVerification(const std::string& objectID, const SceneEcs::ComponentValue& value, std::string* error = nullptr);
    // 8k-3d: verifiers' view of the authored scene: the document while it holds its objects, else the registry's extraction, held
    // in one object that each call refreshes (a reference into it is read again after the next call).
    const SceneDocument& GetVerificationDocument() const;
#endif

    // ECS phase 8: the authored entities in document order (empty when the registry is not current).
    std::vector<Ecs::Entity> AuthoredEntitiesInOrder() const;

#if defined(ENGINE_HAS_VERIFICATION)
    // 8k-3d: verifiers force a registry that is not current on a released document (an edit the registry never adopts).
    void ForceStaleRegistryForVerification() noexcept
    {
        m_fileScene.MarkEdited();
    }
#endif

    // ECS phase 8 (8i-2): every authored entity that has `Component`, in document order, as (runtime id, value): the registry's pool
    // sorted by DocumentOrder (the document's objects when the registry is not current, counted as `reader`). `visit` returns false
    // to stop.
    template<typename Component, typename Visit>
    void ForEachAuthored(std::optional<Component> SceneObjectDocument::* member, const char* reader, Visit&& visit) const
    {
        const SceneEcsShadow* shadow = m_ecsShadow.get();

        if(!shadow || !IsEcsRegistryCurrent())
        {
            CountDocumentFallback(reader);

            for(const SceneObjectDocument& object : m_fileScene.GetDocument().objects)
            {
                if((object.*member) && !visit(object.id, *(object.*member)))
                {
                    return;
                }
            }

            return;
        }

        const Ecs::Registry& registry = shadow->Registry();
        std::vector<std::pair<std::uint64_t, Ecs::Entity>> keyed;

        if(const Ecs::ComponentPoolBase* pool = registry.PoolOf(Ecs::ComponentTypeIdOf<Component>()))
        {
            keyed.reserve(pool->Size());

            for(const Ecs::Entity entity : pool->Entities())
            {
                const SceneEcs::DocumentOrder* order = registry.TryGet<SceneEcs::DocumentOrder>(entity);

                if(order != nullptr && !registry.Has<SceneEcs::RuntimeEntity>(entity))
                {
                    keyed.emplace_back(order->key, entity);
                }
            }
        }

        std::sort(keyed.begin(), keyed.end(), [](const auto& left, const auto& right) { return left.first < right.first; });
        SceneEcsShadow::CountRegistryRead();

        for(const auto& [key, entity] : keyed)
        {
            if(!visit(shadow->EntityRuntimeID(entity), registry.Get<Component>(entity)))
            {
                return;
            }
        }
    }

private:
    bool OwnsPhysicsPresentation(const Renderer& renderer, const PhysicsPresentationLease& lease) const noexcept;
    bool ValidatePhysicsPresentationAssociation(const Renderer& renderer,
        const PhysicsPresentationAssociation& association, std::string& error) const;
    // Every scene-wide invariant GetObjectMetadata checks: document, archive, mapping identity and
    // counts, document validity and each object's unique slot and committed bindings. Returns the
    // document object at `selectedIndex` when one is given (nullptr when none maps to it).
    bool ValidateObjectMetadataState(std::optional<RenderObjectID> selectedIndex,
        Ecs::Entity& selected, std::string* errorMessage) const;
    // The full per-call validation. `byIndex`, when given, receives every runtime index's document object.
    bool ValidateObjectMetadataStateFully(std::optional<RenderObjectID> selectedIndex,
        Ecs::Entity& selected, std::string* errorMessage,
        std::vector<Ecs::Entity>* byIndex = nullptr) const;
    MetadataValidationPass::Fingerprint CaptureMetadataFingerprint() const;
    // The active pass on the owner thread (S0.3); never owned here.
    mutable const MetadataValidationPass* m_metadataPass = nullptr;
    // The last pass's entity list, kept for the next one (a new allocation of this size costs more than the copy).
    mutable std::vector<Ecs::Entity> m_metadataPassEntities;
    // Where DeleteObjectsInPlace last found an object, in document order.
    std::size_t m_lastRemovedPosition = 0;

    // Revised S0.3 (Editor selection performance): entity inspection uses validated, generation-consistent scene state. One full
    // validation result is kept between reads and rebuilt only when it may no longer hold:
    //   - storage: the S0.3 fingerprint (document and object storage, count, structure revisions, mapping storage, archive). Any
    //     reallocation, insertion, deletion, reorder, reload or archive change alters it, so no pointer is used after its storage
    //     changed. A replaced runtime discards its index with itself.
    //   - content: the document edit revision (every EditDocument write) plus m_validityEpoch, bumped by the binding and
    //     publication funnels that change runtime state the validation checks (residency, material assignment, presentation,
    //     load and commit).
    // Entries point into the live document, so values read through them are current, never a stale copy. Owner thread only.
    struct ValidatedObjectIndex
    {
        MetadataValidationPass::Fingerprint storage;
        std::uint64_t editRevision = 0;
        std::uint64_t validityEpoch = 0;
        bool valid = false;
        std::string error;
        std::vector<Ecs::Entity> byIndex;
    };

    mutable std::optional<ValidatedObjectIndex> m_validatedIndex;

    // The hierarchy snapshot derived from the validated index it was built from (same key).
    struct RetainedHierarchy
    {
        MetadataValidationPass::Fingerprint storage;
        std::uint64_t editRevision = 0;
        std::uint64_t validityEpoch = 0;
        std::shared_ptr<const SceneHierarchySnapshot> snapshot;
        // ECS phase 6 (6c): the same snapshot, writable by the in-place structural edits (PatchRetainedHierarchy).
        std::shared_ptr<SceneHierarchySnapshot> patchable;
        std::string error;
    };

    // ECS phase 6 (6c): whether the retained hierarchy snapshot describes the document as it is now (taken before an in-place
    // edit), and, after the edit's commit, the snapshot patched to the new document: `removed` marks the removed objects by
    // their document position before the edit, `insertedPositions` are the new objects' positions after it (ascending). Drops the snapshot (it is then
    // rebuilt) when it was not current. Debug (ECS check on): the patched entries equal a whole rebuild.
    bool RetainedHierarchyCurrent() const;
    // ECS phase 6 (6c): the hierarchy entries from the registry (DocumentOrder, Name, Parent, RenderSlot) of a standalone scene
    // whose registry is current; false (entries empty) when it cannot say.
    bool BuildHierarchyEntriesFromRegistry(std::vector<SceneHierarchyEntry>& entries) const;
    // ECS phase 8 (8k-3d): the authored objects' count: the document's while it holds its objects, else the registry's.
    std::size_t AuthoredObjectCount() const noexcept;
    // ... and each authored object's id, name and parent id in document order, from the registry (the input of a whole
    // hierarchy rebuild once the document's objects are released).
    std::vector<SceneObjectDocument> BuildRegistrySkeleton() const;

    public:
    // ECS phase 6 (6c): for order readers outside the runtime: the registry of a standalone scene whose registry is current, with
    // its entities in document order (each with a RenderSlot), or null (the reader then uses the document). ENGINE_ECS_EXTRACTION=0
    // always gives null.
    const Ecs::Registry* GetCurrentRegistry(std::vector<Ecs::Entity>& ordered) const;
    // ECS phase 7 (7a-2): the physics session's inputs from the registry: one object per entity with a Physics, Trigger Collider
    // or Character Controller component, levels in membership order then document order, each with its id, name, live authored
    // transform and those components. False (inputs empty) when the registry is not current.
    // With `only`, just these objects.
    bool CapturePhysicsInputs(SceneDocument& inputs, std::string& error, const std::set<std::string_view>* only = nullptr) const;
    // Debug compare: the registry's inputs equal the captured document's physics objects in document order.
    static bool SamePhysicsInputs(const SceneDocument& captured, const SceneDocument& inputs, std::string& detail);
    // ECS phase 7 (7g): per-entity readers for the Editor and Engine, in levels then document order: from the registry when it is
    // current and gameplay ECS is on, otherwise from the document (the same values), with a Debug compare on a standalone scene.
    struct CameraObject
    {
        std::string id;
        std::string name;
        const CameraComponent* camera = nullptr;
        std::optional<RenderObjectID> slot;
    };
    struct MeshObject
    {
        std::string id;
        std::string name;
        std::string meshReference;
        const AcousticSettings* acoustics = nullptr;
        std::optional<RenderObjectID> slot;
    };
    struct ShadowOwner
    {
        std::string id;
        std::string name;
        bool parented = false;
        const LightComponent* light = nullptr;
    };
    // Every object with a Camera component.
    void CollectCameraObjects(std::vector<CameraObject>& cameras) const;
    // Every object with a mesh reference.
    void CollectMeshObjects(std::vector<MeshObject>& meshes) const;
    // H1: every authored object's material reference (empty for an object without one) and slot-binding references, read from
    // the registry: the set a live-document capture lists, without extracting and validating the whole document. False (and
    // nothing added) when the registry is not current; the caller then reads the live document.
    bool CollectAuthoredMaterialReferences(std::set<std::string>& references) const;
    // The scene's shadow owner (sun): its first enabled Directional Light (FindDirectionalShadowOwner), or nullopt.
    std::optional<ShadowOwner> FindShadowOwner() const;

    // ECS phase 7: the runtime's registry mirror (gameplay readers resolve entities through it).
    SceneEcsShadow* GetEcsShadow() const noexcept
    {
        return m_ecsShadow.get();
    }

    bool IsEcsRegistryCurrent() const noexcept
    {
        return m_ecsShadow && m_ecsShadow->IsCurrent(CurrentEcsShadowStamp());
    }

    // ECS phase 7: gameplay starts on a current registry (mirrored now when the document changed without a mirror point, as an
    // edit's EnsureEcsRegistryCurrent does); false when it cannot be.
    bool PrepareEcsRegistryForGameplay() noexcept
    {
        return EnsureEcsRegistryCurrent("gameplay start");
    }

    // ECS phase 9 (9g-5): brings the registry's transform state (WorldTransform and the hierarchy links) up to the committed scene
    // now, as the first presented frame would. A packaged World admits its Main Camera from the registry before any frame runs.
    bool SyncTransformRegistry();

    // ECS phase 9 (9h-7): the transform edits of the Editor and of gameplay. Each goes through the transform system (the registry's
    // LocalTransform or RuntimeLocalTransform and the subtree's worlds), which commits the render slots; nothing outside the
    // runtime changes the slots directly. Authored locals (a group edit is accepted or refused as a unit):
    bool SetObjectTransforms(std::span<const RenderObjectTransformUpdate> updates)
    {
        return m_scene.SetRenderObjectTransforms(updates);
    }

    // AS.6B gameplay-only local transforms (never authored); Stop clears them all.
    bool SetRuntimeLocalTransform(RenderObjectID slot, const std::optional<Transform>& local, std::string* error = nullptr)
    {
        return m_scene.SetRuntimeLocalTransform(slot, local, error);
    }

    void ClearRuntimeLocalTransforms() noexcept
    {
        m_scene.ClearRuntimeLocalTransforms();
    }

    // A composite World's level ids (empty for a standalone scene).
    const std::vector<std::string>& GetEcsShadowLevels() const noexcept
    {
        return m_ecsShadowLevels;
    }

    // ECS phase 8 (8a): the World session's level table (row 0 the World or the standalone scene, row i + 1 a Local Level), kept
    // with the session's level list (candidate runtimes copy it). Activity is the simulation flag D4/D12 read; the display flags
    // drive the render mask (a level's slots are drawn when it is revealed and eye-visible).
    // ECS phase 9 (9d-4): the World-wide roles a level composed on its own applies (set when a World opens).
    void SetWorldPolicies(SceneLevels::WorldPolicies policies)
    {
        m_levelTable.SetWorldPolicies(std::move(policies));
    }

    const SceneLevels::LevelTable& GetLevelTable() const noexcept
    {
        return m_levelTable;
    }

    bool SetLevelActive(std::size_t levelIndex, bool active) noexcept;

    // An object with a Light was spawned or destroyed during Play.
    void AcceptRuntimeLightChange() noexcept
    {
        ++m_runtimeLightRevision;
    }

    // A visible level's state follows its activity (Play in a World, where the two are separate).
    void SetLevelActivityState(std::size_t levelIndex, bool active);

    // ECS phase 8 (8d, 19.7): the live entity `ref` (held by an entity of `ownerLevel`) names, or NullEntity when it is unavailable
    // (its level is not in the session or not resident, no entity has that GUID, or the registry is not current). Never loads.
    Ecs::Entity ResolveEntityRef(const Ecs::EntityRef& ref, std::size_t ownerLevel) const;
    // Watched references record availability events at structural changes (mirrors, spawns, destroys; level loads with W7).
    // Nothing is delivered inline: the frame drains them once, at its start (GameRuntime::Update), for the script layer (W8a).
    std::uint32_t WatchEntityRef(Ecs::EntityRef ref, std::size_t ownerLevel);
    bool UnwatchEntityRef(std::uint32_t watch);
    void RecordEntityAvailability();
    std::vector<Ecs::AvailabilityEvent> DrainEntityAvailability();
    bool SetLevelDisplay(std::size_t levelIndex, bool revealed, bool eyeVisible);
    // A loaded level's placement as edited.
    std::optional<ScenePlacement> GetLevelPlacement(std::size_t levelIndex) const;
    // A level of a newly opened World whose entities were left out of its document.
    void MarkLevelUnloaded(std::size_t levelIndex);
    // The box around a loaded level's content in the level's own space: its meshes, and the origins of its other entities. None
    // while a mesh of it is still loading, or when it is empty.
    std::optional<LevelBounds> ComputeLevelBounds(std::size_t levelIndex) const;
    // The boxes around the meshes of a loaded level's entities, by entity GUID, in the level's own space (0: the World's objects).
    std::map<std::string, LevelBounds, std::less<>> ComputeEntityBounds(std::size_t levelIndex) const;
    // What each document of the World holds, the World first. Walks every loaded object.
    std::vector<LevelContents> CaptureLevelContents() const;
    // Authored objects a running game destroyed: not drawn, their Lights and other components off, not found by references, until
    // they are restored (the game stops) or their level unloads.
    void RemoveObjects(std::span<const Ecs::Entity> entities);
    void RestoreRemovedObjects();
    void ForgetRemovedObjects(std::span<const Ecs::Entity> entities) noexcept;
    bool IsObjectRemoved(Ecs::Entity entity) const noexcept
    {
        return !m_removedEntities.empty() && m_removedEntities.contains(EntityKey(entity));
    }

    // Applies the table's render mask to every live slot (nothing when every level is drawn and no slot is hidden).
    void ApplyLevelRenderMask();
    // The same for one level's slots.
    void ApplyLevelRenderMask(std::size_t levelIndex);
    // Whether any object of the level moved since the registry last took its transform (a gizmo drag in progress).
    bool LevelHasLiveTransformEdits(std::size_t levelIndex) const;
    // ECS phase 6 (6f): a live slot's DocumentOrder key (0 when the registry has none).
    std::uint64_t GetSlotOrderKey(RenderObjectID slot) const;

    private:

    InPlaceStructureEdit m_lastInPlaceStructureEdit;

    // ECS phase 7 (7e): one object's component and presented world for the AIR and mist captures.
    template<typename Component>
    struct ComponentSource
    {
        std::string id;
        const Component* component = nullptr;
        Matrix4 current;
        Matrix4 previous;
    };
    template<typename Component>
    void DropInactiveLevels(std::vector<ComponentSource<Component>>& sources) const;
    template<typename Component>
    bool CollectComponentSources(std::vector<ComponentSource<Component>>& sources) const;
    template<typename Component>
    void CollectDocumentSources(const std::optional<Component> SceneObjectDocument::* member,
        std::vector<ComponentSource<Component>>& sources) const;
    template<typename Component>
    void CollectSources(const std::optional<Component> SceneObjectDocument::* member,
        std::vector<ComponentSource<Component>>& sources) const;
    // ECS phase 7 (7a-1): the pose owners of the association being applied (PreparePhysicsPresentation reads them).
    const std::vector<std::pair<std::string, RenderObjectID>>* m_activePresentationOwners = nullptr;
    // ECS phase 9 (9d-3): set while CommitLevel / UnloadLevel run the in-place insertion or deletion for a whole composite level
    // (otherwise those refuse composite Worlds: their edits go through the membership path's whole-candidate checks).
    bool m_wholeLevelEdit = false;
    // ECS phase 9 (9e-7): the level being committed in batches.
    struct LevelCommitJob
    {
        std::size_t levelRow = 0;
        // The composite position of the level's first object (after the World's and every loaded earlier level's).
        std::size_t position = 0;
        std::vector<SceneObjectDocument> slice;
        std::size_t next = 0;
        std::size_t batch = 0;
        bool componentsValidated = false;
    };
    std::optional<LevelCommitJob> m_levelCommit;
    std::uint64_t m_lastLevelCommitNs = 0;
    bool m_lastLevelCommitWasFirst = false;
    // ECS phase 9 (9e-8): the level being unloaded in batches.
    struct LevelUnloadJob
    {
        std::size_t levelRow = 0;
        SceneLevels::LevelState before = SceneLevels::LevelState::Unloaded;
        // Reverse document order: every object's children before it.
        std::vector<std::string> ids;
        std::size_t next = 0;
        std::size_t batch = 0;
    };
    std::optional<LevelUnloadJob> m_levelUnload;
    bool m_playLevelStreaming = false;
    std::size_t m_playSlotReserve = 0;
    std::vector<SceneStructureDelta::PlacedObject> m_lastLevelCommitBatch;
    std::vector<std::string> m_lastLevelUnloadBatch;
    // ECS phase 9 (9c-3): the entity presenting in each runtime slot (TakeRuntimeSlot / ReleaseRuntimeSlot); Null elsewhere.
    std::vector<Ecs::Entity> m_runtimeSlotEntities;
    std::vector<RuntimeSlotAwaitingMesh> m_runtimeSlotsAwaitingMesh;
    // 6f: how many times in-place insertion grew the slots (diagnostics).
    std::uint64_t m_lastSlotGrowth = 0;

    // ECS phase 6 (6c): CaptureEditorLightWireframes' per-Light cache.
    struct LightWireframeCache
    {
        struct Entry
        {
            // ECS phase 8 (8k-3a): the Light's entity and runtime id (the cache no longer points into the document).
            Ecs::Entity entity = Ecs::NullEntity;
            std::string id;
            RenderObjectID slot = 0;
            bool mapped = false;
            bool componentValid = false;
            bool placed = false;
            bool enabled = true;
            bool dirty = true;
            Vector3 origin{};
            std::vector<ColliderOverlayMarker> markers;
        };

        // ECS phase 9 (9h-2): the Scene identity (was its address).
        SceneIdentity scene = 0;
        std::uint64_t structureRevision = 0;
        std::uint64_t editRevision = 0;
        std::uint64_t registryGeneration = 0;
        std::vector<Entry> entries;
        std::vector<std::int32_t> entryBySlot;
    };

    mutable std::optional<LightWireframeCache> m_lightWireframeCache;
    bool CaptureEditorLightWireframesWhole(const Renderer& renderer, EditorColliderOverlay& overlay,
        std::span<const size_t> selectedRuntimeIndices, std::vector<std::string>& rejected, std::string& error) const;
    bool RefreshLightWireframeCache() const;
    // ECS phase 8 (incremental reorder): the retained rows with the row at `from` moved to `to` (a rotation; the patch reports it
    // as a removal at `from` and an insertion at `to`), under the current keys; dropped when they were not current.
    void PatchRetainedHierarchyMove(bool wasCurrent, std::size_t from, std::size_t to) noexcept;
    void PatchRetainedHierarchy(bool wasCurrent, const std::vector<std::uint8_t>* removed,
        std::span<const std::size_t> insertedPositions, std::span<const SceneObjectDocument* const> insertedObjects) noexcept;

    mutable std::optional<RetainedHierarchy> m_retainedHierarchy;

    // M3.5: CaptureSceneLightingShared's last snapshot and the inputs it was built from. lightWorlds holds, per document Light
    // in document order, its runtime slot (npos when unmapped) and the presentation world the snapshot resolved.
    struct LightingCache
    {
        MetadataValidationPass::Fingerprint storage;
        std::uint64_t editRevision = 0;
        std::uint64_t hierarchyRevision = 0;
        // ECS phase 9 (9b-1): which levels were revealed (a hidden level's Lights are not in the snapshot).
        std::uint64_t levelRevealRevision = 0;
        SceneLightingSettings lightingSettings;
        std::vector<std::pair<RenderObjectID, Matrix4>> lightWorlds;
        std::shared_ptr<const SceneLightingSnapshot> snapshot;

        // ECS phase 6 light extract, parallel to lightWorlds: where each Light is in the snapshot (its additionalLights index,
        // or one of the codes below) and its type; and, per runtime slot, its lightWorlds entry (-1: no Light).
        static constexpr std::int32_t Disabled = -1;
        static constexpr std::int32_t Rejected = -2;
        static constexpr std::int32_t Sun = -3;
        std::vector<std::int32_t> snapshotIndex;
        std::vector<LightType> types;
        std::vector<std::int32_t> entryBySlot;

        struct RuntimeLight
        {
            Ecs::Entity entity;
            Matrix4 world;
            std::int32_t snapshotIndex = Disabled;
            LightType type = LightType::Point;
        };
        std::vector<RuntimeLight> runtimeLights;
        std::uint64_t runtimeLightRevision = 0;
    };

    mutable std::optional<LightingCache> m_lightingCache;

    // Decal phase P0: CaptureSceneDecals's last set and the inputs it was built from, and the decal material table (one row per
    // .decalmaterial reference; the retained textures keep their descriptors alive while a row names them).
    struct DecalCache
    {
        MetadataValidationPass::Fingerprint storage;
        std::uint64_t editRevision = 0;
        std::uint64_t hierarchyRevision = 0;
        std::uint64_t levelRevealRevision = 0;
        std::uint64_t materialRevision = 0;
        // Phase P3: the structure revision, for patching in-place edits (level commit and unload batches).
        std::uint64_t structureRevision = 0;
        std::vector<DecalInstance> instances;
        // Per entry, its runtime slot (UnmappedSlot: removed by an in-place edit; the hole stays until Compact).
        std::vector<RenderObjectID> slots;
        std::size_t holes = 0;
        // Per runtime slot, its instances entry (-1: no decal).
        std::vector<std::int32_t> entryBySlot;

        // Decal phase P2: decals attached to an object follow it. Their world is the parent's presented world times the
        // decal's authored placement relative to the parent's authored world, checked every frame (attached decals only).
        struct Attached
        {
            std::size_t entry = 0;
            RenderObjectID parentSlot = 0;
            Matrix4 relative = Matrix4::Identity();
        };

        std::vector<Attached> attached;

        // Decal phase P3: each Local Level's entries and whether the level was drawn at their last visibility, so a reveal
        // touches only the revealed level's decals.
        std::map<std::uint32_t, std::vector<std::size_t>> entriesByOwner;
        std::map<std::uint32_t, bool> ownerDrawn;

        // Decal phase P3: decals whose material's textures are still loading; they join once the library's ready serial
        // moves (and leave with their objects).
        struct Waiting
        {
            std::string objectID;
            Ecs::Entity entity = Ecs::NullEntity;
            RenderObjectID slot = 0;
            std::uint32_t owner = 0;
            DecalComponent decal;
        };

        std::vector<Waiting> waiting;
        std::uint64_t readySerial = 0;
    };

    // Decal phase P3 (SceneDecalCapture.cpp): a decal material failure count and the first failure, for one log line.
    struct DecalCaptureFailures
    {
        std::size_t count = 0;
        std::string first;
    };

    // The authored worlds a full capture places attached decals with, computed on the first attached decal.
    struct DecalAuthoredWorlds
    {
        bool computed = false;
        bool ready = false;
        std::vector<Matrix4> worlds;
    };

    // One decal entity into the cache (and `added`): its instance, visible as its level is drawn. `authored` null: an attached
    // decal keeps its presented place on its parent (an inserted object presents its authored world).
    void AddDecalEntry(DecalCache& cache, const std::string& objectID, Ecs::Entity entity, const DecalComponent& decal,
        RenderObjectID slot, DecalAuthoredWorlds* authored, FileSceneAssetCatalog& catalog,
        const std::filesystem::path& projectRoot, const ProjectAssetRegistry& registry, DecalCaptureFailures& failures,
        std::vector<DecalInstance>& added) const;
    // The last in-place structural edit applied to the cache (removed slots' decals out, inserted objects' decals in), when the
    // cache was built exactly before it; false: rebuild.
    bool PatchDecalStructure(DecalCache& cache, DecalFrameInput& frame, FileSceneAssetCatalog& catalog,
        const std::filesystem::path& projectRoot, const ProjectAssetRegistry& registry, DecalCaptureFailures& failures) const;
    // The decals of levels whose drawn state changed since the cache's last reveal revision turn visible or hidden.
    void FlipRevealedDecals(DecalCache& cache, DecalFrameInput& frame) const;
    // Drops the holes in-place removals left (amortized: only once they outnumber the live entries).
    static void CompactDecalCache(DecalCache& cache);

    struct DecalMaterialLibrary
    {
        std::uint64_t revision = 0;
        std::map<std::string, std::uint32_t, std::less<>> rowByReference;
        std::vector<GPUDecalMaterial> rows;
        std::vector<DecalBlendMode> blendModes;
        // Decal phase P3: per row, whether its runtime decals are saved (DecalMaterialData::saveRuntimeDecals).
        std::vector<std::uint8_t> saveRuntimeDecals;
        std::vector<Texture::Dependency> retained;
        // The rows' textures before the last reload (frames in flight may still read them).
        std::vector<Texture::Dependency> previousRetained;
        std::vector<Texture*> textures;
        // Decal phase P2: each row's textures by slot (color, normal, mask, emission; null: none), each texture's current
        // lease, and leases a mip swap replaced, released RetireCaptures captures later (frames in flight may read them).
        std::vector<std::array<Texture*, 4>> rowTextures;
        std::unordered_map<const Texture*, Texture::Dependency> leaseByTexture;
        std::deque<std::pair<std::uint64_t, Texture::Dependency>> retiring;
        std::uint64_t swapSerial = 0;
        std::uint64_t captures = 0;
        std::set<std::string, std::less<>> failed;
        // Decal phase P3: a row is ready once every texture it names is resident (FileSceneAssetCatalog::RequestDecalTexture).
        // Until then its decals wait (DecalCache::waiting). The serial moves when a row turns ready or fails.
        enum class RowState : std::uint8_t
        {
            Loading,
            Ready,
            Failed
        };

        struct PendingRow
        {
            std::uint32_t row = 0;
            std::string reference;
            std::array<std::optional<std::string>, 4> textures;
        };

        std::vector<RowState> rowStates;
        std::vector<PendingRow> pending;
        std::uint64_t readySerial = 0;
    };

    // The row of a decal material, loading it on first use; false (with error) when it cannot load.
    // Decal phase P2: after mip swaps replaced decal textures, the rows take their textures' new descriptors.
    void RefreshDecalTextureDescriptors(FileSceneAssetCatalog& catalog) const;
    // Decal phase P3: false with `loading` set while its textures load (ask again on a later frame).
    bool ResolveDecalMaterial(std::string_view reference, FileSceneAssetCatalog& catalog, const std::filesystem::path& projectRoot,
        const ProjectAssetRegistry& registry, std::uint32_t& row, bool& loading, std::string& error) const;
    // Decal phase P3: every loading row asks for its textures again; a row whose textures are all resident turns ready (its
    // descriptors written, the row handed to the renderer, its textures into the decal mip feedback).
    void AdvanceLoadingDecalMaterials(FileSceneAssetCatalog& catalog, const std::filesystem::path& projectRoot,
        const ProjectAssetRegistry& registry) const;
    void PublishDecalMipTextures(FileSceneAssetCatalog& catalog) const;

    // Decal phase P3: the runtime decal ring (SceneRuntimeDecals.cpp).
    struct RuntimeDecal
    {
        std::uint32_t generation = 0;
        bool alive = false;
        // The renderer holds it (under instance.key).
        bool published = false;
        // In `changed` already, and in `fading` already.
        bool queued = false;
        bool listedFading = false;
        bool fading = false;
        RuntimeDecalSpawn spawn;
        // Its material's row once resolved (UINT32_MAX: not yet).
        std::uint32_t materialRow = UINT32_MAX;
        double fadeStart = 0.0;
        double fadeEnd = 0.0;
        // Its lifetime ends (infinite: none).
        double expires = 0.0;
        DecalInstance instance;
    };

    struct RuntimeDecalPool
    {
        std::vector<RuntimeDecal> slots;
        // The next slot to fill: the oldest decal (the ring's order is spawn order).
        std::uint32_t cursor = 0;
        std::uint32_t live = 0;
        double clock = 0.0;
        // Slots to hand to the renderer at the next capture, and keys it must drop.
        std::vector<std::uint32_t> changed;
        std::vector<std::uint64_t> removals;
        std::vector<std::uint32_t> fading;
        // Lifetimes ending, earliest first: (time, slot, generation).
        std::multimap<double, std::pair<std::uint32_t, std::uint32_t>> deadlines;
        // Each owning level's decals and whether it was drawn when they were last shown.
        std::map<std::uint32_t, std::set<std::uint32_t>> byOwner;
        std::map<std::uint32_t, bool> ownerDrawn;
        std::uint64_t observedReveal = 0;
        std::uint64_t observedStructure = 0;
        // Decals whose material's textures are still loading; tried again when the library's ready serial moves.
        std::vector<std::uint32_t> waiting;
        std::uint64_t readySerial = 0;
    };

    // The runtime decals' part of a capture: `full`, every live one into `frame.decals` (the complete set); otherwise only those
    // that changed (and the removals).
    void CaptureRuntimeDecals(DecalFrameInput& frame, bool full, FileSceneAssetCatalog& catalog,
        const std::filesystem::path& projectRoot, const ProjectAssetRegistry& registry, DecalCaptureFailures& failures) const;
    // Resolves a decal's material and fills its instance; false while its textures load (it waits) or when it failed (it is gone).
    bool PrepareRuntimeDecal(std::uint32_t slot, FileSceneAssetCatalog& catalog, const std::filesystem::path& projectRoot,
        const ProjectAssetRegistry& registry, DecalCaptureFailures& failures) const;
    void QueueRuntimeDecal(std::uint32_t slot) const;
    void RemoveRuntimeDecal(std::uint32_t slot) const;
    void StartRuntimeDecalFade(std::uint32_t slot, float seconds) const;

    mutable RuntimeDecalPool m_runtimeDecals;

    // Decal phase P4 (SceneAccumulation.cpp).
    struct AccumulationState
    {
        Accumulation::Store store;
        // Paint canvases: the fine paint beside the bricks (loaded, unloaded and saved with them).
        Accumulation::CanvasStore canvases;
        Accumulation::Store::OwnerOf ownerOf;
        // Rows whose bricks are in the store, and the level-table revisions last checked.
        std::set<std::uint32_t> loaded;
        std::uint64_t observedReveal = UINT64_MAX;
        std::uint64_t observedStructure = UINT64_MAX;
        std::size_t observedRows = 0;
        // Play: each loaded level's bricks at the start.
        std::optional<std::map<std::uint32_t, Accumulation::BrickSet>> session;
        std::map<std::uint32_t, Accumulation::CanvasLevel> canvasSession;
    };

    AccumulationState m_accumulation;
    mutable std::optional<DecalCache> m_decalCache;

    // Post processing: CapturePostVolumes's volume objects (slot and component) and what they were found from.
    struct PostVolumeCache
    {
        MetadataValidationPass::Fingerprint storage;
        std::uint64_t editRevision = 0;
        std::uint64_t hierarchyRevision = 0;
        std::uint64_t structureRevision = 0;
        std::vector<std::pair<RenderObjectID, PostVolumeComponent>> volumes;
    };
    mutable std::optional<PostVolumeCache> m_postVolumeCache;
    struct MotionBlurExclusionCache
    {
        MetadataValidationPass::Fingerprint storage;
        std::uint64_t editRevision = 0;
        std::uint64_t structureRevision = 0;
        std::vector<std::uint32_t> slots;
    };
    mutable std::optional<MotionBlurExclusionCache> m_motionBlurExclusionCache;
    mutable DecalMaterialLibrary m_decalMaterialLibrary;
    // Matter MP0: the substances the emitters name (row = the particles' substance index, at most 256), by reference.
    struct SubstanceLibrary
    {
        std::uint64_t revision = 0;
        std::map<std::string, std::uint32_t, std::less<>> rowByReference;
        std::vector<MatterSubstanceGpu> rows;
        std::set<std::string, std::less<>> failed;
        // MP2: rows whose sprite atlas is not resident yet (row, texture reference), the resident atlases and their leases.
        std::vector<std::pair<std::uint32_t, std::string>> pendingSprites;
        std::vector<Texture*> spriteTextures;
        std::unordered_map<const Texture*, Texture::Dependency> leaseByTexture;
        // MP4: each row's impact mark (decal material, size, lifetime; Engine registers its template).
        std::vector<MatterSubstanceMark> marks;
    };
    mutable SubstanceLibrary m_substanceLibrary;
    // AIR humidity H2: what each Mist Emitter substance is, resolved by CaptureMatter (where substances load) and read by
    // CaptureMistEmitters: water (Matter's droplets) and the fold color (working space) other substances' mist takes.
    struct MistSubstanceKind
    {
        bool water = false;
        float color[3] = {1.0f, 1.0f, 1.0f};
    };
    mutable std::map<std::string, MistSubstanceKind, std::less<>> m_mistSubstanceKinds;
    std::uint64_t m_substanceRevision = 0;
    mutable std::vector<std::string> m_matterOrphanEmitters;
    // MP6 (design 12.2): the rows each unrevealed level's Matter names (its reveal waits on their sprites), from the last capture.
    mutable std::unordered_map<std::size_t, std::vector<std::uint32_t>> m_matterUnrevealedRows;
    mutable bool m_matterCaptured = false;
    mutable std::set<std::string, std::less<>> m_matterRequestedSubstances;
    // The level row an object belongs to (0: none or the scene's own), and whether that level is revealed.
    std::size_t MatterLevelRow(std::string_view id) const;
    bool MatterLevelRevealed(std::size_t row) const;
    // The substance row for `reference`, loading it on first use; false: it cannot be used (logged once).
    bool ResolveSubstance(std::string_view reference, FileSceneAssetCatalog& catalog, const std::filesystem::path& projectRoot,
        const ProjectAssetRegistry& registry, std::uint32_t& row) const;
    // Rows the next capture hands over (added or reloaded since the last one).
    mutable std::vector<std::uint32_t> m_decalNewMaterialRows;
    std::uint64_t m_decalMaterialRevision = 0;
    std::uint64_t m_validityEpoch = 0;
    const ValidatedObjectIndex& CurrentValidatedIndex() const;
    bool InspectSelectedObjectFully(RenderObjectID runtimeIndex, SceneObjectMetadata& metadata, SceneObjectDocument& object) const;
    PhysicsPresentationReadiness GetPhysicsPresentationBoundaryReadiness(const Renderer& renderer,
        std::string& error, bool clearing) const;
    std::uint64_t m_physicsPresentationRevision = 0;
    bool ValidatePhysicsPresentationBoundary(const Renderer& renderer, std::string& error, bool clearing = false) const;
    bool PreparePhysicsPresentation(const Physics::RuntimePoseSnapshot& snapshot, std::vector<std::optional<Physics::Pose>>& poses,
        std::string& error) const;
    const std::thread::id m_ownerThread = std::this_thread::get_id();
    std::optional<PhysicsPresentationAssociation> m_activePresentationAssociation;
    // Checked binding-only commits preserve stable object ownership and matrices.
    // Refresh internal evidence; previously issued external associations stay stale.
    void RevalidatePhysicsPresentationBindings(const Renderer& renderer) noexcept;
#ifndef NDEBUG
    // ECS phase 9 (9c-1): records (record) or checks (when the material-table revision moved since the record) every bound slot's
    // material GPU indices and binding revisions; slots whose binding revision changed are skipped when skipRebound (a binding
    // publication changed them). Differences go to the ECS failure channel.
    void GuardPresentationMaterialIndices(const Renderer& renderer, bool record, bool skipRebound) const noexcept;
    // The pose owners point into the accepted association (or nowhere).
    void CheckPresentationOwners() const noexcept;
#endif
    std::shared_ptr<const CookedScene::ArchiveScene> m_archiveScene;
    std::string m_readOnlyReason;
    CandidateValidator m_candidateValidator;
    NewEntityPolicy m_newEntityPolicy;
    ObjectValidator m_objectValidator;
    bool ValidateCompositeCandidate(const SceneDocument& candidate, std::string* errorMessage) const;
    bool ReadOnlyError(std::string* errorMessage) const;

    // ECS mirror points (phase 2). Every operation that may change the document opens an EcsShadowScope. When the outermost
    // scope ends, the registry is brought up to date with the document (and, in Debug, checked; SceneEcsShadow.h); a scope
    // that starts while the document differs from the last mirror reports a change made outside every mirror point. Since
    // phase 4 component edits write the registry first and leave it current, so their scopes resync nothing.
    class EcsShadowScope
    {
        public:
        EcsShadowScope(FileSceneRuntime& runtime, const char* operation) noexcept
            : m_runtime(runtime)
            , m_operation(operation)
        {
            m_runtime.BeginEcsShadowOperation(m_operation);
        }

        ~EcsShadowScope()
        {
            m_runtime.EndEcsShadowOperation(m_operation);
        }

        EcsShadowScope(const EcsShadowScope&) = delete;
        EcsShadowScope& operator=(const EcsShadowScope&) = delete;

        private:
        FileSceneRuntime& m_runtime;
        const char* m_operation;
    };

    // 8g-3: a topology edit's registry side (Parent, LocalTransform, DocumentOrder) before the document is patched; false (counted
    // or reported) when the registry was not current or could not take it, and the next mirror point rebuilds it.
    bool ApplyTopologyToRegistry(std::span<const SceneObjectDocument> objects) noexcept;

    // ECS phase 8 (8k-3c): a material binding acceptance's registry side. Prepare stages the object's MeshRenderer with the new
    // fallback and slot bindings (may allocate; false when the registry is not current or refuses); Commit applies it after the
    // document was patched and adopts the document's stamp (noexcept), or, when nothing was prepared, mirrors as before.
    bool PrepareMeshRendererWrite(const std::string& objectID, const std::string& materialReference,
        const std::map<std::string, std::string>& slotBindings, Ecs::EditTransaction& transaction);
    void CommitMeshRendererWrite(bool prepared, Ecs::EditTransaction& transaction, const char* operation) noexcept;

    // 8g-3: the registry (generation, level-0 revision) at which its objects last matched the clean document; dirty checks at the
    // same revision compare only the header. Counters for the verifiers.
    mutable std::optional<std::pair<std::uint64_t, std::uint64_t>> m_cleanRevision;
    // T-15 (PrepareDirtyCheck): the worker's compare and the state it was prepared at; the revision last seen and since when.
    struct PreparedDirtyCheck
    {
        std::pair<std::uint64_t, std::uint64_t> revision;
        std::uint64_t savedBytesSerial = 0;
        JobPool::Handle job;
        // -1 while the job runs, then 1 when the objects serialize to the saved bytes, 0 otherwise.
        std::shared_ptr<std::atomic<int>> objectsEqual;
    };
    mutable std::optional<PreparedDirtyCheck> m_preparedDirtyCheck;
    std::pair<std::uint64_t, std::uint64_t> m_dirtyCheckStableRevision{};
    std::chrono::steady_clock::time_point m_dirtyCheckStableSince{};
    // Takes a finished (or, with wait, a pending) prepared check: a clean revision when it still applies.
    void HarvestPreparedDirtyCheck(bool wait) const;
    // 8k-3c: the registry state (generation, hierarchy revision, level revisions) the hierarchy association last matched.
    mutable std::vector<std::uint64_t> m_hierarchyAssociationKey;
    // 8i-1: GetLiveDocument's cache and its key (registry generation, every level's revision).
    mutable std::shared_ptr<const SceneDocument> m_liveDocument;
    mutable std::vector<std::uint64_t> m_liveDocumentKey;
    mutable std::uint64_t m_dirtyFastChecks = 0;
    mutable std::uint64_t m_dirtyFullChecks = 0;

public:
    std::uint64_t GetDirtyFastChecks() const noexcept
    {
        return m_dirtyFastChecks;
    }

    std::uint64_t GetDirtyFullChecks() const noexcept
    {
        return m_dirtyFullChecks;
    }

    // T-15 tests: the next CheckUnsavedChanges runs the full compare (as when no check was prepared).
    void ForgetCleanRevisionForTesting() const noexcept
    {
        m_cleanRevision.reset();
    }

    // ECS phase 8 (8k-3d): the document's object releases, restorations for whole-scene operations, deferred releases (the
    // registry did not reproduce the document), and operations refused on a released document whose registry was not current.
    struct DocumentReleaseCounts
    {
        std::uint64_t releases = 0;
        std::uint64_t restorations = 0;
        std::uint64_t deferred = 0;
        std::uint64_t staleRefusals = 0;
        std::size_t savedBytes = 0;
    };

    DocumentReleaseCounts GetDocumentReleaseCounts() const noexcept
    {
        DocumentReleaseCounts counts = m_releaseCounts;
        // A serialization still running counts as none yet (statistics never wait).
        const bool ready = m_savedBytes && m_savedBytes->wait_for(std::chrono::seconds(0)) == std::future_status::ready;
        counts.savedBytes = ready && m_savedBytes->get() ? m_savedBytes->get()->size() : 0;
        return counts;
    }

    bool DocumentObjectsReleased() const noexcept
    {
        return m_fileScene.ObjectsReleased();
    }

    // 8k-3d: a reader answering from the document because the registry is not current: counted while the document holds its
    // objects; on a released document (no objects to answer from) a loud, counted refusal, and the reader answers empty.
    void CountDocumentFallback(std::string_view reader) const;

private:
    // After the document was patched: the registry adopts its stamp (when ApplyTopologyToRegistry succeeded).
    void AdoptTopologyDocument(bool registryFirst, const char* operation) noexcept;

    void BeginEcsShadowOperation(const char* operation) noexcept;
    void EndEcsShadowOperation(const char* operation) noexcept;
    // ECS phase 8 (8k-3d): after an outermost operation, a document holding its objects gives them up once the registry is current
    // and reproduces them (the registry then holds the scene).
    // A clean standalone document leaves its saved bytes for the dirty check.
    void SettleDocument(const char* operation) noexcept;
    // ... and a whole-scene operation (scene preparation and commit) gets them back from the registry first; false when it cannot.
    bool RestoreDocumentObjects(const char* operation, std::string* errorMessage);
    // A released document whose registry is not current: the operation is refused, logged and counted; nothing is written.
    bool RefuseStaleRegistry(std::string_view operation, std::string* errorMessage = nullptr) const;
    // The saved file's bytes of a released standalone scene that was clean when released. H1: serialized on a worker from the
    // released objects (a large scene's serialization was a long main-thread step of every scene commit); the dirty check waits
    // for it only when it needs the bytes. An empty result: serialization failed (no bytes, as before).
    std::optional<std::shared_future<std::optional<std::string>>> m_savedBytes;
    // T-15: changes whenever m_savedBytes is set or reset (a prepared dirty check compared against older bytes is dropped).
    std::uint64_t m_savedBytesSerial = 0;
    const std::string* SavedBytes() const;
    mutable DocumentReleaseCounts m_releaseCounts;
    mutable SceneDocument m_verificationDocument;
    std::uint64_t m_inPlaceReorders = 0;
    std::uint64_t m_wholeReorders = 0;
    // Mirrors now, outside any scope: a candidate runtime that will replace this one, or a friend's direct commit.
    void MirrorEcsShadow(const char* operation) noexcept;
    // A candidate built from `source` keeps the session's level list (like the composite hooks).
    void CopyEcsShadowSession(const FileSceneRuntime& source);
    // The fingerprint of the document as it is now (what the shadow's last mirror or edit must match).
    SceneEcsShadow::Stamp CurrentEcsShadowStamp() const noexcept;
    // Brings the registry up to date for an edit; false when it cannot be (mirroring disabled or failed).
    bool EnsureEcsRegistryCurrent(const char* operation) noexcept;
    // RenameObject's commit once its checks passed (`current` is the validated selection): the Name component and the document
    // object's name in one noexcept step, the composite World's per-entity rules instead of a whole candidate document.
    bool RenameOnRegistry(const SceneObjectMetadata& current, std::string name, std::string* errorMessage);

    std::unique_ptr<SceneEcsShadow> m_ecsShadow;
    // ECS phase 5: installed as m_scene's transform hook (it reads the members above).
    friend class SceneTransformSystem;
#if defined(ENGINE_HAS_VERIFICATION)
    // ECS phase 7: the Play refusal cases edit the mapping and the document directly.
    friend class RenderingVerification;
#endif
    std::unique_ptr<SceneTransformSystem> m_transformSystem;
    std::vector<std::string> m_ecsShadowLevels;
    Ecs::AvailabilityQueue m_entityAvailability;
    SceneLevels::LevelTable m_levelTable = [] { SceneLevels::LevelTable table; table.Reset({std::string()}); return table; }();
    // ECS phase 9 (9b-1): advances when a level's drawn state (revealed and eye-visible) changes (SetLevelDisplay); the lighting
    // cache compares it.
    std::uint64_t m_levelRevealRevision = 0;
    static constexpr std::uint64_t EntityKey(Ecs::Entity entity) noexcept
    {
        return (static_cast<std::uint64_t>(entity.generation) << 32) | entity.index;
    }
    std::unordered_set<std::uint64_t> m_removedEntities;
    // True unless the object's level is not drawn: a level that is hidden (not revealed) or out of the eye's view (Josh, 9c:
    // an eye-hidden Local Level's Lights are hidden too and light nothing) leaves its Lights out of the light extract, and its
    // objects out of the Editor's wireframes.
    bool IsLevelDrawn(const std::string& objectID) const;
    bool IsLevelDrawn(Ecs::Entity entity) const;
    // The Lights of objects spawned during Play: their entities, in creation order. The revision counts joins and departures.
    std::vector<Ecs::Entity> CollectRuntimeLights() const;
    std::uint64_t m_runtimeLightRevision = 0;
    int m_ecsShadowDepth = 0;
    // EditDocument handed out the document; the next mirror point resyncs without reporting the change.
    bool m_ecsShadowExternalEdit = false;
    // No coordinator exists in S.5B. Only the future matching renderer/DXR
    // transaction may call this at the main-thread pre-recording boundary.
    friend class SceneMembershipPublication;
    friend class MeshResidencyPublication;
    friend class SceneMaterialBindingPublication;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class SceneMaterialBindingVerification;
#endif
    friend class Engine;
#if defined(ENGINE_HAS_VERIFICATION)
    friend class ScenePhysicsDataVerification;
    friend class PrimitiveCreationVerification;
    friend class MarqueeSelectionVerification;
    friend class PresentationTransformVerification;
    friend class SceneHierarchyVerification;
    friend class ResidencyBatchVerification;
    // ECS phase 9 (9d-3): the level streaming case reads the runtime's hierarchy state.
    friend class CompositeWorldEditorVerification;

    // H.3 internal seam only. Production admission keeps rejecting nonempty parents until H.4.
    // Validates the candidate edges, evaluates every world, then commits document parents,
    // hierarchy state and Scene topology together, or changes nothing.
    bool CommitHierarchyForVerification(std::span<const std::string> parentIDs, std::string* errorMessage);
#endif
    // Advances `state` to `objects` and maps the forest onto commit-time slots, where slot i will
    // hold slotObjectIDs[i]. A flat forest yields an empty topology. Changes only its outputs.
    static bool PrepareCommitHierarchy(SceneHierarchy::State& state, std::span<const SceneObjectDocument> objects,
        std::span<const std::string_view> slotObjectIDs, SceneHierarchyTopology& topology, std::string* errorMessage);

    // Maps a validated forest onto runtime slots through the object-ID mapping.
    bool BuildHierarchyTopology(const SceneHierarchy::State& state, std::span<const SceneObjectDocument> objects,
        SceneHierarchyTopology& topology, std::string* errorMessage) const;

    // Only Engine archive bootstrap or an explicit diagnostic can open this runtime's gate.
    bool m_cookedPublicationAuthorized = false;
    struct MeshResidencyEntry;
    struct MeshResidencyPreparation;
    std::optional<MeshResidencyEntry> PrepareMeshResidencyEntry(const MeshResidencyRequest& request,
        FileSceneAssetCatalog& catalog, std::span<const MeshResidencyEntry> staged, std::string* errorMessage,
        std::optional<MeshResidencySourceLock>* pin) const;
    bool ValidatePreparedMeshResidencyTransaction(const MeshResidencyToken& token,
        const FileSceneAssetCatalog& catalog, std::string* errorMessage) const;
    std::optional<SceneObjectMetadata> ValidatePreparedMeshResidencyEntry(const MeshResidencyEntry& prepared,
        const FileSceneAssetCatalog& catalog, std::string* errorMessage) const;
    MeshResidencySourceLock ValidatePreparedMeshResidencySources(const MeshResidencyEntry& prepared,
        const SceneObjectMetadata& current, FileSceneAssetCatalog& catalog, std::string* errorMessage) const;
    // Identity of every entry; failedObjectID names the first stale entry.
    bool ValidatePreparedMeshResidencyIdentity(const MeshResidencyToken& token,
        const FileSceneAssetCatalog& catalog, std::string* errorMessage, std::string* failedObjectID = nullptr) const;
    // Identity, sources and staged bindings of every entry, returning one pin per
    // unique source mesh. Empty pins mean failure; failedObjectID names the entry.
    MeshResidencySourcePins ValidatePreparedMeshResidency(const MeshResidencyToken& token,
        FileSceneAssetCatalog& catalog, std::string* errorMessage, std::string* failedObjectID = nullptr) const;
    // Accepted transaction only: caller retains the freshly validated source
    // pins and proves matching renderer readiness, epochs and revision capacity.
    void ApplyPreparedMeshResidency() noexcept;
    bool CommitMeshResidency(const MeshResidencyToken& token, FileSceneAssetCatalog& catalog,
        std::string* errorMessage = nullptr);

    struct MeshResidencyEntry
    {
        SceneObjectMetadata selection;
        MeshResidencyCandidate candidate;
        Material* fallback = nullptr;
        // UV tiling per object: the mesh a resident object held when a swap to or from a derived copy was staged (null: the
        // object was pending, the ordinary arrival).
        Mesh* originalMesh = nullptr;

        std::map<std::string, Material*> originalSlots;
        std::map<std::string, Material*> runtimeSlots;
        std::map<std::string, Material*> committedSlots;
    };

    // Entries are fully built before staging; the commit only iterates them.
    struct MeshResidencyPreparation
    {
        MeshResidencyToken token;
        FileSceneAssetCatalog* catalog = nullptr;
        std::vector<MeshResidencyEntry> entries;
    };
    std::optional<MeshResidencyPreparation> m_meshResidency;

    std::uint64_t m_nextMeshResidency = 1;
    std::uint64_t m_residencyRevision = 0;

    struct MaterialAssignment
    {
        MaterialAssignmentToken token;

        SceneObjectMetadata selection;

        FileScene original;
        FileScene candidate;

        SceneDocument liveBefore;
        // ECS phase 8 (8k-3d): with the document's objects released, the candidate scene's objects are held here instead
        // (the candidate FileScene then carries only the header and the edited state).
        SceneDocument candidateLive;

        const SceneDocument& CandidateDocument() const noexcept
        {
            return candidate.ObjectsReleased() ? candidateLive : candidate.GetDocument();
        }

        const std::vector<SceneObjectDocument>& OriginalObjects() const noexcept
        {
            return original.ObjectsReleased() ? liveBefore.objects : original.GetDocument().objects;
        }

        std::map<std::string, std::string> slotBindings;
        std::map<std::string, Material*> originalSlots;
        std::map<std::string, Material*> stagedRuntimeSlots;
        std::map<std::string, Material*> stagedCommittedSlots;
        std::map<std::string, Material*> expectedAppliedSlots;
        std::optional<MeshResidencyCandidate> pendingSlotSource;
        FileSceneAssetCatalog* pendingSlotCatalog = nullptr;

        std::optional<std::string> slotID;
        Mesh* expectedMesh = nullptr;
        Material* stagedMaterial = nullptr;

        Material* previousMaterial = nullptr;
        Material* appliedMaterial = nullptr;

        bool applied = false;
    };
    std::optional<MaterialAssignment> m_materialAssignment;

    std::uint64_t m_nextMaterialAssignment = 1;
    const std::uint64_t m_instanceIdentity;
    FileScene m_fileScene;
    SceneHierarchy::State m_hierarchy;

    Scene m_scene;
    SceneViewSettings m_viewSettings;

    SceneObjectMapping m_objectMapping;

    std::optional<PreparedScene> m_preparedScene;
    std::optional<PreparedMetadataScene> m_preparedMetadata;
    // T-15: the commit's hierarchy (PrepareCommitHierarchy over the prepared document) built on a worker between the metadata
    // preparation and its commit. The commit uses it only when the hierarchy it started from is still the runtime's and the
    // commit's slots are the prepared objects (the document itself is checked equal first); otherwise it builds it as before.
    // The job reads m_preparedMetadata->document: everything that changes or frees it drops the job first.
    // ENGINE_HIERARCHY_PREPARE_WORKER=0: built in the commit, as before.
    struct PreparedCommitHierarchy
    {
        SceneHierarchy::State base;
        SceneHierarchy::State state;
        SceneHierarchyTopology topology;
        bool succeeded = false;
        std::string error;
    };
    std::shared_ptr<PreparedCommitHierarchy> m_preparedHierarchy;
    JobPool::Handle m_preparedHierarchyJob;
    void StartPreparedHierarchy();
    void DropPreparedHierarchy() noexcept;
};
