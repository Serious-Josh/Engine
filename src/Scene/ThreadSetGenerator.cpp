#include "Scene/ThreadSetGenerator.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace Threads
{
namespace
{
const Vector3 Up{0.0f, 1.0f, 0.0f};
// Fittings (hangers, brackets, trays) are thin rigid tubes of this radius.
constexpr float FittingRadius = 0.006f;

std::uint64_t Mix(std::uint64_t a, std::uint64_t b) noexcept
{
    Random random(a * 0x9E3779B97F4A7C15ull ^ (b + 0x632BE59BD9B4E019ull));
    return random.NextU64();
}

Vector3 Lerp(const Vector3& a, const Vector3& b, float t) noexcept
{
    return a + (b - a) * t;
}

// Appends `points` to `out`, skipping the first when it repeats `out`'s last.
void Join(std::vector<Vector3>& out, const std::vector<Vector3>& points)
{
    for(std::size_t i = 0; i < points.size(); ++i)
    {
        if(i == 0 && !out.empty() && (out.back() - points[0]).Length() < 1e-6f)
        {
            continue;
        }

        out.push_back(points[i]);
    }
}

std::uint32_t DenseCount(float length) noexcept
{
    return std::clamp(static_cast<std::uint32_t>(length / 0.02f) + 2u, 8u, 4096u);
}

// A point at `t` (0 to 1 by length) along a polyline, and the horizontal direction across it there.
struct PolylineSampler
{
    std::vector<Vector3> points;
    std::vector<float> lengths;

    explicit PolylineSampler(std::vector<Vector3> polyline) : points(std::move(polyline))
    {
        lengths.assign(points.size(), 0.0f);

        for(std::size_t i = 1; i < points.size(); ++i)
        {
            lengths[i] = lengths[i - 1] + (points[i] - points[i - 1]).Length();
        }
    }

    float Length() const noexcept
    {
        return lengths.empty() ? 0.0f : lengths.back();
    }

    std::size_t Segment(float distance) const noexcept
    {
        const auto it = std::upper_bound(lengths.begin(), lengths.end(), distance);
        const auto index = static_cast<std::size_t>(std::max<std::ptrdiff_t>(1, it - lengths.begin()));
        return (std::min)(index, points.size() - 1);
    }

    Vector3 At(float distance) const noexcept
    {
        if(points.size() < 2)
        {
            return points.empty() ? Vector3{} : points[0];
        }

        distance = std::clamp(distance, 0.0f, Length());
        const std::size_t i = Segment(distance);
        const float span = lengths[i] - lengths[i - 1];
        return Lerp(points[i - 1], points[i], span > 0.0f ? (distance - lengths[i - 1]) / span : 0.0f);
    }

    // Unit horizontal vector across the polyline (right of travel); +Z when the polyline is vertical there.
    Vector3 Across(float distance) const noexcept
    {
        if(points.size() < 2)
        {
            return {0.0f, 0.0f, 1.0f};
        }

        const std::size_t i = Segment(std::clamp(distance, 0.0f, Length()));
        const Vector3 d = points[i] - points[i - 1];
        const Vector3 across{-d.z, 0.0f, d.x};
        const float length = across.Length();
        return length > 1e-6f ? across * (1.0f / length) : Vector3{0.0f, 0.0f, 1.0f};
    }
};

template<typename Item, typename Weight>
const Item* PickWeighted(const std::vector<Item>& items, Weight weightOf, Random& random)
{
    float total = 0.0f;

    for(const Item& item : items)
    {
        total += (std::max)(weightOf(item), 0.0f);
    }

    if(items.empty() || total <= 0.0f)
    {
        return items.empty() ? nullptr : &items.front();
    }

    float pick = random.NextFloat() * total;

    for(const Item& item : items)
    {
        pick -= (std::max)(weightOf(item), 0.0f);

        if(pick < 0.0f)
        {
            return &item;
        }
    }

    return &items.back();
}

float PickRadius(const ThreadFill* fill, const ThreadStyle& style, Random& random)
{
    const std::vector<WeightedRadius>& mix = fill && !fill->radiusMix.empty() ? fill->radiusMix : style.radiusMix;
    const WeightedRadius* picked = PickWeighted(mix, [](const WeightedRadius& r) { return r.weight; }, random);
    return picked ? picked->radius : style.radius;
}

std::string PickMaterial(const ThreadFill& fill, const ThreadStyle& style, Random& random)
{
    const WeightedMaterial* picked = PickWeighted(fill.materialMix, [](const WeightedMaterial& m) { return m.weight; }, random);
    return picked ? picked->material : style.material;
}

// Cables can't fold to a point: where a pinned point turns the path (a cable over a bracket bar, in a hanger ring, at a rail),
// round the corner and keep the pin on the cable (Josh, 2026-11-29: cables looked spiky at brackets). The corner within `reach`
// of the pin becomes a parabola tangent to the cable at both ends (a quadratic Bezier through where those tangents meet), which passes
// `lift` inside the corner; the cable around it is then shifted back by `lift`, fading out over a wider window, so the rounded
// top sits exactly on the pin. The reach grows with the radius and the turn (a target bend radius) and stops short of
// neighbouring pins and the ends, which never move.
std::vector<Vector3> RoundPinnedCorners(const std::vector<Vector3>& dense, std::span<const Vector3> pins, float radius)
{
    if(dense.size() < 3 || pins.empty())
    {
        return dense;
    }

    std::vector<float> lengths(dense.size(), 0.0f);

    for(std::size_t i = 1; i < dense.size(); ++i)
    {
        lengths[i] = lengths[i - 1] + (dense[i] - dense[i - 1]).Length();
    }

    const float total = lengths.back();
    const auto at = [&](float s)
    {
        const auto it = std::upper_bound(lengths.begin() + 1, lengths.end() - 1, s);
        const std::size_t i = static_cast<std::size_t>(it - lengths.begin());
        const float span = lengths[i] - lengths[i - 1];
        return Lerp(dense[i - 1], dense[i], span > 0.0f ? std::clamp((s - lengths[i - 1]) / span, 0.0f, 1.0f) : 0.0f);
    };

    // Interior pins that sit on the polyline, by arc length (the ends are pinned too and bound every window).
    std::vector<float> stops = {0.0f, total};

    for(const Vector3& pin : pins)
    {
        for(std::size_t i = 1; i + 1 < dense.size(); ++i)
        {
            if((dense[i] - pin).Length() < 1e-4f)
            {
                stops.push_back(lengths[i]);
                break;
            }
        }
    }

    std::sort(stops.begin(), stops.end());
    stops.erase(std::unique(stops.begin(), stops.end()), stops.end());

    struct Corner
    {
        float along = 0.0f;
        float reach = 0.0f;
        float window = 0.0f;
        Vector3 entry;
        Vector3 pin;
        // The parabola's control point: where the cable's own tangents at entry and exit meet (the pin when they don't).
        Vector3 control;
        Vector3 exit;
        Vector3 lift;
    };

    std::vector<Corner> corners;
    // The bend radius at the top of a rounded corner: about fifteen diameters, so harder turns (the lower, slacker cables of a
    // run) get longer bends instead of tighter ones (Josh, 2026-11-29).
    const float bend = std::clamp(30.0f * radius, 0.2f, 0.45f);

    for(std::size_t c = 1; c + 1 < stops.size(); ++c)
    {
        const float s = stops[c];
        const float before = s - stops[c - 1];
        const float after = stops[c + 1] - s;
        Corner corner;
        corner.along = s;
        const float limit = (std::min)({0.6f, 0.4f * before, 0.4f * after});
        // A parabola tangent to legs `reach` long turning by `turn` has radius reach * cos^2(turn/2) / sin(turn/2) at its top.
        // The legs curve, so measure the turn over the reach itself (twice: start from the longest reach allowed).
        corner.reach = limit;

        for(int pass = 0; pass < 2; ++pass)
        {
            const Vector3 legIn = (at(s) - at(s - corner.reach)).Normalized();
            const Vector3 legOut = (at(s + corner.reach) - at(s)).Normalized();
            const float half = 0.5f * std::acos(std::clamp(Vector3::Dot(legIn, legOut), -1.0f, 1.0f));
            corner.reach = (std::min)(bend * std::sin(half) / (std::max)(std::cos(half) * std::cos(half), 0.05f), limit);
        }
        corner.window = (std::min)({6.0f * corner.reach, 0.95f * before, 0.95f * after});
        corner.entry = at(s - corner.reach);
        corner.pin = at(s);
        corner.exit = at(s + corner.reach);
        const Vector3 in = (corner.pin - corner.entry).Normalized();
        const Vector3 out = (corner.exit - corner.pin).Normalized();

        if(corner.reach < 1e-3f || Vector3::Dot(in, out) > 0.999f)
        {
            continue;
        }

        // Tangents of the cable itself at entry and exit (the legs curve), and the closest approach of those two lines.
        const Vector3 tangentIn = (at(s - corner.reach) - at(s - corner.reach - 0.02f)).Normalized();
        const Vector3 tangentOut = (at(s + corner.reach + 0.02f) - at(s + corner.reach)).Normalized();
        const Vector3 gap = corner.exit - corner.entry;
        const float b = Vector3::Dot(tangentIn, tangentOut);
        const float denominator = 1.0f - b * b;
        corner.control = corner.pin;

        if(denominator > 1e-4f)
        {
            const float d = Vector3::Dot(tangentIn, gap);
            const float e = Vector3::Dot(tangentOut, gap);
            const float alongIn = (d - b * e) / denominator;
            const float alongOut = (b * d - e) / denominator;

            // Both meeting points ahead of entry and behind exit, and not far past the corner.
            if(alongIn > 0.0f && alongOut < 0.0f && alongIn < 2.0f * corner.reach && -alongOut < 2.0f * corner.reach)
            {
                corner.control = (corner.entry + tangentIn * alongIn + corner.exit + tangentOut * alongOut) * 0.5f;
            }
        }

        corner.lift = corner.pin - (corner.entry + corner.control * 2.0f + corner.exit) * 0.25f;
        corners.push_back(corner);
    }

    if(corners.empty())
    {
        return dense;
    }

    // The polyline with each corner replaced by its parabola, every point tagged with its arc length.
    std::vector<std::pair<float, Vector3>> points;
    std::size_t next = 0;

    for(const Corner& corner : corners)
    {
        for(; next < dense.size() && lengths[next] < corner.along - corner.reach; ++next)
        {
            points.push_back({lengths[next], dense[next]});
        }

        constexpr int samples = 16;

        for(int k = 0; k <= samples; ++k)
        {
            const float t = static_cast<float>(k) / samples;
            const float u = 1.0f - t;
            points.push_back({corner.along + (2.0f * t - 1.0f) * corner.reach,
                corner.entry * (u * u) + corner.control * (2.0f * u * t) + corner.exit * (t * t)});
        }

        for(; next < dense.size() && lengths[next] <= corner.along + corner.reach; ++next)
        {
        }
    }

    for(; next < dense.size(); ++next)
    {
        points.push_back({lengths[next], dense[next]});
    }

    // Shift back by each corner's lift, fading over its window (a raised cosine: zero slope where it starts).
    std::vector<Vector3> rounded;
    rounded.reserve(points.size());

    for(const auto& [along, point] : points)
    {
        Vector3 shifted = point;

        for(const Corner& corner : corners)
        {
            const float d = std::fabs(along - corner.along);

            if(d < corner.window)
            {
                shifted = shifted + corner.lift * (0.5f + 0.5f * std::cos(3.14159265f * d / corner.window));
            }
        }

        if(rounded.empty() || (shifted - rounded.back()).Length() > 1e-5f)
        {
            rounded.push_back(shifted);
        }
    }

    return rounded;
}

// A finished non-rigid thread: evenly resampled, with its waviness, and pins at `pinnedPoints` (nearest samples).
GeneratedThread MakeThread(GeneratedKind kind, ThreadRef ref, const std::vector<Vector3>& dense,
    std::span<const Vector3> pinnedPoints, const ThreadStyle& style, float radius, float waviness, std::uint64_t seed)
{
    GeneratedThread thread;
    thread.kind = kind;
    thread.ref = ref;
    thread.radius = radius;
    thread.detail = style.detail;
    thread.material = style.material;
    thread.twistRate = style.twistRate;
    thread.wrapOnce = style.wrapOnce;
    thread.castShadows = style.castShadows;
    thread.visibleInReflections = style.visibleInReflections;
    const float spacing = SampleSpacing(radius);
    thread.smooth = ResamplePolyline(RoundPinnedCorners(dense, pinnedPoints, radius), spacing);
    thread.pinned.assign(thread.smooth.size(), 0);

    for(const Vector3& pin : pinnedPoints)
    {
        std::size_t best = 0;
        float bestDistance = 1e30f;

        for(std::size_t i = 0; i < thread.smooth.size(); ++i)
        {
            const float distance = (thread.smooth[i] - pin).Length();

            if(distance < bestDistance)
            {
                bestDistance = distance;
                best = i;
            }
        }

        if(!thread.smooth.empty())
        {
            thread.pinned[best] = 1;
        }
    }

    thread.waviness = GenerateWaviness(static_cast<std::uint32_t>(thread.smooth.size()), spacing, waviness, seed);

    // Pinned points stay exactly where they are: no waviness there, fading back in over a few samples on each side (a wave
    // cut off at a pin left a sharp kink beside every bracket; Josh, 2026-11-29).
    constexpr std::ptrdiff_t fade = 8;
    const auto count = static_cast<std::ptrdiff_t>(thread.pinned.size());

    for(std::ptrdiff_t i = 0; i < count; ++i)
    {
        if(!thread.pinned[static_cast<std::size_t>(i)])
        {
            continue;
        }

        for(std::ptrdiff_t j = (std::max)(i - fade, std::ptrdiff_t{0}); j <= (std::min)(i + fade, count - 1); ++j)
        {
            const float x = static_cast<float>(std::abs(j - i)) / static_cast<float>(fade);
            const float keep = x * x * (3.0f - 2.0f * x);
            thread.waviness.sideways[static_cast<std::size_t>(j)] *= keep;
            thread.waviness.vertical[static_cast<std::size_t>(j)] *= keep;
        }
    }

    return thread;
}

GeneratedThread MakeFitting(std::vector<Vector3> points, const std::string& material)
{
    GeneratedThread thread;
    thread.kind = GeneratedKind::Support;
    thread.smooth = std::move(points);
    thread.pinned.assign(thread.smooth.size(), 1);
    thread.waviness.sideways.assign(thread.smooth.size(), 0.0f);
    thread.waviness.vertical.assign(thread.smooth.size(), 0.0f);
    thread.radius = FittingRadius;
    thread.detail.preset = DetailPreset::Low;
    thread.material = material;
    thread.rigid = true;
    return thread;
}

std::vector<Vector3> Ring(const Vector3& centre, const Vector3& axis, float radius, std::uint32_t segments)
{
    const Vector3 a = std::fabs(axis.y) < 0.9f ? Vector3::Cross(axis, Up).Normalized() : Vector3{1.0f, 0.0f, 0.0f};
    const Vector3 b = Vector3::Cross(axis, a).Normalized();
    std::vector<Vector3> ring;

    for(std::uint32_t i = 0; i <= segments; ++i)
    {
        const float angle = 6.2831853f * static_cast<float>(i) / static_cast<float>(segments);
        ring.push_back(centre + (a * std::cos(angle) + b * std::sin(angle)) * radius);
    }

    return ring;
}

const ThreadPath* FindPath(const ThreadSetData& data, std::uint32_t id) noexcept
{
    for(const ThreadPath& path : data.paths)
    {
        if(path.id == id)
        {
            return &path;
        }
    }

    return nullptr;
}

const ThreadStyle& StyleOf(const ThreadSetData& data, std::uint32_t index) noexcept
{
    return data.styles[std::min<std::size_t>(index, data.styles.size() - 1)];
}

const FillThreadOverride* OverrideFor(const ThreadFill& fill, std::uint32_t index) noexcept
{
    for(const FillThreadOverride& entry : fill.threadOverrides)
    {
        if(entry.index == index)
        {
            return &entry;
        }
    }

    return nullptr;
}

void GeneratePath(const ThreadSetData& data, const ThreadPath& path, std::vector<GeneratedThread>& out)
{
    const ThreadStyle& style = StyleOf(data, path.style);
    const float radius = path.radius > 0.0f ? path.radius : style.radius;
    const ThreadRef ref{false, path.id, 0};
    std::vector<Vector3> anchorPoints;

    for(const Anchor& anchor : path.anchors)
    {
        anchorPoints.push_back(anchor.position);
    }

    if(style.rigid)
    {
        Detail detail = path.overrideDetail ? path.detail : style.detail;
        GeneratedThread thread = MakeFitting(FilletCorners(anchorPoints, style.bendRadius, ResolveDetail(detail).cornerSegments),
            path.material.empty() ? style.material : path.material);
        thread.kind = GeneratedKind::Path;
        thread.ref = ref;
        thread.radius = radius;
        thread.detail = detail;
        thread.twistRate = style.twistRate;
        thread.wrapOnce = style.wrapOnce;
        thread.castShadows = style.castShadows;
        thread.visibleInReflections = style.visibleInReflections;
        out.push_back(std::move(thread));
        return;
    }

    std::vector<Vector3> dense = SamplePath(path, style);
    std::vector<Vector3> pins = anchorPoints;

    if(path.freeEnd && path.freeLength > 0.0f)
    {
        // The last anchor is where the cable leaves its last support; the tail hangs straight down until Settle drapes it.
        pins.pop_back();
        const Vector3 tip = dense.back() - Up * path.freeLength;
        Join(dense, {dense.back(), tip});
    }

    GeneratedThread thread = MakeThread(GeneratedKind::Path, ref, dense, pins, style, radius, style.waviness, path.seed);
    thread.material = path.material.empty() ? style.material : path.material;
    thread.detail = path.overrideDetail ? path.detail : style.detail;
    thread.freeEnd = path.freeEnd;
    out.push_back(std::move(thread));
}

float FillWaviness(const ThreadFill& fill, const ThreadStyle& style) noexcept
{
    return fill.waviness >= 0.0f ? fill.waviness : style.waviness;
}

void GenerateTangle(const ThreadSetData& data, const ThreadFill& fill, std::vector<GeneratedThread>& out)
{
    const ThreadPath* railA = FindPath(data, fill.pathA);
    const ThreadPath* railB = FindPath(data, fill.pathB);

    if(railA == nullptr || railB == nullptr)
    {
        return;
    }

    const ThreadStyle& style = StyleOf(data, fill.style);
    const PolylineSampler a(SamplePath(*railA, StyleOf(data, railA->style)));
    const PolylineSampler b(SamplePath(*railB, StyleOf(data, railB->style)));
    Random random(Mix(fill.seed, fill.id));

    std::vector<float> clustersA(fill.clusters);
    std::vector<float> clustersB(fill.clusters);

    for(float& c : clustersA)
    {
        c = random.NextFloat();
    }

    for(float& c : clustersB)
    {
        c = random.NextFloat();
    }

    std::vector<float> order(fill.count);

    for(float& t : order)
    {
        t = random.NextFloat();
    }

    std::sort(order.begin(), order.end());

    for(std::uint32_t k = 0; k < fill.count; ++k)
    {
        // Every thread draws the same number of values, so editing one parameter never reshuffles the rest.
        Random own(Mix(fill.seed, 0x7A000000ull + k));
        float ta = order[k];
        float tb = (1.0f - fill.crossing) * ta + fill.crossing * own.NextFloat();
        const float jitterA = (own.NextFloat() - 0.5f) * 0.02f;
        const float jitterB = (own.NextFloat() - 0.5f) * 0.02f;
        const float slack = own.Range(fill.slackMin, fill.slackMax);
        const float radius = PickRadius(&fill, style, own);
        std::string material = PickMaterial(fill, style, own);
        const bool free = own.NextFloat() < fill.freeEnds;
        const float tail = own.Range(0.3f, 1.5f);

        if(!clustersA.empty())
        {
            const std::size_t pick = static_cast<std::size_t>(own.NextFloat() * static_cast<float>(clustersA.size())) % clustersA.size();
            ta = clustersA[pick] + jitterA;
            const auto nearest = std::min_element(clustersB.begin(), clustersB.end(), [&](float x, float y)
            {
                return std::fabs(x - tb) < std::fabs(y - tb);
            });
            tb = *nearest + jitterB;
        }

        const Vector3 start = a.At(std::clamp(ta, 0.0f, 1.0f) * a.Length());
        const Vector3 end = b.At(std::clamp(tb, 0.0f, 1.0f) * b.Length());
        std::vector<Vector3> dense;
        std::vector<Vector3> pins = {start};

        if(free)
        {
            // Cut or loose: leaves rail A and hangs, reaching part way across.
            const Vector3 reach = Lerp(start, end, own.Range(0.15f, 0.45f)) - Up * tail;
            dense = SampleCatenary(start, reach, slack, DenseCount((reach - start).Length()));
        }
        else
        {
            dense = SampleCatenary(start, end, slack, DenseCount((end - start).Length()));
            pins.push_back(end);
        }

        const FillThreadOverride* entry = OverrideFor(fill, k);

        if(entry && entry->hidden)
        {
            continue;
        }

        GeneratedThread thread = MakeThread(GeneratedKind::FillThread, {true, fill.id, k}, dense, pins, style, radius,
            FillWaviness(fill, style), Mix(fill.seed, k));
        thread.material = entry && !entry->material.empty() ? entry->material : material;
        thread.freeEnd = free;
        out.push_back(std::move(thread));
    }
}

using Support = RunSupport;

// Supports along a run's route at random spacing, then the hand edits (they survive rerolls), sorted along the route with a Free
// support at each end. Draws from `random`, so GenerateRun's later draws stay as they were.
std::vector<Support> PlaceSupports(const ThreadFill& fill, const PolylineSampler& path, Random& random)
{
    const float length = path.Length();
    std::vector<Support> supports;
    const std::vector<WeightedSupport> defaultMix = {{SupportType::CeilingHanger, 1.0f}};
    const std::vector<WeightedSupport>& mix = fill.supportMix.empty() ? defaultMix : fill.supportMix;

    supports.push_back({0.0f, path.At(0.0f), SupportType::Free});

    for(float along = random.Range(fill.supportSpacingMin, fill.supportSpacingMax); along < length - 0.5f;
        along += random.Range(fill.supportSpacingMin, fill.supportSpacingMax))
    {
        const WeightedSupport* type = PickWeighted(mix, [](const WeightedSupport& s) { return s.weight; }, random);

        if(type->type == SupportType::Free)
        {
            continue;
        }

        // The drop is drawn whether or not a hand edit replaces this support, so an edit never shifts the supports after it.
        const float drop = type->type == SupportType::CeilingHanger ? random.Range(fill.hangerDropMin, fill.hangerDropMax) : 0.0f;
        const bool removed = std::any_of(fill.supportEdits.begin(), fill.supportEdits.end(), [&](const SupportEdit& edit)
        {
            return std::fabs(edit.along - along) < SupportEditReach;
        });

        if(!removed)
        {
            supports.push_back({along, path.At(along) - Up * drop, type->type});
        }
    }

    for(const SupportEdit& edit : fill.supportEdits)
    {
        if(!edit.removed)
        {
            supports.push_back({edit.along, edit.position, edit.type});
        }
    }

    supports.push_back({length, path.At(length), SupportType::Free});
    std::sort(supports.begin(), supports.end(), [](const Support& x, const Support& y) { return x.along < y.along; });
    return supports;
}

void GenerateRun(const ThreadSetData& data, const ThreadFill& fill, std::vector<GeneratedThread>& out)
{
    const ThreadPath* route = FindPath(data, fill.pathA);

    if(route == nullptr)
    {
        return;
    }

    const ThreadStyle& style = StyleOf(data, fill.style);
    const PolylineSampler path(SamplePath(*route, StyleOf(data, route->style)));
    const float length = path.Length();
    Random random(Mix(fill.seed, fill.id));
    const std::vector<Support> supports = PlaceSupports(fill, path, random);

    // Fittings.
    const std::string fittingMaterial = style.material;

    for(const Support& support : supports)
    {
        const Vector3 across = path.Across(support.along);
        const float half = 0.5f * fill.bandWidth * (1.0f - fill.gather) + 0.05f;

        switch(support.type)
        {
        case SupportType::CeilingHanger:
        {
            const Vector3 top = path.At(support.along);
            const float ringRadius = (std::max)(half, 0.04f);
            out.push_back(MakeFitting({top, support.point + Up * ringRadius}, fittingMaterial));
            const Vector3 along = Vector3::Cross(across, Up).Normalized();
            out.push_back(MakeFitting(Ring(support.point, along, ringRadius, 16), fittingMaterial));
            break;
        }
        case SupportType::WallBracket:
        {
            // An arm reaching across the band from the wall side (+across, right of travel), with a lip. The cables rest on the
            // bar at support.point (see pointAt below); the lip is tall enough to hold the stacked band.
            const Vector3 wall = support.point + across * (half + 0.05f);
            const Vector3 tip = support.point - across * (half + 0.05f);
            const float lip = (std::max)(0.05f, 0.5f * fill.bandDepth * (1.0f - fill.gather) + 0.03f);
            out.push_back(MakeFitting({wall + Up * 0.15f, wall, tip, tip + Up * lip}, fittingMaterial));
            break;
        }
        case SupportType::Tray:
        case SupportType::SceneGeometry:
        case SupportType::Free:
            break;
        }
    }

    // A tray along the whole route when any support is a tray: two side rails and rungs.
    if(std::any_of(supports.begin(), supports.end(), [](const Support& s) { return s.type == SupportType::Tray; }))
    {
        const float half = 0.5f * fill.bandWidth + 0.05f;
        std::vector<Vector3> left;
        std::vector<Vector3> right;

        for(float along = 0.0f; along <= length; along += 0.25f)
        {
            const Vector3 centre = path.At(along) - Up * 0.05f;
            const Vector3 across = path.Across(along);
            left.push_back(centre + across * half);
            right.push_back(centre - across * half);
            out.push_back(MakeFitting({centre + across * half, centre - across * half}, fittingMaterial));
        }

        out.push_back(MakeFitting(left, fittingMaterial));
        out.push_back(MakeFitting(right, fittingMaterial));
    }

    // Threads: each keeps a lane across the band that drifts by `crossing` from support to support (Josh, 2026-11-27).
    for(std::uint32_t k = 0; k < fill.count; ++k)
    {
        Random own(Mix(fill.seed, 0x52000000ull + k));
        float lane = own.Range(-0.5f, 0.5f) * fill.bandWidth;
        const float depth = own.NextFloat() * fill.bandDepth;
        const float radius = PickRadius(&fill, style, own);
        std::string material = PickMaterial(fill, style, own);
        const bool branch = own.NextFloat() < fill.branches;
        const bool loose = !branch && own.NextFloat() < fill.freeEnds;
        const bool join = own.NextFloat() < fill.joins;
        const std::size_t interior = supports.size() > 2 ? supports.size() - 2 : 0;
        const std::size_t leaveAt = interior ? 1 + static_cast<std::size_t>(own.NextFloat() * static_cast<float>(interior)) % interior : 0;
        const std::size_t joinAt = interior ? 1 + static_cast<std::size_t>(own.NextFloat() * static_cast<float>(interior)) % interior : 0;
        const float side = own.NextFloat() < 0.5f ? -1.0f : 1.0f;
        const float tail = own.Range(0.4f, 2.0f);
        const float drop = own.Range(1.0f, 2.5f);
        std::vector<Vector3> dense;
        std::vector<Vector3> pins;
        std::size_t first = 0;
        std::size_t last = supports.size() - 1;

        if((branch || loose) && interior)
        {
            last = leaveAt;
        }

        if(join && interior && joinAt < last)
        {
            first = joinAt;
        }

        const auto pointAt = [&](const Support& at)
        {
            // The run's two free ends carry on at the height and spread of their neighbouring support, so a cable doesn't
            // drop off the last bracket in a sharp step.
            Support support = at;

            if(support.type == SupportType::Free && supports.size() > 2 && (&at == &supports.front() || &at == &supports.back()))
            {
                const Support& neighbour = &at == &supports.front() ? supports[1] : supports[supports.size() - 2];
                support.type = neighbour.type;
                support.point = support.point + (neighbour.point - path.At(neighbour.along));
            }

            const Vector3 across = path.Across(support.along);

            if(support.type == SupportType::WallBracket)
            {
                // Resting on the bar: the bottom layer touches it, the rest stack loosely above (Settle packs them).
                const float spread = 1.0f - fill.gather;
                return support.point + across * (lane * spread) + Up * (FittingRadius + radius + 0.5f * depth * spread);
            }

            if(support.type == SupportType::CeilingHanger)
            {
                // Lying in the bottom of the ring (centre support.point, radius as the fitting above), stacked upward by depth.
                const float spread = 1.0f - fill.gather;
                const float ring = (std::max)(0.5f * fill.bandWidth * spread + 0.05f, 0.04f) - FittingRadius - radius;
                const float inside = (std::max)(ring, 0.0f);
                const float x = std::clamp(lane * spread, -0.9f * inside, 0.9f * inside);
                const float bottom = -std::sqrt((std::max)(inside * inside - x * x, 0.0f));
                const float y = (std::min)(bottom + 0.5f * depth * spread, 0.0f);
                return support.point + across * x + Up * y;
            }

            return support.point + across * lane - Up * (depth + radius);
        };

        Vector3 previous;

        if(first > 0)
        {
            // Joins enter from the side of the band, down a wall.
            const Vector3 across = path.Across(supports[first].along);
            previous = supports[first].point + across * side * (0.5f * fill.bandWidth + 0.6f) - Up * drop;
        }
        else
        {
            previous = pointAt(supports.front());
        }

        dense.push_back(previous);
        pins.push_back(previous);

        for(std::size_t s = first == 0 ? 1 : first; s <= last; ++s)
        {
            lane = std::clamp(lane + own.Range(-0.7f, 0.7f) * fill.crossing, -0.5f * fill.bandWidth, 0.5f * fill.bandWidth);
            const Vector3 next = pointAt(supports[s]);
            const float slack = own.Range(fill.slackMin, fill.slackMax);
            Join(dense, SampleCatenary(previous, next, slack, DenseCount((next - previous).Length())));
            const bool held = supports[s].type != SupportType::Free && supports[s].type != SupportType::SceneGeometry;

            if(held || s == supports.size() - 1)
            {
                pins.push_back(next);
            }

            previous = next;
        }

        if(branch && interior)
        {
            const Vector3 across = path.Across(supports[last].along);
            const Vector3 target = supports[last].point + across * side * (0.5f * fill.bandWidth + 0.5f) - Up * drop;
            Join(dense, SampleCatenary(previous, target, own.Range(0.03f, 0.15f), DenseCount((target - previous).Length())));
            pins.push_back(target);
        }
        else if(loose && interior)
        {
            Join(dense, {previous, previous - Up * tail});
        }

        const FillThreadOverride* entry = OverrideFor(fill, k);

        if(entry && entry->hidden)
        {
            continue;
        }

        GeneratedThread thread = MakeThread(GeneratedKind::FillThread, {true, fill.id, k}, dense, pins, style, radius,
            FillWaviness(fill, style), Mix(fill.seed, k));
        thread.material = entry && !entry->material.empty() ? entry->material : material;
        thread.freeEnd = loose;
        out.push_back(std::move(thread));
    }
}

void GenerateBundle(const ThreadSetData& data, const ThreadFill& fill, std::vector<GeneratedThread>& out)
{
    const ThreadPath* guide = FindPath(data, fill.pathA);

    if(guide == nullptr)
    {
        return;
    }

    const ThreadStyle& style = StyleOf(data, fill.style);

    for(std::uint32_t k = 0; k < fill.count; ++k)
    {
        Random own(Mix(fill.seed, 0xB0000000ull + k));
        // An offset within the bundle's disc, the same at every anchor, plus a little extra slack each.
        const float angle = own.Range(0.0f, 6.2831853f);
        const float distance = std::sqrt(own.NextFloat()) * 0.5f * fill.bandWidth;
        const float extra = own.Range(fill.slackMin, fill.slackMax);
        const float radius = PickRadius(&fill, style, own);
        std::string material = PickMaterial(fill, style, own);
        ThreadPath copy = *guide;
        std::vector<Vector3> pins;

        for(std::size_t i = 0; i < copy.anchors.size(); ++i)
        {
            Vector3 direction = i + 1 < copy.anchors.size() ? copy.anchors[i + 1].position - copy.anchors[i].position :
                copy.anchors[i].position - copy.anchors[i - 1].position;
            Vector3 across{-direction.z, 0.0f, direction.x};
            across = across.Length() > 1e-6f ? across.Normalized() : Vector3{0.0f, 0.0f, 1.0f};
            copy.anchors[i].position = copy.anchors[i].position + across * (std::cos(angle) * distance) + Up * (std::sin(angle) * distance);
            pins.push_back(copy.anchors[i].position);
        }

        for(Span& span : copy.spans)
        {
            span.slack += extra;
        }

        const FillThreadOverride* entry = OverrideFor(fill, k);

        if(entry && entry->hidden)
        {
            continue;
        }

        GeneratedThread thread = MakeThread(GeneratedKind::FillThread, {true, fill.id, k}, SamplePath(copy, style), pins, style,
            radius, FillWaviness(fill, style), Mix(fill.seed, k));
        thread.material = entry && !entry->material.empty() ? entry->material : material;
        out.push_back(std::move(thread));
    }
}

// Ties: each member's nearest point is drawn to the tie, with the bundle held within `wrapLength` and easing back over
// `fanOut`. The tie point is pinned.
void ApplyTies(const ThreadSetData& data, std::vector<GeneratedThread>& threads)
{
    for(const Tie& tie : data.ties)
    {
        const auto memberCount = static_cast<float>(tie.members.size());
        std::uint32_t slot = 0;

        for(const ThreadRef& member : tie.members)
        {
            for(GeneratedThread& thread : threads)
            {
                if(thread.kind == GeneratedKind::Support || thread.ref != member || thread.smooth.size() < 3)
                {
                    continue;
                }

                std::size_t nearest = 0;
                float best = 1e30f;

                for(std::size_t i = 0; i < thread.smooth.size(); ++i)
                {
                    const float distance = (thread.smooth[i] - tie.position).Length();

                    if(distance < best)
                    {
                        best = distance;
                        nearest = i;
                    }
                }

                // Members sit in a small ring around the tie centre, tighter with `tightness`.
                const float angle = 6.2831853f * static_cast<float>(slot) / (std::max)(memberCount, 1.0f);
                const float bunch = (1.0f - tie.tightness) * 0.02f * std::sqrt(memberCount) + thread.radius;
                const Vector3 target = tie.position + Vector3{std::cos(angle), std::sin(angle), 0.0f} * bunch;
                const Vector3 shift = target - thread.smooth[nearest];
                const float spacing = SampleSpacing(thread.radius);
                const float hold = 0.5f * tie.wrapLength;
                const float fade = (std::max)(tie.fanOut, spacing);

                for(std::size_t i = 0; i < thread.smooth.size(); ++i)
                {
                    const float distance = std::fabs(static_cast<float>(i) - static_cast<float>(nearest)) * spacing;
                    float weight = distance <= hold ? 1.0f : 1.0f - (std::min)((distance - hold) / fade, 1.0f);
                    weight = weight * weight * (3.0f - 2.0f * weight);

                    if(!thread.pinned[i] || i == nearest)
                    {
                        thread.smooth[i] = thread.smooth[i] + shift * weight;
                    }

                    if(distance <= hold)
                    {
                        thread.waviness.sideways[i] *= 1.0f - weight;
                        thread.waviness.vertical[i] *= 1.0f - weight;
                    }
                }

                thread.pinned[nearest] = 1;

                if(tie.endsHere)
                {
                    thread.smooth.resize(nearest + 1);
                    thread.pinned.resize(nearest + 1);
                    thread.waviness.sideways.resize(nearest + 1);
                    thread.waviness.vertical.resize(nearest + 1);
                }
            }

            ++slot;
        }

        if(tie.showMesh)
        {
            // A plain band around the bundle (custom tie meshes come with the E-05 fittings).
            const float bunch = (1.0f - tie.tightness) * 0.02f * std::sqrt(memberCount) + 0.02f;
            threads.push_back(MakeFitting(Ring(tie.position, {1.0f, 0.0f, 0.0f}, bunch, 12), StyleOf(data, 0).material));
        }
    }
}
} // namespace

float SampleSpacing(float radius) noexcept
{
    return std::clamp(4.0f * radius, 0.03f, 0.12f);
}

std::vector<Vector3> ResamplePolyline(std::span<const Vector3> points, float spacing)
{
    std::vector<Vector3> result;

    if(points.size() < 2)
    {
        result.assign(points.begin(), points.end());
        return result;
    }

    const PolylineSampler sampler(std::vector<Vector3>(points.begin(), points.end()));
    const float length = sampler.Length();
    const auto segments = std::max<std::uint32_t>(1u, static_cast<std::uint32_t>(std::lround(length / (std::max)(spacing, 1e-4f))));

    for(std::uint32_t i = 0; i <= segments; ++i)
    {
        result.push_back(sampler.At(length * static_cast<float>(i) / static_cast<float>(segments)));
    }

    result.front() = points.front();
    result.back() = points.back();
    return result;
}

std::vector<Vector3> SamplePath(const ThreadPath& path, const ThreadStyle& style)
{
    std::vector<Vector3> points;

    if(path.anchors.size() < 2)
    {
        for(const Anchor& anchor : path.anchors)
        {
            points.push_back(anchor.position);
        }

        return points;
    }

    if(style.rigid)
    {
        std::vector<Vector3> corners;

        for(const Anchor& anchor : path.anchors)
        {
            corners.push_back(anchor.position);
        }

        return FilletCorners(corners, style.bendRadius, ResolveDetail(style.detail).cornerSegments);
    }

    for(std::size_t i = 0; i + 1 < path.anchors.size(); ++i)
    {
        const Vector3& a = path.anchors[i].position;
        const Vector3& b = path.anchors[i + 1].position;
        const Span span = i < path.spans.size() ? path.spans[i] : Span{};
        const std::uint32_t count = DenseCount((b - a).Length() * (1.0f + span.slack));

        switch(span.mode)
        {
        case SpanMode::Taut:
            Join(points, {a, b});
            break;
        case SpanMode::Hanging:
            Join(points, SampleCatenary(a, b, span.slack, count));
            break;
        case SpanMode::Curve:
            Join(points, SampleBezier(a, a + span.handle0, b + span.handle1, b, count));
            break;
        }
    }

    return points;
}

std::vector<RunSupport> RunSupports(const ThreadSetData& data, const ThreadFill& fill)
{
    const ThreadPath* route = fill.kind == FillKind::Run ? FindPath(data, fill.pathA) : nullptr;

    if(route == nullptr)
    {
        return {};
    }

    const PolylineSampler path(SamplePath(*route, StyleOf(data, route->style)));
    Random random(Mix(fill.seed, fill.id));
    return PlaceSupports(fill, path, random);
}

std::vector<GeneratedThread> GenerateThreads(const ThreadSetData& data)
{
    std::vector<GeneratedThread> threads;

    if(data.styles.empty())
    {
        return threads;
    }

    for(const ThreadPath& path : data.paths)
    {
        if(!path.guide && path.anchors.size() >= 2)
        {
            GeneratePath(data, path, threads);
        }
    }

    for(const ThreadFill& fill : data.fills)
    {
        switch(fill.kind)
        {
        case FillKind::Bundle:
            GenerateBundle(data, fill, threads);
            break;
        case FillKind::Tangle:
            GenerateTangle(data, fill, threads);
            break;
        case FillKind::Run:
            GenerateRun(data, fill, threads);
            break;
        }
    }

    ApplyTies(data, threads);
    return threads;
}

std::vector<Vector3> FinalPath(const GeneratedThread& thread, std::span<const Vector3> shape)
{
    std::vector<Vector3> points(shape.begin(), shape.end());

    if(!thread.rigid && points.size() == thread.waviness.sideways.size())
    {
        ApplyWaviness(points, thread.waviness);
    }

    return points;
}

std::vector<ThreadGeometryInput> BuildTubeInputs(std::span<const GeneratedThread> threads, std::vector<std::string>& materials,
    std::span<const std::vector<Vector3>> settled)
{
    std::vector<ThreadGeometryInput> inputs;
    inputs.reserve(threads.size());
    std::unordered_map<std::string, std::uint32_t> slots;

    for(const std::string& material : materials)
    {
        slots.emplace(material, static_cast<std::uint32_t>(slots.size()));
    }

    for(std::size_t i = 0; i < threads.size(); ++i)
    {
        const GeneratedThread& thread = threads[i];
        const bool useSettled = i < settled.size() && settled[i].size() == thread.smooth.size() && !settled[i].empty();
        ThreadGeometryInput input;
        input.path = FinalPath(thread, useSettled ? std::span<const Vector3>(settled[i]) : std::span<const Vector3>(thread.smooth));
        input.radius = thread.radius;
        input.detail = thread.detail;
        input.twistRate = thread.twistRate;
        input.wrapOnce = thread.wrapOnce;
        input.capStart = thread.freeStart;
        input.capEnd = thread.freeEnd;

        // Foliage wind: the thread swings between the points that hold it (Settle's pins); rigid threads and support fittings
        // never move.
        const bool still = thread.rigid || thread.kind == GeneratedKind::Support;
        input.windAmount = still ? 0.0f : 1.0f;

        if(!still && thread.pinned.size() == input.path.size())
        {
            float along = 0.0f;

            for(std::size_t point = 0; point < input.path.size(); ++point)
            {
                along += point > 0 ? (input.path[point] - input.path[point - 1]).Length() : 0.0f;

                if(thread.pinned[point] != 0)
                {
                    input.holds.push_back(along);
                }
            }
        }

        const auto [slot, added] = slots.emplace(thread.material, static_cast<std::uint32_t>(materials.size()));

        if(added)
        {
            materials.push_back(thread.material);
        }

        input.material = slot->second;
        inputs.push_back(std::move(input));
    }

    return inputs;
}
} // namespace Threads
