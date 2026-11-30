#pragma once

// Threads (wires, cables, ropes, pipes): span curves, sampling, frames and waviness. Pure CPU math with no renderer or scene
// dependencies, so the Editor tools, Settle and the cell mesh generator share one definition. World up is +Y.
// Design: Documentation/Rendering/Threads.md (project copy threads/Threads_System_Design.md, sections 4 and 8).

#include "Math/Vector3.h"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace Threads
{
// How a span between two anchors is shaped. Persisted as u32 and as a name; keep values stable.
enum class SpanMode : std::uint32_t
{
    // Straight line.
    Taut = 0,
    // Catenary of a stored length (slack), so the sag follows the anchors when they move.
    Hanging = 1,
    // Cubic Bezier with two handles.
    Curve = 2
};

// The catenary parameter a (metres) for a cable of `length` between two points `horizontal` apart across and `vertical` apart
// in height: the root of 2 a sinh(h / 2a) = sqrt(L^2 - v^2), by bisection in log space (Newton diverges for small slack).
// Empty when the span is taut (length no more than the chord) or vertical (no horizontal run).
std::optional<double> SolveCatenaryParameter(double horizontal, double vertical, double length) noexcept;

// `count` points (at least 2) along a hanging span from p0 to p1 whose length is the chord times (1 + slack). Falls back to a
// straight line when the span is taut. A vertical span with slack hangs as a straight line too: it has nowhere to sag.
std::vector<Vector3> SampleCatenary(const Vector3& p0, const Vector3& p1, float slack, std::uint32_t count);

// `count` points (at least 2) along a cubic Bezier.
std::vector<Vector3> SampleBezier(const Vector3& p0, const Vector3& handle0, const Vector3& handle1, const Vector3& p1,
    std::uint32_t count);

// Largest drop of a sampled span below its chord (metres), measured along +Y.
float SagBelowChord(std::span<const Vector3> points) noexcept;

// Polyline length.
float PolylineLength(std::span<const Vector3> points) noexcept;

// Rigid styles: a polyline whose interior corners are replaced by circular fillets of `bendRadius` (clamped so neighbouring
// fillets never overlap) with `cornerSegments` segments each. Straight legs stay straight.
std::vector<Vector3> FilletCorners(std::span<const Vector3> points, float bendRadius, std::uint32_t cornerSegments);

// Greedy chord-error simplification of a densely sampled curve: indices of the points to keep (always the first and last) such
// that no dropped point lies further than `tolerance` from the kept polyline.
std::vector<std::uint32_t> SimplifyByChordError(std::span<const Vector3> points, float tolerance);

// A frame along a polyline: unit tangent, and two unit axes spanning the cross-section.
struct Frame
{
    Vector3 tangent;
    Vector3 normal;
    Vector3 binormal;
};

// Rotation-minimizing frames (double reflection, Wang et al. 2008), so a tube's seam and UVs never twist on their own. The first
// frame's normal is the component of `preferredNormal` across the first tangent (or any perpendicular when they are parallel).
std::vector<Frame> RotationMinimizingFrames(std::span<const Vector3> points, const Vector3& preferredNormal = {0.0f, 1.0f, 0.0f});

// Detail (poly density) for one thread. Presets fill these; Custom sets them directly.
enum class DetailPreset : std::uint32_t
{
    Low = 0,
    Medium = 1,
    High = 2,
    Custom = 3
};

struct Detail
{
    DetailPreset preset = DetailPreset::Medium;
    // 0 = automatic from the radius; otherwise a fixed count, 3 to 32.
    std::uint32_t sides = 0;
    // Chord tolerance as a fraction of the radius (smaller is smoother along the length).
    float smoothness = 0.25f;
    // Rings per rigid elbow.
    std::uint32_t cornerSegments = 6;
    bool operator==(const Detail&) const = default;
};

// The preset's values (Custom returns `detail` unchanged).
Detail ResolveDetail(const Detail& detail) noexcept;

// Cross-section sides for a radius: 3 for thin wires up to 16 for thick pipes, scaled by the preset; Medium caps radii up to
// 6 / 12 / 25 mm at 3 / 4 / 6 sides. An explicit (Custom) count is kept.
std::uint32_t CrossSectionSides(float radius, const Detail& detail) noexcept;

// Chord tolerance (metres) for a radius: never below 1 mm.
float ChordTolerance(float radius, const Detail& detail) noexcept;

// Waviness: per-point offsets on top of the smooth path, kept separate so Settle can drape the smooth path and the kinks are put
// back afterwards. `sideways` moves across the path in the horizontal plane, `vertical` along +Y. Each thread draws its own
// amount from `seed` (most mild, a few strongly kinked) plus occasional local kinks; the ends are faded so anchors stay put.
struct WavinessOffsets
{
    std::vector<float> sideways;
    std::vector<float> vertical;
};

WavinessOffsets GenerateWaviness(std::uint32_t pointCount, float spacing, float amplitude, std::uint64_t seed);

// Adds the offsets to `points` using each point's own path direction (a near-vertical stretch waves in both horizontal axes).
void ApplyWaviness(std::span<Vector3> points, const WavinessOffsets& offsets) noexcept;

// Small deterministic generator for fills and waviness (SplitMix64), so a seed reproduces a layout on every machine.
class Random
{
    public:
    explicit Random(std::uint64_t seed) noexcept : m_state(seed) {}

    std::uint64_t NextU64() noexcept;
    // [0, 1).
    float NextFloat() noexcept;
    float Range(float minimum, float maximum) noexcept { return minimum + (maximum - minimum) * NextFloat(); }

    private:
    std::uint64_t m_state;
};
} // namespace Threads
