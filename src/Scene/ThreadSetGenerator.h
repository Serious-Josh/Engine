#pragma once

// Threads: turns a Thread Set's authored data into finished threads (smooth paths, waviness offsets, pins for Settle) and then
// into tube inputs for the cell mesh builder. Deterministic: the same data gives the same threads on every machine. Design 3.1 to
// 3.7. Positions are in the set's local space.

#include "Renderer/Geometry/ThreadMeshGenerator.h"
#include "Scene/ThreadSetComponent.h"

#include <cstdint>
#include <string>
#include <vector>

namespace Threads
{
// What a generated thread is: a hand-drawn path, a fill's thread, or a support fitting (hanger, bracket, tray).
enum class GeneratedKind : std::uint8_t
{
    Path,
    FillThread,
    Support
};

struct GeneratedThread
{
    GeneratedKind kind = GeneratedKind::Path;
    // Path: id; FillThread: fill id and index (ties and per-thread overrides use these).
    ThreadRef ref;
    // The solved path before waviness, evenly spaced (except rigid threads, which keep their exact corners).
    std::vector<Vector3> smooth;
    // Points Settle must not move (anchors, rail points, supports, tie points).
    std::vector<std::uint8_t> pinned;
    WavinessOffsets waviness;
    float radius = 0.01f;
    Detail detail;
    // Material asset id; empty is the default material.
    std::string material;
    float twistRate = 0.0f;
    bool wrapOnce = false;
    bool rigid = false;
    bool freeStart = false;
    bool freeEnd = false;
    bool castShadows = true;
    bool visibleInReflections = true;
};

// Spacing of the evenly sampled smooth path for a radius: 4 radii, between 3 and 12 cm.
float SampleSpacing(float radius) noexcept;

// Points evenly `spacing` apart along a polyline (first and last kept).
std::vector<Vector3> ResamplePolyline(std::span<const Vector3> points, float spacing);

// The guide polyline of a path (anchors joined by their spans), densely sampled. Used for rails and routes.
std::vector<Vector3> SamplePath(const ThreadPath& path, const ThreadStyle& style);

// A Run fill's support: metres along its route, where it holds the threads, and its type.
struct RunSupport
{
    float along = 0.0f;
    Vector3 point;
    SupportType type = SupportType::CeilingHanger;
};

// A hand edit (SupportEdit) replaces the generated support within this many metres of it along the route.
inline constexpr float SupportEditReach = 0.3f;

// The supports of a Run fill as GenerateThreads places them (sorted along the route, a Free support at each end); empty for
// other fills or a missing route. The Editor shows and edits these.
std::vector<RunSupport> RunSupports(const ThreadSetData& data, const ThreadFill& fill);

// Every thread of the set: hand-drawn paths (guides excluded), fills with their supports, with ties applied.
std::vector<GeneratedThread> GenerateThreads(const ThreadSetData& data);

// The final path of a generated thread: `shape` (the smooth path, or its settled replacement with the same point count) plus its
// waviness.
std::vector<Vector3> FinalPath(const GeneratedThread& thread, std::span<const Vector3> shape);

// Tube inputs for BuildCells, with `materials` receiving the distinct material ids in first-use order (index = material slot).
// `settled`, when not empty, holds one settled shape per thread (same point count as `smooth`; an empty entry keeps the smooth
// path).
std::vector<ThreadGeometryInput> BuildTubeInputs(std::span<const GeneratedThread> threads, std::vector<std::string>& materials,
    std::span<const std::vector<Vector3>> settled = {});
} // namespace Threads
