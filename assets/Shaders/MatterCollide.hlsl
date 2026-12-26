// Matter MP1 (build/matter/RC_Brief_MP1.md §7, MD7): the hero particles' ray queries. On the frame list after AIR's split (the TLAS is
// complete only there: the update may run on AIR's compute queue), before the light pass. Each request (CSMatterUpdate, at most
// MATTER_RAY_BUDGET a frame) traces the particle's move of this frame against the TLAS (the scene's opaque instances and the
// transparents' 0x04 instances, so rain meets windows); a hit puts it on the surface and gives it the substance's response. Two
// side rays parallel to the first give the surface's normal (only on a hit).
#include "Matter.hlsli"
#include "SceneRayMask.hlsli"

RaytracingAccelerationStructure matterScene : register(t2);

cbuffer MatterRootConstants : register(b1)
{
    uint4 matterRoot;
}

// The distance to the first surface along a ray (world origin) among the instances `mask` names, or -1.
float MatterTraceMask(float3 origin, float3 direction, float length, uint mask)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0f;
    ray.TMax = length;
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> query;
    query.TraceRayInline(matterScene, RAY_FLAG_NONE, mask, ray);

    while(query.Proceed())
    {
    }

    return query.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? query.CommittedRayT() : -1.0f;
}

// The opaque instances and the transparents' (0x04).
float MatterTrace(float3 origin, float3 direction, float length)
{
    return MatterTraceMask(origin, direction, length, SCENE_RAY_MASK | 0x04u);
}

// CSMatterRayCollide: one thread per ray request (indirect, CSMatterCounters).
[numthreads(MATTER_THREADS, 1, 1)]
void CSMatterRayCollide(uint3 id : SV_DispatchThreadID)
{
    // The arguments buffer is this dispatch's indirect-argument source: the count comes from the state buffer (CSMatterCounters).
    RWByteAddressBuffer counts = ResourceDescriptorHeap[matterVolumeState];
    const uint requests = min(counts.Load(MatterGlobalAddress(MATTER_GLOBAL_RAYS)), MATTER_RAY_BUDGET);

    if(id.x >= requests || matterRayRequests == 0xFFFFFFFFu)
    {
        return;
    }

    RWByteAddressBuffer buffer = ResourceDescriptorHeap[matterRayRequests];
    const uint4 request = buffer.Load4(id.x * MATTER_RAY_REQUEST_BYTES);
    const uint index = request.x;
    const float3 start = asfloat(request.yzw);
    MatterParticle particle = MatterLoad(index);
    const float3 move = particle.position - start;
    const float distance = length(move);

    if(distance < 1.0e-5f || !all(isfinite(move)))
    {
        return;
    }

    const float3 direction = move / distance;
    const float3 origin = start + matterCameraPosition;
    const float reach = distance + particle.radius;
    const float t = MatterTrace(origin, direction, reach);

    if(t < 0.0f)
    {
        return;
    }

    // The surface's normal from two parallel rays a centimetre to the sides.
    const float3 helper = abs(direction.y) < 0.99f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
    const float3 side0 = normalize(cross(helper, direction)) * 0.01f;
    const float3 side1 = normalize(cross(direction, side0)) * 0.01f;
    const float3 hit = origin + direction * t;
    const float t0 = MatterTrace(origin + side0, direction, reach + 0.1f);
    const float t1 = MatterTrace(origin + side1, direction, reach + 0.1f);
    float3 normal = -direction;

    if(t0 >= 0.0f && t1 >= 0.0f)
    {
        const float3 candidate = cross(origin + side0 + direction * t0 - hit, origin + side1 + direction * t1 - hit);

        if(dot(candidate, candidate) > 1.0e-12f)
        {
            normal = normalize(candidate);
            normal = dot(normal, direction) > 0.0f ? -normal : normal;
        }
    }

    const MatterSubstance substance = matterSubstances[particle.substance];
    const float impactSpeed = -dot(particle.velocity, normal);
    const uint seed = index ^ (matterFrameSeed * 0x27D4EB2Fu);
    particle.position = hit - matterCameraPosition + normal * (particle.radius * 1.01f + 1.0e-3f);
    RWByteAddressBuffer state = ResourceDescriptorHeap[matterVolumeState];
    state.InterlockedAdd((particle.volumeSlot * MATTER_STATE_WORDS + MATTER_STATE_RAY_COLLIDED) * 4u, 1u);
    // MP4 (MD16): a hit on glass (a ray against the transparents alone meets the same point) leaves its deposit on a paint canvas.
    bool glass = false;

    if(MatterSurfacesLive() && substance.depositChannel != 0u)
    {
        const float tGlass = MatterTraceMask(origin, direction, reach, 0x04u);
        glass = tGlass >= 0.0f && abs(tGlass - t) < 1.0e-3f;
    }

    // MP5 (MD12): the hero ray's impact for the audio cells (read back with the next frame's).
    MatterAudioImpact(hit, particle.substance, substance, particle.temperature, 1u, impactSpeed, particle.mass, particle.multiplicity,
        seed ^ 0x9E3779B9u, true);

    if(MatterRespond(particle, substance, normal, 1u) == MATTER_RESPONSE_SHATTERED)
    {
        // Out of the depth buffer's sight the splash is not spawned: the drop ends here (invisible from now: its age is past its
        // life, and the next update frees it). MP4: its whole mass is the deposit.
        if(glass)
        {
            MatterCanvasDab(hit, normal, particle.radius * 2.0f, substance, particle.mass, seed);
        }
        else
        {
            MatterDeposit(hit, substance, particle.mass, seed);
        }

        particle.age = substance.lifetime + 1.0f;
        particle.velocity = float3(0.0f, 0.0f, 0.0f);
        state.InterlockedAdd((particle.volumeSlot * MATTER_STATE_WORDS + MATTER_STATE_RAY_SPLASHES) * 4u, 1u);
    }
    else if(!glass && (impactSpeed > MATTER_MARK_IMPACT_SPEED || (particle.flags & MATTER_FLAG_RESTING) != 0u))
    {
        MatterMark(hit, normal, substance, particle.emitterSlot, seed);
    }

    MatterStore(index, particle);
}

// MP6 (design §11): the weather volume's shelter grid, one thread per column (MatterReference::ShelterColumns square), on the frame
// list (the TLAS is complete only here). From the column's centre on the volume's roof: a ray back up against the fall to 2 km (a hit:
// the sky is blocked above the roof, so nothing spawns in the column and a drop entering it ends) and a ray down along the fall through
// the volume (its first surface: the height below which a drop in the column is under cover; glass counts). matterRoot.x: the grid
// buffer to write (the next frame's simulation reads it).
[numthreads(64, 1, 1)]
void CSMatterWeatherShelter(uint3 id : SV_DispatchThreadID)
{
    const uint columns = matterWeatherColumns;

    if(id.x >= columns * columns || matterRoot.x == 0xFFFFFFFFu || matterWeatherFall.y > -1.0e-3f)
    {
        return;
    }

    const uint2 column = uint2(id.x % columns, id.x / columns);
    const float2 centre = matterWeatherOrigin + (float2(column) + 0.5f) * matterWeatherCell;
    const float3 roof = float3(centre.x, matterWeatherTop, centre.y);
    const float3 fall = matterWeatherFall;
    float height = -1.0e30f;

    if(MatterTrace(roof, -fall, 2000.0f) >= 0.0f)
    {
        height = 1.0e30f;
    }
    else
    {
        const float depth = (2.0f * matterWeatherHalf.y + 2.0f) / max(-fall.y, 0.05f);
        const float t = MatterTrace(roof, fall, depth);

        if(t >= 0.0f)
        {
            height = roof.y + t * fall.y;
        }
    }

    RWByteAddressBuffer shelter = ResourceDescriptorHeap[matterRoot.x];
    shelter.Store(id.x * 4u, asuint(height));
}
