#pragma once

#include "Math/Vector3.h"

#include <cstdint>
#include <vector>

// Foliage wind (build/wind/RC_Brief.md step 1): what drives the wind each frame. The Engine builds the request from the
// scene's resolved AIR simulation settings (AirSimulationSettings: the ambient wind with a World's Local wind override, and
// the gusts), its wind clock and the Editor's pause; ENGINE_WIND=0 leaves it absent, and absent means no wind work at all.
struct WindFrameRequest
{
    // The ambient wind in m/s, world space.
    Vector3 ambientVelocity{0.0f, 0.0f, 0.0f};
    // Gusts (AirSimulationSettings): how far the wind's speed swings around its mean (0 none, 1 from still to twice the
    // mean), and the gusts' typical size in metres.
    float gustStrength = 0.5f;
    float gustSize = 40.0f;
    // The wind clock: seconds since the scene was activated, frozen while the wind is paused.
    double seconds = 0.0;
    // Time the wind advanced this frame (0 while paused, so nothing moves and motion vectors are zero).
    float deltaSeconds = 0.0f;
    // Canopy shelter (AirSimulationSettings::canopyShelter): 0 none, 1 the standard dense-forest attenuation below the canopy.
    float canopyShelter = 1.0f;
    // The gusts' noise (fixed, so benchmarks see the same wind from clock 0).
    std::uint32_t seed = 0;
    // Which objects move (Project Settings, Features): foliage (organic), every other wind profile (inorganic).
    bool organic = true;
    bool inorganic = true;
    // Changes when the clock restarts (another scene, a new Play session): every spring starts again from rest.
    std::uint64_t clockIdentity = 0;
};

// Foliage wind: how one plant moves, from its size and trunk (WindSway): its trunk's natural frequency (Hz), how far its trunk
// bends compared with a reference tree (10 m tall, 14 cm trunk; 1 bends as before, a thick old conifer far less), its branches'
// frequency (Hz) and their bob's amplitude as a share of the plant's height per unit of wind strength. Leaves flutter by leaf
// size: not scaled here.
struct WindPlantMotion
{
    float trunkHertz = 0.35f;
    float rigidity = 1.0f;
    float branchHertz = 1.3f;
    float branchAmplitude = 0.15f;

    bool operator==(const WindPlantMotion&) const = default;
};

// The gust field: a tiling noise pattern scrolled along the ambient wind at its speed, which modulates the wind's speed and
// turns its direction a little. CPU only (the per-instance sway and the shared poses read it on the render thread).
class WindGustField
{
    public:
    // Rebuilds the noise table for `seed`; cheap, and done only when the seed changes.
    void Configure(std::uint32_t seed);

    // The wind at `position`: `wind` (the ambient wind, or the AIR field's velocity where it is simulated) with the gusts of
    // the request applied.
    Vector3 Apply(const WindFrameRequest& request, const Vector3& position, const Vector3& wind) const;

    // The gust factor alone (the speed multiplier, 1 without gusts) and the direction offset in radians, for callers that
    // build their own wind vector.
    void Sample(const WindFrameRequest& request, const Vector3& position, float& speedFactor, float& turnRadians) const;

    private:
    // Noise table cells per side; a gust (one gustSize) spans CellsPerGust cells.
    static constexpr std::uint32_t TableSize = 256;
    static constexpr float CellsPerGust = 32.0f;

    float Lookup(float u, float v, std::uint32_t channel) const;

    // Two channels per cell (speed, turn), each fractal value noise in [0, 1].
    std::vector<float> m_table;
    std::uint32_t m_seed = 0;
    bool m_configured = false;
    // The pattern's drift for the frame last sampled (Sample computes it once per frame time and gust size).
    mutable double m_driftSeconds = -1.0;
    mutable float m_driftSize = 0.0f;
    mutable float m_driftWind[2] = {0.0f, 0.0f};
    mutable float m_driftX = 0.0f;
    mutable float m_driftZ = 0.0f;
};
