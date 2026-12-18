#include "Weather/WeatherField.h"

#include <cstdlib>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace Weather
{
    namespace
    {
        constexpr double Pi = 3.14159265358979323846;

        float LerpFloat(float from, float to, float t)
        {
            return from + (to - from) * t;
        }

        float SmoothStep(float edge0, float edge1, float value)
        {
            const float t = std::clamp((value - edge0) / (edge1 - edge0), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        }

        SlotSample LerpSlot(const SlotSample& from, const SlotSample& to, float t)
        {
            SlotSample result;

            // A column without cloud has no meaningful base or depth: take the other's, so the edge of a cloud region keeps its heights
            // while only the cover fades.
            if(from.cover <= 0.0f && to.cover > 0.0f)
            {
                result.baseKm = to.baseKm;
                result.depthKm = to.depthKm;
            }
            else if(to.cover <= 0.0f && from.cover > 0.0f)
            {
                result.baseKm = from.baseKm;
                result.depthKm = from.depthKm;
            }
            else
            {
                result.baseKm = LerpFloat(from.baseKm, to.baseKm, t);
                result.depthKm = LerpFloat(from.depthKm, to.depthKm, t);
            }

            result.cover = LerpFloat(from.cover, to.cover, t);
            result.instability = LerpFloat(from.instability, to.instability, t);
            result.precipitationMmPerHour = LerpFloat(from.precipitationMmPerHour, to.precipitationMmPerHour, t);
            result.windX = LerpFloat(from.windX, to.windX, t);
            result.windZ = LerpFloat(from.windZ, to.windZ, t);
            result.shear = LerpFloat(from.shear, to.shear, t);
            result.anvil = LerpFloat(from.anvil, to.anvil, t);
            result.densityScale = LerpFloat(from.densityScale, to.densityScale, t);
            result.genus = t < 0.5f ? from.genus : to.genus;
            return result;
        }

        GroundSample LerpGround(const GroundSample& from, const GroundSample& to, float t)
        {
            GroundSample result;
            result.rainMmPerHour = LerpFloat(from.rainMmPerHour, to.rainMmPerHour, t);
            result.snowMmPerHour = LerpFloat(from.snowMmPerHour, to.snowMmPerHour, t);
            result.wetness = LerpFloat(from.wetness, to.wetness, t);
            result.snowCover = LerpFloat(from.snowCover, to.snowCover, t);
            result.windX = LerpFloat(from.windX, to.windX, t);
            result.windZ = LerpFloat(from.windZ, to.windZ, t);
            result.temperatureK = LerpFloat(from.temperatureK, to.temperatureK, t);
            result.relativeHumidity = LerpFloat(from.relativeHumidity, to.relativeHumidity, t);
            result.pressurePa = LerpFloat(from.pressurePa, to.pressurePa, t);
            result.fogExtinctionPerMeter = LerpFloat(from.fogExtinctionPerMeter, to.fogExtinctionPerMeter, t);
            result.boundaryLayerHeightMeters = LerpFloat(from.boundaryLayerHeightMeters, to.boundaryLayerHeightMeters, t);
            result.lightning = LerpFloat(from.lightning, to.lightning, t);
            result.capeJoulesPerKilogram = LerpFloat(from.capeJoulesPerKilogram, to.capeJoulesPerKilogram, t);
            result.totalCover = LerpFloat(from.totalCover, to.totalCover, t);
            result.gustMetersPerSecond = LerpFloat(from.gustMetersPerSecond, to.gustMetersPerSecond, t);
            return result;
        }

        // The weight of a grid at a world position: 1 inside, falling to 0 across its outer `edgeTexels` texels.
        float GridWeight(const Grid& grid, double xKm, double zKm, double edgeTexels)
        {
            if(grid.Empty())
            {
                return 0.0f;
            }

            const double u = (xKm - grid.originXKm) / grid.cellKm;
            const double v = (zKm - grid.originZKm) / grid.cellKm;
            const double inset = (std::min)({u, v, double(grid.width) - u, double(grid.height) - v});
            return SmoothStep(0.0f, 1.0f, float(inset / edgeTexels));
        }

        // Bilinear between texel centres (clamped to the grid).
        void SampleGrid(const Grid& grid, double xKm, double zKm, Sample& sample)
        {
            const double u = std::clamp((xKm - grid.originXKm) / grid.cellKm - 0.5, 0.0, double(grid.width - 1));
            const double v = std::clamp((zKm - grid.originZKm) / grid.cellKm - 0.5, 0.0, double(grid.height - 1));
            const int i0 = (std::min)(int(u), grid.width - 1);
            const int j0 = (std::min)(int(v), grid.height - 1);
            const int i1 = (std::min)(i0 + 1, grid.width - 1);
            const int j1 = (std::min)(j0 + 1, grid.height - 1);
            const float fu = float(u - double(i0));
            const float fv = float(v - double(j0));

            for(std::size_t slot = 0; slot < SlotCount; ++slot)
            {
                const SlotSample bottom = LerpSlot(grid.SlotAt(slot, i0, j0), grid.SlotAt(slot, i1, j0), fu);
                const SlotSample top = LerpSlot(grid.SlotAt(slot, i0, j1), grid.SlotAt(slot, i1, j1), fu);
                sample.slots[slot] = LerpSlot(bottom, top, fv);
            }

            const GroundSample bottom = LerpGround(grid.ground[grid.ColumnIndex(i0, j0)], grid.ground[grid.ColumnIndex(i1, j0)], fu);
            const GroundSample top = LerpGround(grid.ground[grid.ColumnIndex(i0, j1)], grid.ground[grid.ColumnIndex(i1, j1)], fu);
            sample.ground = LerpGround(bottom, top, fv);
        }

        // Which of a stack's layers go to which slot: each to its type's slot, a repeat to the first free slot (S5-S8).
        std::array<int, SlotCount> AssignStackSlots(const std::vector<CloudLayerSettings>& layers)
        {
            std::array<int, SlotCount> layerOfSlot;
            layerOfSlot.fill(-1);

            for(std::size_t index = 0; index < layers.size(); ++index)
            {
                std::size_t slot = static_cast<std::size_t>(SlotForCloudType(ResolveCloudType(layers[index])));

                if(layerOfSlot[slot] >= 0)
                {
                    slot = PrimarySlotCount;

                    while(slot < SlotCount && layerOfSlot[slot] >= 0)
                    {
                        ++slot;
                    }
                }

                if(slot < SlotCount)
                {
                    layerOfSlot[slot] = int(index);
                }
            }

            return layerOfSlot;
        }

        // Fills a grid with the state's mean columns everywhere.
        void FillUniform(Grid& grid, const State& state)
        {
            for(std::size_t slot = 0; slot < SlotCount; ++slot)
            {
                std::fill_n(grid.slots.begin() + std::ptrdiff_t(slot * std::size_t(grid.width) * std::size_t(grid.height)),
                    std::size_t(grid.width) * std::size_t(grid.height), state.meanSlots[slot]);
            }

            std::fill(grid.ground.begin(), grid.ground.end(), state.meanGround);
        }

        // Applies one Force volume to one grid (every column whose centre the volume reaches).
        void ForceGrid(Grid& grid, const WeatherVolume& volume, const std::array<SlotSample, SlotCount>& target,
            const std::array<bool, SlotCount>& targetHas)
        {
            for(int j = 0; j < grid.height; ++j)
            {
                for(int i = 0; i < grid.width; ++i)
                {
                    const double xMeters = (grid.originXKm + (double(i) + 0.5) * grid.cellKm) * 1000.0;
                    const double zMeters = (grid.originZKm + (double(j) + 0.5) * grid.cellKm) * 1000.0;
                    const float weight = VolumeWeight(volume, xMeters, zMeters);

                    if(weight <= 0.0f)
                    {
                        continue;
                    }

                    float rain = 0.0f;

                    for(std::size_t slot = 0; slot < SlotCount; ++slot)
                    {
                        SlotSample& column = grid.SlotAt(slot, i, j);
                        SlotSample goal = target[slot];

                        if(!targetHas[slot])
                        {
                            // The profile has no cloud here: the slot clears, keeping its heights.
                            goal = column;
                            goal.cover = 0.0f;
                            goal.precipitationMmPerHour = 0.0f;
                        }

                        column = LerpSlot(column, goal, weight);
                        rain += column.precipitationMmPerHour * column.cover;
                    }

                    GroundSample& ground = grid.ground[grid.ColumnIndex(i, j)];
                    ground.rainMmPerHour = rain;
                    ground.totalCover = 0.0f;

                    for(std::size_t slot = 0; slot < SlotCount; ++slot)
                    {
                        // Random overlap of the slots' covers.
                        ground.totalCover = 1.0f - (1.0f - ground.totalCover) * (1.0f - grid.SlotAt(slot, i, j).cover);
                    }
                }
            }
        }
    }

    const char* CloudGenusName(CloudGenus genus)
    {
        switch(genus)
        {
        case CloudGenus::Cumulus:
            return "Cumulus";
        case CloudGenus::CumulusCongestus:
            return "Cumulus congestus";
        case CloudGenus::Cumulonimbus:
            return "Cumulonimbus";
        case CloudGenus::Stratus:
            return "Stratus";
        case CloudGenus::Stratocumulus:
            return "Stratocumulus";
        case CloudGenus::Nimbostratus:
            return "Nimbostratus";
        case CloudGenus::Altocumulus:
            return "Altocumulus";
        case CloudGenus::Altostratus:
            return "Altostratus";
        case CloudGenus::Cirrus:
            return "Cirrus";
        case CloudGenus::Cirrocumulus:
            return "Cirrocumulus";
        case CloudGenus::Cirrostratus:
            return "Cirrostratus";
        case CloudGenus::None:
        default:
            return "None";
        }
    }

    Slot SlotForCloudType(CloudType type)
    {
        switch(type)
        {
        case CloudType::Stratus:
        case CloudType::Stratocumulus:
        case CloudType::Nimbostratus:
            return Slot::LowStratiform;
        case CloudType::Altocumulus:
        case CloudType::Altostratus:
            return Slot::Mid;
        case CloudType::Cirrus:
        case CloudType::Cirrostratus:
        case CloudType::Cirrocumulus:
            return Slot::High;
        case CloudType::Cumulus:
        case CloudType::Cumulonimbus:
        case CloudType::Automatic:
        default:
            return Slot::Convective;
        }
    }

    float CloudGenusForm(CloudGenus genus)
    {
        switch(genus)
        {
        case CloudGenus::CumulusCongestus:
        case CloudGenus::Cirrocumulus:
            return 0.5f;
        case CloudGenus::Cumulonimbus:
        case CloudGenus::Stratocumulus:
        case CloudGenus::Altostratus:
        case CloudGenus::Cirrostratus:
            return 1.0f;
        default:
            return 0.0f;
        }
    }

    void Grid::Allocate(int newWidth, int newHeight, double newOriginXKm, double newOriginZKm, double newCellKm)
    {
        width = newWidth;
        height = newHeight;
        originXKm = newOriginXKm;
        originZKm = newOriginZKm;
        cellKm = newCellKm;
        slots.assign(SlotCount * std::size_t(width) * std::size_t(height), SlotSample{});
        ground.assign(std::size_t(width) * std::size_t(height), GroundSample{});
    }

    GroundSample LerpGroundSample(const GroundSample& from, const GroundSample& to, float t)
    {
        return LerpGround(from, to, t);
    }

    SlotSample LerpSlotSample(const SlotSample& from, const SlotSample& to, float t)
    {
        return LerpSlot(from, to, t);
    }

    Sample Lerp(const Sample& from, const Sample& to, float t)
    {
        Sample result;

        for(std::size_t slot = 0; slot < SlotCount; ++slot)
        {
            result.slots[slot] = LerpSlot(from.slots[slot], to.slots[slot], t);
        }

        result.ground = LerpGround(from.ground, to.ground, t);
        return result;
    }

    Sample SampleState(const State& state, double xKm, double zKm)
    {
        Sample mean;
        mean.slots = state.meanSlots;
        mean.ground = state.meanGround;

        if(state.uniform)
        {
            return mean;
        }

        // Coarse to fine: the mean, the Regional grid over it, the Local grid over that.
        Sample result = mean;
        const float regionalWeight = GridWeight(state.regional, xKm, zKm, 2.0);

        if(regionalWeight > 0.0f)
        {
            Sample regional;
            SampleGrid(state.regional, xKm, zKm, regional);
            result = Lerp(result, regional, regionalWeight);
        }

        const float localWeight = GridWeight(state.local, xKm, zKm, 2.0);

        if(localWeight > 0.0f)
        {
            Sample local;
            SampleGrid(state.local, xKm, zKm, local);
            result = Lerp(result, local, localWeight);
        }

        return result;
    }

    Sample SampleBetween(const State& from, const State& to, double t, double xKm, double zKm)
    {
        return Lerp(SampleState(from, xKm, zKm), SampleState(to, xKm, zKm), float(std::clamp(t, 0.0, 1.0)));
    }

    SlotSample SlotFromLayer(const CloudLayerSettings& layer)
    {
        SlotSample sample;
        const CloudType type = ResolveCloudType(layer);
        sample.baseKm = layer.altitudeKm;
        sample.depthKm = layer.kind == CloudLayerKind::Layer ? 0.0f : layer.thicknessKm;
        sample.cover = layer.coverage;
        const double angle = double(layer.windDirectionDegrees) * Pi / 180.0;
        sample.windX = float(double(layer.windSpeedMetersPerSecond) * std::cos(angle));
        sample.windZ = float(double(layer.windSpeedMetersPerSecond) * std::sin(angle));

        // A pinned layer has no physics behind it: its instability, anvil and rain are the type's typical ones, so WeatherAt reports
        // rain under a pinned storm (a cumulonimbus deck rains ~8 mm/h at full cover, a deep stratus deck drizzles).
        switch(type)
        {
        case CloudType::Cumulonimbus:
            sample.genus = CloudGenus::Cumulonimbus;
            sample.instability = 0.8f;
            sample.anvil = 1.0f;
            sample.precipitationMmPerHour = 8.0f * layer.coverage;
            break;
        case CloudType::Stratus:
            sample.genus = CloudGenus::Stratus;
            sample.precipitationMmPerHour = layer.thicknessKm >= 1.5f && layer.coverage >= 0.9f ? 1.0f : 0.0f;
            break;
        case CloudType::Stratocumulus:
            sample.genus = CloudGenus::Stratocumulus;
            break;
        case CloudType::Altocumulus:
            sample.genus = CloudGenus::Altocumulus;
            sample.instability = 0.5f;
            break;
        case CloudType::Cirrus:
            sample.genus = CloudGenus::Cirrus;
            break;
        // Ten types (2026-12-16): the new genera as themselves (nimbostratus rains).
        case CloudType::Nimbostratus:
            sample.genus = CloudGenus::Nimbostratus;
            sample.precipitationMmPerHour = 2.0f;
            break;
        case CloudType::Altostratus:
            sample.genus = CloudGenus::Altostratus;
            break;
        case CloudType::Cirrostratus:
            sample.genus = CloudGenus::Cirrostratus;
            break;
        case CloudType::Cirrocumulus:
            sample.genus = CloudGenus::Cirrocumulus;
            sample.instability = 0.5f;
            break;
        case CloudType::Cumulus:
        default:
            sample.genus = layer.thicknessKm >= 3.0f ? CloudGenus::CumulusCongestus : CloudGenus::Cumulus;
            sample.instability = 0.3f;
            break;
        }

        return sample;
    }

    std::array<int, SlotCount> AssignSlots(const std::vector<CloudLayerSettings>& layers)
    {
        return AssignStackSlots(layers);
    }

    State BuildPinnedState(const std::vector<CloudLayerSettings>& layers, double timeSeconds)
    {
        const std::array<int, SlotCount> layerOfSlot = AssignStackSlots(layers);
        SlotLayers slots;

        for(std::size_t slot = 0; slot < SlotCount; ++slot)
        {
            if(layerOfSlot[slot] >= 0)
            {
                slots[slot] = layers[std::size_t(layerOfSlot[slot])];
            }
        }

        return BuildPinnedSlots(slots, layerOfSlot, timeSeconds);
    }

    State BuildPinnedSlots(const SlotLayers& layers, const std::array<int, SlotCount>& order, double timeSeconds)
    {
        State state;
        state.timeSeconds = timeSeconds;
        state.uniform = true;
        float rain = 0.0f;
        float clear = 1.0f;

        for(std::size_t slot = 0; slot < SlotCount; ++slot)
        {
            if(!layers[slot])
            {
                continue;
            }

            const CloudLayerSettings& layer = *layers[slot];
            state.slotActive[slot] = true;
            state.appearance[slot] = layer;
            state.stackIndex[slot] = order[slot];
            state.meanSlots[slot] = SlotFromLayer(layer);
            rain += state.meanSlots[slot].precipitationMmPerHour * state.meanSlots[slot].cover;
            clear *= 1.0f - layer.coverage;
        }

        state.meanGround.rainMmPerHour = rain;
        state.meanGround.wetness = rain > 0.0f ? 1.0f : 0.0f;
        state.meanGround.totalCover = 1.0f - clear;
        state.meanGround.relativeHumidity = rain > 0.0f ? 0.95f : 0.6f;
        return state;
    }

    float VolumeWeight(const WeatherVolume& volume, double xMeters, double zMeters)
    {
        if(!volume.enabled)
        {
            return 0.0f;
        }

        const double dx = xMeters - volume.centerMeters[0];
        const double dz = zMeters - volume.centerMeters[2];
        double outside = 0.0;

        if(volume.shape == WeatherVolumeShape::Sphere)
        {
            outside = std::sqrt(dx * dx + dz * dz) - double(volume.halfExtentsMeters[0]);
        }
        else
        {
            // The box's frame: yaw about +y.
            const double yaw = double(volume.yawDegrees) * Pi / 180.0;
            const double localX = dx * std::cos(yaw) - dz * std::sin(yaw);
            const double localZ = dx * std::sin(yaw) + dz * std::cos(yaw);
            const double overX = (std::max)(std::abs(localX) - double(volume.halfExtentsMeters[0]), 0.0);
            const double overZ = (std::max)(std::abs(localZ) - double(volume.halfExtentsMeters[2]), 0.0);
            outside = std::sqrt(overX * overX + overZ * overZ);
        }

        if(outside <= 0.0)
        {
            return volume.strength;
        }

        if(volume.falloffMeters <= 0.0f || outside >= double(volume.falloffMeters))
        {
            return 0.0f;
        }

        return volume.strength * (1.0f - SmoothStep(0.0f, 1.0f, float(outside / double(volume.falloffMeters))));
    }

    void ApplyForceVolumes(State& state, const std::vector<WeatherVolume>& volumes, const ProfileResolver& resolveProfile)
    {
        std::vector<const WeatherVolume*> ordered;

        for(const WeatherVolume& volume : volumes)
        {
            if(volume.enabled && volume.kind == WeatherVolumeKind::Force && volume.strength > 0.0f)
            {
                ordered.push_back(&volume);
            }
        }

        if(ordered.empty())
        {
            return;
        }

        std::stable_sort(ordered.begin(), ordered.end(), [](const WeatherVolume* left, const WeatherVolume* right)
        {
            return left->priority < right->priority;
        });

        // A uniform state gets real grids (its mean everywhere) so the volumes have columns to act on.
        if(state.uniform)
        {
            const double localOrigin = -0.5 * double(State::LocalSize) * State::LocalCellKm;
            const double regionalOrigin = -0.5 * double(State::RegionalSize) * State::RegionalCellKm;
            state.local.Allocate(State::LocalSize, State::LocalSize, localOrigin, localOrigin, State::LocalCellKm);
            state.regional.Allocate(State::RegionalSize, State::RegionalSize, regionalOrigin, regionalOrigin, State::RegionalCellKm);
            FillUniform(state.local, state);
            FillUniform(state.regional, state);
            state.uniform = false;
        }

        for(const WeatherVolume* volume : ordered)
        {
            const WeatherProfile* profile = volume->profile.empty() ? nullptr : resolveProfile(volume->profile);
            const std::vector<CloudLayerSettings> layers = profile && profile->layers ? *profile->layers :
                std::vector<CloudLayerSettings>{};
            const std::array<int, SlotCount> layerOfSlot = AssignStackSlots(layers);
            std::array<SlotSample, SlotCount> target{};
            std::array<bool, SlotCount> targetHas{};

            for(std::size_t slot = 0; slot < SlotCount; ++slot)
            {
                if(layerOfSlot[slot] < 0)
                {
                    continue;
                }

                const CloudLayerSettings& layer = layers[std::size_t(layerOfSlot[slot])];
                target[slot] = SlotFromLayer(layer);
                targetHas[slot] = true;

                // A slot the field had no cloud in draws with the volume's appearance.
                if(!state.slotActive[slot])
                {
                    state.slotActive[slot] = true;
                    state.appearance[slot] = layer;
                }
            }

            ForceGrid(state.local, *volume, target, targetHas);
            ForceGrid(state.regional, *volume, target, targetHas);
        }
    }

    bool SlotExtent(const State& state, std::size_t slot, float& lowestBaseKm, float& highestTopKm)
    {
        bool found = false;
        lowestBaseKm = 1.0e9f;
        highestTopKm = -1.0e9f;
        const auto include = [&](const SlotSample& sample)
        {
            if(sample.cover > 0.0f)
            {
                lowestBaseKm = (std::min)(lowestBaseKm, sample.baseKm);
                highestTopKm = (std::max)(highestTopKm, sample.baseKm + sample.depthKm);
                found = true;
            }
        };

        include(state.meanSlots[slot]);

        for(const Grid* grid : {&state.local, &state.regional})
        {
            if(grid->Empty())
            {
                continue;
            }

            const std::size_t columns = std::size_t(grid->width) * std::size_t(grid->height);

            for(std::size_t column = 0; column < columns; ++column)
            {
                include(grid->slots[slot * columns + column]);
            }
        }

        return found;
    }

    RenderPlan PlanRenderLayers(const State& state)
    {
        struct Candidate
        {
            std::size_t slot;
            float key;
        };

        std::vector<Candidate> candidates;
        bool stackOrder = true;

        for(std::size_t slot = 0; slot < SlotCount && candidates.size() < RenderLayerCount; ++slot)
        {
            float lowest = 0.0f;
            float highest = 0.0f;

            if(state.slotActive[slot] && SlotExtent(state, slot, lowest, highest))
            {
                candidates.push_back({slot, lowest});
                stackOrder = stackOrder && state.stackIndex[slot] >= 0;
            }
        }

        if(stackOrder)
        {
            for(Candidate& candidate : candidates)
            {
                candidate.key = float(state.stackIndex[candidate.slot]);
            }
        }

        std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& left, const Candidate& right)
        {
            return left.key < right.key;
        });

        RenderPlan plan;

        for(const Candidate& candidate : candidates)
        {
            plan.slots.push_back(candidate.slot);
        }

        return plan;
    }

    std::uint16_t FloatToHalf(float value)
    {
        std::uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        const std::uint32_t sign = (bits >> 16) & 0x8000u;
        const std::uint32_t exponent = (bits >> 23) & 0xFFu;
        std::uint32_t mantissa = bits & 0x7FFFFFu;

        if(exponent == 0xFFu)
        {
            return std::uint16_t(sign | 0x7C00u | (mantissa != 0 ? 0x200u : 0u));
        }

        const int halfExponent = int(exponent) - 127 + 15;

        if(halfExponent >= 31)
        {
            return std::uint16_t(sign | 0x7C00u);
        }

        if(halfExponent <= 0)
        {
            if(halfExponent < -10)
            {
                return std::uint16_t(sign);
            }

            // Subnormal: round to nearest even.
            mantissa |= 0x800000u;
            const int shift = 14 - halfExponent;
            std::uint32_t halfMantissa = mantissa >> shift;
            const std::uint32_t remainder = mantissa & ((1u << shift) - 1u);
            const std::uint32_t halfway = 1u << (shift - 1);

            if(remainder > halfway || (remainder == halfway && (halfMantissa & 1u) != 0))
            {
                ++halfMantissa;
            }

            return std::uint16_t(sign | halfMantissa);
        }

        std::uint32_t half = sign | (std::uint32_t(halfExponent) << 10) | (mantissa >> 13);
        const std::uint32_t remainder = mantissa & 0x1FFFu;

        // Round to nearest even (a carry into the exponent is correct rounding).
        if(remainder > 0x1000u || (remainder == 0x1000u && (half & 1u) != 0))
        {
            ++half;
        }

        return std::uint16_t(half);
    }

    float HalfToFloat(std::uint16_t value)
    {
        const std::uint32_t sign = std::uint32_t(value & 0x8000u) << 16;
        const std::uint32_t exponent = (value >> 10) & 0x1Fu;
        std::uint32_t mantissa = value & 0x3FFu;
        std::uint32_t bits;

        if(exponent == 0)
        {
            if(mantissa == 0)
            {
                bits = sign;
            }
            else
            {
                int shift = 0;

                while((mantissa & 0x400u) == 0)
                {
                    mantissa <<= 1;
                    ++shift;
                }

                mantissa &= 0x3FFu;
                bits = sign | (std::uint32_t(127 - 15 + 1 - shift) << 23) | (mantissa << 13);
            }
        }
        else if(exponent == 0x1Fu)
        {
            bits = sign | 0x7F800000u | (mantissa << 13);
        }
        else
        {
            bits = sign | ((exponent - 15u + 127u) << 23) | (mantissa << 13);
        }

        float result;
        std::memcpy(&result, &bits, sizeof(result));
        return result;
    }

    namespace
    {
        std::array<std::array<float, 4>, GpuState::PartsPerLayer> PackSlot(const SlotSample& sample, float densityFactor, bool midFamily)
        {
            // Weather species (2026-12-18; ENGINE_WEATHER_SPECIES=0 off): a mid slot's nimbostratus (the deep raining deck's upper part)
            // draws as the featureless altostratus veil (form 1), not as altocumulus cells (its genus form, 0, is the low deck's
            // smooth one).
            static const bool speciesOn = [] { const char* value = std::getenv("ENGINE_WEATHER_SPECIES"); return !(value && *value == '0'); }();
            const float form = speciesOn && midFamily && sample.genus == CloudGenus::Nimbostratus ? 1.0f : CloudGenusForm(sample.genus);
            return {{{sample.baseKm, sample.depthKm, sample.cover, form},
                {sample.instability, sample.precipitationMmPerHour, sample.anvil, sample.densityScale * densityFactor}}};
        }

        GpuGrid PackGrid(const Grid& grid, const RenderPlan& plan, const std::array<float, RenderLayerCount>& densityFactor)
        {
            GpuGrid packed;

            if(grid.Empty())
            {
                return packed;
            }

            packed.width = std::uint32_t(grid.width);
            packed.height = std::uint32_t(grid.height);
            packed.originXKm = float(grid.originXKm);
            packed.originZKm = float(grid.originZKm);
            packed.cellKm = float(grid.cellKm);
            const std::size_t columns = std::size_t(grid.width) * std::size_t(grid.height);
            packed.texels.assign(std::size_t(GpuState::Slices) * columns * 4, 0);

            for(std::size_t layer = 0; layer < plan.slots.size(); ++layer)
            {
                for(std::size_t column = 0; column < columns; ++column)
                {
                    const auto parts = PackSlot(grid.slots[plan.slots[layer] * columns + column], densityFactor[layer],
                        plan.slots[layer] % PrimarySlotCount == std::size_t(Slot::Mid));

                    for(std::size_t part = 0; part < GpuState::PartsPerLayer; ++part)
                    {
                        const std::size_t slice = layer * GpuState::PartsPerLayer + part;
                        std::uint16_t* texel = packed.texels.data() + (slice * columns + column) * 4;

                        for(std::size_t channel = 0; channel < 4; ++channel)
                        {
                            texel[channel] = FloatToHalf(parts[part][channel]);
                        }
                    }
                }
            }

            return packed;
        }
    }

    GpuState PackForGpu(const State& state, const RenderPlan& plan, const std::array<float, RenderLayerCount>* densityFactor)
    {
        std::array<float, RenderLayerCount> factors;
        factors.fill(1.0f);

        if(densityFactor != nullptr)
        {
            factors = *densityFactor;
        }

        GpuState packed;
        packed.local = PackGrid(state.local, plan, factors);
        packed.regional = PackGrid(state.regional, plan, factors);

        for(std::size_t layer = 0; layer < plan.slots.size(); ++layer)
        {
            packed.mean[layer] = PackSlot(state.meanSlots[plan.slots[layer]], factors[layer],
                plan.slots[layer] % PrimarySlotCount == std::size_t(Slot::Mid));
        }

        return packed;
    }
}
