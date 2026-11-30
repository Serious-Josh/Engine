#include "Renderer/Geometry/ThreadMath.h"

#include <algorithm>
#include <cmath>

namespace Threads
{
namespace
{
constexpr double Pi = 3.14159265358979323846;

Vector3 Lerp(const Vector3& a, const Vector3& b, float t) noexcept
{
    return a + (b - a) * t;
}

std::vector<Vector3> Line(const Vector3& p0, const Vector3& p1, std::uint32_t count)
{
    std::vector<Vector3> points(count);

    for(std::uint32_t i = 0; i < count; ++i)
    {
        points[i] = Lerp(p0, p1, static_cast<float>(i) / static_cast<float>(count - 1));
    }

    return points;
}

float DistanceToSegment(const Vector3& point, const Vector3& a, const Vector3& b) noexcept
{
    const Vector3 ab = b - a;
    const float lengthSquared = Vector3::Dot(ab, ab);
    float t = lengthSquared > 0.0f ? Vector3::Dot(point - a, ab) / lengthSquared : 0.0f;
    t = std::clamp(t, 0.0f, 1.0f);
    return (point - (a + ab * t)).Length();
}

// Any unit vector perpendicular to `direction` (unit).
Vector3 AnyPerpendicular(const Vector3& direction) noexcept
{
    const Vector3 axis = std::fabs(direction.y) < 0.9f ? Vector3{0.0f, 1.0f, 0.0f} : Vector3{1.0f, 0.0f, 0.0f};
    return Vector3::Cross(direction, axis).Normalized();
}
} // namespace

std::optional<double> SolveCatenaryParameter(double horizontal, double vertical, double length) noexcept
{
    const double chord = std::sqrt(horizontal * horizontal + vertical * vertical);

    if(horizontal < 1e-6 || length <= chord * (1.0 + 1e-6))
    {
        return std::nullopt;
    }

    // f(a) = 2 a sinh(h / 2a) decreases monotonically in a; the lower bound keeps sinh finite in double.
    const double target = std::sqrt(length * length - vertical * vertical);
    double low = horizontal / (2.0 * 700.0);
    double high = horizontal * 1e6;

    for(int iteration = 0; iteration < 200 && high / low > 1.0 + 1e-12; ++iteration)
    {
        const double a = std::sqrt(low * high);

        if(2.0 * a * std::sinh(horizontal / (2.0 * a)) > target)
        {
            low = a;
        }
        else
        {
            high = a;
        }
    }

    return std::sqrt(low * high);
}

std::vector<Vector3> SampleCatenary(const Vector3& p0, const Vector3& p1, float slack, std::uint32_t count)
{
    count = (std::max)(count, 2u);
    const Vector3 delta = p1 - p0;
    const double vertical = delta.y;
    const double horizontal = std::sqrt(static_cast<double>(delta.x) * delta.x + static_cast<double>(delta.z) * delta.z);
    const double chord = delta.Length();
    const std::optional<double> parameter = SolveCatenaryParameter(horizontal, vertical, chord * (1.0 + (std::max)(slack, 0.0f)));

    if(!parameter)
    {
        return Line(p0, p1, count);
    }

    // y(x) = a cosh((x - x0) / a) + c through (0, 0) and (h, v).
    const double a = *parameter;
    const double x0 = horizontal / 2.0 - a * std::asinh(vertical / (2.0 * a * std::sinh(horizontal / (2.0 * a))));
    const double c = -a * std::cosh(-x0 / a);
    const double directionX = delta.x / horizontal;
    const double directionZ = delta.z / horizontal;
    std::vector<Vector3> points(count);

    for(std::uint32_t i = 0; i < count; ++i)
    {
        const double x = horizontal * static_cast<double>(i) / static_cast<double>(count - 1);
        const double y = a * std::cosh((x - x0) / a) + c;
        points[i] = {static_cast<float>(p0.x + x * directionX), static_cast<float>(p0.y + y), static_cast<float>(p0.z + x * directionZ)};
    }

    // Exact ends, whatever rounding did.
    points.front() = p0;
    points.back() = p1;
    return points;
}

std::vector<Vector3> SampleBezier(const Vector3& p0, const Vector3& handle0, const Vector3& handle1, const Vector3& p1,
    std::uint32_t count)
{
    count = (std::max)(count, 2u);
    std::vector<Vector3> points(count);

    for(std::uint32_t i = 0; i < count; ++i)
    {
        const float t = static_cast<float>(i) / static_cast<float>(count - 1);
        const float u = 1.0f - t;
        points[i] = p0 * (u * u * u) + handle0 * (3.0f * u * u * t) + handle1 * (3.0f * u * t * t) + p1 * (t * t * t);
    }

    return points;
}

float SagBelowChord(std::span<const Vector3> points) noexcept
{
    if(points.size() < 3)
    {
        return 0.0f;
    }

    const Vector3& p0 = points.front();
    const Vector3& p1 = points.back();
    float sag = 0.0f;

    for(std::size_t i = 0; i < points.size(); ++i)
    {
        const float t = static_cast<float>(i) / static_cast<float>(points.size() - 1);
        sag = (std::max)(sag, (p0.y + (p1.y - p0.y) * t) - points[i].y);
    }

    return sag;
}

float PolylineLength(std::span<const Vector3> points) noexcept
{
    float length = 0.0f;

    for(std::size_t i = 1; i < points.size(); ++i)
    {
        length += (points[i] - points[i - 1]).Length();
    }

    return length;
}

std::vector<Vector3> FilletCorners(std::span<const Vector3> points, float bendRadius, std::uint32_t cornerSegments)
{
    std::vector<Vector3> result;

    if(points.size() < 3 || bendRadius <= 0.0f || cornerSegments == 0)
    {
        result.assign(points.begin(), points.end());
        return result;
    }

    result.push_back(points.front());

    for(std::size_t i = 1; i + 1 < points.size(); ++i)
    {
        const Vector3 incoming = points[i] - points[i - 1];
        const Vector3 outgoing = points[i + 1] - points[i];
        const float incomingLength = incoming.Length();
        const float outgoingLength = outgoing.Length();

        if(incomingLength < 1e-6f || outgoingLength < 1e-6f)
        {
            continue;
        }

        const Vector3 u = incoming * (1.0f / incomingLength);
        const Vector3 w = outgoing * (1.0f / outgoingLength);
        const float turn = std::acos(std::clamp(Vector3::Dot(u, w), -1.0f, 1.0f));

        // Straight through, or a full reversal (no fillet can join it).
        if(turn < 1e-4f || turn > static_cast<float>(Pi) - 1e-3f)
        {
            result.push_back(points[i]);
            continue;
        }

        // Each leg gives at most half of itself to a fillet, so neighbouring fillets never overlap.
        const float halfTurnTangent = std::tan(turn * 0.5f);
        const float setBack = (std::min)(bendRadius * halfTurnTangent, 0.5f * (std::min)(incomingLength, outgoingLength));
        const float radius = setBack / halfTurnTangent;
        const Vector3 start = points[i] - u * setBack;
        const Vector3 inward = (w - u * Vector3::Dot(w, u)).Normalized();
        const Vector3 centre = start + inward * radius;

        for(std::uint32_t k = 0; k <= cornerSegments; ++k)
        {
            const float angle = turn * static_cast<float>(k) / static_cast<float>(cornerSegments);
            result.push_back(centre + (inward * -std::cos(angle) + u * std::sin(angle)) * radius);
        }
    }

    result.push_back(points.back());
    return result;
}

std::vector<std::uint32_t> SimplifyByChordError(std::span<const Vector3> points, float tolerance)
{
    std::vector<std::uint32_t> keep;

    if(points.empty())
    {
        return keep;
    }

    keep.push_back(0);
    const std::size_t count = points.size();
    std::size_t start = 0;

    while(start + 1 < count)
    {
        std::size_t end = start + 1;

        // Extend the segment while every point it would skip stays within tolerance.
        while(end + 1 < count)
        {
            bool fits = true;

            for(std::size_t k = start + 1; k <= end && fits; ++k)
            {
                fits = DistanceToSegment(points[k], points[start], points[end + 1]) <= tolerance;
            }

            if(!fits)
            {
                break;
            }

            ++end;
        }

        keep.push_back(static_cast<std::uint32_t>(end));
        start = end;
    }

    return keep;
}

std::vector<Frame> RotationMinimizingFrames(std::span<const Vector3> points, const Vector3& preferredNormal)
{
    const std::size_t count = points.size();
    std::vector<Frame> frames(count);

    if(count < 2)
    {
        if(count == 1)
        {
            frames[0] = {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}};
        }

        return frames;
    }

    // Tangents: central differences, one-sided at the ends; a zero-length step keeps the previous tangent.
    Vector3 previous{1.0f, 0.0f, 0.0f};

    for(std::size_t i = 0; i < count; ++i)
    {
        const Vector3 delta = points[(std::min)(i + 1, count - 1)] - points[i > 0 ? i - 1 : 0];
        const float length = delta.Length();
        frames[i].tangent = length > 1e-9f ? delta * (1.0f / length) : previous;
        previous = frames[i].tangent;
    }

    const Vector3 t0 = frames[0].tangent;
    Vector3 normal = preferredNormal - t0 * Vector3::Dot(preferredNormal, t0);
    normal = normal.Length() > 1e-4f ? normal.Normalized() : AnyPerpendicular(t0);
    frames[0].normal = normal;

    for(std::size_t i = 0; i + 1 < count; ++i)
    {
        const Vector3 v1 = points[i + 1] - points[i];
        const float c1 = Vector3::Dot(v1, v1);

        if(c1 < 1e-18f)
        {
            frames[i + 1].normal = frames[i].normal;
            continue;
        }

        const Vector3 reflectedNormal = frames[i].normal - v1 * (2.0f / c1 * Vector3::Dot(v1, frames[i].normal));
        const Vector3 reflectedTangent = frames[i].tangent - v1 * (2.0f / c1 * Vector3::Dot(v1, frames[i].tangent));
        const Vector3 v2 = frames[i + 1].tangent - reflectedTangent;
        const float c2 = Vector3::Dot(v2, v2);
        Vector3 next = c2 > 1e-18f ? reflectedNormal - v2 * (2.0f / c2 * Vector3::Dot(v2, reflectedNormal)) : reflectedNormal;

        // Re-orthogonalize against float drift.
        const Vector3 t = frames[i + 1].tangent;
        next = next - t * Vector3::Dot(next, t);
        frames[i + 1].normal = next.Length() > 1e-6f ? next.Normalized() : AnyPerpendicular(t);
    }

    for(Frame& frame : frames)
    {
        frame.binormal = Vector3::Cross(frame.tangent, frame.normal);
    }

    return frames;
}

Detail ResolveDetail(const Detail& detail) noexcept
{
    Detail resolved = detail;

    switch(detail.preset)
    {
    case DetailPreset::Low:
        resolved.smoothness = 0.5f;
        resolved.cornerSegments = 3;
        break;
    case DetailPreset::Medium:
        resolved.smoothness = 0.25f;
        resolved.cornerSegments = 6;
        break;
    case DetailPreset::High:
        resolved.smoothness = 0.12f;
        resolved.cornerSegments = 10;
        break;
    case DetailPreset::Custom:
        resolved.smoothness = std::clamp(detail.smoothness, 0.02f, 2.0f);
        resolved.cornerSegments = std::clamp(detail.cornerSegments, 1u, 32u);
        break;
    }

    if(detail.preset != DetailPreset::Custom)
    {
        resolved.sides = 0;
    }

    return resolved;
}

std::uint32_t CrossSectionSides(float radius, const Detail& detail) noexcept
{
    const Detail resolved = ResolveDetail(detail);

    if(resolved.sides != 0)
    {
        return std::clamp(resolved.sides, 3u, 32u);
    }

    // 4 at 5 mm, about 6 at 1 cm, 9 at 2 cm, 11 at 4 cm, 14 at 7.5 cm (a 15 cm pipe).
    const float base = 4.0f + 2.5f * std::log2((std::max)(radius, 1e-4f) / 0.005f);
    const float scale = detail.preset == DetailPreset::Low ? 0.6f : detail.preset == DetailPreset::High ? 1.5f : 1.0f;
    const std::uint32_t sides = std::clamp(static_cast<std::uint32_t>(std::lround((std::max)(base, 3.0f) * scale)), 3u, 32u);

    // Medium caps thin cables (smooth normals hide the facets): 3 sides up to 6 mm, 4 up to 12 mm, 6 up to 25 mm.
    if(detail.preset == DetailPreset::Medium)
    {
        const std::uint32_t cap = radius <= 0.006f ? 3u : radius <= 0.012f ? 4u : radius <= 0.025f ? 6u : 32u;
        return (std::min)(sides, cap);
    }

    return sides;
}

float ChordTolerance(float radius, const Detail& detail) noexcept
{
    return (std::max)(ResolveDetail(detail).smoothness * radius, 0.001f);
}

WavinessOffsets GenerateWaviness(std::uint32_t pointCount, float spacing, float amplitude, std::uint64_t seed)
{
    WavinessOffsets offsets;
    offsets.sideways.assign(pointCount, 0.0f);
    offsets.vertical.assign(pointCount, 0.0f);

    if(amplitude <= 0.0f || pointCount < 4)
    {
        return offsets;
    }

    Random random(seed);
    const float strength = 0.15f + 1.35f * std::pow(random.NextFloat(), 2.2f);
    const float a = amplitude * strength;
    const float longWave = random.Range(0.9f, 2.5f);
    const float shortWave = random.Range(0.45f, 0.85f);
    const float phase1 = random.Range(0.0f, 6.2832f);
    const float phase2 = random.Range(0.0f, 6.2832f);
    const float phase3 = random.Range(0.0f, 6.2832f);

    struct Kink
    {
        float centre;
        float magnitude;
        float width;
    };

    std::vector<Kink> kinks;
    const auto kinkCount = static_cast<std::uint32_t>(random.NextFloat() * 2.5f * strength);

    for(std::uint32_t k = 0; k < kinkCount; ++k)
    {
        const float centre = random.NextFloat() * static_cast<float>(pointCount);
        const float magnitude = (random.NextFloat() - 0.5f) * 2.0f * a;
        kinks.push_back({centre, magnitude, random.Range(3.0f, 7.0f)});
    }

    constexpr float TwoPi = 6.2831853f;

    for(std::uint32_t i = 1; i + 1 < pointCount; ++i)
    {
        const float s = static_cast<float>(i) * spacing;
        const float envelope = (std::min)({1.0f, static_cast<float>(i) / 5.0f, static_cast<float>(pointCount - 1 - i) / 5.0f});
        float sideways = a * std::sin(TwoPi * s / longWave + phase1) + 0.2f * a * std::sin(TwoPi * s / shortWave + phase2);

        for(const Kink& kink : kinks)
        {
            const float x = (static_cast<float>(i) - kink.centre) / kink.width;
            sideways += kink.magnitude * std::exp(-x * x);
        }

        offsets.sideways[i] = sideways * envelope;
        offsets.vertical[i] = 0.4f * a * std::sin(TwoPi * s / (0.7f * longWave) + phase3) * envelope;
    }

    return offsets;
}

void ApplyWaviness(std::span<Vector3> points, const WavinessOffsets& offsets) noexcept
{
    const std::size_t count = (std::min)({points.size(), offsets.sideways.size(), offsets.vertical.size()});

    if(count < 3)
    {
        return;
    }

    // Directions come from the unmodified path, so earlier offsets don't steer later ones.
    std::vector<Vector3> original(points.begin(), points.begin() + static_cast<std::ptrdiff_t>(count));

    for(std::size_t i = 1; i + 1 < count; ++i)
    {
        const Vector3 delta = original[i + 1] - original[i - 1];
        const float horizontal = std::sqrt(delta.x * delta.x + delta.z * delta.z);

        if(horizontal < 0.2f * delta.Length() || horizontal < 1e-6f)
        {
            // A near-vertical stretch: wave in both horizontal axes.
            points[i].x += offsets.sideways[i];
            points[i].z += offsets.vertical[i];
            continue;
        }

        const float tx = delta.x / horizontal;
        const float tz = delta.z / horizontal;
        points[i].x += -tz * offsets.sideways[i];
        points[i].z += tx * offsets.sideways[i];
        points[i].y += offsets.vertical[i];
    }
}

std::uint64_t Random::NextU64() noexcept
{
    std::uint64_t z = (m_state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

float Random::NextFloat() noexcept
{
    return static_cast<float>(NextU64() >> 40) * (1.0f / 16777216.0f);
}
} // namespace Threads
