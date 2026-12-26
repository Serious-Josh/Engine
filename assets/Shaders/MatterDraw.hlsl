// Matter MP0 (build/matter/Matter_Design_MP0_Extract.md §10): the particles' soft camera-facing sprites, drawn in the forward
// transparency pass (one draw per volume, in the per-object back-to-front sort) with its dual-source blending. Each fragment carries
// the fog in front of it as glass does (ForwardFog, the same terms) and fades against the opaque depth.
// MP2 (build/matter/RC_Brief_MP2.md): velocity streaks over the shutter's exposure, sprite atlases, droplet lenses (the glass color
// copy), motion vectors where a particle hides what is behind it (PSMatterMotion), the half-resolution soft target (PSMatter's soft
// passes and PSMatterComposite) and the Matter draw modes.
#include "Matter.hlsli"
#include "HazeVisibility.hlsli"

SamplerState matterLinearClamp : register(s1);

// x: the volume's active index this frame, y: 1 when the volume's sorted list is drawn (else its live list), z: the pass
// (MATTER_PASS_SOFT, MATTER_PASS_TRANSMITTANCE; PSMatterComposite: the soft target's light SRV), w: the draw modes' color scale
// (asfloat; 1 / the exposure multiplier: their colors are display values) or (PSMatterComposite) the transmittance SRV.
// mp3c (glass split): x which particles this draw keeps (MATTER_GLASS_*), y the forward pass's front-layer depth SRV (its x: the
// nearest transparent's ForwardFrontOrder, 1 where none), zw that texture's size (render extent; the draw's own extent may be the
// output's).
cbuffer MatterDrawConstants : register(b1)
{
    uint4 matterDraw;
    uint4 matterGlass;
}

// MP3: one row per emitter slot (MatterEmitterParamsGpu): the distance fade.
StructuredBuffer<MatterEmitterParams> matterEmitterParams : register(t2);

static const uint MATTER_GLASS_ALL = 0u;
static const uint MATTER_GLASS_BEHIND = 1u;
static const uint MATTER_GLASS_FRONT = 2u;

#include "MatterForward.hlsli"

// ForwardTransparency.hlsl ForwardFog, as declared there (the sampler renamed); keep them identical.
float4 ForwardFog(float2 uv, float distance)
{
    float3 inScatter = float3(0.0f, 0.0f, 0.0f);
    float transmittance = 1.0f;

    // SkyAerialPerspective.hlsl PSComposite at this distance (its 2D atlas, quadratic slices, kilometres).
    if((forwardFlags & FORWARD_AERIAL) != 0u)
    {
        Texture2D<float4> volume = ResourceDescriptorHeap[forwardAerialVolumeIndex];
        const float4 value = SkyAerialVisible(volume, forwardHazeVisibilityIndex, matterLinearClamp, uv, distance / 1000.0f,
            forwardAerialMaxDistance, forwardAerialSlices, forwardAerialTiles);

        // The composite skips a negligible blend (alpha <= 1e-4).
        if(saturate(1.0f - value.a) > 1.0e-4f)
        {
            inScatter = value.rgb;
            transmittance = value.a;
        }
    }

    // EditorMist.hlsl CSTransparentHazeVolume: slice k holds the haze over [0, near exp(k logPerSlice)); in front of the first
    // slice the haze fades in from none.
    if((forwardFlags & FORWARD_HAZE) != 0u)
    {
        Texture3D<float4> haze = ResourceDescriptorHeap[forwardHazeIndex];
        const float slice = log(max(distance, forwardHazeNear) / forwardHazeNear) / forwardHazeLogPerSlice;
        const float3 coordinate = float3(uv, (min(slice, float(forwardHazeSize.z) - 1.0f) + 0.5f) / float(forwardHazeSize.z));
        float4 value = haze.SampleLevel(matterLinearClamp, coordinate, 0.0f);

        if(distance < forwardHazeNear)
        {
            value = lerp(float4(0.0f, 0.0f, 0.0f, 1.0f), value, distance / forwardHazeNear);
        }

        inScatter = value.rgb + value.a * inScatter;
        transmittance *= value.a;
    }

    return float4(inScatter, transmittance);
}

struct MatterVertex
{
    float4 position : SV_Position;
    // The sprite's coordinates, -1 to 1 across; along a streak x runs to +-(1 + the half segment).
    float2 corner : TEXCOORD0;
    nointerpolation float3 radiance : TEXCOORD1;
    // x: opacity at the centre, y: the particle's distance (m), z: its drawn radius (m), w: blend (1 additive).
    nointerpolation float4 shape : TEXCOORD2;
    nointerpolation uint spriteShape : TEXCOORD3;
    // MP2. x: the streak's half segment in corner units (0: a round sprite), y: the drawn radius in pixels, zw: the motion in pixels
    // (previous - current position, ForwardMotion's convention).
    nointerpolation float4 streak : TEXCOORD4;
    // MP2. x: the sprite atlas (or 0xFFFFFFFF), y: flags (MatterDrawFlags; bits 8-15: the background contrast aid x 255), z: the
    // volume's tier, w: the draw modes' class.
    nointerpolation uint4 extra : TEXCOORD5;
    // MP2: the atlas frame's scale (xy) and offset (zw) in the texture.
    nointerpolation float4 atlas : TEXCOORD6;
};

// MatterVertex::extra.y.
static const uint MATTER_DRAW_MOVING = 1u;
static const uint MATTER_DRAW_LENS = 2u;

// matterDraw.z (VSMatter / PSMatter).
static const uint MATTER_PASS_SOFT = 1u;
static const uint MATTER_PASS_TRANSMITTANCE = 2u;

static const float2 MatterCorners[6] = {float2(-1, -1), float2(1, -1), float2(-1, 1), float2(-1, 1), float2(1, -1), float2(1, 1)};

// MP2 droplet lenses: drops at least this large (m) and at most this far (m) show the refracted scene.
static const float MatterLensRadius = 1.0e-3f;
static const float MatterLensDistance = 2.0f;

MatterVertex VSMatter(uint vertexID : SV_VertexID, uint instanceID : SV_InstanceID)
{
    MatterVertex output;
    const MatterVolume volume = matterVolumes[matterDraw.x];
    RWByteAddressBuffer list = ResourceDescriptorHeap[matterDraw.y != 0u ? matterSorted : MatterNextList(volume)];
    const uint index = list.Load((volume.base + min(instanceID, volume.capacity - 1u)) * 4u);
    const MatterParticle particle = MatterLoad(index);
    const MatterSubstance substance = matterSubstances[particle.substance];
    RWByteAddressBuffer radianceBuffer = ResourceDescriptorHeap[matterRadiance];
    const uint2 packed = radianceBuffer.Load2(index * 8u);
    const float distance = max(length(particle.position), 1.0e-3f);
    // MP1 clusters (§6.6): a particle standing for N real ones. MP3c (Josh's feedback #7d): drawn as a speck, not a soft blob over
    // their whole area: radius x N^(1/4) (a 16-cluster twice, not four times, one grain's size) at MatterClusterOpacity, with the
    // substance's own sprite. Their N grains scatter over a region far wider than one sprite; a blob covering it read as a clump.
    static const float MatterClusterOpacity = 0.6f;
    // MP6: a weather drop's multiplicity is the real drops it stands for; it is drawn as one (a 4-cluster beyond the near range).
    const bool weather = (substance.features & MATTER_FEATURE_WEATHER) != 0u;
    const uint visualMultiplicity = MatterVisualMultiplicity(particle, substance.features);
    float radius = particle.radius * max(substance.drawScale, 0.01f) * sqrt(sqrt(float(visualMultiplicity)));
    float opacity = visualMultiplicity > 1u ? MatterClusterOpacity : 1.0f;

    // MP6 (design §11): the weather volume's outer quarter fades its drops (the clouds' rain veil carries the look beyond it).
    if(weather)
    {
        const float3 extent = abs(particle.position) / max(matterWeatherHalf, 1.0e-3f);
        opacity *= saturate((1.0f - max(extent.x, max(extent.y, extent.z))) / 0.25f);
    }
    // MP3 (steam): a parcel stands for many droplets: a soft puff growing as it spreads (about 0.35 m a second), thinner as it
    // grows. Dense overlap near the nozzle makes the white core.
    const bool parcel = (particle.flags & MATTER_FLAG_PARCEL) != 0u;

    if(parcel)
    {
        radius = max(radius, 0.03f + 0.35f * particle.age);
        opacity = 0.3f / (1.0f + 6.0f * particle.age);
    }

    // MP3: the emitter's distance fade, over the last fifth of its fade distance.
    if(particle.emitterSlot < matterEmitterSlots)
    {
        const float fadeDistance = matterEmitterParams[particle.emitterSlot].fadeDistance;

        if(fadeDistance > 0.0f)
        {
            opacity *= saturate((fadeDistance - length(particle.position)) / (0.2f * fadeDistance));
        }
    }
    const float pixels = radius * matterPixelScale / distance;

    // MD18 (MatterReference::MinimumSize): the smallest sprite drawn; smaller particles are drawn this size with their opacity scaled
    // down by the area they cover, so a drizzle stays visible without brightening.
    // The draw modes show every particle at least 3 pixels across in radius, so a sub-pixel one can be found (the upscaler keeps
    // a mark that size; their colors ignore the opacity).
    const float minimumPixels = matterDrawMode != MATTER_DRAW_LIT ? max(matterMinimumPixels, 3.0f) : matterMinimumPixels;

    if(pixels < minimumPixels)
    {
        const float grow = minimumPixels / max(pixels, 1.0e-4f);
        radius *= grow;
        // MD20: the substance's readability floors the fade (0: physical).
        opacity *= max(1.0f / (grow * grow), substance.readability);
    }

    // Fade in over the first tenth of a second and out over the last tenth of the life.
    const float lifetime = max(substance.lifetime, 1.0e-3f);

    // MP3a glint motes: their own 1-3 s life, faded in and out (MatterGlintFade).
    if(substance.glint != 0u)
    {
        opacity *= MatterGlintFade(particle.seed, lifetime, particle.age);
    }
    else
    {
        opacity *= saturate(particle.age / 0.1f) * saturate((lifetime - particle.age) / (0.1f * lifetime));
    }

    // MP2 streaks (MatterReference::StreakPixels / StreakOpacity): the path the particle sweeps while the shutter is open, from its own
    // velocity only (MP3c, Josh's feedback: a camera pan or orbit is not particle motion; camera motion belongs to motion vectors and
    // the post motion blur, as for every other surface). The sprite becomes a capsule from where it was when the shutter opened to where
    // it is, and keeps its energy: opacity x 2r / (2r + L).
    float3 axisAlong = matterCameraRight.xyz;
    float3 axisAcross = matterCameraUp.xyz;
    float3 centre = particle.position;
    float halfSegment = 0.0f;

    if(substance.streak != 0u && matterStreakSeconds > 0.0f && (visualMultiplicity <= 1u || weather) && !parcel)
    {
        const float3 sweep = particle.velocity * matterStreakSeconds;
        const float2 plane = float2(dot(sweep, matterCameraRight.xyz), dot(sweep, matterCameraUp.xyz));
        const float sweepLength = length(plane);

        if(sweepLength > 0.05f * radius && all(isfinite(sweep)))
        {
            const float2 along = plane / sweepLength;
            axisAlong = matterCameraRight.xyz * along.x + matterCameraUp.xyz * along.y;
            axisAcross = matterCameraUp.xyz * along.x - matterCameraRight.xyz * along.y;
            centre = particle.position - 0.5f * sweep;
            halfSegment = 0.5f * sweepLength / radius;
            // MD20: the readability floors this spread too (0: physical).
            opacity *= max(2.0f * radius / (2.0f * radius + sweepLength), substance.readability);
        }
    }

    const float2 corner = MatterCorners[vertexID % 6u];
    const float3 position = centre + (axisAlong * (corner.x * (1.0f + halfSegment)) + axisAcross * corner.y) * radius;
    output.position = mul(matterDrawViewProjection, float4(position, 1.0f));
    output.corner = float2(corner.x * (1.0f + halfSegment), corner.y);
    output.radiance = float3(f16tof32(packed.x), f16tof32(packed.x >> 16u), f16tof32(packed.y));
   output.shape = float4(opacity, distance, radius, substance.blend == MATTER_BLEND_ADDITIVE ? 1.0f : 0.0f);
    output.spriteShape = parcel ? MATTER_SPRITE_SOFT_DISC : substance.spriteShape;

    // MP2 motion: where the particle was last frame (its position less this frame's velocity step) in the previous view.
    float2 motion = float2(0.0f, 0.0f);
    uint flags = 0u;

    if(matterPreviousValid != 0u)
    {
        const float4 current = mul(matterViewProjection, float4(particle.position, 1.0f));
        const float4 previous = mul(matterPreviousViewProjection, float4(particle.position - particle.velocity * matterFrameSeconds, 1.0f));

        if(current.w > 1.0e-6f && previous.w > 1.0e-6f)
        {
            const float2 currentUV = current.xy / current.w * float2(0.5f, -0.5f) + 0.5f;
            const float2 previousUV = previous.xy / previous.w * float2(0.5f, -0.5f) + 0.5f;
            motion = (previousUV - currentUV) * float2(matterRenderSize);
            flags |= all(isfinite(motion)) ? MATTER_DRAW_MOVING : 0u;
        }
    }

    if(substance.lens != 0u && substance.liquid != 0u && particle.radius >= MatterLensRadius && distance < MatterLensDistance &&
        halfSegment == 0.0f)
    {
        flags |= MATTER_DRAW_LENS;
    }

    output.streak = float4(halfSegment, radius * matterPixelScale / distance, motion);
    // MP6 (design 12.3): the draw modes' per-particle class. Activity: 1 lifted, 2 beaded (Unfold, drips), 3 a parcel (folds when
    // slow), 4 past its emitter's fold distance soon (within a fifth of it). Collision: 1 the depth buffer, 2 AIR's solids, 3 a hero
    // ray, 0 none (Coast tier). Embers: a glowing particle of a substance that can light (its temperature), else 0.
    uint drawClass = 0u;

    if(matterDrawMode == MATTER_DRAW_ACTIVITY)
    {
        const float foldDistance = particle.emitterSlot < matterEmitterSlots ? matterEmitterParams[particle.emitterSlot].foldDistance : 0.0f;
        drawClass = (particle.flags & MATTER_FLAG_LIFTED) != 0u ? 1u : (particle.flags & MATTER_FLAG_UNFOLDED) != 0u ? 2u : parcel ? 3u :
            foldDistance > 0.0f && distance > 0.8f * foldDistance ? 4u : 0u;
    }
    else if(matterDrawMode == MATTER_DRAW_COLLISION)
    {
        drawClass = volume.tier == MATTER_TIER_COAST || substance.glint != 0u ? 0u : (particle.flags & MATTER_FLAG_COLLIDE_RAY) != 0u ? 3u :
            (particle.flags & MATTER_FLAG_COLLIDE_AIR) != 0u ? 2u : 1u;
    }
    else if(matterDrawMode == MATTER_DRAW_EMBERS)
    {
        drawClass = (substance.features & MATTER_FEATURE_LIGHT) != 0u ? asuint(particle.temperature) : 0u;
    }

    // MP6 feedback 2: the substance's background contrast aid rides in the flags' bits 8-15.
    flags |= uint(saturate(substance.backgroundContrast) * 255.0f + 0.5f) << 8u;
    output.extra = uint4(halfSegment == 0.0f && !parcel ? substance.spriteTexture : 0xFFFFFFFFu, flags, volume.tier, drawClass);

    // The atlas frame: one of its cells, chosen by the particle's seed (fixed for its life).
    const uint columns = max(substance.atlasColumns, 1u);
    const uint rows = max(substance.atlasRows, 1u);
    const uint frame = MatterHash(particle.seed ^ 0x51ED270Bu) % (columns * rows);
    const float2 scale = float2(1.0f / float(columns), 1.0f / float(rows));
    output.atlas = float4(scale, float2(float(frame % columns), float(frame / columns)) * scale);
    return output;
}

struct MatterFragment
{
    float4 light : SV_Target0;
    float4 transmittance : SV_Target1;
};

// The Matter draw modes' heat ramp (0 blue, 0.5 green, 1 red).
float3 MatterHeat(float value)
{
    const float t = saturate(value);
    return saturate(float3(2.0f * t - 0.5f, 1.0f - abs(2.0f * t - 1.0f) * 1.2f + 0.2f, 1.5f - 2.0f * t));
}

// The sprite's coverage at the fragment (its procedural shape, or its atlas frame's alpha), and the atlas's tint.
float MatterCoverage(MatterVertex input, out float3 tint)
{
    tint = float3(1.0f, 1.0f, 1.0f);
    // A streak is a capsule: the distance to its centre segment.
    const float2 corner = float2(max(abs(input.corner.x) - input.streak.x, 0.0f), input.corner.y);
    const float r = length(corner);

    if(input.extra.x != 0xFFFFFFFFu)
    {
        Texture2D<float4> atlas = ResourceDescriptorHeap[NonUniformResourceIndex(input.extra.x)];
        const float4 texel = atlas.Sample(matterLinearClamp, input.atlas.zw + (input.corner * float2(0.5f, -0.5f) + 0.5f) * input.atlas.xy);
        tint = texel.rgb;
        return texel.a * (1.0f - smoothstep(0.9f, 1.0f, max(abs(input.corner.x), abs(input.corner.y))));
    }

    if(input.spriteShape == MATTER_SPRITE_HARD_DISC)
    {
        return 1.0f - smoothstep(0.85f, 1.0f, r);
    }

    if(input.spriteShape == MATTER_SPRITE_FLAKE)
    {
        // Six soft arms.
        const float angle = atan2(corner.y, corner.x);
        const float arms = 0.55f + 0.45f * abs(cos(3.0f * angle));
        return 1.0f - smoothstep(0.6f * arms, arms, r);
    }

    const float soft = saturate(1.0f - r * r);
    return soft * soft;
}

// The fragment's opacity (alpha) against the opaque scene, its screen uv and the atlas tint; pixel: the render-extent pixel whose
// depth it fades against (the soft target's fragments take the top-left pixel of their 2 x 2).
float MatterFragmentAlpha(MatterVertex input, out float2 uv, out float3 tint)
{
    float coverage = MatterCoverage(input, tint);
    const bool soft = (matterDraw.z & MATTER_PASS_SOFT) != 0u;
    const uint2 softSize = (forwardRenderSize + 1u) / 2u;
    const uint2 pixel = soft ? min(uint2(input.position.xy) * 2u, forwardRenderSize - 1u) : uint2(input.position.xy);
    uv = soft ? input.position.xy / float2(softSize) : (float2(pixel) + 0.5f) / float2(forwardRenderSize);

    // mp3c glass split: the nearest glass at this pixel (the front-layer depth, render extent) decides which recording draws the
    // fragment: behind it, the one before upscaling (refracted, tinted, frosted by the glass drawn over it); in front of it (or
    // where there is no glass), the one after upscaling. Device depths compare across the two (the same projection, unjittered
    // or not: the jitter moves x and y only). ForwardFrontOrder: -depth (reversed Z), so a smaller order is nearer.
    if(matterGlass.x != MATTER_GLASS_ALL)
    {
        Texture2D<float2> frontDepth = ResourceDescriptorHeap[matterGlass.y];
        const uint2 glassPixel = min(uint2(uv * float2(matterGlass.zw)), matterGlass.zw - 1u);
        const float glassOrder = frontDepth.Load(int3(glassPixel, 0)).x;
        const bool behind = -input.position.z > glassOrder;

        if(behind != (matterGlass.x == MATTER_GLASS_BEHIND))
        {
            discard;
        }
    }

    // Soft against the opaque scene: fade out as the sprite nears the surface behind it (and hidden behind it: the soft target has
    // no depth test).
    Texture2D<float> depthTexture = ResourceDescriptorHeap[forwardDepthIndex];
    const float depth = depthTexture.Load(int3(min(pixel, forwardRenderSize - 1u), 0));

    if(depth > 0.0f)
    {
        const float2 depthUV = (float2(pixel) + 0.5f) / float2(forwardRenderSize);
        const float4 world = mul(forwardInverseViewProjection, float4(depthUV.x * 2.0f - 1.0f, 1.0f - depthUV.y * 2.0f, depth, 1.0f));
        const float sceneDistance = length(world.xyz / world.w - forwardCameraPosition);
        coverage *= saturate((sceneDistance - input.shape.y) / max(2.0f * input.shape.z, 0.02f));
    }

    return saturate(coverage * input.shape.x);
}

MatterFragment PSMatter(MatterVertex input)
{
    MatterFragment output;
    float2 uv;
    float3 tint;
    const float alpha = MatterFragmentAlpha(input, uv, tint);

    if(alpha <= 1.0e-4f)
    {
        discard;
    }

    // MP2 draw modes: the volume's fill (count heat), each sprite layer adding a little (overdraw heat), the volume's tier.
    if(matterDrawMode != MATTER_DRAW_LIT)
    {
        static const float3 TierColors[4] = {float3(0.1f, 0.8f, 0.1f), float3(0.9f, 0.8f, 0.1f), float3(0.9f, 0.4f, 0.05f),
            float3(0.2f, 0.4f, 1.0f)};
        const MatterVolume volume = matterVolumes[matterDraw.x];
        const bool transmittancePass = (matterDraw.z & MATTER_PASS_TRANSMITTANCE) != 0u;
        const float displayScale = asfloat(matterDraw.w) > 0.0f ? asfloat(matterDraw.w) : 1.0f;
        // The sprite's shape only (not its opacity: MD18 fades a sub-pixel particle to a percent, and the modes show where they are).
        const float shape = saturate(alpha / max(input.shape.x, 1.0e-4f));

        if(matterDrawMode == MATTER_DRAW_OVERDRAW)
        {
            output.light = float4(transmittancePass ? 0.0f.xxx : float3(0.15f, 0.07f, 0.02f) * shape * displayScale,
                0.0f);
            output.transmittance = float4(1.0f, 1.0f, 1.0f, 1.0f);
            return output;
        }

        float3 color = matterDrawMode == MATTER_DRAW_COUNT ? MatterHeat(volume.fill) : TierColors[min(input.extra.z, 3u)];

        // MP6: activity (grey idle, orange lifted, cyan beaded, white parcel, violet folding soon), collision (green depth, yellow AIR,
        // magenta ray, grey none), embers (grey not glowing; the glow's heat ramp from 800 K to 2000 K).
        if(matterDrawMode == MATTER_DRAW_ACTIVITY)
        {
            static const float3 ActivityColors[5] = {float3(0.25f, 0.25f, 0.25f), float3(1.0f, 0.5f, 0.1f), float3(0.1f, 0.8f, 1.0f),
                float3(0.95f, 0.95f, 0.95f), float3(0.7f, 0.3f, 1.0f)};
            color = ActivityColors[min(input.extra.w, 4u)];
        }
        else if(matterDrawMode == MATTER_DRAW_COLLISION)
        {
            static const float3 CollisionColors[4] = {float3(0.3f, 0.3f, 0.3f), float3(0.1f, 0.85f, 0.2f), float3(0.95f, 0.85f, 0.1f),
                float3(1.0f, 0.2f, 0.9f)};
            color = CollisionColors[min(input.extra.w, 3u)];
        }
        else if(matterDrawMode == MATTER_DRAW_EMBERS)
        {
            const float temperature = asfloat(input.extra.w);
            color = temperature > 800.0f ? MatterHeat(saturate((temperature - 800.0f) / 1200.0f)) : float3(0.2f, 0.2f, 0.2f);
        }

        const float a = shape * 0.8f;
        output.light = float4(transmittancePass ? 0.0f.xxx : color * a * displayScale, 0.0f);
        output.transmittance = float4((1.0f - a).xxx, 1.0f);
        return output;
    }

    // The fog in front of the particle, as glass takes it: src0 = tau a L + a I over the fogged background, src1 = 1 - a. Additive
    // particles add their fogged light and hide nothing.
    const float4 fog = ForwardFog(uv, input.shape.y);
    float3 radiance = input.radiance * tint;

    // MP2 droplet lenses: a near drop is a tiny ball lens; the scene behind it shows through it inverted and shrunk (the glass color
    // copy, taken before this volume), plus its reflection at the rim (Schlick, water).
    if((input.extra.y & MATTER_DRAW_LENS) != 0u && forwardSceneColorLevels > 0u && (matterDraw.z & MATTER_PASS_SOFT) == 0u)
    {
        Texture2D<float4> sceneColor = ResourceDescriptorHeap[forwardSceneColorIndices.x];
        const float2 offset = float2(input.corner.x, -input.corner.y) * input.streak.y;
        const float2 centrePixel = input.position.xy - offset;
        const float2 lensUV = saturate((centrePixel - 3.0f * offset) / float2(forwardRenderSize));
        const float3 behind = sceneColor.SampleLevel(matterLinearClamp, lensUV, 0.0f).rgb;
        const float r = saturate(length(input.corner));
        const float fresnel = 0.02f + 0.98f * pow(r, 5.0f);
        radiance = (1.0f - fresnel) * behind + radiance;
    }

    // MP6 feedback 2 (non-physical, the substance's background contrast aid): over a background brighter than itself the particle is
    // darkened to at most (1 - 0.6 x the aid) of the background's luminance (the glass color copy's 4 x 4 level around it, taken
    // before this volume), so a sunlit drop still reads over a sunlit pale floor. Over a darker background nothing changes.
    const float contrast = float((input.extra.y >> 8u) & 0xFFu) / 255.0f;

    if(contrast > 0.0f && forwardSceneColorLevels > 2u && (matterDraw.z & MATTER_PASS_SOFT) == 0u)
    {
        // The copy's levels are separate textures (level 2: a quarter of the render size).
        Texture2D<float4> sceneColor = ResourceDescriptorHeap[forwardSceneColorIndices.z];
        static const float3 LuminanceWeights = float3(0.2126f, 0.7152f, 0.0722f);
        const float background = dot(sceneColor.SampleLevel(matterLinearClamp, uv, 0.0f).rgb, LuminanceWeights);
        const float own = dot(radiance, LuminanceWeights);
        const float limit = background * (1.0f - 0.6f * contrast);

        if(own > limit)
        {
            radiance *= limit / max(own, 1.0e-6f);
        }
    }

    const float3 light = fog.w * alpha * radiance;

    if((matterDraw.z & MATTER_PASS_TRANSMITTANCE) != 0u)
    {
        output.light = float4(0.0f, 0.0f, 0.0f, 0.0f);
        output.transmittance = float4(input.shape.w > 0.5f ? 1.0f.xxx : (1.0f - alpha).xxx, 1.0f);
        return output;
    }

    if(input.shape.w > 0.5f)
    {
        output.light = float4(light, 0.0f);
        output.transmittance = float4(1.0f, 1.0f, 1.0f, 1.0f);
    }
    else
    {
        output.light = float4(light + alpha * fog.rgb, 0.0f);
        output.transmittance = float4((1.0f - alpha).xxx, 1.0f);
    }

    return output;
}

// MP2 (F2): where the sprite hides most of what is behind it, its motion replaces the background's in the front-layer motion target
// (Super Resolution's and Ray Reconstruction's motion vectors). Alpha selects (straight-alpha "over").
float4 PSMatterMotion(MatterVertex input) : SV_Target0
{
    float2 uv;
    float3 tint;
    const float alpha = MatterFragmentAlpha(input, uv, tint);
    const bool hides = input.shape.w < 0.5f && alpha > forwardMotionThreshold && (input.extra.y & MATTER_DRAW_MOVING) != 0u;

    if(!hides)
    {
        discard;
    }

    return float4(input.streak.zw, 0.0f, 1.0f);
}

// MP2 half-resolution soft target: a full-screen triangle that composites the soft target's light and transmittance (drawn at half
// the render extent) over the color, in the volume's sort place. Depth-aware: of the four half-resolution texels around the pixel,
// those whose depth (their top-left render pixel's, as they faded against it) differs from the pixel's count less.
struct MatterCompositeVertex
{
    float4 position : SV_Position;
};

MatterCompositeVertex VSMatterComposite(uint vertexID : SV_VertexID)
{
    MatterCompositeVertex output;
    const float2 uv = float2((vertexID << 1u) & 2u, vertexID & 2u);
    output.position = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return output;
}

float MatterLinearDistance(float depth, uint2 pixel)
{
    if(depth <= 0.0f)
    {
        return 1.0e6f;
    }

    const float2 uv = (float2(pixel) + 0.5f) / float2(forwardRenderSize);
    const float4 world = mul(forwardInverseViewProjection, float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, depth, 1.0f));
    return length(world.xyz / world.w - forwardCameraPosition);
}

MatterFragment PSMatterComposite(MatterCompositeVertex input)
{
    MatterFragment output;
    Texture2D<float4> softLight = ResourceDescriptorHeap[matterDraw.z];
    Texture2D<float4> softTransmittance = ResourceDescriptorHeap[matterDraw.w];
    Texture2D<float> depthTexture = ResourceDescriptorHeap[forwardDepthIndex];
    const int2 softSize = int2((forwardRenderSize + 1u) / 2u);
    const uint2 pixel = uint2(input.position.xy);
    const float pixelDistance = MatterLinearDistance(depthTexture.Load(int3(pixel, 0)), pixel);
    // The bilinear footprint in the half-resolution target.
    const float2 position = (float2(pixel) + 0.5f) * 0.5f - 0.5f;
    const int2 base = int2(floor(position));
    const float2 f = position - float2(base);
    float3 light = float3(0.0f, 0.0f, 0.0f);
    float transmittance = 0.0f;
    float weights = 0.0f;

    [unroll]
    for(int tap = 0; tap < 4; ++tap)
    {
        const int2 texel = clamp(base + int2(tap & 1, tap >> 1), int2(0, 0), softSize - 1);
        const float bilinear = ((tap & 1) != 0 ? f.x : 1.0f - f.x) * ((tap >> 1) != 0 ? f.y : 1.0f - f.y);
        const uint2 texelPixel = min(uint2(texel) * 2u, forwardRenderSize - 1u);
        const float texelDistance = MatterLinearDistance(depthTexture.Load(int3(texelPixel, 0)), texelPixel);
        const float similarity = 1.0f / (1.0f + abs(texelDistance - pixelDistance) / max(0.02f * pixelDistance, 0.05f));
        const float weight = max(bilinear, 1.0e-3f) * similarity * similarity;
        light += softLight.Load(int3(texel, 0)).rgb * weight;
        transmittance += softTransmittance.Load(int3(texel, 0)).r * weight;
        weights += weight;
    }

    light /= max(weights, 1.0e-6f);
    transmittance = weights > 0.0f ? saturate(transmittance / weights) : 1.0f;

    if(transmittance > 0.9999f && all(light <= 0.0f))
    {
        discard;
    }

    output.light = float4(light, 0.0f);
    output.transmittance = float4(transmittance.xxx, 1.0f);
    return output;
}
