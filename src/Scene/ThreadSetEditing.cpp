#include "Scene/ThreadSetEditing.h"

#include "Renderer/Geometry/ThreadMath.h"
#include "Scene/ThreadSetGenerator.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Threads
{
namespace
{
constexpr float Pi = 3.14159265f;

const ThreadStyle& StyleAt(const ThreadSetData& data, std::uint32_t style) noexcept
{
    static const ThreadStyle fallback;
    return style < data.styles.size() ? data.styles[style] : (data.styles.empty() ? fallback : data.styles.front());
}

Span MakeSpan(const ThreadStyle& style, float tautness)
{
    Span span;

    if(style.rigid || tautness >= 0.999f)
    {
        span.mode = SpanMode::Taut;
        span.slack = 0.0f;
    }
    else
    {
        span.mode = SpanMode::Hanging;
        span.slack = TautnessToSlack(tautness);
    }

    return span;
}

bool Apart(const Vector3& a, const Vector3& b) noexcept
{
    return (b - a).Length() > 1e-4f;
}
} // namespace

float TautnessToSlack(float tautness) noexcept
{
    const float loose = 1.0f - std::clamp(tautness, 0.0f, 1.0f);
    return MaxDragSlack * loose * loose;
}

float SlackToTautness(float slack) noexcept
{
    return 1.0f - std::sqrt(std::clamp(slack / MaxDragSlack, 0.0f, 1.0f));
}

std::uint32_t AddDraggedThread(ThreadSetData& data, std::uint32_t style, const Vector3& start, const Vector3& end, float tautness)
{
    ThreadPath path;
    path.id = data.nextId++;
    path.style = style < data.styles.size() ? style : 0;
    path.anchors = {{start, {}}, {end, {}}};
    path.spans = {MakeSpan(StyleAt(data, path.style), tautness)};
    path.seed = path.id;
    data.paths.push_back(std::move(path));
    data.settleStale = data.settleStale || !data.strandsFile.empty();
    return data.paths.back().id;
}

std::optional<std::uint32_t> AddLinePath(ThreadSetData& data, std::uint32_t style, std::span<const Vector3> points, bool guide)
{
    std::vector<Vector3> kept;

    for(const Vector3& point : points)
    {
        if(kept.empty() || Apart(kept.back(), point))
        {
            kept.push_back(point);
        }
    }

    if(kept.size() < 2)
    {
        return std::nullopt;
    }

    ThreadPath path;
    path.id = data.nextId++;
    path.style = style < data.styles.size() ? style : 0;
    path.guide = guide;
    path.seed = path.id;
    const ThreadStyle& look = StyleAt(data, path.style);

    for(const Vector3& point : kept)
    {
        path.anchors.push_back({point, {}});
    }

    Span span;
    span.mode = look.rigid || guide ? SpanMode::Taut : look.defaultSpanMode;
    span.slack = span.mode == SpanMode::Hanging ? look.defaultSlack : 0.0f;

    // A curve span drawn with the line tool starts with its handles a third of the way along, which draws it straight.
    for(std::size_t i = 0; i + 1 < kept.size(); ++i)
    {
        Span each = span;

        if(each.mode == SpanMode::Curve)
        {
            const Vector3 third = (kept[i + 1] - kept[i]) * (1.0f / 3.0f);
            each.handle0 = third;
            each.handle1 = third * -1.0f;
        }

        path.spans.push_back(each);
    }

    data.paths.push_back(std::move(path));
    data.settleStale = data.settleStale || !data.strandsFile.empty();
    return data.paths.back().id;
}

ThreadPath* FindEditablePath(ThreadSetData& data, std::uint32_t pathId) noexcept
{
    const auto found = std::find_if(data.paths.begin(), data.paths.end(), [&](const ThreadPath& path) { return path.id == pathId; });
    return found == data.paths.end() ? nullptr : &*found;
}

bool ExtendPath(ThreadSetData& data, std::uint32_t pathId, const Vector3& end, float tautness)
{
    ThreadPath* path = FindEditablePath(data, pathId);

    if(!path || path->anchors.empty() || !Apart(path->anchors.back().position, end))
    {
        return false;
    }

    path->anchors.push_back({end, {}});
    path->spans.push_back(MakeSpan(StyleAt(data, path->style), tautness));
    data.settleStale = data.settleStale || !data.strandsFile.empty();
    return true;
}

bool InsertAnchor(ThreadSetData& data, std::uint32_t pathId, std::size_t span, const Vector3& position)
{
    ThreadPath* path = FindEditablePath(data, pathId);

    if(!path || span >= path->spans.size() || !Apart(path->anchors[span].position, position) ||
        !Apart(path->anchors[span + 1].position, position))
    {
        return false;
    }

    Span half = path->spans[span];

    if(half.mode == SpanMode::Curve)
    {
        half.mode = SpanMode::Hanging;
        half.slack = StyleAt(data, path->style).defaultSlack;
        half.handle0 = {};
        half.handle1 = {};
        path->spans[span] = half;
    }

    path->anchors.insert(path->anchors.begin() + static_cast<std::ptrdiff_t>(span) + 1, Anchor{position, {}});
    path->spans.insert(path->spans.begin() + static_cast<std::ptrdiff_t>(span) + 1, half);
    data.settleStale = data.settleStale || !data.strandsFile.empty();
    return true;
}

bool RemovePath(ThreadSetData& data, std::uint32_t pathId)
{
    const auto found = std::find_if(data.paths.begin(), data.paths.end(), [&](const ThreadPath& path) { return path.id == pathId; });

    if(found == data.paths.end())
    {
        return false;
    }

    data.paths.erase(found);
    // Fills that need the path (as a rail, route or bundle guide) go with it, and so do their ties' memberships.
    std::vector<std::uint32_t> removedFills;

    for(const ThreadFill& fill : data.fills)
    {
        const bool usesB = fill.kind == FillKind::Tangle;

        if(fill.pathA == pathId || (usesB && fill.pathB == pathId))
        {
            removedFills.push_back(fill.id);
        }
    }

    std::erase_if(data.fills, [&](const ThreadFill& fill)
    {
        return std::find(removedFills.begin(), removedFills.end(), fill.id) != removedFills.end();
    });

    for(Tie& tie : data.ties)
    {
        std::erase_if(tie.members, [&](const ThreadRef& member)
        {
            return member.fromFill ? std::find(removedFills.begin(), removedFills.end(), member.id) != removedFills.end() :
                member.id == pathId;
        });
    }

    std::erase_if(data.ties, [](const Tie& tie) { return tie.members.empty(); });
    data.settleStale = data.settleStale || !data.strandsFile.empty();
    return true;
}

bool RemoveAnchor(ThreadSetData& data, std::uint32_t pathId, std::size_t anchor)
{
    ThreadPath* path = FindEditablePath(data, pathId);

    if(!path || anchor >= path->anchors.size())
    {
        return false;
    }

    if(path->anchors.size() <= 2)
    {
        return RemovePath(data, pathId);
    }

    path->anchors.erase(path->anchors.begin() + static_cast<std::ptrdiff_t>(anchor));
    // The span after the anchor goes (the last anchor takes the span before it), so the first span keeps its settings.
    const std::size_t span = anchor == 0 ? 0 : anchor - 1 + (anchor < path->spans.size() ? 1 : 0);
    path->spans.erase(path->spans.begin() + static_cast<std::ptrdiff_t>((std::min)(span, path->spans.size() - 1)));

    for(std::size_t i = 0; i < path->spans.size(); ++i)
    {
        if(path->spans[i].mode == SpanMode::Curve)
        {
            // Handles were relative to the old anchors; clamp them to the new span's length.
            const float length = (path->anchors[i + 1].position - path->anchors[i].position).Length();

            for(Vector3* handle : {&path->spans[i].handle0, &path->spans[i].handle1})
            {
                const float h = handle->Length();

                if(h > length && h > 0.0f)
                {
                    *handle = *handle * (length / h);
                }
            }
        }
    }

    data.settleStale = data.settleStale || !data.strandsFile.empty();
    return true;
}

bool MoveAnchor(ThreadSetData& data, std::uint32_t pathId, std::size_t anchor, const Vector3& position)
{
    ThreadPath* path = FindEditablePath(data, pathId);

    if(!path || anchor >= path->anchors.size() || !std::isfinite(position.x) || !std::isfinite(position.y) ||
        !std::isfinite(position.z))
    {
        return false;
    }

    // Neighbours must stay apart, or the span would have no direction.
    if((anchor > 0 && !Apart(path->anchors[anchor - 1].position, position)) ||
        (anchor + 1 < path->anchors.size() && !Apart(path->anchors[anchor + 1].position, position)))
    {
        return false;
    }

    path->anchors[anchor].position = position;
    data.settleStale = data.settleStale || !data.strandsFile.empty();
    return true;
}

bool SetSpanTautness(ThreadSetData& data, std::uint32_t pathId, std::size_t span, float tautness)
{
    ThreadPath* path = FindEditablePath(data, pathId);

    if(!path || span >= path->spans.size())
    {
        return false;
    }

    const Span made = MakeSpan(StyleAt(data, path->style), tautness);
    path->spans[span].mode = made.mode;
    path->spans[span].slack = made.slack;
    data.settleStale = data.settleStale || !data.strandsFile.empty();
    return true;
}

Vector3 SnapSegment(const Vector3& from, const Vector3& to, float stepDegrees, const Vector3& right, const Vector3& up,
    const Vector3& forward)
{
    const Vector3 d = to - from;
    const float length = d.Length();

    if(length < 1e-6f || !(stepDegrees > 0.0f))
    {
        return to;
    }

    const float x = Vector3::Dot(d, right);
    const float y = Vector3::Dot(d, up);
    const float z = Vector3::Dot(d, forward);
    const float step = stepDegrees * Pi / 180.0f;
    const float horizontal = std::sqrt(x * x + z * z);
    // Heading in the horizontal plane, then elevation, each to the nearest step.
    const float heading = std::round(std::atan2(z, x) / step) * step;
    const float elevation = std::round(std::atan2(y, horizontal) / step) * step;
    const float flat = std::cos(elevation);
    const Vector3 direction = right * (std::cos(heading) * flat) + forward * (std::sin(heading) * flat) + up * std::sin(elevation);
    return from + direction * length;
}

std::vector<Vector3> OrthogonalRoute(const Vector3& from, const Vector3& to, float minimumLeg)
{
    const Vector3 d = to - from;
    // Longer horizontal axis first, then up or down, then the other horizontal axis.
    const bool xFirst = std::fabs(d.x) >= std::fabs(d.z);
    std::vector<Vector3> corners;
    Vector3 at = from;
    const auto leg = [&](const Vector3& next)
    {
        if((next - at).Length() >= minimumLeg)
        {
            corners.push_back(next);
            at = next;
        }
    };

    if(xFirst)
    {
        leg({to.x, at.y, at.z});
    }
    else
    {
        leg({at.x, at.y, to.z});
    }

    leg({at.x, to.y, at.z});
    leg(to);

    if(corners.empty() || Apart(corners.back(), to))
    {
        corners.push_back(to);
    }

    return corners;
}

Vector3 ConstrainSegment(const Vector3& from, const Vector3& to) noexcept
{
    const Vector3 d = to - from;
    const float horizontal = std::sqrt(d.x * d.x + d.z * d.z);
    return std::fabs(d.y) > horizontal ? Vector3{from.x, to.y, from.z} : Vector3{to.x, from.y, to.z};
}

std::optional<std::uint32_t> AddFill(ThreadSetData& data, FillKind kind, std::uint32_t style, std::uint32_t pathA, std::uint32_t pathB)
{
    ThreadPath* a = FindEditablePath(data, pathA);
    ThreadPath* b = kind == FillKind::Tangle ? FindEditablePath(data, pathB) : nullptr;

    if(a == nullptr || (kind == FillKind::Tangle && (b == nullptr || pathA == pathB)))
    {
        return std::nullopt;
    }

    ThreadFill fill;
    fill.id = data.nextId++;
    fill.kind = kind;
    fill.style = style < data.styles.size() ? style : 0;
    fill.pathA = pathA;
    fill.pathB = kind == FillKind::Tangle ? pathB : 0;
    fill.seed = fill.id;

    switch(kind)
    {
    case FillKind::Bundle:
        fill.count = 8;
        fill.bandWidth = 0.3f;
        fill.slackMin = 0.0f;
        fill.slackMax = 0.03f;
        break;
    case FillKind::Tangle:
        fill.count = 20;
        break;
    case FillKind::Run:
        fill.count = 40;
        fill.supportMix = {{SupportType::CeilingHanger, 1.0f}};
        break;
    }

    a->guide = true;

    if(b != nullptr)
    {
        b->guide = true;
    }

    data.fills.push_back(std::move(fill));
    return data.fills.back().id;
}

ThreadFill* FindFill(ThreadSetData& data, std::uint32_t fillId) noexcept
{
    const auto found = std::find_if(data.fills.begin(), data.fills.end(), [fillId](const ThreadFill& fill) { return fill.id == fillId; });
    return found == data.fills.end() ? nullptr : &*found;
}

bool RemoveFill(ThreadSetData& data, std::uint32_t fillId)
{
    const auto found = std::find_if(data.fills.begin(), data.fills.end(), [fillId](const ThreadFill& fill) { return fill.id == fillId; });

    if(found == data.fills.end())
    {
        return false;
    }

    data.fills.erase(found);

    for(Tie& tie : data.ties)
    {
        std::erase_if(tie.members, [fillId](const ThreadRef& ref) { return ref.fromFill && ref.id == fillId; });
    }

    std::erase_if(data.ties, [](const Tie& tie) { return tie.members.empty(); });
    return true;
}

bool RerollFill(ThreadSetData& data, std::uint32_t fillId)
{
    ThreadFill* fill = FindFill(data, fillId);

    if(fill == nullptr)
    {
        return false;
    }

    // A splitmix step: well spread, never repeats a recent seed.
    std::uint64_t z = fill->seed + 0x9E3779B97F4A7C15ull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    fill->seed = (z ^ (z >> 31)) | 1u;
    return true;
}

bool FillHasTies(const ThreadSetData& data, std::uint32_t fillId) noexcept
{
    return std::any_of(data.ties.begin(), data.ties.end(), [fillId](const Tie& tie)
    {
        return std::any_of(tie.members.begin(), tie.members.end(), [fillId](const ThreadRef& ref) { return ref.fromFill && ref.id == fillId; });
    });
}

std::vector<std::uint32_t> BakeFill(ThreadSetData& data, std::uint32_t fillId)
{
    const ThreadFill* fill = FindFill(data, fillId);

    if(fill == nullptr || fill->kind == FillKind::Run)
    {
        return {};
    }

    // Generate without the ties, so each thread is whole; the ties are re-pointed at the new paths afterwards.
    ThreadSetData untied = data;
    untied.ties.clear();
    const std::vector<GeneratedThread> threads = GenerateThreads(untied);
    const std::uint32_t style = fill->style;
    std::vector<std::uint32_t> created;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> indexToPath;

    for(const GeneratedThread& thread : threads)
    {
        if(thread.kind != GeneratedKind::FillThread || thread.ref.id != fillId || thread.smooth.size() < 2)
        {
            continue;
        }

        // Anchors at the pinned points (and both ends), spans as hanging lengths between them.
        std::vector<std::size_t> stops;

        for(std::size_t index = 0; index < thread.smooth.size(); ++index)
        {
            const bool pinned = index < thread.pinned.size() && thread.pinned[index] != 0;

            if(index == 0 || index + 1 == thread.smooth.size() || pinned)
            {
                if(stops.empty() || Apart(thread.smooth[stops.back()], thread.smooth[index]))
                {
                    stops.push_back(index);
                }
            }
        }

        if(stops.size() < 2)
        {
            continue;
        }

        ThreadPath path;
        path.id = data.nextId++;
        path.style = style;
        path.radius = thread.radius;
        path.material = thread.material;
        path.seed = path.id;

        for(std::size_t stop = 0; stop < stops.size(); ++stop)
        {
            path.anchors.push_back({thread.smooth[stops[stop]], {}});

            if(stop + 1 < stops.size())
            {
                const std::span<const Vector3> piece(thread.smooth.data() + stops[stop], stops[stop + 1] - stops[stop] + 1);
                const float chord = (thread.smooth[stops[stop + 1]] - thread.smooth[stops[stop]]).Length();
                const float slack = chord > 1e-5f ? (std::max)(PolylineLength(piece) / chord - 1.0f, 0.0f) : 0.0f;
                Span span;
                span.mode = thread.rigid || slack < 1e-4f ? SpanMode::Taut : SpanMode::Hanging;
                span.slack = span.mode == SpanMode::Taut ? 0.0f : slack;
                path.spans.push_back(span);
            }
        }

        indexToPath.emplace_back(thread.ref.index, path.id);
        created.push_back(path.id);
        data.paths.push_back(std::move(path));
    }

    for(Tie& tie : data.ties)
    {
        for(ThreadRef& ref : tie.members)
        {
            if(!ref.fromFill || ref.id != fillId)
            {
                continue;
            }

            const auto found = std::find_if(indexToPath.begin(), indexToPath.end(), [&](const auto& entry) { return entry.first == ref.index; });

            if(found != indexToPath.end())
            {
                ref = ThreadRef{false, found->second, 0};
            }
        }
    }

    // RemoveFill drops the memberships still pointing at the fill (threads the fill no longer had).
    RemoveFill(data, fillId);
    return created;
}

namespace
{
std::vector<SupportEdit>* SupportEditsOf(ThreadSetData& data, std::uint32_t fillId)
{
    ThreadFill* fill = FindFill(data, fillId);
    return fill != nullptr && fill->kind == FillKind::Run ? &fill->supportEdits : nullptr;
}

// The type of the support at `along` as the generator places it (CeilingHanger when none is there).
SupportType SupportTypeAt(const ThreadSetData& data, const ThreadFill& fill, float along)
{
    for(const RunSupport& support : RunSupports(data, fill))
    {
        if(std::fabs(support.along - along) < SupportEditReach && support.type != SupportType::Free)
        {
            return support.type;
        }
    }

    return SupportType::CeilingHanger;
}
} // namespace

bool MoveSupport(ThreadSetData& data, std::uint32_t fillId, float along, const Vector3& position)
{
    const ThreadFill* fill = FindFill(data, fillId);
    std::vector<SupportEdit>* edits = SupportEditsOf(data, fillId);

    if(edits == nullptr || !std::isfinite(along) || !std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
    {
        return false;
    }

    const SupportType type = SupportTypeAt(data, *fill, along);
    // The moved support keeps its place along the route, so it still replaces the generated one there after a reroll.
    std::erase_if(*edits, [along](const SupportEdit& edit) { return std::fabs(edit.along - along) < 1e-4f; });
    edits->push_back({along, false, position, type});
    return true;
}

bool RemoveSupport(ThreadSetData& data, std::uint32_t fillId, float along)
{
    std::vector<SupportEdit>* edits = SupportEditsOf(data, fillId);

    if(edits == nullptr || !std::isfinite(along))
    {
        return false;
    }

    // A hand-placed or moved support at this place goes, and a removal edit keeps the generated one there away (a stray removal
    // with nothing generated nearby is harmless).
    std::erase_if(*edits, [along](const SupportEdit& edit) { return std::fabs(edit.along - along) < 1e-4f; });
    edits->push_back({along, true, {}, SupportType::CeilingHanger});
    return true;
}

bool AddSupport(ThreadSetData& data, std::uint32_t fillId, float along, const Vector3& position, SupportType type)
{
    std::vector<SupportEdit>* edits = SupportEditsOf(data, fillId);

    if(edits == nullptr || !std::isfinite(along) || type == SupportType::Free)
    {
        return false;
    }

    edits->push_back({along, false, position, type});
    return true;
}

std::optional<std::uint32_t> TieThreads(ThreadSetData& data, std::span<const ThreadRef> members)
{
    const std::vector<GeneratedThread> threads = GenerateThreads(data);
    std::vector<const GeneratedThread*> found;
    std::vector<ThreadRef> refs;

    for(const ThreadRef& ref : members)
    {
        if(std::find(refs.begin(), refs.end(), ref) != refs.end())
        {
            continue;
        }

        const auto match = std::find_if(threads.begin(), threads.end(), [&](const GeneratedThread& thread)
        {
            return thread.kind == (ref.fromFill ? GeneratedKind::FillThread : GeneratedKind::Path) && thread.ref.id == ref.id &&
                (!ref.fromFill || thread.ref.index == ref.index) && thread.smooth.size() >= 2;
        });

        if(match != threads.end())
        {
            found.push_back(&*match);
            refs.push_back(ref);
        }
    }

    if(found.size() < 2)
    {
        return std::nullopt;
    }

    Vector3 centre{0.0f, 0.0f, 0.0f};

    for(const GeneratedThread* thread : found)
    {
        centre = centre + thread->smooth[thread->smooth.size() / 2];
    }

    centre = centre * (1.0f / static_cast<float>(found.size()));

    for(int iteration = 0; iteration < 8; ++iteration)
    {
        Vector3 sum{0.0f, 0.0f, 0.0f};

        for(const GeneratedThread* thread : found)
        {
            float best = (std::numeric_limits<float>::max)();
            Vector3 nearest = thread->smooth.front();

            for(std::size_t index = 0; index + 1 < thread->smooth.size(); ++index)
            {
                const Vector3 a = thread->smooth[index];
                const Vector3 d = thread->smooth[index + 1] - a;
                const float lengthSquared = Vector3::Dot(d, d);
                const float t = lengthSquared > 1e-12f ? std::clamp(Vector3::Dot(centre - a, d) / lengthSquared, 0.0f, 1.0f) : 0.0f;
                const Vector3 point = a + d * t;
                const float distance = (point - centre).Length();

                if(distance < best)
                {
                    best = distance;
                    nearest = point;
                }
            }

            sum = sum + nearest;
        }

        centre = sum * (1.0f / static_cast<float>(found.size()));
    }

    Tie tie;
    tie.id = data.nextId++;
    tie.position = centre;
    tie.members = std::move(refs);
    data.ties.push_back(std::move(tie));
    return data.ties.back().id;
}

bool RemoveTie(ThreadSetData& data, std::uint32_t tieId)
{
    return std::erase_if(data.ties, [tieId](const Tie& tie) { return tie.id == tieId; }) > 0;
}

bool MoveTie(ThreadSetData& data, std::uint32_t tieId, const Vector3& position)
{
    const auto found = std::find_if(data.ties.begin(), data.ties.end(), [tieId](const Tie& tie) { return tie.id == tieId; });

    if(found == data.ties.end() || !std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
    {
        return false;
    }

    found->position = position;
    return true;
}
} // namespace Threads
