#ifndef ENGINE_AREA_LIGHT_LTC
#define ENGINE_AREA_LIGHT_LTC

// Area lights (A3, decision AL4): Ray Tracing (Legacy) mode's Area Light shading. Each OpenPBR lobe integrates the panel's
// light with a linearly transformed cosine (Heitz, Dupuy, Hill and Neubelt 2016):
// - Diffuse: the exact clamped-cosine integral of the panel polygon (the identity transform, Lambert's polygon formula), times
//   the diffuse lobe's value along the polygon's vector irradiance.
// - Base and coat specular: the GGX LTC (AreaLightLtcTable.hlsli, our own fit) gives the share I of the lobe that the polygon
//   covers and the lobe's mean direction w over it; the light is f(w) cos(w) / D_LTC(w) I L, the ratio estimator, exact when the
//   LTC matches the lobe and robust where it does not (Fresnel, layering, multiple scatter are the BSDF's own at w).
// - Fuzz: OpenPBR's own sheen LTC (Zeltner et al. 2022), so its integral is exact: tint I L.
// Barn doors clip the polygon by the plane through the shading point and each flap's free edge (where the point lies outside the
// flap's plane); the horizon clip is the LTC's own. Spread is the panel's profile towards the point (EEVEE's approximation);
// the source texture is read where w meets the panel, at a level set by the lobe's footprint (Heitz 2016 section 5 in spirit),
// and the diffuse lobe takes the texture's average. Shadowing is the caller's (AreaLightShadowRatio).

#include "AreaLightLtcTable.hlsli"

static const uint AREA_LIGHT_LTC_MAX_VERTICES = 12u;
static const float AREA_LIGHT_LTC_PI = 3.14159265358979f;

struct AreaLightPolygon
{
    float3 vertices[AREA_LIGHT_LTC_MAX_VERTICES];
    uint count;
};

// Sutherland-Hodgman against the plane through the origin with normal `normal`, keeping dot(v, normal) >= 0.
AreaLightPolygon AreaLightClipPolygon(AreaLightPolygon polygon, float3 normal)
{
    AreaLightPolygon clipped;
    clipped.count = 0u;
    [unroll]
    for(uint init = 0u; init < AREA_LIGHT_LTC_MAX_VERTICES; ++init)
    {
        clipped.vertices[init] = float3(0.0f, 0.0f, 0.0f);
    }

    [loop]
    for(uint index = 0u; index < polygon.count; ++index)
    {
        const float3 current = polygon.vertices[index];
        const float3 next = polygon.vertices[index + 1u < polygon.count ? index + 1u : 0u];
        const float currentSide = dot(current, normal);
        const float nextSide = dot(next, normal);

        if(currentSide >= 0.0f && clipped.count < AREA_LIGHT_LTC_MAX_VERTICES)
        {
            clipped.vertices[clipped.count++] = current;
        }

        if((currentSide >= 0.0f) != (nextSide >= 0.0f) && clipped.count < AREA_LIGHT_LTC_MAX_VERTICES)
        {
            const float t = currentSide / (currentSide - nextSide);
            clipped.vertices[clipped.count++] = lerp(current, next, t);
        }
    }

    return clipped;
}

// M^-1 of the GGX LTC for n.v and alpha, bilinear in the table (rows by perceptual roughness sqrt(alpha)).
float3x3 AreaLightLtcGgxInverse(float normalDotView, float alpha)
{
    const float last = float(AREA_LIGHT_LTC_SIZE - 1u);
    const float column = sqrt(saturate(1.0f - normalDotView)) * last;
    const float row = sqrt(saturate(alpha)) * last;
    const uint column0 = min(uint(column), AREA_LIGHT_LTC_SIZE - 2u);
    const uint row0 = min(uint(row), AREA_LIGHT_LTC_SIZE - 2u);
    const float fx = saturate(column - float(column0));
    const float fy = saturate(row - float(row0));
    const float4 e00 = AREA_LIGHT_LTC_GGX[row0 * AREA_LIGHT_LTC_SIZE + column0];
    const float4 e01 = AREA_LIGHT_LTC_GGX[row0 * AREA_LIGHT_LTC_SIZE + column0 + 1u];
    const float4 e10 = AREA_LIGHT_LTC_GGX[(row0 + 1u) * AREA_LIGHT_LTC_SIZE + column0];
    const float4 e11 = AREA_LIGHT_LTC_GGX[(row0 + 1u) * AREA_LIGHT_LTC_SIZE + column0 + 1u];
    const float4 e = lerp(lerp(e00, e01, fx), lerp(e10, e11, fx), fy);
    return float3x3(e.x, 0.0f, e.y, 0.0f, e.z, 0.0f, e.w, 0.0f, 1.0f);
}

// The density of the LTC with inverse `inverse` in the local direction `local` (unit).
float AreaLightLtcDensity(float3x3 inverse, float3 local)
{
    const float3 original = mul(inverse, local);
    const float lengthSquared = dot(original, original);

    if(!(lengthSquared > 1.0e-20f))
    {
        return 0.0f;
    }

    const float length = sqrt(lengthSquared);
    const float cosine = original.z / length;
    return cosine > 0.0f ? cosine / AREA_LIGHT_LTC_PI * abs(determinant(inverse)) / (lengthSquared * length) : 0.0f;
}

struct AreaLightLtcIntegral
{
    // The share of the (transformed) cosine distribution the polygon covers, in [0, 1].
    float share;
    // The lobe's mean direction over the polygon, in the frame's local coordinates (unit; z up).
    float3 localDirection;
};

// The polygon (relative to the shading point, world space) integrated against the LTC with inverse `inverse` in the frame whose
// rows are (tangent, bitangent, normal): transformed, clipped to the transformed horizon, then Lambert's formula on the unit
// sphere: share = |F . z| with F = (1 / 2 pi) sum_i acos(v_i . v_(i+1)) normalize(v_i x v_(i+1)).
AreaLightLtcIntegral AreaLightLtcIntegrate(AreaLightPolygon polygon, float3x3 frame, float3x3 inverse)
{
    AreaLightLtcIntegral result;
    result.share = 0.0f;
    result.localDirection = float3(0.0f, 0.0f, 1.0f);
    AreaLightPolygon local = polygon;

    [loop]
    for(uint index = 0u; index < polygon.count; ++index)
    {
        local.vertices[index] = mul(inverse, mul(frame, polygon.vertices[index]));
    }

    local = AreaLightClipPolygon(local, float3(0.0f, 0.0f, 1.0f));

    if(local.count < 3u)
    {
        return result;
    }

    float3 vectorFormFactor = float3(0.0f, 0.0f, 0.0f);

    [loop]
    for(uint edge = 0u; edge < local.count; ++edge)
    {
        const float3 a = normalize(local.vertices[edge]);
        const float3 b = normalize(local.vertices[edge + 1u < local.count ? edge + 1u : 0u]);
        const float cosine = clamp(dot(a, b), -1.0f, 1.0f);
        const float angle = acos(cosine);
        const float sine = sqrt(max(1.0f - cosine * cosine, 0.0f));
        vectorFormFactor += cross(a, b) * (sine > 1.0e-7f ? angle / sine : 1.0f);
    }

    vectorFormFactor *= 1.0f / (2.0f * AREA_LIGHT_LTC_PI);
    result.share = saturate(abs(vectorFormFactor.z));
    const float vectorLength = length(vectorFormFactor);

    if(vectorLength > 1.0e-12f)
    {
        // Back through M (the inverse of M^-1): the lobe's direction in the frame.
        const float3 transformed = vectorFormFactor * (vectorFormFactor.z < 0.0f ? -1.0f : 1.0f) / vectorLength;
        float3 direction = mul(AreaLightInverse3x3(inverse), transformed);
        direction.z = max(direction.z, 1.0e-4f);
        result.localDirection = normalize(direction);
    }

    return result;
}

// The panel polygon relative to `position` (world space): the rectangle's corners, or a regular octagon of the disk's area,
// with each barn door that hides part of it from `position` clipped away. Count 0 when nothing can reach `position`.
AreaLightPolygon AreaLightPanelPolygon(AreaLight area, float3 position)
{
    AreaLightPolygon polygon;
    polygon.count = 0u;
    [unroll]
    for(uint init = 0u; init < AREA_LIGHT_LTC_MAX_VERTICES; ++init)
    {
        polygon.vertices[init] = float3(0.0f, 0.0f, 0.0f);
    }

    const float3 centre = area.centre - position;

    if((area.flags & AREA_LIGHT_FLAG_DISK) != 0u)
    {
        // A regular octagon with the disk's area: r_8 = r sqrt(pi / (2 sqrt(2))).
        const float radius = area.halfWidth * 1.05390085f;
        polygon.count = 8u;
        [unroll]
        for(uint corner = 0u; corner < 8u; ++corner)
        {
            const float angle = float(corner) * (AREA_LIGHT_LTC_PI / 4.0f);
            polygon.vertices[corner] = centre + (area.tangent * cos(angle) + area.bitangent * sin(angle)) * radius;
        }

        return polygon;
    }

    const float3 x = area.tangent * area.halfWidth;
    const float3 y = area.bitangent * area.halfHeight;
    polygon.count = 4u;
    polygon.vertices[0] = centre - x - y;
    polygon.vertices[1] = centre + x - y;
    polygon.vertices[2] = centre + x + y;
    polygon.vertices[3] = centre - x + y;

    // Barn doors act on the front only.
    if((area.flags & AREA_LIGHT_FLAG_BARN_DOORS) == 0u || !(dot(-centre, area.normal) > 0.0f))
    {
        return polygon;
    }

    [unroll]
    for(uint flap = 0u; flap < 4u; ++flap)
    {
        const float angle = area.barnDoorAngles[flap];
        const float flapLength = area.barnDoorLengths[flap];

        if(!(flapLength > 0.0f) || angle >= AREA_LIGHT_BARN_DOOR_OPEN_ANGLE)
        {
            continue;
        }

        // Right (+X), left (-X), top (+Y), bottom (-Y): the outward axis, the hinge's half extent and the edge's half length.
        const float sideSign = (flap & 1u) == 0u ? 1.0f : -1.0f;
        const float3 side = (flap < 2u ? area.tangent : area.bitangent) * sideSign;
        const float3 edge = flap < 2u ? area.bitangent : area.tangent;
        const float halfExtent = flap < 2u ? area.halfWidth : area.halfHeight;
        const float halfEdge = flap < 2u ? area.halfHeight : area.halfWidth;
        const float3 hinge = centre + side * halfExtent;
        const float3 lean = side * sin(angle) + area.normal * cos(angle);
        // The flap's plane, its normal towards the panel's interior.
        float3 flapNormal = normalize(cross(edge, lean));
        flapNormal = dot(flapNormal, centre - hinge) < 0.0f ? -flapNormal : flapNormal;

        // The shading point (the origin) on the flap's inner side: the flap hides nothing from it.
        if(dot(-hinge, flapNormal) >= 0.0f)
        {
            continue;
        }

        // The plane through the point and the free edge: the hinge's side is hidden.
        const float3 tip = hinge + lean * flapLength;
        float3 clipNormal = cross(tip - edge * halfEdge, tip + edge * halfEdge);
        const float clipLength = length(clipNormal);

        if(!(clipLength > 1.0e-12f))
        {
            continue;
        }

        clipNormal /= clipLength;
        clipNormal = dot(hinge, clipNormal) > 0.0f ? -clipNormal : clipNormal;
        polygon = AreaLightClipPolygon(polygon, clipNormal);

        if(polygon.count < 3u)
        {
            polygon.count = 0u;
            return polygon;
        }
    }

    return polygon;
}

// The radiance the panel sends along a lobe's mean direction (world, unit, from `position`): the emission times the texture
// where the direction meets the panel (clamped into it) at the level of a footprint `footprintPerDistance` times the distance
// wide (the average for a negative footprint).
float3 AreaLightLtcTexturedEmission(AreaLight area, float3 position, float3 direction, float footprintPerDistance)
{
    if((area.flags & AREA_LIGHT_FLAG_TEXTURED) == 0u)
    {
        return area.emission;
    }

    float2 local = float2(0.0f, 0.0f);
    float distance = length(area.centre - position);
    const float facing = dot(direction, area.normal);

    if(abs(facing) > 1.0e-6f)
    {
        const float t = dot(area.centre - position, area.normal) / facing;

        if(t > 0.0f)
        {
            const float3 hit = position + direction * t - area.centre;
            local = float2(dot(hit, area.tangent), dot(hit, area.bitangent));
            distance = t;
        }
    }

    local = clamp(local, -float2(area.halfWidth, area.halfHeight), float2(area.halfWidth, area.halfHeight));
    float level = area.textureMaximumMip;

    if(footprintPerDistance >= 0.0f)
    {
        const float texels = exp2(area.textureMaximumMip);
        const float footprint = footprintPerDistance * distance / max(2.0f * max(area.halfWidth, area.halfHeight), 1.0e-6f);
        level = clamp(log2(max(footprint * texels, 1.0f)), 0.0f, area.textureMaximumMip);
    }

    return area.emission * AreaLightTexture(area, AreaLightTextureCoordinates(area, local), level);
}

#endif
