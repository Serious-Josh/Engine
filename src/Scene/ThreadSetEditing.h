#pragma once

// Threads (design 3.1 and 3.2): the edits the Editor's Threads tools make to a Thread Set's data. Pure functions on
// ThreadSetData in the set's local space, so every tool is one before/after component value (one undo step), and the
// geometry rules (tautness, angle snap, orthogonal routing, anchor insertion and removal) are testable without the Editor.

#include "Math/Vector3.h"
#include "Scene/ThreadSetComponent.h"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace Threads
{
// Tautness 0 (loose) to 1 (taut), the drag tool's control (design 3.1), and the stored slack (extra length over the chord) it
// maps to: 1 is a taut span, 0 is MaxDragSlack. The square gives the slider fine control near taut, where most cables are.
inline constexpr float MaxDragSlack = 0.25f;
float TautnessToSlack(float tautness) noexcept;
float SlackToTautness(float slack) noexcept;

// A new hand-drawn thread from `start` to `end` with the given style and tautness: a Taut span at tautness 1 (or a rigid
// style), otherwise Hanging. Returns its id.
std::uint32_t AddDraggedThread(ThreadSetData& data, std::uint32_t style, const Vector3& start, const Vector3& end, float tautness);

// A new path through `points` (at least two, consecutive points apart): rigid styles get Taut spans, others the style's
// default mode and slack. `guide` makes a rail or route that renders nothing. Returns its id, or none for too few points.
std::optional<std::uint32_t> AddLinePath(ThreadSetData& data, std::uint32_t style, std::span<const Vector3> points, bool guide);

// Continues a path from its last anchor (Shift-release in the drag tool): a new span to `end`.
bool ExtendPath(ThreadSetData& data, std::uint32_t pathId, const Vector3& end, float tautness);

ThreadPath* FindEditablePath(ThreadSetData& data, std::uint32_t pathId) noexcept;

// Splits span `span` of the path at `position`: both halves keep the old span's mode and slack (a curve span's halves become
// hanging spans at the style's slack, since its handles belong to the whole span).
bool InsertAnchor(ThreadSetData& data, std::uint32_t pathId, std::size_t span, const Vector3& position);

// Removes an anchor and joins its two spans (keeping the first one's mode and slack). A path left with fewer than two
// anchors is removed, with everything that refers to it.
bool RemoveAnchor(ThreadSetData& data, std::uint32_t pathId, std::size_t anchor);

// Removes a path and what refers to it: fills that use it as a rail or route, and its tie memberships (a tie left without
// members goes too).
bool RemovePath(ThreadSetData& data, std::uint32_t pathId);

bool MoveAnchor(ThreadSetData& data, std::uint32_t pathId, std::size_t anchor, const Vector3& position);

// Sets every span of a path (or one span) to a mode and tautness.
bool SetSpanTautness(ThreadSetData& data, std::uint32_t pathId, std::size_t span, float tautness);

// Angle snap (design 3.1): the direction from `from` to `to` snapped to the nearest multiple of `stepDegrees` within the
// plane of the basis axes, keeping its length; the basis is the world axes or a surface's frame (`right`, `up`, `forward`
// orthonormal). The snap is per pair of axes: the horizontal angle (right/forward) and the elevation (towards up).
Vector3 SnapSegment(const Vector3& from, const Vector3& to, float stepDegrees, const Vector3& right = {1.0f, 0.0f, 0.0f},
    const Vector3& up = {0.0f, 1.0f, 0.0f}, const Vector3& forward = {0.0f, 0.0f, 1.0f});

// Orthogonal routing for rigid styles (design 3.1): the corner points from `from` to `to` along the axes (the longer
// horizontal axis first, then the vertical, then the other horizontal), without `from` and with `to` last. Legs shorter
// than `minimumLeg` are skipped.
std::vector<Vector3> OrthogonalRoute(const Vector3& from, const Vector3& to, float minimumLeg = 0.01f);

// Shift in the line tool: the segment from `from` to `to` constrained to horizontal or vertical, whichever is closer.
Vector3 ConstrainSegment(const Vector3& from, const Vector3& to) noexcept;
// Fills (design 3.3 to 3.5). A new fill of `kind` on hand-drawn paths: a Bundle around `pathA`, a Tangle between rails `pathA`
// and `pathB`, a Run along route `pathA`. The paths it uses become guides (they render nothing, the fill draws the threads).
// Returns the fill's id, or none when a path is missing (or a Tangle's rails are the same path).
std::optional<std::uint32_t> AddFill(ThreadSetData& data, FillKind kind, std::uint32_t style, std::uint32_t pathA,
    std::uint32_t pathB = 0);

ThreadFill* FindFill(ThreadSetData& data, std::uint32_t fillId) noexcept;

// Removes a fill and its tie memberships (a tie left without members goes too).
bool RemoveFill(ThreadSetData& data, std::uint32_t fillId);

// A new seed: the fill regenerates differently. Ties on the fill keep their thread indices, so they may gather other threads;
// FillHasTies tells the Editor to ask first (design 3.4).
bool RerollFill(ThreadSetData& data, std::uint32_t fillId);
bool FillHasTies(const ThreadSetData& data, std::uint32_t fillId) noexcept;

// Bake to paths (design 3.3, 3.4): a Bundle or Tangle fill becomes ordinary paths, one per thread, anchored at its pinned points
// with hanging spans of the same length, keeping each thread's radius and material. Ties on the fill move to the new paths.
// Run fills are not baked (their supports are part of the fill). Returns the new paths' ids.
std::vector<std::uint32_t> BakeFill(ThreadSetData& data, std::uint32_t fillId);

// Run fill supports (design 3.5): hand edits keyed by the support's place along the route, so they survive a reroll.
bool MoveSupport(ThreadSetData& data, std::uint32_t fillId, float along, const Vector3& position);
bool RemoveSupport(ThreadSetData& data, std::uint32_t fillId, float along);
bool AddSupport(ThreadSetData& data, std::uint32_t fillId, float along, const Vector3& position, SupportType type);

// Tie (design 3.4): the point where the threads come closest (from the average of their midpoints, each thread's nearest point
// to the centre, re-averaged a few times), stored as a new tie of those threads. None for fewer than two threads found.
std::optional<std::uint32_t> TieThreads(ThreadSetData& data, std::span<const ThreadRef> members);
bool RemoveTie(ThreadSetData& data, std::uint32_t tieId);
bool MoveTie(ThreadSetData& data, std::uint32_t tieId, const Vector3& position);
} // namespace Threads
