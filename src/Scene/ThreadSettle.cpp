#include "Scene/ThreadSettle.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace Threads
{
namespace
{
Vector3 Min3(const Vector3& a, const Vector3& b) noexcept
{
    return {(std::min)(a.x, b.x), (std::min)(a.y, b.y), (std::min)(a.z, b.z)};
}

Vector3 Max3(const Vector3& a, const Vector3& b) noexcept
{
    return {(std::max)(a.x, b.x), (std::max)(a.y, b.y), (std::max)(a.z, b.z)};
}

// Closest point on triangle abc to p (Ericson, Real-Time Collision Detection 5.1.5).
Vector3 ClosestOnTriangle(const Vector3& p, const Vector3& a, const Vector3& b, const Vector3& c) noexcept
{
    const Vector3 ab = b - a;
    const Vector3 ac = c - a;
    const Vector3 ap = p - a;
    const float d1 = Vector3::Dot(ab, ap);
    const float d2 = Vector3::Dot(ac, ap);

    if(d1 <= 0.0f && d2 <= 0.0f)
    {
        return a;
    }

    const Vector3 bp = p - b;
    const float d3 = Vector3::Dot(ab, bp);
    const float d4 = Vector3::Dot(ac, bp);

    if(d3 >= 0.0f && d4 <= d3)
    {
        return b;
    }

    const float vc = d1 * d4 - d3 * d2;

    if(vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
    {
        return a + ab * (d1 / (d1 - d3));
    }

    const Vector3 cp = p - c;
    const float d5 = Vector3::Dot(ab, cp);
    const float d6 = Vector3::Dot(ac, cp);

    if(d6 >= 0.0f && d5 <= d6)
    {
        return c;
    }

    const float vb = d5 * d2 - d1 * d6;

    if(vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
    {
        return a + ac * (d2 / (d2 - d6));
    }

    const float va = d3 * d6 - d5 * d4;

    if(va <= 0.0f && (d4 - d3) >= 0.0f && (d5 - d6) >= 0.0f)
    {
        return b + (c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6)));
    }

    const float denominator = 1.0f / (va + vb + vc);
    return a + ab * (vb * denominator) + ac * (vc * denominator);
}

Vector3 ClosestOnSegment(const Vector3& p, const Vector3& a, const Vector3& b, float& t) noexcept
{
    const Vector3 ab = b - a;
    const float lengthSquared = Vector3::Dot(ab, ab);
    t = lengthSquared > 1e-12f ? std::clamp(Vector3::Dot(p - a, ab) / lengthSquared, 0.0f, 1.0f) : 0.0f;
    return a + ab * t;
}

// Closest points between segments p1q1 and p2q2 (Ericson 5.1.9): parameters s and t along each.
void ClosestSegmentSegment(const Vector3& p1, const Vector3& q1, const Vector3& p2, const Vector3& q2, float& s, float& t) noexcept
{
    const Vector3 d1 = q1 - p1;
    const Vector3 d2 = q2 - p2;
    const Vector3 r = p1 - p2;
    const float a = Vector3::Dot(d1, d1);
    const float e = Vector3::Dot(d2, d2);
    const float f = Vector3::Dot(d2, r);
    constexpr float epsilon = 1e-12f;

    if(a <= epsilon && e <= epsilon)
    {
        s = t = 0.0f;
        return;
    }

    if(a <= epsilon)
    {
        s = 0.0f;
        t = std::clamp(f / e, 0.0f, 1.0f);
        return;
    }

    const float c = Vector3::Dot(d1, r);

    if(e <= epsilon)
    {
        t = 0.0f;
        s = std::clamp(-c / a, 0.0f, 1.0f);
        return;
    }

    const float b = Vector3::Dot(d1, d2);
    const float denominator = a * e - b * b;
    s = denominator > epsilon ? std::clamp((b * f - c * e) / denominator, 0.0f, 1.0f) : 0.0f;
    t = (b * s + f) / e;

    if(t < 0.0f)
    {
        t = 0.0f;
        s = std::clamp(-c / a, 0.0f, 1.0f);
    }
    else if(t > 1.0f)
    {
        t = 1.0f;
        s = std::clamp((b - c) / a, 0.0f, 1.0f);
    }
}

// Segments of settled threads (and obstacles) in a uniform hash, for cable-on-cable contact.
class SegmentGrid
{
    public:
    // A dense grid over [low, high] (the threads' bounds with a margin). Positions outside clamp to the border cells, which keeps
    // queries exact there, only slower. The cell grows when the grid would be too large.
    SegmentGrid(const Vector3& low, const Vector3& high, float cell) : m_low(low), m_cell(cell)
    {
        const Vector3 extent = high - low;

        for(;;)
        {
            m_size[0] = (std::max)(1, static_cast<int>(std::ceil(extent.x / m_cell)));
            m_size[1] = (std::max)(1, static_cast<int>(std::ceil(extent.y / m_cell)));
            m_size[2] = (std::max)(1, static_cast<int>(std::ceil(extent.z / m_cell)));

            if(static_cast<double>(m_size[0]) * m_size[1] * m_size[2] <= 2.0e6)
            {
                break;
            }

            m_cell *= 1.5f;
        }

        m_cells.resize(static_cast<std::size_t>(m_size[0]) * m_size[1] * m_size[2]);
    }

    struct Segment
    {
        Vector3 a;
        Vector3 b;
        float radius;
        // The thread it belongs to, so a thread never collides with itself in Full mode.
        std::uint32_t owner;
    };

    std::size_t SegmentCount() const noexcept { return m_segments.size(); }
    float Cell() const noexcept { return m_cell; }

    // Removes every segment added after the first `count` (Full mode re-adds the moving threads each step).
    void Truncate(std::size_t count)
    {
        for(std::size_t i = m_segments.size(); i-- > count;)
        {
            auto& cell = m_cells[m_segmentCell[i]];

            // Segments are appended in order, so a removed one is always last in its cell.
            if(!cell.empty() && cell.back() == i)
            {
                cell.pop_back();
            }
        }

        m_segments.resize(count);
        m_segmentCell.resize(count);
    }

    void Add(const Vector3& a, const Vector3& b, float radius, std::uint32_t owner)
    {
        const auto index = static_cast<std::uint32_t>(m_segments.size());
        m_segments.push_back({a, b, radius, owner});
        // Stored once, in the cell of its midpoint; queries widen by the largest half length plus radius instead, so a query
        // never meets the same segment twice. Callers split long segments (AddToGrid), so the reach stays small.
        const Vector3 midpoint = (a + b) * 0.5f;
        m_maximumReach = (std::max)(m_maximumReach, radius + 0.5f * (b - a).Length());
        const std::uint32_t key = CellIndex(midpoint);
        m_cells[key].push_back(index);
        m_segmentCell.push_back(key);
    }

    // Pushes a sphere out of every nearby segment of another owner.
    bool PushOut(Vector3& centre, float radius, std::uint32_t self) const
    {
        bool moved = false;
        const float pad = radius + m_maximumReach;
        const Vector3 reach{pad, pad, pad};
        ForCells(centre - reach, centre + reach, [&](std::uint32_t key)
        {
            for(const std::uint32_t index : m_cells[key])
            {
                const Segment& segment = m_segments[index];

                if(segment.owner == self)
                {
                    continue;
                }

                float t = 0.0f;
                const Vector3 closest = ClosestOnSegment(centre, segment.a, segment.b, t);
                const Vector3 offset = centre - closest;
                const float distance = offset.Length();
                const float minimum = radius + segment.radius;

                if(distance < minimum)
                {
                    // Directly on the axis: push up, the way a cable falls onto another.
                    const Vector3 direction = distance > 1e-7f ? offset * (1.0f / distance) : Vector3{0.0f, 1.0f, 0.0f};
                    centre = closest + direction * minimum;
                    moved = true;
                }
            }
        });
        return moved;
    }

    // Capsule against capsule: the shift that moves the closest point of segment ab (at parameter `s`, returned) out of every
    // nearby segment of another owner. Zero when clear.
    Vector3 SegmentShift(const Vector3& a, const Vector3& b, float radius, std::uint32_t self, float& s) const
    {
        Vector3 total{0.0f, 0.0f, 0.0f};
        float deepest = 0.0f;
        s = 0.5f;
        const float pad = radius + m_maximumReach;
        const Vector3 reach{pad, pad, pad};
        ForCells(Min3(a, b) - reach, Max3(a, b) + reach, [&](std::uint32_t key)
        {
            for(const std::uint32_t index : m_cells[key])
            {
                const Segment& other = m_segments[index];

                if(other.owner == self)
                {
                    continue;
                }

                float u = 0.0f;
                float v = 0.0f;
                ClosestSegmentSegment(a, b, other.a, other.b, u, v);
                const Vector3 mine = a + (b - a) * u;
                const Vector3 theirs = other.a + (other.b - other.a) * v;
                const Vector3 offset = mine - theirs;
                const float distance = offset.Length();
                const float minimum = radius + other.radius;

                if(distance < minimum)
                {
                    const Vector3 direction = distance > 1e-7f ? offset * (1.0f / distance) : Vector3{0.0f, 1.0f, 0.0f};
                    // The deepest contact wins: adjacent segments of the same thread report the same contact, and adding them
                    // would push twice as far.
                    const float depth = minimum - distance;

                    if(depth > deepest)
                    {
                        deepest = depth;
                        total = direction * depth;
                        s = u;
                    }
                }
            }
        });

        return total;
    }

    private:
    int Axis(float v, int axis) const noexcept
    {
        const float origin = axis == 0 ? m_low.x : axis == 1 ? m_low.y : m_low.z;
        return std::clamp(static_cast<int>(std::floor((v - origin) / m_cell)), 0, m_size[axis] - 1);
    }

    std::uint32_t CellIndex(const Vector3& p) const noexcept
    {
        return static_cast<std::uint32_t>((Axis(p.z, 2) * m_size[1] + Axis(p.y, 1)) * m_size[0] + Axis(p.x, 0));
    }

    template<typename Visit>
    void ForCells(const Vector3& low, const Vector3& high, Visit visit) const
    {
        const int x0 = Axis(low.x, 0), x1 = Axis(high.x, 0);
        const int y0 = Axis(low.y, 1), y1 = Axis(high.y, 1);
        const int z0 = Axis(low.z, 2), z1 = Axis(high.z, 2);

        for(int z = z0; z <= z1; ++z)
        {
            for(int y = y0; y <= y1; ++y)
            {
                const int row = (z * m_size[1] + y) * m_size[0];

                for(int x = x0; x <= x1; ++x)
                {
                    if(!m_cells[static_cast<std::size_t>(row + x)].empty())
                    {
                        visit(static_cast<std::uint32_t>(row + x));
                    }
                }
            }
        }
    }

    Vector3 m_low;
    float m_cell;
    float m_maximumReach = 0.0f;
    int m_size[3] = {1, 1, 1};
    std::vector<std::vector<std::uint32_t>> m_cells;
    std::vector<std::uint32_t> m_segmentCell;
    std::vector<Segment> m_segments;
};

// A particle chain. Settle runs on a coarse chain (about 10 cm apart, so constraints converge in few iterations) and then
// refines the full-resolution chain from it.
struct Chain
{
    std::uint32_t thread = 0;
    std::vector<Vector3> position;
    std::vector<Vector3> previous;
    std::vector<float> rest;
    // Bending: rest distance from each point's neighbour to the one after next (i to i + 2), from the unsettled shape. A soft
    // constraint on it resists kinks without pulling the thread straight (smoothing towards the neighbours' midpoint would).
    std::vector<float> skip;
    std::vector<std::uint8_t> pinned;
    // Long-range tethers (unilateral): a particle may be no farther from the nearest pin on each side than the length of thread
    // between them, which removes the stretch Gauss-Seidel iterations leave on long chains. Pin index -1: no pin on that side.
    std::vector<std::int32_t> pinBefore;
    std::vector<std::int32_t> pinAfter;
    std::vector<float> arc;
    float radius = 0.01f;
};

Chain MakeChain(std::vector<Vector3> points, std::vector<std::uint8_t> pinned, std::vector<float> rest, float radius,
    std::uint32_t thread)
{
    Chain chain;
    chain.thread = thread;
    chain.position = std::move(points);
    chain.previous = chain.position;
    chain.pinned = std::move(pinned);
    chain.rest = std::move(rest);
    chain.radius = radius;
    const std::size_t n = chain.position.size();
    chain.skip.assign(n > 2 ? n - 2 : 0, 0.0f);

    for(std::size_t i = 0; i + 2 < n; ++i)
    {
        chain.skip[i] = (chain.position[i + 2] - chain.position[i]).Length();
    }

    chain.arc.assign(n, 0.0f);

    for(std::size_t i = 1; i < n; ++i)
    {
        chain.arc[i] = chain.arc[i - 1] + chain.rest[i - 1];
    }

    chain.pinBefore.assign(n, -1);
    chain.pinAfter.assign(n, -1);
    std::int32_t last = -1;

    for(std::size_t i = 0; i < n; ++i)
    {
        if(chain.pinned[i])
        {
            last = static_cast<std::int32_t>(i);
        }

        chain.pinBefore[i] = last;
    }

    last = -1;

    for(std::size_t i = n; i-- > 0;)
    {
        if(chain.pinned[i])
        {
            last = static_cast<std::int32_t>(i);
        }

        chain.pinAfter[i] = last;
    }

    return chain;
}

std::vector<float> RestLengths(const std::vector<Vector3>& points)
{
    std::vector<float> rest(points.size() > 0 ? points.size() - 1 : 0);

    for(std::size_t i = 0; i + 1 < points.size(); ++i)
    {
        rest[i] = (points[i + 1] - points[i]).Length();
    }

    return rest;
}

void SolveDistances(Chain& chain, bool forward)
{
    const std::size_t n = chain.position.size();

    for(std::size_t k = 0; k + 1 < n; ++k)
    {
        const std::size_t i = forward ? k : n - 2 - k;
        const float wa = chain.pinned[i] ? 0.0f : 1.0f;
        const float wb = chain.pinned[i + 1] ? 0.0f : 1.0f;

        if(wa + wb == 0.0f)
        {
            continue;
        }

        const Vector3 d = chain.position[i + 1] - chain.position[i];
        const float length = (std::max)(d.Length(), 1e-9f);
        const Vector3 correction = d * ((length - chain.rest[i]) / length / (wa + wb));
        chain.position[i] = chain.position[i] + correction * wa;
        chain.position[i + 1] = chain.position[i + 1] - correction * wb;
    }
}

void Tether(Vector3& p, const Vector3& pin, float allowed)
{
    const Vector3 d = p - pin;
    const float length = d.Length();

    if(length > allowed && length > 1e-9f)
    {
        p = pin + d * (allowed / length);
    }
}

void SolveTethers(Chain& chain)
{
    for(std::size_t i = 0; i < chain.position.size(); ++i)
    {
        if(chain.pinned[i])
        {
            continue;
        }

        if(chain.pinBefore[i] >= 0)
        {
            const auto pin = static_cast<std::size_t>(chain.pinBefore[i]);
            Tether(chain.position[i], chain.position[pin], chain.arc[i] - chain.arc[pin]);
        }

        if(chain.pinAfter[i] >= 0)
        {
            const auto pin = static_cast<std::size_t>(chain.pinAfter[i]);
            Tether(chain.position[i], chain.position[pin], chain.arc[pin] - chain.arc[i]);
        }
    }
}

void SolveBending(Chain& chain, float stiffness)
{
    for(std::size_t i = 0; i + 2 < chain.position.size(); ++i)
    {
        const float wa = chain.pinned[i] ? 0.0f : 1.0f;
        const float wb = chain.pinned[i + 2] ? 0.0f : 1.0f;

        if(wa + wb == 0.0f)
        {
            continue;
        }

        const Vector3 d = chain.position[i + 2] - chain.position[i];
        const float length = (std::max)(d.Length(), 1e-9f);
        const Vector3 correction = d * (stiffness * (length - chain.skip[i]) / length / (wa + wb));
        chain.position[i] = chain.position[i] + correction * wa;
        chain.position[i + 2] = chain.position[i + 2] - correction * wb;
    }
}

// Exact length limit for the whole chain at once (fast projection, Goldenthal et al. 2007): the constraint matrix of a
// chain is tridiagonal, so one Newton step is a Thomas solve. Gauss-Seidel sweeps leave long, nearly taut chains stretched
// (a few per cent under gravity), which shows as extra sag; a few of these steps remove it.
void ProjectLengths(Chain& chain, int iterations)
{
    const std::size_t n = chain.position.size();

    if(n < 2)
    {
        return;
    }

    const std::size_t m = n - 1;
    std::vector<Vector3> direction(m);
    std::vector<float> diagonal(m), upper(m), rhs(m), lambda(m);
    std::vector<std::uint8_t> active(m);

    for(int iteration = 0; iteration < iterations; ++iteration)
    {
        float worst = 0.0f;

        for(std::size_t i = 0; i < m; ++i)
        {
            const Vector3 d = chain.position[i + 1] - chain.position[i];
            const float length = (std::max)(d.Length(), 1e-9f);
            direction[i] = d * (1.0f / length);
            const float wa = chain.pinned[i] ? 0.0f : 1.0f;
            const float wb = chain.pinned[i + 1] ? 0.0f : 1.0f;
            // Stretch only: a segment shorter than its rest length is slack the step's own iterations take up gently. Projecting
            // it out in one jump would push the thread through whatever it rests on.
            active[i] = wa + wb > 0.0f && length > chain.rest[i];
            diagonal[i] = active[i] ? wa + wb : 1.0f;
            rhs[i] = active[i] ? length - chain.rest[i] : 0.0f;
            worst = (std::max)(worst, rhs[i]);
        }

        if(worst < 1e-6f)
        {
            break;
        }

        for(std::size_t i = 0; i + 1 < m; ++i)
        {
            upper[i] = active[i] && active[i + 1] && !chain.pinned[i + 1] ? -Vector3::Dot(direction[i], direction[i + 1]) : 0.0f;
        }

        // Thomas algorithm (the matrix is symmetric: lower = upper).
        std::vector<float>& c = lambda;
        c[0] = m > 1 ? upper[0] / diagonal[0] : 0.0f;
        rhs[0] /= diagonal[0];

        for(std::size_t i = 1; i < m; ++i)
        {
            const float denominator = diagonal[i] - upper[i - 1] * c[i - 1];
            c[i] = i + 1 < m ? upper[i] / denominator : 0.0f;
            rhs[i] = (rhs[i] - upper[i - 1] * rhs[i - 1]) / denominator;
        }

        for(std::size_t i = m - 1; i-- > 0;)
        {
            rhs[i] -= c[i] * rhs[i + 1];
        }

        for(std::size_t i = 0; i < n; ++i)
        {
            if(chain.pinned[i])
            {
                continue;
            }

            Vector3 delta{0.0f, 0.0f, 0.0f};

            if(i < m)
            {
                delta = delta + direction[i] * rhs[i];
            }

            if(i > 0)
            {
                delta = delta - direction[i - 1] * rhs[i - 1];
            }

            chain.position[i] = chain.position[i] + delta;
        }
    }
}

void LimitStrain(Chain& chain, int passes)
{
    for(int pass = 0; pass < passes; ++pass)
    {
        SolveDistances(chain, (pass & 1) == 0);
        SolveTethers(chain);
    }

    ProjectLengths(chain, 6);
}

// Moves the point at parameter `s` of segment i by `shift`, sharing it between the ends by their weights.
void MoveSegmentPoint(Chain& chain, std::size_t i, float s, const Vector3& shift, float wa, float wb)
{
    if(Vector3::Dot(shift, shift) == 0.0f)
    {
        return;
    }

    const float ka = wa * (1.0f - s);
    const float kb = wb * s;
    const float denominator = ka * (1.0f - s) + kb * s;

    if(denominator <= 1e-6f)
    {
        return;
    }

    // Next to a pin the free end would have to move by up to 1 / s to carry the contact point: cap it, so a contact right at an
    // anchor can't fling the segment (the following iterations finish the job).
    chain.position[i] = chain.position[i] + shift * (std::min)(ka / denominator, 2.0f);
    chain.position[i + 1] = chain.position[i + 1] + shift * (std::min)(kb / denominator, 2.0f);
}

void SolveContacts(Chain& chain, const TriangleBvh& world, const SegmentGrid& others)
{
    const std::size_t n = chain.position.size();

    for(std::size_t i = 0; i < n; ++i)
    {
        if(!chain.pinned[i])
        {
            world.PushOut(chain.position[i], chain.radius);
            others.PushOut(chain.position[i], chain.radius, chain.thread);
        }
    }

    // Segment midpoints too, so thin obstacles can't slip between particles; the correction is shared by both ends.
    for(std::size_t i = 0; i + 1 < n; ++i)
    {
        const float wa = chain.pinned[i] ? 0.0f : 1.0f;
        const float wb = chain.pinned[i + 1] ? 0.0f : 1.0f;

        if(wa + wb == 0.0f)
        {
            continue;
        }

        // Against the world: the midpoint, as a sphere.
        const Vector3 midpoint = (chain.position[i] + chain.position[i + 1]) * 0.5f;
        Vector3 moved = midpoint;
        world.PushOut(moved, chain.radius);
        MoveSegmentPoint(chain, i, 0.5f, moved - midpoint, wa, wb);

        // Against other threads: capsule on capsule, so a crossing can't slip between two samples.
        float s = 0.5f;
        const Vector3 shift = others.SegmentShift(chain.position[i], chain.position[i + 1], chain.radius, chain.thread, s);
        MoveSegmentPoint(chain, i, s, shift, wa, wb);
    }
}

void Step(Chain& chain, const TriangleBvh& world, const SegmentGrid& others, const SettleSettings& settings, float gravity)
{
    const std::size_t n = chain.position.size();

    for(std::size_t i = 0; i < n; ++i)
    {
        if(chain.pinned[i])
        {
            continue;
        }

        Vector3 velocity = (chain.position[i] - chain.previous[i]) * settings.damping;
        const float speed = velocity.Length();

        // At most a radius per step, so a particle can't pass through a thin surface between two contact passes.
        if(speed > chain.radius)
        {
            velocity = velocity * (chain.radius / speed);
        }

        chain.previous[i] = chain.position[i];
        chain.position[i] = chain.position[i] + velocity - Vector3{0.0f, gravity, 0.0f};
    }

    for(std::uint32_t iteration = 0; iteration < settings.iterations; ++iteration)
    {
        SolveDistances(chain, (iteration & 1u) == 0);
        SolveTethers(chain);

        SolveBending(chain, settings.bending);

        // Contacts every third iteration and after the length limit: enough to stay out at a third of the cost.
        if(iteration % 3u == 2u)
        {
            SolveContacts(chain, world, others);
        }
    }

    ProjectLengths(chain, 2);
    SolveContacts(chain, world, others);
}

void AddToGrid(SegmentGrid& grid, const std::vector<Vector3>& points, float radius, std::uint32_t owner)
{
    for(std::size_t i = 0; i + 1 < points.size(); ++i)
    {
        // Pieces no longer than a quarter of a cell.
        const float length = (points[i + 1] - points[i]).Length();
        const int pieces = (std::max)(1, static_cast<int>(std::ceil(length / (0.25f * grid.Cell()))));

        for(int k = 0; k < pieces; ++k)
        {
            const Vector3 a = points[i] + (points[i + 1] - points[i]) * (static_cast<float>(k) / pieces);
            const Vector3 b = points[i] + (points[i + 1] - points[i]) * (static_cast<float>(k + 1) / pieces);
            grid.Add(a, b, radius, owner);
        }
    }
}

// Indices of the fine points simulated on the coarse chain: every pin, the ends, and points about `spacing` apart between.
std::vector<std::uint32_t> CoarseIndices(const GeneratedThread& thread, float spacing)
{
    std::vector<std::uint32_t> indices{0};
    float run = 0.0f;
    const auto n = static_cast<std::uint32_t>(thread.smooth.size());

    for(std::uint32_t i = 1; i < n; ++i)
    {
        run += (thread.smooth[i] - thread.smooth[i - 1]).Length();

        if(i + 1 == n || thread.pinned[i] || run >= spacing)
        {
            indices.push_back(i);
            run = 0.0f;
        }
    }

    return indices;
}

// The solved shape can pass through scene geometry or a thread settled earlier (a cable drawn across a table, a second cable
// sagging through the first), and contacts only push a particle out of a surface it is near, not out of a solid it is deep
// inside. So each free point starts where the thread first meets something on the way from the straight line between its pins
// down to its solved position; gravity then drapes it from there.
void LiftStart(Chain& chain, const TriangleBvh& world, const SegmentGrid& others)
{
    const std::size_t n = chain.position.size();
    std::vector<Vector3> from(chain.position);
    std::vector<std::uint8_t> moving(n, 0);
    float longest = 0.0f;

    for(std::size_t i = 0; i < n; ++i)
    {
        if(chain.pinned[i] || chain.pinBefore[i] < 0 || chain.pinAfter[i] < 0)
        {
            continue;
        }

        const auto before = static_cast<std::size_t>(chain.pinBefore[i]);
        const auto after = static_cast<std::size_t>(chain.pinAfter[i]);
        const float span = chain.arc[after] - chain.arc[before];
        const float t = span > 0.0f ? (chain.arc[i] - chain.arc[before]) / span : 0.0f;
        from[i] = chain.position[before] + (chain.position[after] - chain.position[before]) * t;
        moving[i] = 1;
        longest = (std::max)(longest, (chain.position[i] - from[i]).Length());
    }

    const float stepLength = (std::max)(chain.radius, 0.005f);
    const auto steps = static_cast<int>(std::ceil(longest / stepLength));

    if(steps == 0)
    {
        return;
    }

    const std::vector<Vector3> to(chain.position);
    std::vector<Vector3> current(from);
    std::vector<Vector3> candidate(n);
    const auto sphereBlocked = [&](Vector3 p) { return world.PushOut(p, chain.radius) || others.PushOut(p, chain.radius, chain.thread); };
    const auto segmentBlocked = [&](const Vector3& a, const Vector3& b)
    {
        float s = 0.5f;
        const Vector3 shift = others.SegmentShift(a, b, chain.radius, chain.thread, s);
        return Vector3::Dot(shift, shift) > 0.0f || sphereBlocked((a + b) * 0.5f);
    };

    // A point that starts blocked (its straight line already touches something) stays at its solved position, and a segment that
    // starts blocked (next to an anchor on a wall, say) is not checked, or it would hold the whole thread on the straight line.
    for(std::size_t i = 0; i < n; ++i)
    {
        if(moving[i] && sphereBlocked(from[i]))
        {
            moving[i] = 0;
            current[i] = to[i];
        }
    }

    std::vector<std::uint8_t> touching(n > 0 ? n - 1 : 0, 0);

    for(std::size_t i = 0; i + 1 < n; ++i)
    {
        touching[i] = segmentBlocked(current[i], current[i + 1]);
    }

    // All points move down together from the straight line towards their solved positions; a point stops at the last free
    // position when its sphere or a segment to a neighbour first meets something, so crossings can't slip between samples.
    for(int k = 1; k <= steps; ++k)
    {
        const float u = static_cast<float>(k) / static_cast<float>(steps);
        bool any = false;

        for(std::size_t i = 0; i < n; ++i)
        {
            candidate[i] = moving[i] ? from[i] + (to[i] - from[i]) * u : current[i];
            any = any || moving[i];
        }

        if(!any)
        {
            break;
        }

        std::vector<std::uint8_t> stop(n, 0);

        for(std::size_t i = 0; i < n; ++i)
        {
            if(moving[i] && sphereBlocked(candidate[i]))
            {
                stop[i] = 1;
            }
        }

        for(std::size_t i = 0; i + 1 < n; ++i)
        {
            if(!touching[i] && (moving[i] || moving[i + 1]) && segmentBlocked(candidate[i], candidate[i + 1]))
            {
                stop[i] = moving[i];
                stop[i + 1] = moving[i + 1];
            }
        }

        for(std::size_t i = 0; i < n; ++i)
        {
            if(stop[i])
            {
                moving[i] = 0;
            }
            else if(moving[i])
            {
                current[i] = candidate[i];
            }
        }
    }

    for(std::size_t i = 0; i < n; ++i)
    {
        if(!chain.pinned[i])
        {
            chain.position[i] = current[i];
            chain.previous[i] = current[i];
        }
    }
}

struct Coarse
{
    std::vector<std::uint32_t> indices;
    Chain chain;
};

Coarse MakeCoarse(const GeneratedThread& thread, std::uint32_t index)
{
    Coarse coarse;
    coarse.indices = CoarseIndices(thread, (std::max)(0.1f, 6.0f * thread.radius));
    std::vector<Vector3> points;
    std::vector<std::uint8_t> pinned;

    for(const std::uint32_t i : coarse.indices)
    {
        points.push_back(thread.smooth[i]);
        pinned.push_back(thread.pinned[i]);
    }

    // Rest lengths are the chords between coarse points: the curve refined through them then has the thread's own length (the
    // arc between them would make the coarse chain, and so the refined curve, slightly too long).
    std::vector<float> rest = RestLengths(points);
    coarse.chain = MakeChain(std::move(points), std::move(pinned), std::move(rest), thread.radius, index);
    return coarse;
}

Vector3 CatmullRom(const Vector3& p0, const Vector3& p1, const Vector3& p2, const Vector3& p3, float t) noexcept
{
    const float t2 = t * t;
    const float t3 = t2 * t;
    return (p1 * 2.0f + (p2 - p0) * t + (p0 * 2.0f - p1 * 5.0f + p2 * 4.0f - p3) * t2 + (p1 * 3.0f - p0 - p2 * 3.0f + p3) * t3) *
        0.5f;
}

// The fine points from the settled coarse chain, by Catmull-Rom between coarse points at each fine point's arc position.
std::vector<Vector3> Refine(const GeneratedThread& thread, const Coarse& coarse)
{
    std::vector<Vector3> fine(thread.smooth.size());
    const auto& points = coarse.chain.position;
    const std::size_t m = points.size();

    for(std::size_t j = 0; j + 1 < m; ++j)
    {
        const std::uint32_t a = coarse.indices[j];
        const std::uint32_t b = coarse.indices[j + 1];
        const Vector3& p0 = points[j == 0 ? 0 : j - 1];
        const Vector3& p3 = points[j + 2 < m ? j + 2 : m - 1];
        float total = 0.0f;

        for(std::uint32_t k = a; k < b; ++k)
        {
            total += (thread.smooth[k + 1] - thread.smooth[k]).Length();
        }

        float along = 0.0f;

        for(std::uint32_t k = a; k <= b; ++k)
        {
            fine[k] = k == a ? points[j] : k == b ? points[j + 1] : CatmullRom(p0, points[j], points[j + 1], p3, along / total);

            if(k < b)
            {
                along += (thread.smooth[k + 1] - thread.smooth[k]).Length();
            }
        }
    }

    for(std::size_t i = 0; i < fine.size(); ++i)
    {
        if(thread.pinned[i])
        {
            fine[i] = thread.smooth[i];
        }
    }

    return fine;
}

// Full-resolution clean-up after the coarse settle: restores the fine spacing and lifts any fine point the coarse chain let
// touch an edge, without gravity.
std::vector<Vector3> Finish(const GeneratedThread& thread, std::vector<Vector3> fine, const TriangleBvh& world,
    const SegmentGrid& others, const SettleSettings& settings, std::uint32_t index)
{
    Chain chain = MakeChain(std::move(fine), thread.pinned, RestLengths(thread.smooth), thread.radius, index);
    SettleSettings finish = settings;
    finish.iterations = 12;
    finish.damping = 0.0f;

    for(int step = 0; step < 3; ++step)
    {
        Step(chain, world, others, finish, 0.0f);
    }

    LimitStrain(chain, 4);
    SolveContacts(chain, world, others);
    return std::move(chain.position);
}
} // namespace

TriangleBvh::TriangleBvh(std::vector<SettleTriangle> triangles) : m_triangles(std::move(triangles))
{
    if(!m_triangles.empty())
    {
        m_nodes.reserve(2 * (m_triangles.size() / 4 + 1));
        m_nodes.emplace_back();
        Build(0, 0, static_cast<std::uint32_t>(m_triangles.size()), 0);
        m_planes.resize(m_triangles.size());

        for(std::size_t i = 0; i < m_triangles.size(); ++i)
        {
            const SettleTriangle& t = m_triangles[i];
            const Vector3 normal = Vector3::Cross(t.b - t.a, t.c - t.a);
            const float length = normal.Length();

            if(length > 1e-12f)
            {
                m_planes[i].normal = normal * (1.0f / length);
                m_planes[i].offset = Vector3::Dot(m_planes[i].normal, t.a);
            }
        }
    }
}

void TriangleBvh::Build(std::uint32_t node, std::uint32_t first, std::uint32_t count, std::uint32_t depth)
{
    Vector3 low = m_triangles[first].a;
    Vector3 high = low;

    for(std::uint32_t i = first; i < first + count; ++i)
    {
        const SettleTriangle& t = m_triangles[i];
        low = Min3(low, Min3(t.a, Min3(t.b, t.c)));
        high = Max3(high, Max3(t.a, Max3(t.b, t.c)));
    }

    m_nodes[node].minimum = low;
    m_nodes[node].maximum = high;

    if(count <= 4 || depth > 40)
    {
        m_nodes[node].first = first;
        m_nodes[node].count = count;
        return;
    }

    const Vector3 extent = high - low;
    const int axis = extent.x >= extent.y && extent.x >= extent.z ? 0 : extent.y >= extent.z ? 1 : 2;
    const auto centroid = [axis](const SettleTriangle& t)
    {
        const Vector3 c = t.a + t.b + t.c;
        return axis == 0 ? c.x : axis == 1 ? c.y : c.z;
    };
    const std::uint32_t half = count / 2;
    std::nth_element(m_triangles.begin() + first, m_triangles.begin() + first + half, m_triangles.begin() + first + count,
        [&](const SettleTriangle& x, const SettleTriangle& y) { return centroid(x) < centroid(y); });

    const auto left = static_cast<std::uint32_t>(m_nodes.size());
    m_nodes.emplace_back();
    m_nodes.emplace_back();
    m_nodes[node].first = left;
    m_nodes[node].count = 0;
    Build(left, first, half, depth + 1);
    Build(left + 1, first + half, count - half, depth + 1);
}

bool TriangleBvh::PushOutTriangle(Vector3& centre, float radius, std::uint32_t index) const
{
    const Plane& plane = m_planes[index];

    // Most triangles a query reaches are big surfaces the sphere is nowhere near the plane of.
    if(std::fabs(Vector3::Dot(plane.normal, centre) - plane.offset) >= radius || Vector3::Dot(plane.normal, plane.normal) == 0.0f)
    {
        return false;
    }

    const SettleTriangle& triangle = m_triangles[index];
    const Vector3 closest = ClosestOnTriangle(centre, triangle.a, triangle.b, triangle.c);
    const Vector3 offset = centre - closest;
    const float distanceSquared = Vector3::Dot(offset, offset);

    if(distanceSquared >= radius * radius)
    {
        return false;
    }

    const Vector3& n = plane.normal;
    const float distance = std::sqrt(distanceSquared);
    Vector3 direction;

    if(distance > 1e-6f)
    {
        direction = offset * (1.0f / distance);

        // A centre that crossed to the back of a face (within a radius of the plane) belongs in front: the front side is the side
        // the scene's surfaces face, so cables never end up inside walls.
        if(Vector3::Dot(direction, n) < 0.0f && std::fabs(Vector3::Dot(offset, n)) > 0.5f * distance)
        {
            direction = n;
            centre = closest + n * radius;
            return true;
        }
    }
    else
    {
        direction = n;
    }

    centre = closest + direction * radius;
    return true;
}

bool TriangleBvh::PushOut(Vector3& centre, float radius) const
{
    if(m_nodes.empty())
    {
        return false;
    }

    bool moved = false;
    std::uint32_t stack[96];
    std::uint32_t top = 0;
    stack[top++] = 0;

    while(top > 0)
    {
        const Node& node = m_nodes[stack[--top]];

        if(centre.x + radius < node.minimum.x || centre.x - radius > node.maximum.x || centre.y + radius < node.minimum.y ||
            centre.y - radius > node.maximum.y || centre.z + radius < node.minimum.z || centre.z - radius > node.maximum.z)
        {
            continue;
        }

        if(node.count > 0)
        {
            for(std::uint32_t i = node.first; i < node.first + node.count; ++i)
            {
                moved = PushOutTriangle(centre, radius, i) || moved;
            }
        }
        else if(top + 2 <= 96)
        {
            stack[top++] = node.first;
            stack[top++] = node.first + 1;
        }
    }

    return moved;
}

std::vector<std::vector<Vector3>> SettleThreads(std::span<const GeneratedThread> threads, const TriangleBvh& world,
    const SettleSettings& settings, SettleProgress* progress)
{
    std::vector<std::vector<Vector3>> result(threads.size());
    float largest = 0.01f;

    for(const GeneratedThread& thread : threads)
    {
        largest = (std::max)(largest, thread.radius);
    }

    // Grid bounds: every thread's points, with a margin for draping below them.
    Vector3 low{1e30f, 1e30f, 1e30f};
    Vector3 high{-1e30f, -1e30f, -1e30f};

    for(const GeneratedThread& thread : threads)
    {
        for(const Vector3& p : thread.smooth)
        {
            low = Min3(low, p);
            high = Max3(high, p);
        }
    }

    if(low.x > high.x)
    {
        return result;
    }

    const Vector3 margin{1.0f, 1.0f, 1.0f};
    const float cell = (std::max)(0.25f, 4.0f * largest);
    SegmentGrid grid(low - margin, high + margin, cell);
    std::vector<std::uint32_t> movable;

    // Fittings and rigid threads are obstacles from the start and keep their shapes.
    for(std::uint32_t i = 0; i < threads.size(); ++i)
    {
        const GeneratedThread& thread = threads[i];
        const bool fixed = thread.kind == GeneratedKind::Support || thread.rigid || thread.smooth.size() < 3 ||
            thread.pinned.size() != thread.smooth.size();

        if(fixed)
        {
            result[i] = thread.smooth;
            AddToGrid(grid, thread.smooth, thread.radius, i);

            if(progress != nullptr)
            {
                progress->threadsDone.fetch_add(1, std::memory_order_relaxed);
            }
        }
        else
        {
            movable.push_back(i);
        }
    }

    const auto cancelled = [progress] { return progress != nullptr && progress->cancel.load(std::memory_order_relaxed); };
    const auto done = [progress]
    {
        if(progress != nullptr)
        {
            progress->threadsDone.fetch_add(1, std::memory_order_relaxed);
        }
    };
    // Gravity per step squared (the time step is 1/60 s).
    const float gravity = settings.gravityScale * 9.81f / 3600.0f;

    if(settings.mode == SettleMode::Sequential)
    {
        for(const std::uint32_t i : movable)
        {
            const GeneratedThread& thread = threads[i];

            if(cancelled())
            {
                result[i] = thread.smooth;
                done();
                continue;
            }

            Coarse coarse = MakeCoarse(thread, i);
            LiftStart(coarse.chain, world, grid);

            for(std::uint32_t step = 0; step < settings.steps; ++step)
            {
                Step(coarse.chain, world, grid, settings, gravity);
            }

            // Gravity leaves a little stretch on long chains: take it out before refining, then lift out of contact again.
            LimitStrain(coarse.chain, 4);
            SolveContacts(coarse.chain, world, grid);

            result[i] = Finish(thread, Refine(thread, coarse), world, grid, settings, i);
            AddToGrid(grid, result[i], thread.radius, i);
            done();
        }

        return result;
    }

    // Full mode: every movable thread steps together, each against the others' positions from the previous step.
    std::vector<Coarse> chains;
    chains.reserve(movable.size());

    for(const std::uint32_t i : movable)
    {
        chains.push_back(MakeCoarse(threads[i], i));
        LiftStart(chains.back().chain, world, grid);
    }

    const std::size_t fixedSegments = grid.SegmentCount();

    for(std::uint32_t step = 0; step < settings.steps && !cancelled(); ++step)
    {
        grid.Truncate(fixedSegments);

        for(const Coarse& coarse : chains)
        {
            AddToGrid(grid, coarse.chain.position, coarse.chain.radius, coarse.chain.thread);
        }

        for(Coarse& coarse : chains)
        {
            Step(coarse.chain, world, grid, settings, gravity);
        }
    }

    std::vector<std::vector<Vector3>> refined(chains.size());

    for(Coarse& coarse : chains)
    {
        LimitStrain(coarse.chain, 4);
        SolveContacts(coarse.chain, world, grid);
    }

    // The fine shapes replace the coarse ones as obstacles for the finishing pass.
    grid.Truncate(fixedSegments);

    for(std::size_t c = 0; c < chains.size(); ++c)
    {
        refined[c] = Refine(threads[chains[c].chain.thread], chains[c]);
        AddToGrid(grid, refined[c], chains[c].chain.radius, chains[c].chain.thread);
    }

    for(std::size_t c = 0; c < chains.size(); ++c)
    {
        const std::uint32_t i = chains[c].chain.thread;
        result[i] = Finish(threads[i], std::move(refined[c]), world, grid, settings, i);
        done();
    }

    return result;
}
} // namespace Threads
