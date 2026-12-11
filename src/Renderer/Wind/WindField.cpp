#include "Renderer/Wind/WindField.h"

#include <algorithm>
#include <cmath>

namespace
{
    std::uint32_t Hash(std::uint32_t value)
    {
        // PCG output permutation: well mixed and the same on every compiler.
        std::uint32_t state = value * 747796405u + 2891336453u;
        const std::uint32_t word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
        return (word >> 22u) ^ word;
    }

    float Smooth(float t)
    {
        return t * t * (3.0f - 2.0f * t);
    }

    // Tiling value noise of period `period` lattice cells, evaluated at table cell (x, y) of a table `size` cells wide.
    float ValueNoise(std::uint32_t seed, std::uint32_t x, std::uint32_t y, std::uint32_t size, std::uint32_t period)
    {
        const float scale = static_cast<float>(period) / static_cast<float>(size);
        const float u = static_cast<float>(x) * scale;
        const float v = static_cast<float>(y) * scale;
        const auto x0 = static_cast<std::uint32_t>(u);
        const auto y0 = static_cast<std::uint32_t>(v);
        const float fx = Smooth(u - static_cast<float>(x0));
        const float fy = Smooth(v - static_cast<float>(y0));

        const auto corner = [&](std::uint32_t cx, std::uint32_t cy)
        {
            const std::uint32_t key = Hash(seed ^ Hash((cx % period) + 7919u * (cy % period)));
            return static_cast<float>(key & 0xFFFFu) / 65535.0f;
        };

        const float bottom = corner(x0, y0) + (corner(x0 + 1, y0) - corner(x0, y0)) * fx;
        const float top = corner(x0, y0 + 1) + (corner(x0 + 1, y0 + 1) - corner(x0, y0 + 1)) * fx;
        return bottom + (top - bottom) * fy;
    }
}

void WindGustField::Configure(std::uint32_t seed)
{
    if(m_configured && m_seed == seed)
    {
        return;
    }

    m_seed = seed;
    m_configured = true;
    m_table.assign(std::size_t{TableSize} * TableSize * 2, 0.0f);

    // Three octaves; the coarsest has one feature per gust (TableSize / CellsPerGust lattice cells across the table).
    constexpr std::uint32_t BasePeriod = static_cast<std::uint32_t>(TableSize / CellsPerGust);
    constexpr float Weights[3] = {0.72f, 0.22f, 0.06f};

    for(std::uint32_t channel = 0; channel < 2; ++channel)
    {
        const std::uint32_t channelSeed = Hash(seed + 0x9E3779B9u * (channel + 1));

        for(std::uint32_t y = 0; y < TableSize; ++y)
        {
            for(std::uint32_t x = 0; x < TableSize; ++x)
            {
                float value = 0.0f;

                for(std::uint32_t octave = 0; octave < 3; ++octave)
                {
                    value += Weights[octave] * ValueNoise(channelSeed + octave * 101u, x, y, TableSize, BasePeriod << octave);
                }

                m_table[(std::size_t{y} * TableSize + x) * 2 + channel] = value;
            }
        }
    }
}

float WindGustField::Lookup(float u, float v, std::uint32_t channel) const
{
    // The table repeats every TableSize cells (a power of two): the cell is the whole part's low bits (no division).
    static_assert((TableSize & (TableSize - 1)) == 0);
    const float floorU = std::floor(u);
    const float floorV = std::floor(v);
    const auto x0 = static_cast<std::uint32_t>(static_cast<std::int64_t>(floorU)) & (TableSize - 1);
    const auto y0 = static_cast<std::uint32_t>(static_cast<std::int64_t>(floorV)) & (TableSize - 1);
    const std::uint32_t x1 = (x0 + 1) & (TableSize - 1);
    const std::uint32_t y1 = (y0 + 1) & (TableSize - 1);
    // Smoothstep between table cells too: the wind a plant feels changes without kinks.
    const float fx = Smooth(u - floorU);
    const float fy = Smooth(v - floorV);

    const auto at = [&](std::uint32_t cx, std::uint32_t cy)
    {
        return m_table[(std::size_t{cy} * TableSize + cx) * 2 + channel];
    };

    const float bottom = at(x0, y0) + (at(x1, y0) - at(x0, y0)) * fx;
    const float top = at(x0, y1) + (at(x1, y1) - at(x0, y1)) * fx;
    return bottom + (top - bottom) * fy;
}

void WindGustField::Sample(const WindFrameRequest& request, const Vector3& position, float& speedFactor,
    float& turnRadians) const
{
    speedFactor = 1.0f;
    turnRadians = 0.0f;

    if(!m_configured || !(request.gustStrength > 0.0f) || !(request.gustSize > 0.0f))
    {
        return;
    }

    // The pattern travels with the ambient wind (frozen turbulence), and drifts slowly on its own so it also evolves in still
    // air around a fan. Two layers at different scales and speeds keep it from repeating as a rigid pattern; the finer one is
    // weak, so gusts build and fade over seconds rather than flicker.
    const float cellsPerMetre = CellsPerGust / request.gustSize;

    // The same for every point of a frame (the ambient wind is the frame's too).
    if(m_driftSeconds != request.seconds || m_driftSize != request.gustSize || m_driftWind[0] != request.ambientVelocity.x ||
        m_driftWind[1] != request.ambientVelocity.z)
    {
        const auto time = static_cast<float>(std::fmod(request.seconds, 86400.0));
        m_driftX = request.ambientVelocity.x * time + 0.03f * request.gustSize * time;
        m_driftZ = request.ambientVelocity.z * time + 0.02f * request.gustSize * time;
        m_driftSeconds = request.seconds;
        m_driftSize = request.gustSize;
        m_driftWind[0] = request.ambientVelocity.x;
        m_driftWind[1] = request.ambientVelocity.z;
    }

    const float driftX = m_driftX;
    const float driftZ = m_driftZ;
    const float x = (position.x - driftX) * cellsPerMetre;
    const float z = (position.z - driftZ) * cellsPerMetre;
    // The second layer: rotated, about half the size, and moving 30 percent faster than the first.
    const float x2 = (0.8f * (position.x - 1.3f * driftX) - 0.6f * (position.z - 1.3f * driftZ)) * cellsPerMetre * 1.9f;
    const float z2 = (0.6f * (position.x - 1.3f * driftX) + 0.8f * (position.z - 1.3f * driftZ)) * cellsPerMetre * 1.9f;

    const float speedNoise = 0.8f * Lookup(x, z, 0) + 0.2f * Lookup(x2 + 97.0f, z2 + 31.0f, 0);
    const float turnNoise = 0.8f * Lookup(x, z, 1) + 0.2f * Lookup(x2 + 13.0f, z2 + 211.0f, 1);

    // Fractal value noise sits mostly within 0.25..0.75; this maps that range to the full swing, softly (a hard clamp turns a
    // gust's peak into a plateau with sharp corners).
    const float speedSwing = std::tanh((speedNoise - 0.5f) * 4.4f);
    const float turnSwing = std::tanh((turnNoise - 0.5f) * 4.4f);
    speedFactor = (std::max)(1.0f + request.gustStrength * speedSwing, 0.0f);
    // Up to about 20 degrees at full strength.
    turnRadians = 0.35f * request.gustStrength * turnSwing;
}

Vector3 WindGustField::Apply(const WindFrameRequest& request, const Vector3& position, const Vector3& wind) const
{
    float speedFactor = 1.0f;
    float turnRadians = 0.0f;
    Sample(request, position, speedFactor, turnRadians);

    // The turn is about the vertical axis: gusts swing the wind's heading, not its climb.
    const float cosine = std::cos(turnRadians);
    const float sine = std::sin(turnRadians);
    return Vector3{(wind.x * cosine - wind.z * sine) * speedFactor, wind.y * speedFactor,
        (wind.x * sine + wind.z * cosine) * speedFactor};
}
