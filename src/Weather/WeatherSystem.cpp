#include "Weather/WeatherSystem.h"

#include "Core/JobPool.h"
#include "Core/Log.h"
#include "Debug/TransitionTiming.h"
#include "Weather/WeatherGenera.h"
#include "Weather/WeatherSimulated.h"

#include <zstd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <limits>
#include <sstream>
#include <utility>

namespace Weather
{
    namespace
    {
        constexpr double Pi = 3.14159265358979323846;
        // Follow-up item 2: the weather save's zstd level, and the largest payload a load accepts (a damaged size is refused).
        constexpr int SaveCompressionLevel = 3;
        constexpr std::uint64_t MaximumSavePayload = 1ull << 30;
        // A static pinned stack produces one state; this only spaces the bookkeeping.
        constexpr double StaticIntervalSeconds = 60.0;
        // Clouds pass 2 (Josh 18:25Z): the shortest drawn blend to a state that arrives late (weather seconds).
        constexpr double LateArrivalBlendSeconds = 10.0;
        // A transition is drawn from this many states (at most one per half second, at least one a minute).
        constexpr double TransitionStates = 32.0;
        // Envelope margins and rounding (km): below the lowest base, above the highest top, the grid the bounds snap to.
        constexpr float EnvelopeMarginBelowKm = 0.1f;
        constexpr float EnvelopeMarginAboveKm = 0.25f;
        constexpr float EnvelopeStepKm = 0.25f;
        // An envelope is kept while it holds the slot's extent and is at most this much deeper than needed (x needed + km).
        constexpr float EnvelopeSlackFactor = 1.5f;
        constexpr float EnvelopeSlackKm = 1.0f;
        // A 2D sheet's altitude is kept while the slot's lowest base stays within this (km).
        constexpr float SheetSlackKm = 0.5f;
        // Clouds pass 2: the drawn field of simulated weather eases toward each new state (seconds: cover growing, cover shrinking;
        // the other values follow the growing rate). The model's own cumulus growth (ColumnPhysics::CumulusGrowthSeconds) sets how
        // fast a cell builds; this only keeps the 45 s Local steps from showing as cells popping in a cross-fade.
        constexpr double ShownGrowthSeconds = 120.0;
        constexpr double ShownDecaySeconds = 240.0;
        // A shown slot keeps drawing while some column still holds this much cover.
        constexpr float ShownActiveCover = 0.005f;

        // One slot of the drawn field eased toward the model's over `dt` seconds.
        SlotSample EaseSlot(const SlotSample& shown, const SlotSample& target, double dt)
        {
            const double seconds = target.cover >= shown.cover ? ShownGrowthSeconds : ShownDecaySeconds;
            const float t = float(1.0 - std::exp(-dt / seconds));
            return LerpSlotSample(shown, target, t);
        }

        void EaseSlots(std::vector<SlotSample>& shown, const std::vector<SlotSample>& target, double dt)
        {
            for(std::size_t index = 0; index < shown.size(); ++index)
            {
                shown[index] = EaseSlot(shown[index], target[index], dt);
            }
        }

        bool SameGeometry(const Grid& a, const Grid& b)
        {
            return a.width == b.width && a.height == b.height && a.originXKm == b.originXKm && a.originZKm == b.originZKm &&
                a.cellKm == b.cellKm && a.slots.size() == b.slots.size();
        }

        // Clouds pass 2 (Josh 18:25Z, the sky hard-cutting to other weather 10-20 s after the start): `from` as drawn at the columns of
        // `grid` (clouds and ground), for a grid `from` does not have or has elsewhere or at another size.
        void SampleOnto(const State& from, Grid& grid)
        {
            const std::size_t columns = std::size_t(grid.width) * std::size_t(grid.height);

            for(int j = 0; j < grid.height; ++j)
            {
                for(int i = 0; i < grid.width; ++i)
                {
                    const Sample drawn = SampleState(from, grid.originXKm + (double(i) + 0.5) * grid.cellKm,
                        grid.originZKm + (double(j) + 0.5) * grid.cellKm);

                    for(std::size_t slot = 0; slot < SlotCount && (slot + 1) * columns <= grid.slots.size(); ++slot)
                    {
                        grid.slots[slot * columns + grid.ColumnIndex(i, j)] = drawn.slots[slot];
                    }

                    if(grid.ColumnIndex(i, j) < grid.ground.size())
                    {
                        grid.ground[grid.ColumnIndex(i, j)] = drawn.ground;
                    }
                }
            }
        }

        // The drawn field after `dt` seconds: `previous` (the last drawn state) eased toward `model`: the clouds and (Clouds pass 2,
        // Josh 18:25Z: the haze follows it) the ground weather, at the clouds' growing rate. The Global view and the time are the
        // model's; the model's state itself is what scripts and At() read (the renderer reads DrawnAt()). A grid the model moved or
        // resized (or that `previous` lacks) eases from `previous` as drawn at its columns.
        State EaseShownState(const State& previous, const State& model, double dt)
        {
            State shown = model;

            if(dt <= 0.0 || previous.uniform != model.uniform)
            {
                return shown;
            }

            for(std::size_t slot = 0; slot < SlotCount; ++slot)
            {
                shown.meanSlots[slot] = EaseSlot(previous.meanSlots[slot], model.meanSlots[slot], dt);
            }

            shown.meanGround = LerpGroundSample(previous.meanGround, model.meanGround, float(1.0 - std::exp(-dt / ShownGrowthSeconds)));

            const auto easeGrid = [dt, &previous](Grid& grid, const Grid& before)
            {
                if(grid.Empty())
                {
                    return;
                }

                Grid drawn = grid;

                if(SameGeometry(grid, before))
                {
                    drawn.slots = before.slots;
                    drawn.ground = before.ground;
                }
                else
                {
                    SampleOnto(previous, drawn);
                }

                EaseSlots(drawn.slots, grid.slots, dt);
                grid.slots = std::move(drawn.slots);

                if(drawn.ground.size() == grid.ground.size())
                {
                    const float t = float(1.0 - std::exp(-dt / ShownGrowthSeconds));

                    for(std::size_t index = 0; index < grid.ground.size(); ++index)
                    {
                        grid.ground[index] = LerpGroundSample(drawn.ground[index], grid.ground[index], t);
                    }
                }
            };

            easeGrid(shown.local, previous.local);
            easeGrid(shown.regional, previous.regional);

            // A slot the model has dropped keeps drawing until its clouds have faded.
            for(std::size_t slot = 0; slot < SlotCount; ++slot)
            {
                if(shown.slotActive[slot] || !previous.slotActive[slot])
                {
                    continue;
                }

                const auto holds = [slot](const Grid& grid)
                {
                    if(grid.Empty())
                    {
                        return false;
                    }

                    const std::size_t columns = std::size_t(grid.width) * std::size_t(grid.height);
                    const auto first = grid.slots.begin() + std::ptrdiff_t(slot * columns);
                    return std::any_of(first, first + std::ptrdiff_t(columns), [](const SlotSample& sample)
                    {
                        return sample.cover >= ShownActiveCover;
                    });
                };

                shown.slotActive[slot] = shown.meanSlots[slot].cover >= ShownActiveCover || holds(shown.local) || holds(shown.regional);

                if(shown.slotActive[slot])
                {
                    shown.appearance[slot] = previous.appearance[slot];
                }
            }

            return shown;
        }

        double Milliseconds(std::chrono::steady_clock::time_point start)
        {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }

        float SmoothStep(double value)
        {
            const double t = std::clamp(value, 0.0, 1.0);
            return float(t * t * (3.0 - 2.0 * t));
        }

        bool Compatible(const CloudLayerSettings& left, const CloudLayerSettings& right)
        {
            return left.kind == right.kind && ResolveCloudType(left) == ResolveCloudType(right);
        }

        // A layer's appearance without the values the field or the planner set (geometry, cover, density, wind).
        // Ten types T5 (2026-12-16): a simulated slot's render type follows the genus covering most of it (cover-weighted over the
        // Local grid, the Regional where there is none), within what the slot's kind can draw: the low slot is stratocumulus or,
        // where nimbostratus dominates, nimbostratus (stratus stays the form's smooth end of the stratocumulus deck); the high sheet
        // is cirrus, cirrostratus or cirrocumulus. The convective slot stays cumulus (its form already draws congestus and the
        // Cb anvil) and the mid sheet altocumulus (its form veils it into altostratus). Pinned stacks keep their authored types.
        // A switch needs the new genus to cover 1.3x what the current type's genus does (no flicker at a tie).
        CloudType DominantSlotType(const State& state, std::size_t slot, CloudType current)
        {
            if(state.stackIndex[slot] >= 0 || (slot != std::size_t(Slot::LowStratiform) && slot != std::size_t(Slot::High)))
            {
                return current;
            }

            const Grid& grid = state.local.Empty() ? state.regional : state.local;

            if(grid.Empty())
            {
                return current;
            }

            std::array<float, CloudTypeCount> weight{};

            for(int j = 0; j < grid.height; ++j)
            {
                for(int i = 0; i < grid.width; ++i)
                {
                    const SlotSample& sample = grid.slots[slot * std::size_t(grid.width) * std::size_t(grid.height) + grid.ColumnIndex(i, j)];
                    weight[static_cast<std::size_t>(CloudTypeForGenus(sample.genus))] += sample.cover;
                }
            }

            const auto allowed = [&](CloudType type)
            {
                return slot == std::size_t(Slot::LowStratiform) ? type == CloudType::Stratocumulus || type == CloudType::Nimbostratus :
                    type == CloudType::Cirrus || type == CloudType::Cirrostratus || type == CloudType::Cirrocumulus;
            };
            // Stratus columns count toward the stratocumulus deck (the form draws them).
            weight[static_cast<std::size_t>(CloudType::Stratocumulus)] += weight[static_cast<std::size_t>(CloudType::Stratus)];
            CloudType best = current;

            for(std::size_t index = 0; index < CloudTypeCount; ++index)
            {
                const CloudType type = static_cast<CloudType>(index);

                if(allowed(type) && weight[index] > 1.3f * weight[static_cast<std::size_t>(best)])
                {
                    best = type;
                }
            }

            return allowed(best) ? best : current;
        }

        // Weather species (2026-12-18; ENGINE_WEATHER_SPECIES=0 off): a simulated slot's species from its columns' physics, cover-weighted
        // (a layer has one species; the per-column genus still drives the form). Mid altocumulus: castellanus where the layer is
        // unstable. High cirrus: fibratus. The convective slot keeps Automatic (its columns'
        // own depths already size each cloud, which a humilis/mediocris species would override), the low deck too (castellanus would
        // replace the deck's cells; its stratus fractus is per column, in the shader). The current species holds inside a margin.
        CloudSpecies DominantSlotSpecies(const State& state, std::size_t slot, CloudType type, CloudSpecies current)
        {
            static const bool speciesOn = [] { const char* value = std::getenv("ENGINE_WEATHER_SPECIES"); return !(value && *value == '0'); }();
            const std::size_t family = slot % PrimarySlotCount;

            if(!speciesOn || state.stackIndex[slot] >= 0 ||
                (family != std::size_t(Slot::Mid) && family != std::size_t(Slot::High)))
            {
                return current;
            }

            const Grid& grid = state.local.Empty() ? state.regional : state.local;

            if(grid.Empty())
            {
                return current;
            }

            double weight = 0.0;
            double instability = 0.0;

            for(int j = 0; j < grid.height; ++j)
            {
                for(int i = 0; i < grid.width; ++i)
                {
                    const SlotSample& sample = grid.slots[slot * std::size_t(grid.width) * std::size_t(grid.height) + grid.ColumnIndex(i, j)];
                    weight += sample.cover;
                    instability += double(sample.cover) * sample.instability;
                }
            }

            if(weight <= 1.0e-6)
            {
                return current;
            }

            instability /= weight;

            if(family == std::size_t(Slot::Mid))
            {
                if(type != CloudType::Altocumulus)
                {
                    return CloudSpecies::Automatic;
                }

                const double threshold = current == CloudSpecies::Castellanus ? 0.5 : 0.6;
                return instability >= threshold ? CloudSpecies::Castellanus : CloudSpecies::Automatic;
            }

            if(type != CloudType::Cirrus)
            {
                return CloudSpecies::Automatic;
            }

            // (The sim has no shear for the high slot, so no uncinus yet.)
            return CloudSpecies::Fibratus;
        }

        CloudLayerSettings AppearanceKey(CloudLayerSettings layer)
        {
            layer.altitudeKm = 0.0f;
            layer.thicknessKm = 0.0f;
            layer.coverage = 0.0f;
            layer.density = 0.0f;
            layer.windDirectionDegrees = 0.0f;
            layer.windSpeedMetersPerSecond = 0.0f;
            layer.preset.clear();
            return layer;
        }

        // The settings that define a simulation run (everything but what acts on it from outside).
        WeatherSettings SimulationKey(WeatherSettings settings)
        {
            settings.pinnedProfile.clear();
            settings.timeScale = 1.0f;
            settings.profiles.clear();
            settings.volumes.clear();
            settings.steering.clear();
            return settings;
        }

        // A pinned stack with an optional transition (§7 scripted transitions): before the start the `from` slots, after the end
        // the `to` slots, between them slots both fill interpolate and the rest fade out and in (smoothstep in time).
        class PinnedSource final : public StateSource
        {
        public:
            PinnedSource(const SlotLayers& from, const SlotLayers& to, const std::array<int, SlotCount>& toOrder, double start,
                double duration) :
                m_from(from), m_to(to), m_toOrder(toOrder), m_start(start), m_duration(duration)
            {
            }

            State Produce(double timeSeconds) override
            {
                const float u = m_duration > 0.0 ? SmoothStep((timeSeconds - m_start) / m_duration) : 1.0f;

                if(u >= 1.0f)
                {
                    return BuildPinnedSlots(m_to, m_toOrder, timeSeconds);
                }

                State state;
                state.timeSeconds = timeSeconds;
                state.uniform = true;
                float rain = 0.0f;
                float clear = 1.0f;

                for(std::size_t slot = 0; slot < SlotCount; ++slot)
                {
                    const std::optional<CloudLayerSettings>& from = m_from[slot];
                    const std::optional<CloudLayerSettings>& to = m_to[slot];

                    if(!from && !to)
                    {
                        continue;
                    }

                    SlotSample sample;

                    if(from && to)
                    {
                        // The incoming appearance throughout (its density the reference: the outgoing one's is a density scale).
                        SlotSample fromSample = SlotFromLayer(*from);
                        fromSample.densityScale = to->density > 0.0f ? from->density / to->density : 1.0f;
                        sample = LerpSlotSample(fromSample, SlotFromLayer(*to), u);
                        state.appearance[slot] = *to;
                    }
                    else if(from)
                    {
                        sample = SlotFromLayer(*from);
                        sample.cover *= 1.0f - u;
                        sample.precipitationMmPerHour *= 1.0f - u;
                        state.appearance[slot] = *from;
                    }
                    else
                    {
                        sample = SlotFromLayer(*to);
                        sample.cover *= u;
                        sample.precipitationMmPerHour *= u;
                        state.appearance[slot] = *to;
                    }

                    state.slotActive[slot] = true;
                    state.meanSlots[slot] = sample;
                    rain += sample.precipitationMmPerHour * sample.cover;
                    clear *= 1.0f - sample.cover;
                }

                state.meanGround.rainMmPerHour = rain;
                state.meanGround.wetness = rain > 0.0f ? 1.0f : 0.0f;
                state.meanGround.totalCover = 1.0f - clear;
                state.meanGround.relativeHumidity = rain > 0.0f ? 0.95f : 0.6f;
                return state;
            }

            double Interval() const override
            {
                return m_duration > 0.0 ? std::clamp(m_duration / TransitionStates, 0.5, 60.0) : StaticIntervalSeconds;
            }

            double SettleTime() const override
            {
                return m_duration > 0.0 ? m_start + m_duration : -std::numeric_limits<double>::infinity();
            }

        private:
            SlotLayers m_from;
            SlotLayers m_to;
            std::array<int, SlotCount> m_toOrder;
            double m_start;
            double m_duration;
        };
    }

    namespace
    {
        // A Local Level's own clouds, with the scene's simulation kept running behind them.
        class OwnSkySource final : public StateSource
        {
        public:
            OwnSkySource(std::shared_ptr<StateSource> own, std::shared_ptr<StateSource> hidden, double start) :
                m_own(std::move(own)), m_hidden(std::move(hidden)), m_hiddenTime(start)
            {
            }

            State Produce(double timeSeconds) override
            {
                if(timeSeconds >= m_hiddenTime + m_hidden->Interval())
                {
                    m_hidden->Produce(timeSeconds);
                    m_hiddenTime = timeSeconds;
                }

                return m_own->Produce(timeSeconds);
            }

            double Interval() const override
            {
                return m_hidden->Interval();
            }

            double SettleTime() const override
            {
                return m_hidden->SettleTime();
            }

        private:
            std::shared_ptr<StateSource> m_own;
            std::shared_ptr<StateSource> m_hidden;
            double m_hiddenTime;
        };

        // A5 mode switch: the outgoing sky (its last state, frozen) fades out in slots S5-S8 while the incoming source's S1-S4 fade
        // in. The incoming stack's own S5-S8 layers wait until the crossfade ends.
        class ModeTransitionSource final : public StateSource
        {
        public:
            ModeTransitionSource(std::shared_ptr<const State> outgoing, std::shared_ptr<StateSource> incoming, double start,
                double duration) :
                m_outgoing(std::move(outgoing)), m_incoming(std::move(incoming)), m_start(start), m_duration(duration)
            {
            }

            State Produce(double timeSeconds) override
            {
                State state = m_incoming->Produce(timeSeconds);
                const float weight = SmoothStep((timeSeconds - m_start) / m_duration);

                if(weight >= 1.0f)
                {
                    return state;
                }

                const State& outgoing = *m_outgoing;
                Blend(outgoing.local, outgoing, state.local, state, weight);
                Blend(outgoing.regional, outgoing, state.regional, state, weight);

                for(std::size_t slot = 0; slot < PrimarySlotCount; ++slot)
                {
                    Fade(state.meanSlots[slot], weight);
                    state.meanSlots[slot + PrimarySlotCount] = outgoing.meanSlots[slot];
                    Fade(state.meanSlots[slot + PrimarySlotCount], 1.0f - weight);
                    state.slotActive[slot + PrimarySlotCount] = outgoing.slotActive[slot];
                    state.appearance[slot + PrimarySlotCount] = outgoing.appearance[slot];
                    state.stackIndex[slot + PrimarySlotCount] = -1;
                }

                state.uniform = false;
                return state;
            }

            double Interval() const override
            {
                return (std::min)(m_incoming->Interval(), std::clamp(m_duration / TransitionStates, 0.5, 60.0));
            }

            double SettleTime() const override
            {
                return (std::max)(m_incoming->SettleTime(), m_start + m_duration);
            }

            bool FormDriven() const override
            {
                return m_incoming->FormDriven();
            }

            std::vector<std::pair<std::string, double>> StageMilliseconds() const override
            {
                return m_incoming->StageMilliseconds();
            }

        private:
            static void Fade(SlotSample& sample, float weight)
            {
                sample.cover *= weight;
                sample.precipitationMmPerHour *= weight;
            }

            // One grid of the blend: the incoming grid (or, without one, the outgoing grid's geometry filled with the incoming mean),
            // its S1-S4 faded in and the outgoing S1-S4 (its grid's, else its mean) faded out in S5-S8.
            static void Blend(const Grid& from, const State& outgoing, Grid& to, const State& incoming, float weight)
            {
                if(to.Empty() && from.Empty())
                {
                    return;
                }

                if(to.Empty())
                {
                    to.Allocate(from.width, from.height, from.originXKm, from.originZKm, from.cellKm);

                    for(int j = 0; j < to.height; ++j)
                    {
                        for(int i = 0; i < to.width; ++i)
                        {
                            for(std::size_t slot = 0; slot < SlotCount; ++slot)
                            {
                                to.SlotAt(slot, i, j) = incoming.meanSlots[slot];
                            }

                            to.ground[to.ColumnIndex(i, j)] = incoming.meanGround;
                        }
                    }
                }

                const bool sameGrid = !from.Empty() && from.width == to.width && from.height == to.height && from.originXKm == to.originXKm &&
                    from.originZKm == to.originZKm && from.cellKm == to.cellKm;

                for(int j = 0; j < to.height; ++j)
                {
                    for(int i = 0; i < to.width; ++i)
                    {
                        for(std::size_t slot = 0; slot < PrimarySlotCount; ++slot)
                        {
                            Fade(to.SlotAt(slot, i, j), weight);
                            SlotSample old = sameGrid ? from.SlotAt(slot, i, j) : outgoing.meanSlots[slot];
                            Fade(old, 1.0f - weight);
                            to.SlotAt(slot + PrimarySlotCount, i, j) = old;
                        }
                    }
                }
            }

            std::shared_ptr<const State> m_outgoing;
            std::shared_ptr<StateSource> m_incoming;
            double m_start;
            double m_duration;
        };
    }

    struct WeatherSystem::Keyframe
    {
        std::shared_ptr<const State> state;
        // Clouds pass 2: the state the renderer draws (simulated weather: eased toward `state`, EaseShownState; otherwise `state`).
        std::shared_ptr<const State> shown;
        std::shared_ptr<const GpuState> gpu;
        std::uint64_t generation = 0;
        double timeSeconds = 0.0;
    };

    // Keeps the renderer layers stable. Called only from the worker job (one at a time).
    struct WeatherSystem::Planner
    {
        struct Envelope
        {
            bool valid = false;
            float baseKm = 0.0f;
            float topKm = 0.0f;
            CloudLayerSettings layer;
        };

        std::array<Envelope, SlotCount> envelopes{};
        std::vector<std::size_t> slots;
        std::vector<CloudLayerSettings> layers;
        std::array<float, RenderLayerCount> densityFactorOlder{};
        std::array<float, RenderLayerCount> densityFactorNewer{};
        bool fieldActive = false;

        // Plans the pair (older null: the first state). Returns true when the slots or layers changed.
        bool Plan(const State* older, const State& newer)
        {
            const std::vector<std::size_t> previousSlots = slots;
            const std::vector<CloudLayerSettings> previousLayers = layers;
            const bool previousField = fieldActive;

            if(StaticPair(older, newer))
            {
                PlanStatic(newer);
            }
            else
            {
                PlanField(older, newer);
            }

            const bool changed = slots != previousSlots || layers != previousLayers || fieldActive != previousField;

            // 2026-12-18 (the field drives every slot): which slots the renderer draws, as they change. ENGINE_DIAG_WEATHER_LAYERS=1
            // (diagnostics): also for every new state, with each slot's largest precipitation and depth.
            static const bool everyState = [] { const char* value = std::getenv("ENGINE_DIAG_WEATHER_LAYERS"); return value && *value == '1'; }();
            static const State* lastLogged = nullptr;
            const bool newState = everyState && &newer != lastLogged;
            lastLogged = &newer;

            if(changed || newState)
            {
                std::string text = "Weather: render layers (" + std::to_string(slots.size()) + (fieldActive ? ", field):" : ", static):");

                for(std::size_t index = 0; index < slots.size(); ++index)
                {
                    const CloudLayerSettings& layer = layers[index];
                    text += " S" + std::to_string(slots[index] + 1) + " " + CloudTypeNames[std::size_t(layer.type)] +
                        (layer.species != CloudSpecies::Automatic ? std::string(" ") + CloudSpeciesNames[std::size_t(layer.species)] : std::string()) +
                        " " + std::to_string(int(layer.altitudeKm * 1000.0f)) + "-" +
                        std::to_string(int((layer.altitudeKm + layer.thicknessKm) * 1000.0f)) + " m";

                    // The slot's genera, cover-weighted percent of its columns' cover.
                    const Grid& grid = newer.local.Empty() ? newer.regional : newer.local;

                    if(!grid.Empty())
                    {
                        std::array<double, 12> share{};
                        double total = 0.0;
                        float maxPrecipitation = 0.0f;
                        float maxDepth = 0.0f;
                        const std::size_t columns = std::size_t(grid.width) * std::size_t(grid.height);

                        for(std::size_t column = 0; column < columns; ++column)
                        {
                            const SlotSample& sample = grid.slots[slots[index] * columns + column];
                            share[std::size_t(sample.genus)] += sample.cover;
                            total += sample.cover;
                            maxPrecipitation = (std::max)(maxPrecipitation, sample.precipitationMmPerHour);
                            maxDepth = sample.cover > 0.0f ? (std::max)(maxDepth, sample.depthKm) : maxDepth;
                        }

                        for(std::size_t genus = 1; genus < share.size() && total > 0.0; ++genus)
                        {
                            const int percent = int(100.0 * share[genus] / total + 0.5);

                            if(percent > 0)
                            {
                                text += std::string(" ") + CloudGenusName(CloudGenus(genus)) + " " + std::to_string(percent) + "%";
                            }
                        }

                        if(everyState)
                        {
                            text += " (max rain " + std::to_string(maxPrecipitation) + " mm/h, max depth " + std::to_string(maxDepth) + " km)";
                        }
                    }

                    text += ";";
                }

                Log::Info(text);
            }

            return changed;
        }

    private:
        // A uniform pinned stack that does not change: its layers exactly, without the field.
        static bool StaticPair(const State* older, const State& newer)
        {
            if(!newer.uniform)
            {
                return false;
            }

            for(std::size_t slot = 0; slot < SlotCount; ++slot)
            {
                if(newer.slotActive[slot] && newer.stackIndex[slot] < 0)
                {
                    return false;
                }
            }

            return older == nullptr || (older->uniform && older->slotActive == newer.slotActive &&
                older->meanSlots == newer.meanSlots && older->appearance == newer.appearance && older->stackIndex == newer.stackIndex);
        }

        void PlanStatic(const State& state)
        {
            std::vector<std::size_t> active;

            for(std::size_t slot = 0; slot < SlotCount; ++slot)
            {
                if(state.slotActive[slot])
                {
                    active.push_back(slot);
                }
            }

            std::stable_sort(active.begin(), active.end(), [&](std::size_t left, std::size_t right)
            {
                return state.stackIndex[left] < state.stackIndex[right];
            });

            active.resize((std::min)(active.size(), RenderLayerCount));
            slots = active;
            layers.clear();

            for(const std::size_t slot : slots)
            {
                layers.push_back(state.appearance[slot]);
            }

            densityFactorOlder.fill(1.0f);
            densityFactorNewer.fill(1.0f);
            fieldActive = false;

            // The next field plan starts its envelopes afresh.
            for(Envelope& envelope : envelopes)
            {
                envelope.valid = false;
            }
        }

        void PlanField(const State* older, const State& newer)
        {
            struct Candidate
            {
                std::size_t slot;
                float lowest;
                float highest;
                bool kept;
            };

            std::vector<Candidate> candidates;

            for(std::size_t slot = 0; slot < SlotCount; ++slot)
            {
                float lowest = 1.0e9f;
                float highest = -1.0e9f;
                bool found = false;

                for(const State* state : {older, &newer})
                {
                    float low = 0.0f;
                    float high = 0.0f;

                    if(state != nullptr && state->slotActive[slot] && SlotExtent(*state, slot, low, high))
                    {
                        lowest = (std::min)(lowest, low);
                        highest = (std::max)(highest, high);
                        found = true;
                    }
                }

                if(found)
                {
                    const bool kept = std::find(slots.begin(), slots.end(), slot) != slots.end();
                    candidates.push_back({slot, lowest, highest, kept});
                }
            }

            // Slots already drawn keep their layers first (stable), then the rest by slot (the primary slots before the free ones).
            std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& left, const Candidate& right)
            {
                return left.kept && !right.kept;
            });

            if(candidates.size() > RenderLayerCount)
            {
                candidates.resize(RenderLayerCount);
            }

            for(const Candidate& candidate : candidates)
            {
                CloudLayerSettings appearance = newer.slotActive[candidate.slot] ? newer.appearance[candidate.slot] :
                    older->appearance[candidate.slot];
                // Ten types T5: the slot's type from its dominant genus (kept while the envelope's own type still holds).
                const CloudType current = envelopes[candidate.slot].valid ? envelopes[candidate.slot].layer.type : appearance.type;
                appearance.type = DominantSlotType(newer.slotActive[candidate.slot] ? newer : *older, candidate.slot, current);
                appearance.species = DominantSlotSpecies(newer.slotActive[candidate.slot] ? newer : *older, candidate.slot, appearance.type,
                    envelopes[candidate.slot].valid ? envelopes[candidate.slot].layer.species : appearance.species);
                float neededDensity = appearance.density;

                if(older != nullptr && older->slotActive[candidate.slot])
                {
                    neededDensity = (std::max)(neededDensity, older->appearance[candidate.slot].density);
                }

                UpdateEnvelope(envelopes[candidate.slot], appearance, candidate.lowest, candidate.highest, neededDensity);
            }

            // Order: a pinned stack's order when every drawn slot has one in both states, else by the envelope's base.
            bool stackOrder = true;

            for(const Candidate& candidate : candidates)
            {
                stackOrder = stackOrder && newer.stackIndex[candidate.slot] >= 0 &&
                    (older == nullptr || older->stackIndex[candidate.slot] == newer.stackIndex[candidate.slot]);
            }

            std::stable_sort(candidates.begin(), candidates.end(), [&](const Candidate& left, const Candidate& right)
            {
                if(stackOrder)
                {
                    return newer.stackIndex[left.slot] < newer.stackIndex[right.slot];
                }

                return envelopes[left.slot].baseKm < envelopes[right.slot].baseKm;
            });

            slots.clear();
            layers.clear();
            densityFactorOlder.fill(1.0f);
            densityFactorNewer.fill(1.0f);

            for(std::size_t index = 0; index < candidates.size(); ++index)
            {
                const std::size_t slot = candidates[index].slot;
                const CloudLayerSettings& layer = envelopes[slot].layer;
                slots.push_back(slot);
                layers.push_back(layer);

                if(older != nullptr && older->slotActive[slot] && layer.density > 0.0f)
                {
                    densityFactorOlder[index] = older->appearance[slot].density / layer.density;
                }

                if(newer.slotActive[slot] && layer.density > 0.0f)
                {
                    densityFactorNewer[index] = newer.appearance[slot].density / layer.density;
                }
            }

            fieldActive = true;
        }

        static void UpdateEnvelope(Envelope& envelope, const CloudLayerSettings& appearance, float lowestKm, float highestKm,
            float neededDensity)
        {
            const bool sheet = appearance.kind == CloudLayerKind::Layer;
            bool keep = envelope.valid && AppearanceKey(envelope.layer) == AppearanceKey(appearance) &&
                envelope.layer.density >= neededDensity && envelope.layer.density <= 2.0f * neededDensity;

            if(sheet)
            {
                keep = keep && std::abs(envelope.baseKm - lowestKm) <= SheetSlackKm;
            }
            else
            {
                const float needed = highestKm - lowestKm;
                keep = keep && envelope.baseKm <= lowestKm && envelope.topKm >= highestKm &&
                    envelope.topKm - envelope.baseKm <= EnvelopeSlackFactor * needed + EnvelopeSlackKm;
            }

            if(keep)
            {
                return;
            }

            envelope.valid = true;
            envelope.layer = appearance;
            envelope.layer.density = neededDensity;

            if(sheet)
            {
                envelope.baseKm = std::round(lowestKm * 10.0f) / 10.0f;
                envelope.topKm = envelope.baseKm;
                envelope.layer.altitudeKm = (std::max)(envelope.baseKm, 0.0f);
                envelope.layer.thicknessKm = 0.0f;
                return;
            }

            const float base = (std::max)(std::floor((lowestKm - EnvelopeMarginBelowKm) / EnvelopeStepKm) * EnvelopeStepKm, 0.0f);
            float top = std::ceil((highestKm + EnvelopeMarginAboveKm) / EnvelopeStepKm) * EnvelopeStepKm;
            top = std::clamp(top, base + CloudLayerSettings::MinimumThicknessKm, base + CloudLayerSettings::MaximumThicknessKm);
            envelope.baseKm = base;
            envelope.topKm = top;
            envelope.layer.altitudeKm = base;
            envelope.layer.thicknessKm = top - base;
        }
    };

    namespace
    {
        std::vector<std::byte> CompressSave(const std::string& text)
        {
            const std::uint64_t size = text.size();
            constexpr char Magic[8] = {'E', 'W', 'S', 'A', 'V', 'E', '0', '2'};
            const std::size_t header = sizeof(Magic) + sizeof(size);
            std::vector<std::byte> bytes(header + ZSTD_compressBound(text.size()));
            std::memcpy(bytes.data(), Magic, sizeof(Magic));
            std::memcpy(bytes.data() + sizeof(Magic), &size, sizeof(size));
            const std::size_t compressed = ZSTD_compress(bytes.data() + header, bytes.size() - header, text.data(), text.size(), SaveCompressionLevel);

            if(ZSTD_isError(compressed))
            {
                throw std::runtime_error(std::string("The weather save could not be compressed: ") + ZSTD_getErrorName(compressed));
            }

            bytes.resize(header + compressed);
            return bytes;
        }
    }

    struct WeatherSystem::Job
    {
        struct Result
        {
            std::shared_ptr<Keyframe> next;
            std::shared_ptr<Keyframe> repackedNewer;
            std::vector<CloudLayerSettings> layers;
            std::vector<std::size_t> slots;
            bool fieldActive = false;
            bool layersChanged = false;
            double produceMilliseconds = 0.0;
            double packMilliseconds = 0.0;
            std::vector<std::pair<std::string, double>> stages;
        };

        JobPool::Handle handle;
        std::shared_ptr<Result> result = std::make_shared<Result>();
    };

    struct WeatherSystem::Save
    {
        JobPool::Handle handle;
        // Written by the job.
        std::shared_ptr<std::vector<std::byte>> bytes = std::make_shared<std::vector<std::byte>>();
    };

    WeatherSystem::WeatherSystem() :
        m_sceneSun(std::make_shared<SceneSun>())
    {
    }

    void WeatherSystem::SetAssetsDirectory(const std::filesystem::path& directory)
    {
        m_assetsDirectory = directory;
    }

    void WeatherSystem::SetSimulatedOptions(const SimulatedOptions& options)
    {
        m_simulatedOptions = std::make_unique<SimulatedOptions>(options);
    }

    void WeatherSystem::SetPlanet(std::shared_ptr<const Planet> planet)
    {
        m_planet = std::move(planet);
    }

    void WeatherSystem::SetSceneSun(const std::optional<std::array<double, 3>>& towardSun)
    {
        m_sceneSun->Set(towardSun);
    }

    WeatherSystem::~WeatherSystem()
    {
        if(m_job && m_job->handle.Valid())
        {
            m_job->handle.Cancel();
            m_job->handle.Wait();
        }

        if(m_save)
        {
            m_save->handle.Wait();
        }
    }

    void WeatherSystem::SetLibrary(std::shared_ptr<const ProfileLibrary> library)
    {
        m_library = std::move(library);

        // The pinned profile may resolve differently now.
        if(m_settings)
        {
            const WeatherSettings settings = *m_settings;
            Reconfigure(settings, m_skyLayers);
        }
    }

    float WeatherSystem::TimeScale() const
    {
        if(m_timeScaleOverride)
        {
            return *m_timeScaleOverride;
        }

        return m_settings ? m_settings->timeScale : 1.0f;
    }

    bool WeatherSystem::SetTimeScale(float scale, std::string* error)
    {
        if(!std::isfinite(scale) || scale < 0.0f || scale > WeatherSettings::MaximumTimeScale)
        {
            if(error != nullptr)
            {
                *error = "The weather time scale must be from 0 to " + std::to_string(int(WeatherSettings::MaximumTimeScale)) + ".";
            }

            return false;
        }

        m_timeScaleOverride = scale;
        return true;
    }

    void WeatherSystem::Update(const WeatherSettings* settings, const std::vector<CloudLayerSettings>& skyLayers,
        double frameDeltaSeconds, double skyClockSeconds)
    {
        const auto start = std::chrono::steady_clock::now();

        if(settings == nullptr)
        {
            if(m_settings)
            {
                Reset();
                m_settings.reset();
                m_sceneSettings.reset();
                m_controls = ScriptControls{};
                m_frame.reset();
                m_problem.clear();
            }

            m_ownSky.reset();
            m_hiddenSimulation.reset();
            m_hiddenSettings.reset();
            return;
        }

        if(m_wantedOwnSky != m_ownSky && (!m_job || m_job->handle.Finished()) && !Saving())
        {
            m_ownSky = m_wantedOwnSky;
            m_ownSkyChanged = true;
            m_modeTransitionSeconds = m_ownSkySeconds * double(TimeScale());
        }

        m_sceneSettings = *settings;
        const WeatherSettings composed = Compose(*settings);
        // A pinned block without a profile draws the sky's own layers, so they are part of its configuration.
        const bool skyMatters = composed.mode == WeatherMode::Pinned && composed.pinnedProfile.empty();

        const std::vector<CloudLayerSettings>& layers = m_ownSky ? *m_ownSky : skyLayers;

        if(!m_settings || !(*m_settings == composed) || (skyMatters && layers != m_skyLayers))
        {
            Reconfigure(composed, layers);
        }

        m_ownSkyChanged = false;

        const double delta = std::clamp(frameDeltaSeconds, 0.0, 0.25) * double(TimeScale());
        m_weatherTime += delta;
        Collect();

        if(m_job && m_newer && m_weatherTime > m_newer->timeSeconds)
        {
            m_statistics.stalledSeconds += delta;
        }

        BuildFrame(skyClockSeconds);
        m_statistics.updateMilliseconds = Milliseconds(start);
    }

    void WeatherSystem::Reset()
    {
        if(m_job && m_job->handle.Valid())
        {
            // The job keeps its own references; its result is dropped.
            m_job->handle.Cancel();
        }

        m_job.reset();
        m_source.reset();
        m_simulated.reset();
        m_planner.reset();
        m_older.reset();
        m_retired.clear();
        m_newer.reset();
        m_loggedStart.clear();
        m_layers.clear();
        m_layerSlots.clear();
        m_fieldActive = false;
        m_timeScaleOverride.reset();
        m_transitionTarget.clear();
        m_pinnedStack.clear();
    }

    const std::vector<CloudLayerSettings>* WeatherSystem::PinnedStack(std::string* error) const
    {
        if(m_settings->pinnedProfile.empty())
        {
            return &m_skyLayers;
        }

        const WeatherProfile* profile = ResolveProfile(*m_settings, m_library.get(), m_settings->pinnedProfile);

        if(profile == nullptr)
        {
            *error = "The pinned weather profile '" + m_settings->pinnedProfile + "' is neither the scene's nor a built-in one.";
            return nullptr;
        }

        if(!profile->layers)
        {
            *error = "The pinned weather profile '" + m_settings->pinnedProfile + "' has no cloud layers.";
            return nullptr;
        }

        return &*profile->layers;
    }

    void WeatherSystem::Reconfigure(const WeatherSettings& settings, const std::vector<CloudLayerSettings>& skyLayers)
    {
        // Simulated weather keeps running when only what acts on it from outside changed (volumes, steering, profiles, time scale):
        // moving a volume in the Editor does not restart the simulation.
        if(settings.mode == WeatherMode::Simulated && m_simulated && m_settings && m_settings->mode == WeatherMode::Simulated &&
            SimulationKey(settings) == SimulationKey(*m_settings))
        {
            if(settings.volumes != m_settings->volumes)
            {
                m_simulated->SetVolumes(settings.volumes);
            }

            if(settings.steering != m_settings->steering || settings.profiles != m_settings->profiles)
            {
                m_simulated->SetSteering(settings);
            }

            m_settings = settings;
            m_skyLayers = skyLayers;
            return;
        }

        // A script's mode switch crossfades from the sky drawn now.
        const double transitionSeconds = std::exchange(m_modeTransitionSeconds, 0.0);
        const std::shared_ptr<const State> outgoing = transitionSeconds > 0.0 && m_newer && m_settings &&
            (m_settings->mode != settings.mode || m_ownSkyChanged) ? (m_newer->shown ? m_newer->shown : m_newer->state) : nullptr;

        // Behind a level's own sky the scene's simulation lives on.
        if(m_ownSky && m_simulated)
        {
            m_hiddenSimulation = m_simulated;
            m_hiddenSettings = m_settings;
        }

        const std::optional<float> timeScale = m_ownSkyChanged ? m_timeScaleOverride : std::nullopt;

        // The weather clock runs on across edits (a volume moved in the Editor does not restart the weather).
        Reset();
        m_timeScaleOverride = timeScale;
        m_settings = settings;
        m_skyLayers = skyLayers;
        m_problem.clear();
        m_planner = std::make_shared<Planner>();

        if(!m_ownSky && m_hiddenSimulation)
        {
            if(settings.mode == WeatherMode::Simulated && SimulationKey(settings) == SimulationKey(*m_hiddenSettings))
            {
                m_simulated = m_hiddenSimulation;
                m_simulated->SetVolumes(settings.volumes);
                m_simulated->SetSteering(settings);
                m_loggedStart = m_simulated->StartDescription();
            }

            m_hiddenSimulation.reset();
            m_hiddenSettings.reset();
        }

        if(settings.mode == WeatherMode::Simulated)
        {
            if(!m_simulated)
            {
                m_simulated = std::make_shared<SimulatedSource>(settings, m_planet, m_sceneSun,
                    m_simulatedOptions ? *m_simulatedOptions : SimulatedOptions{}, m_assetsDirectory);
                m_simulated->SetLibrary(m_library);
                m_simulated->SetStartCache(m_startCacheDirectory);

                if(m_files)
                {
                    m_simulated->SetFiles(m_files);
                }
            }

            m_simulated->RequestProfile(m_profilePlace);

            if(m_controls.climate)
            {
                m_simulated->SetClimate(*m_controls.climate);
            }

            m_source = m_simulated;

            if(outgoing)
            {
                m_source = std::make_shared<ModeTransitionSource>(outgoing, m_source, m_weatherTime, transitionSeconds);
            }

            Submit(m_weatherTime);
            return;
        }

        std::string error;
        const std::vector<CloudLayerSettings>* stack = PinnedStack(&error);

        if(stack == nullptr)
        {
            m_problem = error;
            m_frame.reset();
            return;
        }

        m_pinnedStack = *stack;
        m_source = CreatePinnedSource(m_pinnedStack, m_pinnedStack, m_weatherTime, 0.0, &error);

        if(!m_source)
        {
            m_problem = error;
            m_frame.reset();
            return;
        }

        if(m_hiddenSimulation)
        {
            m_source = std::make_shared<OwnSkySource>(m_source, m_hiddenSimulation, m_weatherTime);
        }

        if(outgoing)
        {
            m_source = std::make_shared<ModeTransitionSource>(outgoing, m_source, m_weatherTime, transitionSeconds);
        }

        Submit(m_weatherTime);
    }

    void WeatherSystem::SetOwnSky(std::optional<std::vector<CloudLayerSettings>> layers, double seconds)
    {
        m_wantedOwnSky = std::move(layers);
        m_ownSkySeconds = std::clamp(seconds, 0.0, double(WeatherSettings::MaximumTransitionSeconds));
    }

    std::shared_ptr<StateSource> WeatherSystem::CreatePinnedSource(const std::vector<CloudLayerSettings>& from,
        const std::vector<CloudLayerSettings>& to, double startSeconds, double durationSeconds, std::string* error)
    {
        // The outgoing stack keeps the slots it has (the planner's current ones when a transition follows another).
        SlotLayers fromSlots;
        const std::array<int, SlotCount> fromOrder = AssignSlots(from);

        for(std::size_t slot = 0; slot < SlotCount; ++slot)
        {
            if(fromOrder[slot] >= 0)
            {
                fromSlots[slot] = from[std::size_t(fromOrder[slot])];
            }
        }

        if(durationSeconds <= 0.0)
        {
            return std::make_shared<PinnedSource>(fromSlots, fromSlots, fromOrder, startSeconds, 0.0);
        }

        // Each incoming layer takes a slot of a compatible outgoing layer (they interpolate), else its type's slot, else a free one.
        SlotLayers toSlots;
        std::array<int, SlotCount> toOrder;
        toOrder.fill(-1);

        for(std::size_t index = 0; index < to.size(); ++index)
        {
            const CloudLayerSettings& layer = to[index];
            const std::size_t preferred = static_cast<std::size_t>(SlotForCloudType(ResolveCloudType(layer)));
            std::optional<std::size_t> chosen;

            if(fromSlots[preferred] && !toSlots[preferred] && Compatible(*fromSlots[preferred], layer))
            {
                chosen = preferred;
            }

            for(std::size_t slot = 0; !chosen && slot < SlotCount; ++slot)
            {
                if(fromSlots[slot] && !toSlots[slot] && Compatible(*fromSlots[slot], layer))
                {
                    chosen = slot;
                }
            }

            if(!chosen && !fromSlots[preferred] && !toSlots[preferred])
            {
                chosen = preferred;
            }

            for(std::size_t slot = PrimarySlotCount; !chosen && slot < SlotCount; ++slot)
            {
                if(!fromSlots[slot] && !toSlots[slot])
                {
                    chosen = slot;
                }
            }

            for(std::size_t slot = 0; !chosen && slot < PrimarySlotCount; ++slot)
            {
                if(!fromSlots[slot] && !toSlots[slot])
                {
                    chosen = slot;
                }
            }

            if(!chosen)
            {
                *error = "The transition needs more than eight cloud slots.";
                return nullptr;
            }

            toSlots[*chosen] = layer;
            toOrder[*chosen] = int(index);
        }

        return std::make_shared<PinnedSource>(fromSlots, toSlots, toOrder, startSeconds, durationSeconds);
    }

    void WeatherSystem::RequestProfile(std::optional<std::array<double, 2>> placeKm)
    {
        m_profilePlace = placeKm;

        if(m_simulated)
        {
            m_simulated->RequestProfile(placeKm);
        }
    }

    WeatherSettings WeatherSystem::Compose(const WeatherSettings& scene) const
    {
        WeatherSettings composed = scene;

        if(m_controls.mode)
        {
            composed.mode = *m_controls.mode;
            composed.pinnedProfile = m_controls.pinnedProfile;
        }

        if(m_ownSky)
        {
            composed.mode = WeatherMode::Pinned;
            composed.pinnedProfile.clear();
            composed.volumes.clear();
            composed.steering.clear();
            return composed;
        }

        const auto named = [](const std::vector<std::string>& names, const std::string& name)
        {
            return std::find(names.begin(), names.end(), name) != names.end();
        };

        std::erase_if(composed.steering, [&](const WeatherSteering& steering)
        {
            return named(m_controls.stoppedSteering, steering.name) || std::any_of(m_controls.steering.begin(), m_controls.steering.end(),
                [&](const WeatherSteering& added) { return added.name == steering.name; });
        });
        composed.steering.insert(composed.steering.end(), m_controls.steering.begin(), m_controls.steering.end());
        std::erase_if(composed.volumes, [&](const WeatherVolume& volume)
        {
            return named(m_controls.removedVolumes, volume.name) || std::any_of(m_controls.volumes.begin(), m_controls.volumes.end(),
                [&](const WeatherVolume& added) { return added.name == volume.name; });
        });
        composed.volumes.insert(composed.volumes.end(), m_controls.volumes.begin(), m_controls.volumes.end());
        return composed;
    }

    bool WeatherSystem::ValidateComposed(const WeatherSettings& composed, std::string* error) const
    {
        const std::vector<std::string> builtins = m_library ? m_library->Names() : std::vector<std::string>{};
        return ValidateWeatherSettings(composed, error, &builtins);
    }

    bool WeatherSystem::SwitchMode(WeatherMode mode, const std::string& pinnedProfile, double seconds, std::string* error)
    {
        const auto fail = [&](const std::string& text)
        {
            if(error != nullptr)
            {
                *error = text;
            }

            return false;
        };

        if(!m_sceneSettings)
        {
            return fail("There is no weather to switch.");
        }

        if(!std::isfinite(seconds) || seconds < 0.0 || seconds > double(WeatherSettings::MaximumTransitionSeconds))
        {
            return fail("The transition must be from 0 to " + std::to_string(int(WeatherSettings::MaximumTransitionSeconds)) + " seconds.");
        }

        ScriptControls controls = m_controls;
        controls.mode = mode;
        controls.pinnedProfile = mode == WeatherMode::Pinned ? pinnedProfile : std::string();
        std::swap(controls, m_controls);
        const bool valid = ValidateComposed(Compose(*m_sceneSettings), error);
        std::swap(controls, m_controls);

        if(!valid)
        {
            return false;
        }

        m_controls.mode = mode;
        m_controls.pinnedProfile = controls.pinnedProfile;
        m_modeTransitionSeconds = seconds;
        return true;
    }

    bool WeatherSystem::SetClimate(const WeatherClimate& climate, std::string* error)
    {
        if(!m_sceneSettings)
        {
            return false;
        }

        WeatherSettings check = *m_sceneSettings;
        check.climate = climate;

        if(!ValidateWeatherSettings(check, error))
        {
            return false;
        }

        m_controls.climate = climate;

        if(m_simulated)
        {
            m_simulated->SetClimate(climate);
        }

        return true;
    }

    bool WeatherSystem::StartSteering(const WeatherSteering& steering, std::string* error)
    {
        if(!m_sceneSettings)
        {
            return false;
        }

        ScriptControls controls = m_controls;
        std::erase(controls.stoppedSteering, steering.name);
        std::erase_if(controls.steering, [&](const WeatherSteering& entry) { return entry.name == steering.name; });
        controls.steering.push_back(steering);
        std::swap(controls, m_controls);
        const bool valid = ValidateComposed(Compose(*m_sceneSettings), error);

        if(!valid)
        {
            std::swap(controls, m_controls);
        }

        return valid;
    }

    bool WeatherSystem::StopSteering(const std::string& name)
    {
        if(!m_sceneSettings)
        {
            return false;
        }

        std::erase_if(m_controls.steering, [&](const WeatherSteering& entry) { return entry.name == name; });

        if(std::find(m_controls.stoppedSteering.begin(), m_controls.stoppedSteering.end(), name) == m_controls.stoppedSteering.end())
        {
            m_controls.stoppedSteering.push_back(name);
        }

        return true;
    }

    bool WeatherSystem::SetVolume(const WeatherVolume& volume, std::string* error)
    {
        if(!m_sceneSettings)
        {
            return false;
        }

        ScriptControls controls = m_controls;
        std::erase(controls.removedVolumes, volume.name);
        std::erase_if(controls.volumes, [&](const WeatherVolume& entry) { return entry.name == volume.name; });
        controls.volumes.push_back(volume);
        std::swap(controls, m_controls);
        const bool valid = ValidateComposed(Compose(*m_sceneSettings), error);

        if(!valid)
        {
            std::swap(controls, m_controls);
        }

        return valid;
    }

    bool WeatherSystem::RemoveVolume(const std::string& name)
    {
        if(!m_sceneSettings)
        {
            return false;
        }

        std::erase_if(m_controls.volumes, [&](const WeatherVolume& entry) { return entry.name == name; });

        if(std::find(m_controls.removedVolumes.begin(), m_controls.removedVolumes.end(), name) == m_controls.removedVolumes.end())
        {
            m_controls.removedVolumes.push_back(name);
        }

        return true;
    }

    bool WeatherSystem::Skip(double seconds, std::string* error)
    {
        constexpr double MaximumSkipSeconds = 30.0 * 86400.0;

        if(!m_settings || !std::isfinite(seconds) || seconds < 0.0 || seconds > MaximumSkipSeconds)
        {
            if(error != nullptr)
            {
                *error = "A weather time skip must be from 0 to 30 days, with weather running.";
            }

            return false;
        }

        // The clock jumps; the pair then moves on as soon as the worker has caught up (the simulated source coarsens the gap).
        m_weatherTime += seconds;

        if(!m_job && m_source)
        {
            Submit(m_weatherTime);
        }

        return true;
    }

    bool WeatherSystem::SaveState(std::vector<std::byte>& bytes, std::string* error)
    {
        if(!m_settings)
        {
            if(error != nullptr)
            {
                *error = "There is no weather to save.";
            }

            return false;
        }

        // The worker must be idle: let it finish the state it is on (the pair keeps it).
        if(m_job)
        {
            m_job->handle.Wait();
        }

        if(m_save)
        {
            m_save->handle.Wait();
        }

        const std::shared_ptr<const Save> save = BeginSaveState();
        save->handle.Wait();
        std::string problem;

        if(!TakeSave(*save, bytes, problem))
        {
            if(error != nullptr)
            {
                *error = problem;
            }

            return false;
        }

        return true;
    }

    bool WeatherSystem::Saving() const
    {
        return m_save && !m_save->handle.Finished();
    }

    bool WeatherSystem::CanSaveState() const
    {
        return m_settings && (!m_job || m_job->handle.Finished()) && !Saving();
    }

    bool WeatherSystem::IsSaveFinished(const Save& save)
    {
        return save.handle.Finished();
    }

    void WeatherSystem::WaitForSave(const Save& save)
    {
        save.handle.Wait();
    }

    bool WeatherSystem::TakeSave(const Save& save, std::vector<std::byte>& bytes, std::string& error)
    {
        if(save.handle.GetState() != JobPool::State::Succeeded)
        {
            error = save.handle.Error();
            return false;
        }

        bytes = std::move(*save.bytes);
        return true;
    }

    std::shared_ptr<const WeatherSystem::Save> WeatherSystem::BeginSaveState()
    {
        if(!CanSaveState())
        {
            return nullptr;
        }

        // Follow-up item 2: the save is "EWSAVE02", the payload's size and the payload compressed with zstd (the tiers' doubles are
        // written packed for it; WeatherDynamics WritePacked).
        std::ostringstream stream(std::ios::binary);
        const auto put = [&](const auto& value)
        {
            stream.write(reinterpret_cast<const char*>(&value), sizeof(value));
        };

        put(m_weatherTime);
        // The newest state's time (a finished job's, not yet taken, is newer still): the loaded weather produces its first state there,
        // from tiers that have reached it, so its states fall where the saved run's would have.
        const bool pending = m_job && m_job->handle.Finished() && m_job->handle.GetState() == JobPool::State::Succeeded && m_job->result->next;
        put(pending ? m_job->result->next->timeSeconds : m_newer ? m_newer->timeSeconds : m_weatherTime);
        put(std::uint8_t(m_timeScaleOverride ? 1 : 0));
        put(m_timeScaleOverride.value_or(1.0f));
        // The scene's own simulation, also while a Local Level's sky is drawn instead.
        const std::shared_ptr<SimulatedSource> simulation = m_simulated ? m_simulated : m_hiddenSimulation;
        put(std::uint8_t(simulation ? 1 : 0));
        auto save = std::make_shared<Save>();
        constexpr std::uint64_t PeakBytes = 128ull * 1024ull * 1024ull;
        save->handle = JobPool::Pool::Shared().Submit(JobPool::Priority::Background, PeakBytes,
            [simulation, header = stream.str(), target = save->bytes](const JobPool::Context&)
        {
            std::ostringstream payload(std::ios::binary);
            payload.write(header.data(), std::streamsize(header.size()));

            if(simulation)
            {
                simulation->SnapToSavePrecision();
                simulation->Save(payload);
            }

            *target = CompressSave(payload.str());
        });
        m_save = save;
        return save;
    }

    bool WeatherSystem::LoadState(const std::vector<std::byte>& bytes, std::string* error)
    {
        const auto fail = [&](const char* text)
        {
            if(error != nullptr)
            {
                *error = text;
            }

            return false;
        };

        if(!m_settings)
        {
            return fail("There is no weather to load into.");
        }

        // The save is of the scene's weather; a Local Level's own sky takes over again at the next update.
        if(m_ownSky && m_hiddenSettings)
        {
            if(m_job)
            {
                m_job->handle.Wait();
            }

            m_settings = m_hiddenSettings;
            m_ownSky.reset();
            m_hiddenSimulation.reset();
            m_hiddenSettings.reset();
        }

        // "EWSAVE02", the payload's size, the payload compressed (SaveState).
        constexpr std::size_t Header = 16;
        std::uint64_t payloadSize = 0;

        if(bytes.size() < Header || std::memcmp(bytes.data(), "EWSAVE02", 8) != 0)
        {
            return fail("The weather save does not match this scene's weather.");
        }

        std::memcpy(&payloadSize, bytes.data() + 8, sizeof(payloadSize));

        if(payloadSize > MaximumSavePayload)
        {
            return fail("The weather save is damaged.");
        }

        std::string payload(std::size_t(payloadSize), '\0');
        const std::size_t decoded = ZSTD_decompress(payload.data(), payload.size(), bytes.data() + Header, bytes.size() - Header);

        if(ZSTD_isError(decoded) || decoded != payload.size())
        {
            return fail("The weather save is damaged.");
        }

        std::size_t place = 0;
        double weatherTime = 0.0;
        double newestTime = 0.0;
        std::uint8_t hasScale = 0;
        float scale = 1.0f;
        std::uint8_t simulated = 0;
        const auto get = [&](auto& value)
        {
            if(payload.size() - place < sizeof(value))
            {
                return false;
            }

            std::memcpy(&value, payload.data() + place, sizeof(value));
            place += sizeof(value);
            return true;
        };

        if(!get(weatherTime) || !get(newestTime) || !get(hasScale) || !get(scale) || !get(simulated) ||
            (simulated != 0) != (m_settings->mode == WeatherMode::Simulated))
        {
            return fail("The weather save does not match this scene's weather.");
        }

        // A fresh source from the current block at the saved clock; a simulated one reads the saved tiers on the worker, at its first
        // state (a save that turns out unreadable there is reported as the weather's problem).
        const WeatherSettings settings = *m_settings;
        m_weatherTime = weatherTime;

        if(simulated != 0)
        {
            Reset();
            m_planner = std::make_shared<Planner>();
            m_simulated = std::make_shared<SimulatedSource>(settings, m_planet, m_sceneSun,
                m_simulatedOptions ? *m_simulatedOptions : SimulatedOptions{}, m_assetsDirectory);
            m_simulated->SetLibrary(m_library);
            m_simulated->SetStartCache(m_startCacheDirectory);

            if(m_files)
            {
                m_simulated->SetFiles(m_files);
            }

            m_simulated->RequestProfile(m_profilePlace);
            payload.erase(0, place);
            m_simulated->SetSavedState(std::move(payload));
            m_source = m_simulated;
            Submit(newestTime);
        }
        else
        {
            Reconfigure(settings, m_skyLayers);
        }

        if(hasScale != 0)
        {
            m_timeScaleOverride = scale;
        }

        return true;
    }

    bool WeatherSystem::Transition(const std::string& profileName, double seconds, std::string* error)
    {
        std::string message;
        const auto fail = [&](const std::string& text)
        {
            if(error != nullptr)
            {
                *error = text;
            }

            return false;
        };

        if(!m_settings)
        {
            return fail("The scene has no weather.");
        }

        if(m_settings->mode != WeatherMode::Pinned)
        {
            return fail("Transitions apply to pinned weather; simulated weather is steered.");
        }

        if(!std::isfinite(seconds) || seconds < 0.0 || seconds > double(WeatherSettings::MaximumTransitionSeconds))
        {
            return fail("A weather transition lasts from 0 to " + std::to_string(int(WeatherSettings::MaximumTransitionSeconds)) +
                " seconds.");
        }

        const WeatherProfile* profile = ResolveProfile(*m_settings, m_library.get(), profileName);

        if(profile == nullptr || !profile->layers)
        {
            return fail("The weather profile '" + profileName + "' does not exist or has no cloud layers.");
        }

        // The transition starts at the newest state's time when the clock has not reached it yet (the states stay in order).
        const double start = m_newer ? (std::max)(m_weatherTime, m_newer->timeSeconds) : m_weatherTime;
        std::shared_ptr<StateSource> source = CreatePinnedSource(m_pinnedStack, *profile->layers, start, seconds, &message);

        if(!source)
        {
            return fail(message);
        }

        if(m_job && m_job->handle.Valid())
        {
            m_job->handle.Cancel();
        }

        m_job.reset();
        m_source = std::move(source);
        m_pinnedStack = *profile->layers;
        m_transitionTarget = profileName;

        // A pinned stack placed by type keeps the slots the transition gave it only while it lasts; afterwards the source is rebuilt
        // by type (CreatePinnedSource with no duration) when the block changes. Within this session the to-slots stay.
        Submit(start);
        return true;
    }

    void WeatherSystem::Submit(double timeSeconds)
    {
        // The worker owns the simulation while it writes it.
        if(m_save)
        {
            m_save->handle.Wait();
            m_save.reset();
        }

        auto job = std::make_unique<Job>();
        std::shared_ptr<Job::Result> result = job->result;
        std::shared_ptr<StateSource> source = m_source;
        std::shared_ptr<Planner> planner = m_planner;
        std::shared_ptr<Keyframe> newer = m_newer;
        const std::shared_ptr<const WeatherSettings> settings = std::make_shared<const WeatherSettings>(*m_settings);
        const std::shared_ptr<const ProfileLibrary> library = m_library;
        const std::uint64_t generation = ++m_statistics.states * 2;
        auto retired = std::make_shared<std::vector<std::shared_ptr<Keyframe>>>(std::move(m_retired));
        m_retired.clear();

        // Two Local and two Regional half-float slot sets at most, plus the state's grids.
        constexpr std::uint64_t PeakBytes = 64ull * 1024ull * 1024ull;
        job->handle = JobPool::Pool::Shared().Submit(JobPool::Priority::Background, PeakBytes,
            [result, source, planner, newer, settings, library, generation, timeSeconds, retired](const JobPool::Context& context)
        {
            // The keyframes the pair moved past are freed here, off the main thread (the holder itself is a few bytes).
            retired->clear();

            if(context.CancelRequested())
            {
                return;
            }

            const auto produceStart = std::chrono::steady_clock::now();
            auto state = std::make_shared<State>(source->Produce(timeSeconds));
            const ProfileResolver resolve = [&](const std::string& name)
            {
                return ResolveProfile(*settings, library.get(), name);
            };

            ApplyForceVolumes(*state, settings->volumes, resolve);
            result->produceMilliseconds = Milliseconds(produceStart);
            result->stages = source->StageMilliseconds();

            const auto packStart = std::chrono::steady_clock::now();
            std::shared_ptr<const State> shown = state;

            if(settings->mode == WeatherMode::Simulated && newer && newer->shown)
            {
                shown = std::make_shared<const State>(EaseShownState(*newer->shown, *state, timeSeconds - newer->timeSeconds));
            }

            const State* older = newer ? newer->shown.get() : nullptr;
            result->layersChanged = planner->Plan(older, *shown);
            result->layers = planner->layers;
            result->slots = planner->slots;
            result->fieldActive = planner->fieldActive;
            RenderPlan plan;
            plan.slots = planner->slots;

            auto next = std::make_shared<Keyframe>();
            next->timeSeconds = timeSeconds;
            next->generation = generation;

            if(planner->fieldActive)
            {
                next->gpu = std::make_shared<GpuState>(PackForGpu(*shown, plan, &planner->densityFactorNewer));

                // The older state of the pair is repacked for this plan (layers in the same order, densities against the same
                // layer density).
                if(newer)
                {
                    auto repacked = std::make_shared<Keyframe>(*newer);
                    repacked->gpu = std::make_shared<GpuState>(PackForGpu(*newer->shown, plan,
                        &planner->densityFactorOlder));
                    repacked->generation = generation + 1;
                    result->repackedNewer = repacked;
                }
            }

            next->state = std::move(state);
            next->shown = std::move(shown);
            result->next = std::move(next);
            result->packMilliseconds = Milliseconds(packStart);
        });

        m_job = std::move(job);
    }

    void WeatherSystem::Collect()
    {
        if(m_job && m_job->handle.Finished())
        {
            const JobPool::State status = m_job->handle.GetState();

            if(status == JobPool::State::Failed)
            {
                m_problem = "The weather failed: " + m_job->handle.Error();
                m_job.reset();
                return;
            }

            if(status != JobPool::State::Succeeded || !m_job->result->next)
            {
                m_job.reset();
                return;
            }

            // The pair moves on once the clock has reached the newer state and its drawn blend has finished (or at once for the first
            // state).
            const std::shared_ptr<Job::Result> result = m_job->result;

            if(m_newer && m_weatherTime < DrawnBlendEnd())
            {
                return;
            }

            m_job.reset();

            // A simulated start is logged when its state arrives: the provisional one, then the full start's (follow-up item 4).
            if(m_source)
            {
                const std::string start = m_source->StartDescription();

                if(!start.empty() && start != m_loggedStart)
                {
                    m_loggedStart = start;
                    // Startup timing (2026-12-17, slow project opens): when each simulated start's state reaches the sky.
                    TransitionTiming::StartupMilestone("Weather state arrived (simulated start from " + start + ", produced in " +
                        std::to_string(int(result->produceMilliseconds)) + " ms)");
                    Log::Info("Weather: simulated start from " + start + "; state in " + std::to_string(int(result->produceMilliseconds)) +
                        " ms.");
                }
            }

            m_statistics.produceMilliseconds = result->produceMilliseconds;
            m_statistics.packMilliseconds = result->packMilliseconds;
            m_statistics.stages = result->stages;

            if(m_older)
            {
                m_retired.push_back(std::move(m_older));
            }

            if(m_newer)
            {
                if(result->repackedNewer)
                {
                    m_retired.push_back(m_newer);
                }

                m_older = result->repackedNewer ? result->repackedNewer : m_newer;
            }
            else
            {
                m_older = result->next;
            }

            m_newer = result->next;
            // Clouds pass 2 (Josh 18:25Z): a state that arrives after the clock has passed the older one's time (the full simulated
            // start, ~25 s after the provisional one) is blended in from its arrival over at least LateArrivalBlendSeconds (or the
            // source's interval if shorter), not from part way or at once (the sky cut over to the new state's clouds).
            m_drawnBlendStartSeconds = (std::max)(m_older->timeSeconds, m_weatherTime);
            const double lateBlend = m_source ? (std::min)(LateArrivalBlendSeconds, m_source->Interval()) : 0.0;
            m_drawnBlendEndSeconds = (std::max)(m_newer->timeSeconds,
                m_weatherTime > m_older->timeSeconds ? m_drawnBlendStartSeconds + lateBlend : m_newer->timeSeconds);

            if(result->layers != m_layers || result->fieldActive != m_fieldActive)
            {
                ++m_statistics.layerChanges;
            }

            m_layers = result->layers;
            m_layerSlots = result->slots;
            m_fieldActive = result->fieldActive;
        }

        // Keep one state ahead until the source has settled (both states of the pair past its settle time).
        if(!m_job && m_source && m_newer && !Saving())
        {
            const double settle = m_source->SettleTime();
            const bool settled = m_older->timeSeconds >= settle && m_newer->timeSeconds >= settle;

            if(!settled)
            {
                Submit((std::max)(m_newer->timeSeconds + m_source->Interval(), m_weatherTime));
            }
        }
    }

    void WeatherSystem::BuildFrame(double skyClockSeconds)
    {
        if(!m_newer)
        {
            return;
        }

        auto frame = std::make_shared<RenderFrame>();
        frame->layers = m_layers;
        frame->fieldActive = m_fieldActive;
        const double blend = DrawnBlend();
        frame->blend = float(blend);

        if(m_fieldActive)
        {
            frame->older = m_older->gpu;
            frame->newer = m_newer->gpu;
            frame->olderGeneration = m_older->generation;
            frame->newerGeneration = m_newer->generation;
        }

        const bool formDriven = m_source && m_source->FormDriven();
        const float timeScale = TimeScale();

        for(std::size_t index = 0; index < m_layers.size() && index < RenderLayerCount; ++index)
        {
            const std::size_t slot = m_layerSlots[index];
            float speed = m_layers[index].windSpeedMetersPerSecond;
            float direction = m_layers[index].windDirectionDegrees;

            // In the field the slot's mean wind between the two states (a static stack keeps its layers' own).
            if(m_fieldActive)
            {
                const SlotSample& from = m_older->state->meanSlots[slot];
                const SlotSample& to = m_newer->state->meanSlots[slot];
                const double windX = double(from.windX) + (double(to.windX) - double(from.windX)) * blend;
                const double windZ = double(from.windZ) + (double(to.windZ) - double(from.windZ)) * blend;
                speed = float(std::hypot(windX, windZ));
                direction = speed > 0.0f ? float(std::atan2(windZ, windX) * 180.0 / Pi) : direction;
            }

            speed *= timeScale;
            Drift& drift = m_drift[slot];

            if(!drift.set)
            {
                drift.set = true;
                drift.speed = speed;
                drift.directionDegrees = direction;
            }
            else if(drift.speed != speed || drift.directionDegrees != direction)
            {
                // Keep the drift continuous at this frame's sky clock.
                const double oldAngle = double(drift.directionDegrees) * Pi / 180.0;
                const double newAngle = double(direction) * Pi / 180.0;
                const double oldTravelled = double(drift.speed) * skyClockSeconds / 1000.0;
                const double newTravelled = double(speed) * skyClockSeconds / 1000.0;
                drift.baseKm[0] += newTravelled * std::cos(newAngle) - oldTravelled * std::cos(oldAngle);
                drift.baseKm[1] += newTravelled * std::sin(newAngle) - oldTravelled * std::sin(oldAngle);
                drift.speed = speed;
                drift.directionDegrees = direction;
            }

            frame->windBaseKm[index] = drift.baseKm;
            frame->windSpeedMetersPerSecond[index] = speed;
            frame->windDirectionDegrees[index] = direction;
            frame->formDriven[index] = formDriven && slot < PrimarySlotCount;
        }

        m_frame = std::move(frame);
    }

    Sample WeatherSystem::At(double xMeters, double zMeters) const
    {
        if(!m_newer)
        {
            return Sample{};
        }

        const double span = m_newer->timeSeconds - m_older->timeSeconds;
        const double blend = span > 0.0 ? std::clamp((m_weatherTime - m_older->timeSeconds) / span, 0.0, 1.0) : 1.0;
        return SampleBetween(*m_older->state, *m_newer->state, blend, xMeters / 1000.0, zMeters / 1000.0);
    }

    double WeatherSystem::DrawnBlendEnd() const
    {
        return m_newer ? (std::max)(m_newer->timeSeconds, m_drawnBlendEndSeconds) : 0.0;
    }

    double WeatherSystem::DrawnBlend() const
    {
        if(!m_newer)
        {
            return 1.0;
        }

        const double drawnStart = (std::max)(m_older->timeSeconds, m_drawnBlendStartSeconds);
        const double span = DrawnBlendEnd() - drawnStart;
        return span > 0.0 ? std::clamp((m_weatherTime - drawnStart) / span, 0.0, 1.0) : 1.0;
    }

    Sample WeatherSystem::DrawnAt(double xMeters, double zMeters) const
    {
        if(!m_newer)
        {
            return Sample{};
        }

        const double blend = DrawnBlend();
        const State& older = m_older->shown ? *m_older->shown : *m_older->state;
        const State& newer = m_newer->shown ? *m_newer->shown : *m_newer->state;
        return SampleBetween(older, newer, blend, xMeters / 1000.0, zMeters / 1000.0);
    }

    std::shared_ptr<const State> WeatherSystem::NewestState() const
    {
        return m_newer ? m_newer->state : nullptr;
    }

    bool WeatherSystem::RunForward(double seconds)
    {
        if(!m_source || !Simulated() || !m_newer || seconds <= 0.0)
        {
            return false;
        }

        const double target = m_weatherTime + seconds;
        const double interval = (std::max)(m_source->Interval(), 1.0);
        Flush();

        while(m_weatherTime < target)
        {
            m_weatherTime = (std::min)(m_weatherTime + interval, target);
            Collect();
            Flush();
        }

        return true;
    }

    void WeatherSystem::Flush()
    {
        // Runs the pair forward until no job is pending or one is waiting only for the clock.
        for(int round = 0; round < 64 && m_job; ++round)
        {
            m_job->handle.Wait();
            const bool waitingForClock = m_newer && m_weatherTime < DrawnBlendEnd() && m_job->handle.Finished();
            Collect();

            if(waitingForClock)
            {
                break;
            }
        }
    }
}
