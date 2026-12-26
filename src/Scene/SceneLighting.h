#pragma once

#include "Math/Matrix4.h"
#include "Math/Vector3.h"
#include "Scene/LightComponent.h"
#include "Scene/SceneLightingSettings.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <string>
#include <vector>

struct SceneDocument;
struct SceneObjectDocument;

// A Directional Light's celestial-body look (custom sky SK-1/SK-2): LightComponent's surface texture, limb darkening,
// rotation, spin, flipbook and glow fields, unchanged. Defaults are today's disk with no glow.
struct ResolvedCelestialBody
{
    std::string surfaceTexture;
    float limbDarkening = LightComponent::DefaultLimbDarkening;
    float surfaceRotation = 0.0f;
    float surfaceSpin = 0.0f;
    std::uint32_t flipbookColumns = 1;
    std::uint32_t flipbookRows = 1;
    float flipbookFramesPerSecond = 0.0f;
    float glowIntensity = 0.0f;
    float glowRadius = LightComponent::DefaultGlowRadius;
    float glowFalloff = LightComponent::DefaultGlowFalloff;
    std::string glowTexture;

    bool operator==(const ResolvedCelestialBody&) const = default;
};

// One enabled Light resolved at an accepted world transform. Values only: no scene object,
// component pointer or GPU resource. Direction is the direction light travels (world +Z of the
// object), matching the legacy DirectionalLight::direction convention.
struct ResolvedSceneLight
{
    LightType type = LightType::Point;
    Vector3 position;
    Vector3 direction{0.0f, 0.0f, 1.0f};
    Vector3 color{1.0f, 1.0f, 1.0f};
    float intensity = 0.0f;
    float angularRadius = 0.0f;
    // LightComponent::sourceRadius (Point/Spot).
    float sourceRadius = 0.0f;
    // Physical sky S2: LightComponent::affectsAtmosphere (Directional).
    bool affectsAtmosphere = true;
    float range = 0.0f;
    bool rangeAttenuation = true;
    float innerConeAngle = 0.0f;
    float outerConeAngle = 0.0f;
    // LightComponent::colorInput (CS10/CS10c).
    ColorInput colorInput;
    // Area lights (Area only): the panel's width axis (world +X of the object, unit, orthogonal to direction; the height axis
    // is cross(direction, tangent)) and the LightComponent's area fields.
    Vector3 tangent{1.0f, 0.0f, 0.0f};
    AreaLightShape areaShape = AreaLightShape::Rectangle;
    float areaWidth = 1.0f;
    float areaHeight = 1.0f;
    float areaDiameter = 1.0f;
    bool areaTwoSided = false;
    float areaSpread = LightComponent::MaximumAreaSpread;
    std::array<float, AreaLightFlapCount> barnDoorAngles{};
    std::array<float, AreaLightFlapCount> barnDoorLengths{};
    // Project-relative path of the panel's source texture (empty: none).
    std::string areaSourceTexture;
    // Directional only: the disk's look and the sun's glow (custom sky SK-1/SK-2).
    ResolvedCelestialBody celestial;

    // The owning scene object's stable ID. Identity only: no lighting path reads it (RTXPT.3 RTXDI only).
    std::string objectID;
};

// Frame-local lighting of one committed scene, captured from a coherent document and its accepted
// presentation transforms and passed by value to the renderer.
//
// File-scene snapshots are authoritative, including scenes with no directional components. The first
// enabled directional in document order owns the existing shadow/secondary-lighting sun path.
// Other directionals retain the existing direct table-light behavior.
struct SceneLightingSnapshot
{
    // M3.5: identifies this snapshot's content. Equal non-zero revisions mean identical snapshots (FileSceneRuntime::
    // CaptureSceneLightingShared assigns a new process-unique value whenever it rebuilds), so consumers may reuse what they
    // derived from it. 0 means unknown: always rebuild (hand-built and per-frame snapshots).
    std::uint64_t revision = 0;

    // Explicit procedural-demo/diagnostic compatibility only. Captured file scenes always
    // leave this true; their Scene has no legacy storage regardless of this flag.
    bool suppressLegacyDirectional = true;
    SceneLightingSettings lightingSettings;

    // The shadow owner, when it is enabled and resolved this frame.
    std::optional<ResolvedSceneLight> sunDirectional;

    // Point, Spot and non-owner Directional Lights in document order: unshadowed direct light.
    std::vector<ResolvedSceneLight> additionalLights;

    // Diagnostics only: names of Lights skipped this frame because their transform is invalid.
    std::vector<std::string> rejectedNames;

    // ECS phase 6 (light extract): when non-zero, this snapshot equals the one of revision `patchedFrom` except for the
    // additionalLights at `patchedLights` (ascending), all Point or Spot Lights in both, whose placement moved. Consumers that
    // derived something from that revision may update only those entries.
    std::uint64_t patchedFrom = 0;
    std::vector<std::uint32_t> patchedLights;
    // 6b: Point and Spot Lights of that revision deleted with their objects (indices into its additionalLights, ascending); the
    // patched snapshot holds the rest in the same order. A patch either moves (patchedLights) or removes, never both.
    // (9b-1: a hidden level's Lights are not in a snapshot, so deleting them removes nothing and raises no region; the 6d
    // hidden-commit flag is gone.)
    std::vector<std::uint32_t> removedLights;
};

// The checked world placement of a Light. Point needs only a finite affine position. Spot and
// Directional also need a direction basis: the same checks as CAM.4 Camera views (finite affine,
// no singular axis, no shear, no reflection); positive scale is removed and full roll is kept.
bool ResolveLightWorldPlacement(const Matrix4& world, LightType type, Vector3& position, Vector3& direction,
    std::string* error = nullptr);

// Area lights: the unit world +X axis of a Light with a valid basis (its panel's width axis); false when the basis is invalid.
bool ResolveAreaLightTangent(const Matrix4& world, Vector3& tangent, std::string* error = nullptr);

// Area lights (editor overlay): the wireframe parts of an Area Light, under its rigid world: the panel outline (a flat unit Box,
// edges +-0.5, scaled to width x height; a Disk is the unit ring, radius 1, scaled to its radius), the emission direction (unit
// Arrows along +Z) and each barn door that has an effect (a flat Box hinged on its edge, leaning out by its angle).
enum class AreaLightWireframeShape
{
    Box,
    Ring,
    Arrows
};

struct AreaLightWireframePart
{
    Matrix4 model;
    AreaLightWireframeShape shape = AreaLightWireframeShape::Box;
};

std::vector<AreaLightWireframePart> BuildAreaLightWireframeModels(const Matrix4& rigidWorld, const LightComponent& light);

// The rigid world (rotation and translation, scale removed) of a Light with a valid basis.
bool BuildLightRigidWorld(const Matrix4& world, Matrix4& rigidWorld, std::string* error = nullptr);

// The Directional Light that owns the existing shadow/RTGI sun path: the first enabled
// Directional Light in document order, or none.
const SceneObjectDocument* FindDirectionalShadowOwner(const SceneDocument& document);

// Editor wireframe model matrices for the overlay's unit shapes. They depict direct-light shape
// and influence (the range, also the culling bound) only, never RTGI or bounced light. Ranges are
// drawn at their authored size (at most 10 km); vertex counts are fixed, so extreme values stay finite.
// - Point: the unit Sphere (three great circles) scaled to the range, centered on the Light.
// - Spot: the unit Cone, apex at the Light, axis along world +Z of the rigid world; radial edges
//   have the authored range as length and the ring sits at the authored half-angle.
// - Directional: the unit Arrows at a fixed schematic length, since the light has no range.
inline constexpr float DirectionalLightDisplayLength = 1.5f;
Matrix4 BuildPointLightWireframeModel(const Vector3& position, float range);
Matrix4 BuildSpotLightConeModel(const Matrix4& rigidWorld, float range, float coneHalfAngle);
Matrix4 BuildDirectionalLightArrowsModel(const Matrix4& rigidWorld);

// Builds a whole snapshot from a validated document. worldOf returns an object's accepted world,
// or nothing when the object is not part of the committed runtime scene. A Light whose world is
// missing or invalid is skipped (named in rejectedNames) and the remaining Lights still publish.
// Many-light M3: there is no light-count limit, so this currently always succeeds; the result and `error` remain for the
// callers' existing failure handling.
// ECS phase 8 (8i-2): the snapshot from (id, Light) sources in document order (the registry's Lights); `worldOf` and `nameOf`
// take the source's id. The document overload below builds its sources from the document's objects.
struct SceneLightSource
{
    std::string_view id;
    const LightComponent* light = nullptr;
};
bool BuildSceneLightingSnapshot(std::span<const SceneLightSource> lights, const SceneLightingSettings& lightingSettings,
    const std::function<std::optional<Matrix4>(std::string_view id)>& worldOf,
    const std::function<std::string(std::string_view id)>& nameOf, SceneLightingSnapshot& snapshot, std::string* error = nullptr);

bool BuildSceneLightingSnapshot(const SceneDocument& document,
    const std::function<std::optional<Matrix4>(const SceneObjectDocument&)>& worldOf,
    SceneLightingSnapshot& snapshot, std::string* error = nullptr);

// ECS phase 6: ENGINE_ECS_EXTRACTION=0 turns the incremental light extract off (every change rebuilds the snapshot and the
// frame lighting whole, as in phase 5). Read once per process.
bool LightExtractionEnabled();

// M3.5: whether two snapshots hold the same lighting, bit for bit, ignoring their revisions (the cached-snapshot
// verification compares a reused snapshot with a fresh capture).
bool SameSceneLightingContent(const SceneLightingSnapshot& left, const SceneLightingSnapshot& right);
