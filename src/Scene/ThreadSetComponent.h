#pragma once

// Threads: a Thread Set, the one scene object that holds a group of wires, cables, ropes and pipes (T2: threads are edited
// inside it and never appear in the hierarchy). Pure authored data: generated meshes, cells and BLASes are derived from it, and
// settled shapes live in the `.strands` sidecar it names (T16). Design: Documentation/Rendering/Threads.md.
//
// Positions are in the Thread Set object's local space (metres). Everything persisted is a vector of plain structs, so the
// component moves without throwing (Ecs::ComponentPool) and compares exactly. Enum values are persisted; keep them stable.

#include "Math/Vector3.h"
#include "Renderer/Geometry/ThreadMath.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Threads
{
// A weighted choice for fills: radius in metres, or a material asset id.
struct WeightedRadius
{
    float radius = 0.01f;
    float weight = 1.0f;
    bool operator==(const WeightedRadius&) const = default;
};

struct WeightedMaterial
{
    std::string material;
    float weight = 1.0f;
    bool operator==(const WeightedMaterial&) const = default;
};

// A Thread Style: how a thread looks and behaves (design 3.6). Stored in the set; a shared style asset library comes later.
struct ThreadStyle
{
    std::string name = "Cable";
    // Radius in metres (fills pick from `radiusMix` when it is not empty).
    float radius = 0.01f;
    std::vector<WeightedRadius> radiusMix;
    // Material asset id; empty uses the default material.
    std::string material;
    SpanMode defaultSpanMode = SpanMode::Hanging;
    // Extra length over the chord for new hanging spans (0.03 = 3%).
    float defaultSlack = 0.03f;
    // Waviness amplitude in metres (0 = perfect curves).
    float waviness = 0.03f;
    Detail detail;
    // Rigid: straight legs with filleted corners (pipes, conduits); Settle never moves it.
    bool rigid = false;
    float bendRadius = 0.15f;
    // Normal-map spiral, metres around per metre along; and V as one 0..1 wrap instead of metres.
    float twistRate = 0.0f;
    bool wrapOnce = false;
    // Ray tracing: cast shadows and appear in reflections and GI (design 7).
    bool castShadows = true;
    bool visibleInReflections = true;
    bool operator==(const ThreadStyle&) const = default;
};

struct Anchor
{
    Vector3 position;
    // The scene object this anchor follows in the Editor (T4), or empty.
    std::string attachedObject;
    bool operator==(const Anchor& other) const
    {
        return position.x == other.position.x && position.y == other.position.y && position.z == other.position.z &&
            attachedObject == other.attachedObject;
    }
};

struct Span
{
    SpanMode mode = SpanMode::Hanging;
    // Hanging: extra length as a fraction of the chord.
    float slack = 0.03f;
    // Curve: Bezier handles, relative to the span's start and end anchors.
    Vector3 handle0;
    Vector3 handle1;
    bool operator==(const Span& other) const
    {
        return mode == other.mode && slack == other.slack && handle0.x == other.handle0.x && handle0.y == other.handle0.y &&
            handle0.z == other.handle0.z && handle1.x == other.handle1.x && handle1.y == other.handle1.y && handle1.z == other.handle1.z;
    }
};

// A hand-drawn thread, rail or route: anchors with a span between each pair.
struct ThreadPath
{
    // Stable within the set (ties, fills and the sidecar refer to it).
    std::uint32_t id = 0;
    std::uint32_t style = 0;
    std::vector<Anchor> anchors;
    // anchors.size() - 1 entries.
    std::vector<Span> spans;
    // Overrides; <= 0 or empty keeps the style's value.
    float radius = 0.0f;
    std::string material;
    bool overrideDetail = false;
    Detail detail;
    // A rail or route is a guide for fills and renders nothing.
    bool guide = false;
    // A free end: the last anchor is not fixed and hangs (`freeLength` metres past it, straight down before Settle).
    bool freeEnd = false;
    float freeLength = 0.0f;
    std::uint64_t seed = 1;
    bool operator==(const ThreadPath&) const = default;
};

// Fill kinds (design 3.3 to 3.5). Persisted; keep values stable.
enum class FillKind : std::uint32_t
{
    // Parallel threads around one path.
    Bundle = 0,
    // Threads spanning between two rails.
    Tangle = 1,
    // Threads running along a route, across a band, held by supports.
    Run = 2
};

// Run fill support types (design 3.5). Persisted; keep values stable.
enum class SupportType : std::uint32_t
{
    SceneGeometry = 0,
    CeilingHanger = 1,
    WallBracket = 2,
    Tray = 3,
    Free = 4
};

struct WeightedSupport
{
    SupportType type = SupportType::CeilingHanger;
    float weight = 1.0f;
    bool operator==(const WeightedSupport&) const = default;
};

// A support the user placed, moved or deleted by hand: kept across rerolls (keyed by position along the route).
struct SupportEdit
{
    // Metres along the route where the generated support was (or the new one is).
    float along = 0.0f;
    bool removed = false;
    Vector3 position;
    SupportType type = SupportType::CeilingHanger;
    bool operator==(const SupportEdit& other) const
    {
        return along == other.along && removed == other.removed && type == other.type && position.x == other.position.x &&
            position.y == other.position.y && position.z == other.position.z;
    }
};

// A per-thread override inside a fill, by the thread's index (kept where possible across rerolls).
struct FillThreadOverride
{
    std::uint32_t index = 0;
    std::string material;
    bool hidden = false;
    bool operator==(const FillThreadOverride&) const = default;
};

struct ThreadFill
{
    std::uint32_t id = 0;
    FillKind kind = FillKind::Tangle;
    std::uint32_t style = 0;
    // Bundle and Run: the guide path. Tangle: the two rails.
    std::uint32_t pathA = 0;
    std::uint32_t pathB = 0;
    std::uint32_t count = 40;
    float slackMin = 0.01f;
    float slackMax = 0.10f;
    // Tangle: 0 parallel to 1 random far ends. Run: how far threads drift across the band per support.
    float crossing = 0.35f;
    // Tangle: shared attachment points per rail (0 = spread evenly).
    std::uint32_t clusters = 0;
    std::vector<WeightedRadius> radiusMix;
    std::vector<WeightedMaterial> materialMix;
    // Metres; < 0 uses the style's.
    float waviness = -1.0f;
    // Fractions 0 to 1.
    float freeEnds = 0.0f;
    float branches = 0.0f;
    float joins = 0.0f;
    // Run and Bundle: band across and below the guide path (metres).
    float bandWidth = 1.0f;
    float bandDepth = 0.3f;
    // Run supports.
    std::vector<WeightedSupport> supportMix;
    float supportSpacingMin = 2.0f;
    float supportSpacingMax = 4.0f;
    // 0 = loosely bunched, 1 = all threads through one point.
    float gather = 0.6f;
    float hangerDropMin = 0.1f;
    float hangerDropMax = 0.4f;
    std::vector<SupportEdit> supportEdits;
    std::vector<FillThreadOverride> threadOverrides;
    std::uint64_t seed = 1;
    bool operator==(const ThreadFill&) const = default;
};

// A thread reference for ties: a hand-drawn path, or thread `index` of a fill.
struct ThreadRef
{
    bool fromFill = false;
    std::uint32_t id = 0;
    std::uint32_t index = 0;
    bool operator==(const ThreadRef&) const = default;
};

// Design 3.4, Tying threads.
struct Tie
{
    std::uint32_t id = 0;
    Vector3 position;
    std::vector<ThreadRef> members;
    // 0 loose to 1 tight bunch.
    float tightness = 0.8f;
    // Metres of bundle held together around the tie.
    float wrapLength = 0.1f;
    float fanOut = 0.3f;
    // Members end at the tie instead of passing through.
    bool endsHere = false;
    bool showMesh = false;
    bool operator==(const Tie& other) const
    {
        return id == other.id && position.x == other.position.x && position.y == other.position.y && position.z == other.position.z &&
            members == other.members && tightness == other.tightness && wrapLength == other.wrapLength && fanOut == other.fanOut &&
            endsHere == other.endsHere && showMesh == other.showMesh;
    }
};

// Settle mode (design 3.7). Persisted; keep values stable.
enum class SettleMode : std::uint32_t
{
    Sequential = 0,
    Full = 1
};

struct ThreadSetData
{
    std::vector<ThreadStyle> styles{ThreadStyle{}};
    std::vector<ThreadPath> paths;
    std::vector<ThreadFill> fills;
    std::vector<Tie> ties;
    // Next free id for paths, fills and ties.
    std::uint32_t nextId = 1;
    SettleMode settleMode = SettleMode::Sequential;
    // The `.strands` sidecar (relative to the scene) holding settled shapes; empty when never settled.
    std::string strandsFile;
    // Changes since the last Settle: the sidecar's shapes are stale (shown in the Inspector).
    bool settleStale = false;
    // T17: object ids whose render triangles Settle ignores (glass, decals, anything threads should pass through).
    std::vector<std::string> settleIgnore;
    bool operator==(const ThreadSetData&) const = default;
};

// Checks indices and ranges: style and path references, span counts, finite positions, non-negative sizes.
bool ValidateThreadSetData(const ThreadSetData& data, std::string& error);

// JSON text and bytes (CBOR) for the scene and cooked codecs.
std::string ThreadSetDataToJson(const ThreadSetData& data);
bool ThreadSetDataFromJson(std::string_view json, ThreadSetData& data, std::string& error);
std::vector<std::byte> ThreadSetDataToBytes(const ThreadSetData& data);
bool ThreadSetDataFromBytes(std::span<const std::byte> bytes, ThreadSetData& data, std::string& error);

const char* SpanModeName(SpanMode mode) noexcept;
const char* FillKindName(FillKind kind) noexcept;
const char* SupportTypeName(SupportType type) noexcept;
} // namespace Threads

// The scene component (key "thread_set").
struct ThreadSetComponent
{
    bool enabled = true;
    Threads::ThreadSetData data;
    bool operator==(const ThreadSetComponent&) const = default;
};
