// Foliage wind (build/wind/RC_Brief.md step 1): AIR's wind at the crowns of the wind groups (WindAirSampler.cpp), read back
// to the CPU springs (WindSway) a few frames later. Trilinear over the eight cells around each point, leaving out blocked
// cells and cells outside the simulated window; the weight fades to 0 over the window's outer four cells, where the
// ambient wind takes over.
#include "Air.hlsli"

cbuffer WindAirSampleConstants : register(b0)
{
    AirFieldBinding field;
    uint pointCount;
    uint resultIndex;
    uint2 padding;
}

// Three floats per point.
ByteAddressBuffer points : register(t0);

static const float AirFadeCells = 4.0f;

[numthreads(64, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    const uint index = id.x;

    if(index >= pointCount)
    {
        return;
    }

    RWByteAddressBuffer result = ResourceDescriptorHeap[resultIndex];
    float4 sample = float4(0.0f, 0.0f, 0.0f, 0.0f);

    if(field.valid != 0u)
    {
        const float3 position = asfloat(points.Load3(index * 12u));
        // Cell centres sit at (cell + 0.5) * cellSize.
        const float3 coordinate = position * field.inverseCellSize - 0.5f;
        const int3 low = int3(floor(coordinate));
        const float3 fraction = coordinate - float3(low);
        float3 velocity = float3(0.0f, 0.0f, 0.0f);
        float weight = 0.0f;

        for(uint corner = 0; corner < 8u; ++corner)
        {
            const int3 offset = int3(corner & 1u, (corner >> 1u) & 1u, (corner >> 2u) & 1u);
            const int3 cell = low + offset;

            if(!AirContains(field, cell) || (AirObstacle(field, cell) & AirObstacleBlocked) != 0u)
            {
                continue;
            }

            const float3 along = lerp(1.0f - fraction, fraction, float3(offset));
            const float cornerWeight = along.x * along.y * along.z;
            velocity += AirVelocity(field, cell) * cornerWeight;
            weight += cornerWeight;
        }

        if(weight > 1.0e-4f)
        {
            // How deep inside the window the point is, in cells.
            const float3 fromLow = coordinate - float3(field.minimum);
            const float3 fromHigh = float3(field.minimum + int3(field.dimensions)) - 1.0f - coordinate;
            const float depth = min(min(min(fromLow.x, fromLow.y), fromLow.z), min(min(fromHigh.x, fromHigh.y), fromHigh.z));
            sample = float4(velocity / weight, saturate(depth / AirFadeCells) * saturate(weight));
        }
    }

    result.Store4(index * 16u, asuint(sample));
}
