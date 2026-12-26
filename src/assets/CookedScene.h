#pragma once
#include "Scene/SceneDocument.h"
#include "assets/ArchiveCookedMeshProvider.h"
#include "assets/ProjectAssetRegistry.h"
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>

struct CompositeWorld;

namespace CookedScene
{
    // What a packaged World opens with: every Local Level's objects, or the World's own (its levels stream in). A World without a
    // Main Camera of its own also opens with the first Local Level that has one, so there is a view from the first frame.
    enum class WorldContent { AllLevels, WorldOnly };

    inline constexpr std::uint32_t LegacyVersion = 1;
    inline constexpr std::uint32_t BoxPhysicsVersion = 2;
    inline constexpr std::uint32_t SpherePhysicsVersion = 3;
    inline constexpr std::uint32_t CapsulePhysicsVersion = 4;
    inline constexpr std::uint32_t CapsuleRotationVersion = 5;
    inline constexpr std::uint32_t ContactEventsVersion = 6;
    inline constexpr std::uint32_t TriggerColliderVersion = 7;
    inline constexpr std::uint32_t CharacterControllerVersion = 8;
    inline constexpr std::uint32_t HierarchyVersion = 9;
    inline constexpr std::uint32_t CameraVersion = 10;
    inline constexpr std::uint32_t LightVersion = 11;
    inline constexpr std::uint32_t EnvironmentNoneVersion = 12;
    inline constexpr std::uint32_t ObjectLightingVersion = 13;
    // Physical light units (PhotometricUnits.h): no range; scene calibration replaces ambient strength.
    inline constexpr std::uint32_t PhysicalLightingVersion = 14;
    // Photographic exposure on every Camera component and on the Editor viewport camera.
    inline constexpr std::uint32_t CameraExposureVersion = 15;
    // AS.5 Script component per object (enabled, script asset reference, class name).
    inline constexpr std::uint32_t ScriptVersion = 16;
    // Audio.2A Audio Source and Audio Listener components per object.
    inline constexpr std::uint32_t AudioVersion = 17;
    // Same layout as AudioVersion; collider dimensions and offsets are object-local (ColliderScaleMigration.h).
    inline constexpr std::uint32_t ColliderScaleVersion = 18;
    // M4: per-object acoustic settings.
    inline constexpr std::uint32_t AcousticsVersion = 19;
    // M6.9: Audio Source and Audio Listener reflection settings.
    inline constexpr std::uint32_t ReflectionSettingsVersion = 20;
    // M7: Probe Volumes.
    inline constexpr std::uint32_t ProbeVolumeVersion = 21;
    // M7.1: a Probe Volume's inside-solid filter setting.
    inline constexpr std::uint32_t ProbeFilterVersion = 22;
    // M8.2: a Probe Volume's reflection bake settings and baked reflections reference.
    inline constexpr std::uint32_t BakedReflectionsVersion = 23;
    // M9.5: a Probe Volume's pathing enable, pathing bake settings and baked pathing reference; an Audio Source's pathing opt-in.
    inline constexpr std::uint32_t PathingVersion = 24;
    // AIR.3: an Air Motor per object.
    inline constexpr std::uint32_t AirMotorVersion = 25;
    // AIR.4D D2: an Air Motor's emission origin and emission radius.
    inline constexpr std::uint32_t AirMotorEmissionVersion = 26;
    // AIR.4D D2.1: Air Motor emission semi-axes and rotation replace the emission radius.
    inline constexpr std::uint32_t AirMotorShapeVersion = 27;
    // AIR.4F F2: a Mist Emitter per object.
    inline constexpr std::uint32_t MistEmitterVersion = 28;
    // AIR.4F F4.5.1b: a Mist Emitter's temperature.
    inline constexpr std::uint32_t MistEmitterTemperatureVersion = 29;
    // AIR.4F.2b: a Mist Emitter's mode and a counted list of its mode fields (Point; AIR.4F.2c appends Volume's within this version).
    inline constexpr std::uint32_t MistEmitterModeVersion = 30;
    // AIR.4F.2d.3: the scene's environmental haze, after the camera exposure.
    inline constexpr std::uint32_t EnvironmentalHazeVersion = 31;
    // AIR.4F.2d.3a: the haze's ambient contribution, after its near transition (a V31 haze reads 0: the sun alone).
    inline constexpr std::uint32_t HazeAmbientVersion = 32;
    // AIR.4F.2d.3b: the haze's height bounds, after its ambient (V32 and earlier: off). A V31/V32 haze's clearance stays the haze's: the
    // mist appearance, with its own clearance, is cooked only from V35.
    inline constexpr std::uint32_t HazeHeightVersion = 33;
    // R1.1: the scene's air environment and AIR simulation configuration, after the haze. Earlier payloads read neither (the
    // defaults apply through ResolveAirSimulation).
    inline constexpr std::uint32_t AirConfigurationVersion = 34;
    // R1.3: the scene's mist appearance (SceneDocument::mistRendering), after the air configuration. Earlier payloads have none (the
    // defaults apply), as packaged games rendered before.
    inline constexpr std::uint32_t MistRenderingVersion = 35;
    // R1.4a: the scene's voxel bake settings and manifest reference (SceneDocument::voxelBake), after the mist appearance. Earlier
    // payloads have none, so their scenes have no bake, as packaged games ran before.
    inline constexpr std::uint32_t VoxelBakeVersion = 36;
    // R1.5: moving-solid participation: each physics record's airParticipation (u32), and the scene's AIR moving-solid enable (u32)
    // after the voxel bake. Earlier payloads read Automatic and off.
    inline constexpr std::uint32_t MovingSolidParticipationVersion = 37;
    // Physical sky S0: the scene's stored sky type and physical sky (SceneDocument::skyType, physicalSky), after the moving-solid
    // setting. Earlier payloads store neither (the type is derived from the environment reference, DeriveSkyType). Only an Hdri sky
    // with an asset reference carries an environment binding (SceneSkyUsesEnvironmentAsset).
    inline constexpr std::uint32_t PhysicalSkyVersion = 38;
    // Physical sky S2: a Light's range-attenuation word also carries bit 1, set when the light does not affect the atmosphere
    // (LightComponent::affectsAtmosphere false). Earlier payloads allow bit 0 only and read true.
    inline constexpr std::uint32_t LightAtmosphereVersion = 39;
    // Physical sky S4: the HDRI sky's yaw (SceneLightingSettings::environmentRotationDegrees), one float after the sky record.
    // Earlier payloads read 0.
    inline constexpr std::uint32_t HdriRotationVersion = 40;
    // Physical sky S5: with a physical sky, its night sky and cloud layers, after the HDRI rotation. Earlier payloads read the
    // defaults (no clouds).
    inline constexpr std::uint32_t CloudVersion = 41;
    // Cloud rebuild K1/K3: each cloud layer's type after its coverage map, and the sky's cloud quality after the layers. Earlier
    // payloads read Automatic and Medium.
    inline constexpr std::uint32_t CloudTypeVersion = 42;
    // Atmosphere and weather (S-20): the scene's Weather block (u32 present, then u32 byte count and its WeatherSettingsJson text, at
    // most MaximumWeatherBytes) after the clouds. Earlier payloads have none: no weather.
    inline constexpr std::uint32_t WeatherVersion = 43;
    // Ten cloud types (2026-12-16): the layer type may be any CloudType up to Cirrocumulus (earlier payloads: up to Cirrus), and each
    // layer's species and variety (u32 each) follow its type. Earlier payloads read Automatic and None.
    inline constexpr std::uint32_t CloudGeneraVersion = 44;
    // AIR humidity H2: after the weather, the air environment's humidity (u32 on, f32 relative humidity) when the scene has an air
    // environment; each Mist Emitter's substance (string) and water phase (u32) after its mode fields. Earlier payloads read humidity on
    // at 0.6 and emitters without a substance.
    inline constexpr std::uint32_t AirHumidityVersion = 45;
    inline constexpr std::uint32_t Version = AirHumidityVersion;
    inline constexpr std::uint32_t MaximumWeatherBytes = 1024 * 1024;
    // ECS phase 9 (9g-3): the pak entry payload version of cooked v2 level payloads (CookedLevel, magic ENGCLV01). The v1 versions
    // above are frozen; OpenArchive picks the decoder by the payload's magic.
    inline constexpr std::uint32_t LevelPayloadVersion = 1000;

    constexpr bool IsSupportedVersion(std::uint32_t version)
    {
        return version == LegacyVersion ||
            version == BoxPhysicsVersion ||
            version == SpherePhysicsVersion ||
            version == CapsulePhysicsVersion ||
            version == CapsuleRotationVersion ||
            version == ContactEventsVersion ||
            version == TriggerColliderVersion ||
            version == CharacterControllerVersion ||
            version == HierarchyVersion ||
            version == CameraVersion ||
            version == LightVersion ||
            version == EnvironmentNoneVersion ||
            version == ObjectLightingVersion ||
            version == PhysicalLightingVersion ||
            version == CameraExposureVersion ||
            version == ScriptVersion ||
            version == AudioVersion ||
            version == ColliderScaleVersion ||
            version == AcousticsVersion ||
            version == ReflectionSettingsVersion ||
            version == ProbeVolumeVersion ||
            version == ProbeFilterVersion ||
            version == BakedReflectionsVersion ||
            version == PathingVersion ||
            version == AirMotorVersion ||
            version == AirMotorEmissionVersion ||
            version == AirMotorShapeVersion ||
            version == MistEmitterVersion ||
            version == MistEmitterTemperatureVersion ||
            version == MistEmitterModeVersion ||
            version == EnvironmentalHazeVersion ||
            version == HazeAmbientVersion ||
            version == HazeHeightVersion ||
            version == AirConfigurationVersion ||
            version == MistRenderingVersion ||
            version == VoxelBakeVersion ||
            version == MovingSolidParticipationVersion ||
            version == PhysicalSkyVersion ||
            version == LightAtmosphereVersion ||
            version == HdriRotationVersion ||
            version == CloudVersion ||
            version == CloudTypeVersion ||
            version == WeatherVersion ||
            version == CloudGeneraVersion ||
            version == AirHumidityVersion;
    }
    struct Policy
    {
        // M3.5: the cooked payload bound is the scene loader's decode budget (asset pak entries have no format cap since
        // M-14; World Streaming splits larger levels); the source bound is the JSON the cooker reads. Both bound
        // untrusted input and are checked against actual sizes before reading; nothing is allocated to them.
        size_t maxBytes = 256 * 1024 * 1024, maxObjects = MaximumSceneObjects, maxStringBytes = 4096, maxSlots = 4096;
        std::uintmax_t maxSourceBytes = MaximumSceneSourceBytes;
    };
    struct MeshInput
    {
        AssetID id;
        std::uint64_t generation;
        std::span<const std::byte> payload;
        // M-14: Build Game streams mesh payloads into the archive and keeps only their decoded metadata. When set, it is
        // used instead of decoding `payload` (which may then be empty): the cook reads nothing else from the mesh.
        std::shared_ptr<const CookedMesh::MetadataSnapshot> metadata;
    };
    struct MeshBinding
    {
        CookedMesh::Evidence payload;
        std::uint64_t generation = 0;
        std::vector<MeshMaterialSlot> slots;
        bool operator==(const MeshBinding&) const = default;
    };
    struct EnvironmentInput { AssetID id; std::uint64_t generation; std::span<const std::byte> payload; };
    struct EnvironmentBinding { std::uint64_t generation; EngineAssetPak::Digest sha256; };
    struct Metadata
    {
        SceneDocument document;
        std::optional<EnvironmentBinding> environment;
        // Same order/count as document objects; no mesh means nullopt.
        std::vector<std::optional<MeshBinding>> meshes;
        // Retained to verify archive entry metadata against the decoded payload header.
        std::uint32_t payloadVersion = Version;
    };
    struct ArchiveScene
    {
        const AssetID sceneAsset;
        const std::uint64_t generation;
        const std::shared_ptr<const CookedMeshSource::ArchiveProvider> provider;
        const Metadata metadata;
        // ECS phase 9 (9g-5): a packaged World's composite (metadata then describes its composite document); null for one scene.
        const std::shared_ptr<const CompositeWorld> composite;
        // Every member is const and the provider is a pinned snapshot, so the whole-scene result is computed once and reused
        // (C-10: per-object residency checks called this once per object, O(objects^2) on large packaged scenes).
        bool ValidateReferences(std::string* error = nullptr) const;
        // Object indices whose authored mesh reference equals `reference` (document order); empty when absent.
        std::span<const size_t> ObjectsWithMesh(std::string_view reference) const;
    private:
        struct ReferenceIndex
        {
            std::once_flag once;
            bool valid = false;
            std::string error;
            std::unordered_map<std::string, std::vector<size_t>> objectsByMesh;
        };
        const ReferenceIndex& References() const;
        bool ValidateReferencesUncached(std::string* error) const;
        const std::unique_ptr<ReferenceIndex> m_references = std::make_unique<ReferenceIndex>();
        ArchiveScene(AssetID id, std::uint64_t gen, std::shared_ptr<const CookedMeshSource::ArchiveProvider> source, Metadata data,
            std::shared_ptr<const CompositeWorld> world = nullptr)
            : sceneAsset(std::move(id)), generation(gen), provider(std::move(source)), metadata(std::move(data)),
              composite(std::move(world)) {}
        friend std::shared_ptr<const ArchiveScene> OpenArchive(const std::filesystem::path&, const std::filesystem::path&, const AssetID&, const Policy&,
            WorldContent);
    };
    // Authoring only. Explicit prepared mesh bytes, no path discovery/fallback.
    // Throws diagnostic runtime_error; allocation exceptions propagate.
    std::vector<std::byte> Cook(const SceneDocument&, std::span<const MeshInput>, const ProjectAssetRegistry&, const Policy& = {}, const EnvironmentInput* = nullptr);
    std::vector<std::byte> CookFile(const std::filesystem::path&, std::span<const MeshInput>, const ProjectAssetRegistry&, const Policy& = {});
    Metadata Decode(std::span<const std::byte>, const Policy& = {});
    std::shared_ptr<const ArchiveScene> OpenArchive(const std::filesystem::path& toc, const std::filesystem::path& pak,
        const AssetID& sceneAsset, const Policy& = {}, WorldContent content = WorldContent::AllLevels);
}
