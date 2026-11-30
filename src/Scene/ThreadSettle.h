#pragma once

// Threads: Settle (design 3.7). Drapes generated threads onto the scene's triangles and onto each other, in the Editor only; the
// result is saved to the `.strands` sidecar and costs nothing at runtime. Position-based dynamics on particle chains: distance
// constraints keep each thread's length, a bending term from the style keeps it from kinking, gravity pulls it down, and contacts
// push particles and segments out of triangles and out of already settled threads. Pinned points never move; rigid threads are
// obstacles only. CPU only, deterministic for the same input.

#include "Math/Vector3.h"
#include "Scene/ThreadSetGenerator.h"

#include <atomic>
#include <cstdint>
#include <span>
#include <vector>

namespace Threads
{
struct SettleTriangle
{
    Vector3 a;
    Vector3 b;
    Vector3 c;
};

// A bounding volume hierarchy over the scene's triangles (in the Thread Set's local space) for sphere queries.
class TriangleBvh
{
    public:
    explicit TriangleBvh(std::vector<SettleTriangle> triangles);

    // Pushes a sphere at `centre` of `radius` out of every triangle it overlaps (towards each triangle's front side, or away from
    // it when the centre is off its plane). Returns whether it moved.
    bool PushOut(Vector3& centre, float radius) const;

    std::size_t TriangleCount() const noexcept { return m_triangles.size(); }

    private:
    struct Node
    {
        Vector3 minimum;
        Vector3 maximum;
        // Leaf: first triangle and count (count > 0). Inner: left child index (right is left + 1), count == 0.
        std::uint32_t first = 0;
        std::uint32_t count = 0;
    };

    void Build(std::uint32_t node, std::uint32_t first, std::uint32_t count, std::uint32_t depth);
    // Each triangle's unit normal and plane offset (a zero normal for a degenerate triangle), for a cheap distance reject.
    struct Plane
    {
        Vector3 normal;
        float offset = 0.0f;
    };

    bool PushOutTriangle(Vector3& centre, float radius, std::uint32_t index) const;

    std::vector<SettleTriangle> m_triangles;
    std::vector<Node> m_nodes;
    std::vector<Plane> m_planes;
};

struct SettleSettings
{
    SettleMode mode = SettleMode::Sequential;
    // Simulated steps and constraint iterations per step. The defaults drape a typical alley within a few seconds of CPU.
    std::uint32_t steps = 150;
    std::uint32_t iterations = 18;
    // Fraction of real gravity per step squared: Settle only needs contact, not a physical drop, so a gentle pull keeps the solved
    // shapes (the browser prototype's values).
    float gravityScale = 0.3f;
    float damping = 0.97f;
    // Bending: 0 floppy to 1 stiff (cables 0.12, hoses 0.05).
    float bending = 0.12f;
};

struct SettleProgress
{
    std::atomic<std::uint32_t> threadsDone{0};
    std::atomic<bool> cancel{false};
};

// Settles `threads` against `world` (may be empty). Returns one shape per thread (same point count as its smooth path); fittings
// and rigid threads keep their shapes. Sequential mode settles threads one at a time in order, each against the world and those
// already settled; Full mode iterates all of them together.
std::vector<std::vector<Vector3>> SettleThreads(std::span<const GeneratedThread> threads, const TriangleBvh& world,
    const SettleSettings& settings, SettleProgress* progress = nullptr);
} // namespace Threads
