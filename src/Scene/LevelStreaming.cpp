#include "Scene/LevelStreaming.h"

#include "Math/Matrix4.h"
#include "assets/AssetID.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <unordered_set>

const char* ValidateWorldStreamingSettings(const WorldStreamingSettings& settings)
{
    std::unordered_set<std::string_view> named;

    for(const std::string& level : settings.startLevels)
    {
        if(!AssetID::Parse(level))
        {
            return "A World's start levels must be asset IDs.";
        }

        if(!named.insert(level).second)
        {
            return "A World's start levels can name a level only once.";
        }
    }

    return nullptr;
}

const char* ValidateLevelStreamingSettings(const LevelStreamingSettings& settings) noexcept
{
    const auto distance = [](float value) { return std::isfinite(value) && value >= 0.0f; };

    if(!distance(settings.loadDistance) || !distance(settings.unloadDistance) || !distance(settings.activationDistance) ||
        !distance(settings.deactivationDistance) || !distance(settings.proxyDistance))
    {
        return "Streaming distances must be finite and not negative.";
    }

    if(!distance(settings.environmentBlendSeconds) || settings.environmentBlendSeconds > 3600.0f)
    {
        return "A level's environment blend must last from 0 to 3600 seconds.";
    }

    if(settings.unloadDistance < settings.loadDistance || settings.deactivationDistance < settings.activationDistance)
    {
        return "A level's unload and deactivation distances cannot be smaller than its load and activation distances.";
    }

    for(const LevelBounds& box : settings.bounds)
    {
        const auto axis = [](float minimum, float maximum)
        {
            return std::isfinite(minimum) && std::isfinite(maximum) && minimum <= maximum;
        };

        if(!axis(box.minimum.x, box.maximum.x) || !axis(box.minimum.y, box.maximum.y) || !axis(box.minimum.z, box.maximum.z))
        {
            return "Level bounds must be finite boxes whose minimum is not above their maximum.";
        }
    }

    return nullptr;
}

namespace LevelStreaming
{
namespace
{
bool IsInFlight(LevelState state) noexcept
{
    return state == LevelState::Loading || state == LevelState::Committing;
}

bool IsRevealed(LevelState state) noexcept
{
    return state == LevelState::Revealed || state == LevelState::Active;
}

PlacementTranslation Ahead(const Source& source) noexcept
{
    return {source.position.x + static_cast<double>(source.velocity.x) * source.predictSeconds,
        source.position.y + static_cast<double>(source.velocity.y) * source.predictSeconds,
        source.position.z + static_cast<double>(source.velocity.z) * source.predictSeconds};
}
}

void Controller::SetLimits(const Limits& limits)
{
    m_limits = limits;
}

void Controller::PlaceLevel(std::size_t index)
{
    const Matrix4 rotation = Matrix4::Rotation(m_levels[index].rotation);
    m_axes[index] = {{rotation[0][0], rotation[1][0], rotation[2][0]}, {rotation[0][1], rotation[1][1], rotation[2][1]},
        {rotation[0][2], rotation[1][2], rotation[2][2]}};
    const LevelStreamingSettings& settings = m_levels[index].settings;
    SetClaim(index, ClaimKind::AlwaysLoaded, settings.alwaysLoaded ? LevelState::Revealed : LevelState::Unloaded, "World");
    SetClaim(index, ClaimKind::AlwaysActive, settings.alwaysActive ? LevelState::Active : LevelState::Unloaded, "World");
}

namespace
{
std::uint64_t CellKey(std::int64_t x, std::int64_t z) noexcept
{
    return static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32 | static_cast<std::uint32_t>(z);
}

float Reach(const LevelStreamingSettings& settings) noexcept
{
    return (std::max)(settings.unloadDistance, settings.deactivationDistance);
}
}

bool Controller::EachCell(std::size_t index, const std::function<void(std::uint64_t)>& visit) const
{
    const Level& level = m_levels[index];
    const Axes& axes = m_axes[index];

    for(const LevelBounds& box : level.settings.bounds)
    {
        const Vector3 center = (box.minimum + box.maximum) * 0.5f;
        const Vector3 half = (box.maximum - box.minimum) * 0.5f;
        const float reach = Reach(level.settings);
        // The rotated box's extent on each ground axis.
        const double x = level.position.x + axes.x.x * center.x + axes.y.x * center.y + axes.z.x * center.z;
        const double z = level.position.z + axes.x.z * center.x + axes.y.z * center.y + axes.z.z * center.z;
        const double halfX = std::abs(axes.x.x) * half.x + std::abs(axes.y.x) * half.y + std::abs(axes.z.x) * half.z + reach;
        const double halfZ = std::abs(axes.x.z) * half.x + std::abs(axes.y.z) * half.y + std::abs(axes.z.z) * half.z + reach;
        const double firstX = std::floor((x - halfX) / m_grid.cell);
        const double lastX = std::floor((x + halfX) / m_grid.cell);
        const double firstZ = std::floor((z - halfZ) / m_grid.cell);
        const double lastZ = std::floor((z + halfZ) / m_grid.cell);

        if(!((lastX - firstX + 1.0) * (lastZ - firstZ + 1.0) <= static_cast<double>(Grid::MostCells)))
        {
            return false;
        }

        for(double cellX = firstX; cellX <= lastX; ++cellX)
        {
            for(double cellZ = firstZ; cellZ <= lastZ; ++cellZ)
            {
                visit(CellKey(static_cast<std::int64_t>(cellX), static_cast<std::int64_t>(cellZ)));
            }
        }
    }

    return true;
}

void Controller::AddToGrid(std::size_t index)
{
    const auto entry = static_cast<std::uint32_t>(index);

    // Every box is counted before any is added, so a level is in the grid whole or not at all.
    if(!EachCell(index, [](std::uint64_t) {}))
    {
        m_grid.wide.push_back(entry);
        return;
    }

    m_grid.reach = (std::max)(m_grid.reach, Reach(m_levels[index].settings));
    EachCell(index, [&](std::uint64_t key)
    {
        std::vector<std::uint32_t>& cell = m_grid.cells[key];

        if(cell.empty() || cell.back() != entry)
        {
            cell.push_back(entry);
        }
    });
}

void Controller::RemoveFromGrid(std::size_t index)
{
    const auto entry = static_cast<std::uint32_t>(index);

    if(std::erase(m_grid.wide, entry) != 0)
    {
        return;
    }

    EachCell(index, [&](std::uint64_t key)
    {
        if(const auto cell = m_grid.cells.find(key); cell != m_grid.cells.end())
        {
            std::erase(cell->second, entry);
        }
    });
}

void Controller::FindNear(std::span<const Source> sources, std::set<std::size_t>& near) const
{
    const auto look = [&](const PlacementTranslation& point, double margin)
    {
        const double firstX = std::floor((point.x - margin) / m_grid.cell);
        const double lastX = std::floor((point.x + margin) / m_grid.cell);
        const double firstZ = std::floor((point.z - margin) / m_grid.cell);
        const double lastZ = std::floor((point.z + margin) / m_grid.cell);

        // Wider than the grid itself: everything in it.
        if(!((lastX - firstX + 1.0) * (lastZ - firstZ + 1.0) <= static_cast<double>(m_grid.cells.size())))
        {
            for(const auto& [key, levels] : m_grid.cells)
            {
                near.insert(levels.begin(), levels.end());
            }

            return;
        }

        for(double x = firstX; x <= lastX; ++x)
        {
            for(double z = firstZ; z <= lastZ; ++z)
            {
                const auto cell = m_grid.cells.find(CellKey(static_cast<std::int64_t>(x), static_cast<std::int64_t>(z)));

                if(cell != m_grid.cells.end())
                {
                    near.insert(cell->second.begin(), cell->second.end());
                }
            }
        }
    };

    for(const Source& source : sources)
    {
        // The boxes are already widened by the levels' own distances; a source that multiplies them looks further.
        const double margin = (std::max)(source.distanceScale - 1.0f, 0.0f) * m_grid.reach;
        look(source.position, margin);
        look(Ahead(source), margin);
    }

    if(!sources.empty())
    {
        near.insert(m_grid.wide.begin(), m_grid.wide.end());
    }
}

std::optional<std::size_t> Controller::FindLevel(std::string_view id) const
{
    const auto found = m_byID.find(std::string(id));
    return found == m_byID.end() ? std::nullopt : std::optional(found->second);
}

void Controller::UpdateLevel(std::size_t index, Level level)
{
    if(index < m_levels.size() && m_levels[index].id == level.id)
    {
        RemoveFromGrid(index);
        m_levels[index] = std::move(level);
        PlaceLevel(index);
        AddToGrid(index);
    }
}

void Controller::SetLevels(std::vector<Level> levels)
{
    std::unordered_map<std::string, Tracking> known;

    for(std::size_t index = 0; index < m_levels.size(); ++index)
    {
        known.emplace(m_levels[index].id, std::move(m_tracking[index]));
    }

    m_levels = std::move(levels);
    m_tracking.assign(m_levels.size(), {});
    m_needs.assign(m_levels.size(), {});
    m_reports.assign(m_levels.size(), {});
    m_stalls.clear();
    m_axes.assign(m_levels.size(), {});
    m_byID.clear();
    m_watched.clear();
    m_grid = {};
    // A cell about as wide as a typical level with its distances, so a level touches few cells and a point finds few levels.
    std::vector<float> widths;

    for(const Level& level : m_levels)
    {
        for(const LevelBounds& box : level.settings.bounds)
        {
            widths.push_back((std::max)(box.maximum.x - box.minimum.x, box.maximum.z - box.minimum.z) + 2.0f * Reach(level.settings));
        }
    }

    if(!widths.empty())
    {
        const auto middle = widths.begin() + static_cast<std::ptrdiff_t>(widths.size() / 2);
        std::nth_element(widths.begin(), middle, widths.end());
        m_grid.cell = (std::max)(static_cast<double>(*middle), 1.0);
    }

    for(std::size_t index = 0; index < m_levels.size(); ++index)
    {
        if(const auto found = known.find(m_levels[index].id); found != known.end())
        {
            m_tracking[index] = std::move(found->second);
        }

        m_byID.emplace(m_levels[index].id, index);
        PlaceLevel(index);
        AddToGrid(index);

        if(m_tracking[index].state != LevelState::Unloaded || !m_tracking[index].claims.empty())
        {
            m_watched.insert(index);
        }
    }
}

float Controller::DistanceTo(std::size_t level, const PlacementTranslation& point) const
{
    const Level& target = m_levels[level];
    const Axes& axes = m_axes[level];
    // Subtracted in double, so a level far from the origin keeps its precision.
    const Vector3 offset(static_cast<float>(point.x - target.position.x), static_cast<float>(point.y - target.position.y),
        static_cast<float>(point.z - target.position.z));
    const Vector3 local(Vector3::Dot(axes.x, offset), Vector3::Dot(axes.y, offset), Vector3::Dot(axes.z, offset));
    const auto outside = [](float value, float minimum, float maximum)
    {
        return (std::max)({minimum - value, value - maximum, 0.0f});
    };
    float nearest = std::numeric_limits<float>::infinity();

    for(const LevelBounds& box : target.settings.bounds)
    {
        const Vector3 gap(outside(local.x, box.minimum.x, box.maximum.x), outside(local.y, box.minimum.y, box.maximum.y),
            outside(local.z, box.minimum.z, box.maximum.z));
        nearest = (std::min)(nearest, gap.Length());
    }

    return nearest;
}

ClaimHandle Controller::AddClaim(std::size_t level, ClaimKind kind, LevelState wanted, std::string_view owner)
{
    if(level >= m_levels.size() || wanted == LevelState::Unloaded)
    {
        return 0;
    }

    Tracking& tracking = m_tracking[level];
    tracking.claims.push_back({m_nextHandle, {std::string(owner), kind, wanted}});
    m_watched.insert(level);
    ForgetFailures(tracking);
    return m_nextHandle++;
}

bool Controller::ReleaseClaim(ClaimHandle handle)
{
    for(const std::size_t level : m_watched)
    {
        if(handle != 0 && std::erase_if(m_tracking[level].claims, [&](const OwnedClaim& claim) { return claim.handle == handle; }) != 0)
        {
            return true;
        }
    }

    return false;
}

void Controller::SetClaim(std::size_t level, ClaimKind kind, LevelState wanted, std::string_view owner)
{
    if(level >= m_levels.size())
    {
        return;
    }

    std::vector<OwnedClaim>& claims = m_tracking[level].claims;
    const auto found = std::find_if(claims.begin(), claims.end(), [&](const OwnedClaim& claim)
    {
        return claim.handle == 0 && claim.claim.kind == kind && claim.claim.owner == owner;
    });

    if(found == claims.end())
    {
        if(wanted != LevelState::Unloaded)
        {
            claims.push_back({0, {std::string(owner), kind, wanted}});
            m_watched.insert(level);
            ForgetFailures(m_tracking[level]);
        }
    }
    else if(wanted == LevelState::Unloaded)
    {
        claims.erase(found);
    }
    else
    {
        found->claim.wanted = wanted;
    }
}

std::vector<LevelClaim> Controller::ClaimsOn(std::size_t level) const
{
    std::vector<LevelClaim> claims;

    if(level < m_tracking.size())
    {
        for(const OwnedClaim& claim : m_tracking[level].claims)
        {
            claims.push_back(claim.claim);
        }
    }

    return claims;
}

LevelState Controller::WantedState(std::size_t level) const
{
    LevelState wanted = LevelState::Unloaded;

    for(const OwnedClaim& claim : m_tracking[level].claims)
    {
        wanted = (std::max)(wanted, claim.claim.wanted);
    }

    return wanted;
}

int Controller::Urgency(std::size_t level) const
{
    int urgency = m_needs[level].prefetch ? 3 : 2;

    for(const OwnedClaim& claim : m_tracking[level].claims)
    {
        if(claim.claim.kind == ClaimKind::Blocking)
        {
            return 0;
        }

        if(claim.claim.kind != ClaimKind::Spatial)
        {
            urgency = 1;
        }
    }

    return urgency;
}

void Controller::ForgetFailures(Tracking& tracking)
{
    tracking.failures = 0;
    tracking.retryAt = 0.0;
    tracking.error.clear();
}

void Controller::SetState(std::size_t level, LevelState state, double seconds)
{
    if(level >= m_tracking.size() || m_tracking[level].state == state)
    {
        return;
    }

    Tracking& tracking = m_tracking[level];

    if(IsRevealed(state) && !IsRevealed(tracking.state))
    {
        tracking.revealedAt = seconds;
        ForgetFailures(tracking);
    }

    tracking.state = state;
    m_watched.insert(level);
}

void Controller::UpdateSourceClaims(std::size_t index, double seconds, std::span<const Source> sources)
{
    {
        const LevelStreamingSettings& settings = m_levels[index].settings;
        Tracking& tracking = m_tracking[index];
        Need& need = m_needs[index];
        need = {};
        const bool tooFresh = IsRevealed(tracking.state) && seconds < tracking.revealedAt + m_limits.minimumRevealedSeconds;

        // A source that is gone drops its claims.
        std::erase_if(tracking.claims, [&](const OwnedClaim& claim)
        {
            return claim.claim.kind == ClaimKind::Spatial && std::none_of(sources.begin(), sources.end(),
                [&](const Source& source) { return source.id == claim.claim.owner; });
        });

        for(const Source& source : sources)
        {
            const float here = DistanceTo(index, source.position);

            if(!std::isfinite(here) || !m_levels[index].byDistance)
            {
                std::erase_if(tracking.claims, [&](const OwnedClaim& claim)
                {
                    return claim.claim.kind == ClaimKind::Spatial && claim.claim.owner == source.id;
                });
                continue;
            }

            const float ahead = DistanceTo(index, Ahead(source));
            const float nearest = (std::min)(here, ahead);
            LevelState held = LevelState::Unloaded;

            for(const OwnedClaim& claim : tracking.claims)
            {
                if(claim.claim.kind == ClaimKind::Spatial && claim.claim.owner == source.id)
                {
                    held = claim.claim.wanted;
                }
            }

            const float scale = source.distanceScale;
            LevelState wanted = LevelState::Unloaded;

            if(here <= (held == LevelState::Active ? settings.deactivationDistance : settings.activationDistance) * scale)
            {
                wanted = LevelState::Active;
            }
            else if(nearest <= (held != LevelState::Unloaded ? settings.unloadDistance : settings.loadDistance) * scale ||
                (held != LevelState::Unloaded && tooFresh))
            {
                wanted = LevelState::Revealed;
            }

            wanted = (std::min)(wanted, source.wanted);
            SetClaim(index, ClaimKind::Spatial, wanted, source.id);

            if(need.distance < 0.0f || nearest < need.distance)
            {
                need.distance = nearest;
            }

            if(wanted != LevelState::Unloaded)
            {
                need.sourcePriority = (std::max)(need.sourcePriority, source.priority);
                need.prefetch = need.prefetch && here > settings.unloadDistance * scale;
            }
        }
    }
}

std::vector<Decision> Controller::Update(double seconds, std::span<const Source> sources, std::span<const LevelState> states,
    const std::function<bool(std::size_t)>& fits)
{
    if(states.size() != m_levels.size())
    {
        m_stalls.clear();
        return {};
    }

    for(std::size_t index = 0; index < states.size(); ++index)
    {
        SetState(index, states[index], seconds);
    }

    return Update(seconds, sources, fits);
}

std::vector<Decision> Controller::Update(double seconds, std::span<const Source> sources,
    const std::function<bool(std::size_t)>& fits)
{
    std::vector<Decision> decisions;
    m_stalls.clear();
    FindNear(sources, m_watched);
    std::vector<std::size_t> loads;
    std::vector<std::size_t> unloads;
    int loading = 0;

    for(auto watched = m_watched.begin(); watched != m_watched.end();)
    {
        const std::size_t index = *watched;
        UpdateSourceClaims(index, seconds, sources);
        Tracking& tracking = m_tracking[index];
        const LevelState state = tracking.state;
        const LevelState wanted = WantedState(index);
        LevelReport& report = m_reports[index];
        report = {wanted, m_needs[index].distance, wanted != LevelState::Unloaded && Urgency(index) == 3, false, tracking.failures,
            tracking.error};
        loading += state == LevelState::Loading ? 1 : 0;

        if(wanted != LevelState::Unloaded)
        {
            tracking.unwantedSince = -1.0;

            if(state == LevelState::Unloaded && tracking.failures < m_limits.attempts && seconds >= tracking.retryAt)
            {
                loads.push_back(index);
            }
            else if(state == LevelState::Revealed && wanted == LevelState::Active)
            {
                decisions.push_back({Action::Activate, index});
            }
            else if(state == LevelState::Active && wanted != LevelState::Active)
            {
                decisions.push_back({Action::Deactivate, index});
            }
        }
        else
        {
            ForgetFailures(tracking);
            tracking.unwantedSince = tracking.unwantedSince < 0.0 ? seconds : tracking.unwantedSince;

            if(IsInFlight(state))
            {
                decisions.push_back({Action::Cancel, index});
                loading -= state == LevelState::Loading ? 1 : 0;
            }
            else if(state == LevelState::Resident || IsRevealed(state))
            {
                unloads.push_back(index);
            }
        }

        // Stalls: the source is inside the level and cannot use it yet.
        bool inside = false;

        for(const Source& source : sources)
        {
            inside = inside || (source.reportsStalls && source.wanted == LevelState::Active && DistanceTo(index, source.position) <= 0.0f);
        }

        const bool stalled = inside && state != LevelState::Active;

        if(stalled && !tracking.stalled)
        {
            m_stalls.push_back(index);
        }

        tracking.stalled = stalled;
        // Unloaded and unclaimed: the grid finds it again when a source comes near.
        watched = state == LevelState::Unloaded && tracking.claims.empty() ? m_watched.erase(watched) : std::next(watched);
    }

    std::stable_sort(loads.begin(), loads.end(), [&](std::size_t left, std::size_t right)
    {
        const int leftUrgency = Urgency(left);
        const int rightUrgency = Urgency(right);

        if(leftUrgency != rightUrgency)
        {
            return leftUrgency < rightUrgency;
        }

        // Nearest first; levels no source is near come last.
        const auto distance = [&](std::size_t index)
        {
            return m_needs[index].distance < 0.0f ? std::numeric_limits<float>::infinity() : m_needs[index].distance;
        };

        if(distance(left) != distance(right))
        {
            return distance(left) < distance(right);
        }

        const int leftPriority = m_levels[left].settings.priority + m_needs[left].sourcePriority;
        const int rightPriority = m_levels[right].settings.priority + m_needs[right].sourcePriority;
        return leftPriority > rightPriority;
    });

    const bool hadLoads = !loads.empty();
    bool starved = false;

    for(const std::size_t index : loads)
    {
        if(loading >= m_limits.loading)
        {
            break;
        }

        // The most urgent level that does not fit holds back the ones behind it; smaller ones must not take its room.
        if(Urgency(index) != 0 && fits && !fits(index))
        {
            m_reports[index].waitsForMemory = true;
            starved = true;
            break;
        }

        decisions.push_back({Action::Load, index});
        ++loading;
    }

    // The furthest level goes first. Unloads wait for loads unless those need the memory.
    std::stable_sort(unloads.begin(), unloads.end(), [&](std::size_t left, std::size_t right)
    {
        return m_needs[left].distance > m_needs[right].distance;
    });

    for(const std::size_t index : unloads)
    {
        if((!hadLoads && loading == 0) || starved || seconds >= m_tracking[index].unwantedSince + m_limits.unloadWaitSeconds)
        {
            decisions.push_back({Action::Unload, index});
        }
    }

    return decisions;
}

void Controller::ReportFailure(std::size_t level, double seconds, std::string_view error)
{
    if(level < m_tracking.size())
    {
        Tracking& tracking = m_tracking[level];
        ++tracking.failures;
        tracking.retryAt = seconds + m_limits.retrySeconds;
        tracking.error = error;
    }
}
}
