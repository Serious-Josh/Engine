// Daylight haze blocked by rooms (HazeVisibilityPass.h; HazeVisibility.hlsli describes the volume).
//   CSTrace      per froxel: rays toward the sky and the sun (or moon) from a point of the froxel, averaged into the reprojected history
//   CSIntegrate  per column: the weights of each slice and their running mean from the camera
// The haze of a closed room is lit by neither; the air at a window or a door sees the sky, and the sun through it.

#include "SceneDepth.hlsli"
#include "SceneRayMask.hlsli"
#include "HazeVisibility.hlsli"

cbuffer HazeVisibilityConstants : register(b0)
{
    // The unjittered camera's, and the previous frame's world to clip.
    row_major float4x4 inverseViewProjection;
    row_major float4x4 previousViewProjection;

    float3 cameraPosition;
    uint frameIndex;

    float3 previousCameraPosition;
    uint historyValid;

    // Toward the sun, or the moon while the sun is down.
    float3 directionToLight;
    // The air's extinction per metre at the camera.
    float extinction;

    uint depthIndex;
    uint previousIndex;
    uint tracedIndex;
    uint outputIndex;

    // The sky openness from which air starts to count as outdoors, and from which it fully does.
    float openLow;
    float openHigh;
    uint2 padding;
}

RaytracingAccelerationStructure scene : register(t0);
SamplerState linearClamp : register(s0);

// The history's length in frames, and the rays a froxel with little history takes toward the sky.
static const float HISTORY_FRAMES = 32.0f;
static const uint NEW_FROXEL_RAYS = 4u;
static const float SKY_RAY_LENGTH = 300.0f;
static const float SUN_RAY_LENGTH = 2000.0f;

uint Hash(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

float Unit(uint hash)
{
    return float(hash >> 8) * (1.0f / 16777216.0f);
}

float3 ViewDirection(float2 uv)
{
    const float4 world = mul(inverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, SCENE_DEPTH_FAR, 1.0f));
    return normalize(world.xyz / world.w - cameraPosition);
}

bool Open(float3 origin, float3 direction, float length)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.001f;
    ray.TMax = length;
    // As the mist's sun rays: cutouts count as solid, glass (not in the mask) lets the light in.
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(scene, RAY_FLAG_NONE, SCENE_RAY_MASK, ray);
    query.Proceed();
    return query.CommittedStatus() == COMMITTED_NOTHING;
}

// The traced volume: x the sky openness (cosine-weighted over the upper hemisphere), y the sun's visibility, z the history's length
// over HISTORY_FRAMES.
[numthreads(4, 4, 4)]
void CSTrace(uint3 froxel : SV_DispatchThreadID)
{
    if(any(froxel >= HAZE_VISIBILITY_SIZE))
    {
        return;
    }

    // Each froxel walks the same low-discrepancy sequences (the plastic constant's) from its own start.
    const uint seed = Hash(froxel.x + HAZE_VISIBILITY_SIZE.x * (froxel.y + HAZE_VISIBILITY_SIZE.y * froxel.z) + 1u);
    const float frame = float(frameIndex % 4096u);
    const float3 jitter = frac(float3(Unit(seed), Unit(Hash(seed)), Unit(Hash(seed + 1u))) +
        frame * float3(0.8191725134f, 0.6710436067f, 0.5497004779f));
    const float2 uv = (float2(froxel.xy) + jitter.xy) / float2(HAZE_VISIBILITY_SIZE.xy);
    const float3 direction = ViewDirection(uv);
    const float wanted = HazeVisibilityDistance(float(froxel.z) + jitter.z);
    float distance = wanted;

    // Never behind what the pixel sees: the air there is hidden, and would leak daylight from behind a wall into the room.
    Texture2D<float> depthTexture = ResourceDescriptorHeap[depthIndex];
    uint width;
    uint height;
    depthTexture.GetDimensions(width, height);
    const float depth = depthTexture.Load(int3(min(uint2(uv * float2(float(width), float(height))), uint2(width, height) - 1u), 0));

    if(SceneDepthIsSurface(depth))
    {
        const float4 world = mul(inverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f));
        const float surface = length(world.xyz / world.w - cameraPosition);
        distance = min(distance, max(surface - clamp(0.03f * surface, 0.02f, 0.25f), 0.0f));
    }

    const float3 origin = cameraPosition + direction * distance;

    // The history, at the froxel's centre.
    float3 history = float3(0.0f, 0.0f, 0.0f);

    if(historyValid != 0u)
    {
        const float2 centreUV = (float2(froxel.xy) + 0.5f) / float2(HAZE_VISIBILITY_SIZE.xy);
        const float3 centre = cameraPosition + ViewDirection(centreUV) * HazeVisibilityDistance(float(froxel.z) + 0.5f);
        const float4 clip = mul(previousViewProjection, float4(centre, 1.0f));

        if(clip.w > 0.0f)
        {
            const float2 previousUV = float2(clip.x / clip.w * 0.5f + 0.5f, 0.5f - clip.y / clip.w * 0.5f);

            if(all(previousUV >= 0.0f) && all(previousUV <= 1.0f))
            {
                Texture3D<float4> previous = ResourceDescriptorHeap[previousIndex];
                history = previous.SampleLevel(linearClamp, float3(previousUV,
                    HazeVisibilitySlice(length(centre - previousCameraPosition)) / float(HAZE_VISIBILITY_SIZE.z)), 0.0f).xyz;
            }
        }
    }

    float frames = history.z * HISTORY_FRAMES;

    // A froxel behind a surface holds the air in front of it, so what it remembers is soon wrong when the camera moves.
    if(distance < 0.8f * wanted)
    {
        frames = min(frames, 12.0f);
    }

    const uint rays = frames < 4.0f ? NEW_FROXEL_RAYS : 1u;
    float openness = 0.0f;

    for(uint index = 0u; index < rays; ++index)
    {
        // Cosine-weighted about +y.
        const float2 sequence = frac(float2(Unit(Hash(seed + 2u)), Unit(Hash(seed + 3u))) +
            (frame * float(NEW_FROXEL_RAYS) + float(index)) * float2(0.7548776662f, 0.5698402910f));
        const float sine = sqrt(sequence.x);
        const float angle = 6.2831853f * sequence.y;
        openness += Open(origin, float3(sine * cos(angle), sqrt(1.0f - sequence.x), sine * sin(angle)), SKY_RAY_LENGTH) ? 1.0f : 0.0f;
    }

    openness /= float(rays);
    const float sun = directionToLight.y > -0.05f && Open(origin, directionToLight, SUN_RAY_LENGTH) ? 1.0f : 0.0f;
    const float length = min(frames + 1.0f, HISTORY_FRAMES);
    RWTexture3D<unorm float4> traced = ResourceDescriptorHeap[tracedIndex];
    traced[froxel] = float4(lerp(history.xy, float2(openness, sun), 1.0f / length), length / HISTORY_FRAMES, 0.0f);
}

[numthreads(8, 8, 1)]
void CSIntegrate(uint3 thread : SV_DispatchThreadID)
{
    if(any(thread.xy >= HAZE_VISIBILITY_SIZE.xy))
    {
        return;
    }

    Texture3D<float4> traced = ResourceDescriptorHeap[tracedIndex];
    RWTexture3D<unorm float4> output = ResourceDescriptorHeap[outputIndex];
    const int2 last = int2(HAZE_VISIBILITY_SIZE.xy) - 1;
    float2 seen = float2(0.0f, 0.0f);
    float total = 0.0f;
    float start = 0.0f;

    for(uint slice = 0u; slice < HAZE_VISIBILITY_SIZE.z; ++slice)
    {
        // A 3 x 3 tent across the columns: the openness of few rays is noisy.
        float2 visibility = float2(0.0f, 0.0f);

        [unroll]
        for(int tap = 0; tap < 9; ++tap)
        {
            const int2 offset = int2(tap % 3, tap / 3) - 1;
            const float weight = (offset.x == 0 ? 0.5f : 0.25f) * (offset.y == 0 ? 0.5f : 0.25f);
            visibility += weight * traced.Load(int4(clamp(int2(thread.xy) + offset, int2(0, 0), last), slice, 0)).xy;
        }

        // Air that sees enough of the sky is outdoors and keeps all its haze, as without this volume; elsewhere only sunbeams do.
        const float sky = smoothstep(openLow, openHigh, visibility.x);
        const float2 weights = float2(sky, max(visibility.y, sky));
        // The slice's share of what the column scatters toward the camera.
        const float end = HazeVisibilityDistance(float(slice + 1u));
        const float share = extinction * end > 1.0e-3f ? exp(-extinction * start) - exp(-extinction * end) : extinction * (end - start);
        const float positive = max(share, 1.0e-12f * (end - start));
        seen += positive * weights;
        total += positive;
        output[uint3(thread.xy, slice)] = float4(seen / total, weights);
        start = end;
    }
}
