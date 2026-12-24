#ifndef ENGINE_PATH_TRACE_LIGHTS
#define ENGINE_PATH_TRACE_LIGHTS

#include "ColorSpace.hlsli"

// RTXPT.1 light sampling for next-event estimation. Kept independent of TraceRay so a future RTXDI
// bridge can reuse the light definitions and densities; visibility is the caller's responsibility.
//
// Light classes and how each is counted exactly once:
// - Point, Spot and table Directional lights are delta lights: sampled only by NEE (MIS weight 1),
//   never found by BSDF sampling. Incidence is EvaluateSceneLightIncidence, shared with deferred.
// - The frame sun (legacy sun or shadow-owner Directional) is a uniform-radiance disk of half-angle
//   angularRadius whose irradiance at normal incidence equals the authored illuminance. NEE samples the
//   cone uniformly; BSDF-sampled misses inside the cone add its radiance. Both use the power heuristic.
//   A zero angular radius degrades to a delta directional light.
// - The HDRI is sampled with its existing marginal/conditional CDF (exact solid-angle density inside
//   each cell) and combined with BSDF-sampled misses by the power heuristic.

#include "Common.hlsli"
#include "SceneLights.hlsli"

struct PathTraceEnvironment
{
    uint textureIndex;
    uint conditionalCDFIndex;
    uint marginalCDFIndex;
    uint width;
    uint height;
    float totalWeight;
};

struct PathTraceSun
{
    float3 directionToSun;
    float cosAngularRadius; // 1 for a delta sun.
    float3 irradiance;      // Illuminance at normal incidence in render units (unit-luminance tint * pre-scaled lux).
};

struct PathTraceLightSample
{
    bool valid;
    float3 direction;  // Towards the light.
    float distance;    // Visibility segment length; a large value for distant lights.
    float3 radiance;   // Incident radiance (area/distant lights) or irradiance (delta lights).
    float pdf;         // Solid-angle density; 0 marks a delta light.
    // Emissive mesh lights: a point sampled on an emissive triangle carries, like a sphere light, its unbiased incidence
    // L |cos_l| / (d^2 p_area) in radiance with pdf 0, and here the MIS proxy density PathTraceMeshLightMisDensity (> 0) that
    // weighs it against BSDF-sampled hits of the same point (PathTraceMeshLightNeeWeight). 0 for every other light.
    float misDensity;
};

static const float PATH_TRACE_DISTANT_LIGHT_DISTANCE = 1.0e27f;

// Emissive mesh lights: while true, a mesh light's point is a RIS candidate only. Its radiance uses the material's emission
// factor (no emission texture), no alpha test and no MIS weight against BSDF hits, each of which only lowers the full value,
// so the cheap target is positive wherever the full integrand is and RIS stays unbiased. The selected candidate is
// evaluated again in full at the same uv before it is shaded (RTXDI keeps the light and uv in its reservoir).
static bool g_meshLightCandidate = false;

// Emissive mesh lights: false where light sampling leaves mesh lights to BSDF hits (ReSTIR PT's NEE at x2 and deeper,
// whose continuation hits then take MIS weight 1). A mesh light then yields no sample.
static bool g_meshLightSampling = true;

float PathTracePowerHeuristic(float pdfA, float pdfB)
{
    float a = pdfA * pdfA;
    float b = pdfB * pdfB;
    return a + b > 0.0f ? a / (a + b) : 0.0f;
}

bool PathTraceEnvironmentSamplingEnabled(PathTraceEnvironment environment)
{
    return environment.width != 0u && environment.height != 0u && isfinite(environment.totalWeight) &&
        environment.totalWeight > 0.0f && environment.conditionalCDFIndex != 0xFFFFFFFFu &&
        environment.marginalCDFIndex != 0xFFFFFFFFu;
}

float3 PathTraceEnvironmentRadiance(PathTraceEnvironment environment, SamplerState environmentSampler,
    float3 direction)
{
    Texture2D<float4> texture = ResourceDescriptorHeap[environment.textureIndex];
    float2 uv = DirectionToEquirectangularUV(direction);
    float3 radiance = texture.SampleLevel(environmentSampler, uv, 0.0f).rgb;
    return all(isfinite(radiance)) ? max(radiance, 0.0f) : float3(0.0f, 0.0f, 0.0f);
}

uint PathTraceSampleCDF(StructuredBuffer<float> cdf, uint offset, uint count, float randomValue)
{
    uint low = 0u;
    uint high = count - 1u;

    while(low < high)
    {
        uint middle = low + (high - low) / 2u;

        if(randomValue < cdf[offset + middle])
        {
            high = middle;
        }
        else
        {
            low = middle + 1u;
        }
    }

    return low;
}

float PathTraceEnvironmentCellSolidAngle(PathTraceEnvironment environment, uint row)
{
    float upper = cos(PI * float(row) / float(environment.height));
    float lower = cos(PI * float(row + 1u) / float(environment.height));
    return (2.0f * PI / float(environment.width)) * (upper - lower);
}

float PathTraceEnvironmentPdf(PathTraceEnvironment environment, float3 direction)
{
    if(!PathTraceEnvironmentSamplingEnabled(environment))
    {
        return 0.0f;
    }

    float2 uv = DirectionToEquirectangularUV(direction);
    uint column = min(uint(frac(uv.x) * environment.width), environment.width - 1u);
    uint row = min(uint(saturate(uv.y) * environment.height), environment.height - 1u);

    StructuredBuffer<float> rows = ResourceDescriptorHeap[environment.marginalCDFIndex];
    StructuredBuffer<float> columns = ResourceDescriptorHeap[environment.conditionalCDFIndex];
    uint rowOffset = row * environment.width;
    float rowMass = max(rows[row] - (row > 0u ? rows[row - 1u] : 0.0f), 0.0f);
    float columnMass = max(columns[rowOffset + column] - (column > 0u ? columns[rowOffset + column - 1u] : 0.0f), 0.0f);
    float solidAngle = PathTraceEnvironmentCellSolidAngle(environment, row);
    return solidAngle > 0.0f ? rowMass * columnMass / solidAngle : 0.0f;
}

PathTraceLightSample PathTraceSampleEnvironment(PathTraceEnvironment environment, SamplerState environmentSampler,
    float4 random)
{
    PathTraceLightSample result;
    result.valid = false;
    result.direction = float3(0.0f, 1.0f, 0.0f);
    result.distance = PATH_TRACE_DISTANT_LIGHT_DISTANCE;
    result.radiance = float3(0.0f, 0.0f, 0.0f);
    result.pdf = 0.0f;
    result.misDensity = 0.0f;

    if(!PathTraceEnvironmentSamplingEnabled(environment))
    {
        return result;
    }

    StructuredBuffer<float> rows = ResourceDescriptorHeap[environment.marginalCDFIndex];
    StructuredBuffer<float> columns = ResourceDescriptorHeap[environment.conditionalCDFIndex];
    uint row = PathTraceSampleCDF(rows, 0u, environment.height, random.x);
    uint column = PathTraceSampleCDF(columns, row * environment.width, environment.width, random.y);

    // Uniform in longitude and in cos(theta) inside the cell: uniform solid angle within the cell.
    float u = (float(column) + random.z) / float(environment.width);
    float cosTheta = lerp(cos(PI * float(row) / float(environment.height)),
        cos(PI * float(row + 1u) / float(environment.height)), random.w);
    float v = acos(clamp(cosTheta, -1.0f, 1.0f)) / PI;

    result.direction = normalize(EquirectangularUVToDirection(float2(u, v)));
    result.pdf = PathTraceEnvironmentPdf(environment, result.direction);
    result.radiance = PathTraceEnvironmentRadiance(environment, environmentSampler, result.direction);
    result.valid = result.pdf > 0.0f && isfinite(result.pdf);
    return result;
}

bool PathTraceSunIsDelta(PathTraceSun sun)
{
    return !(sun.cosAngularRadius < 1.0f);
}

float PathTraceSunSolidAngle(PathTraceSun sun)
{
    return 2.0f * PI * (1.0f - sun.cosAngularRadius);
}

bool PathTraceSunHasEnergy(PathTraceSun sun)
{
    return any(sun.irradiance > 0.0f) && all(isfinite(sun.irradiance));
}

// Radiance of the sun disk seen along direction (zero outside the cone or for a delta sun). A uniform disk of
// half-angle alpha delivers E = integral of L cos(theta) d omega = L pi sin^2(alpha) at normal incidence, so
// L = E / (pi (1 - c)(1 + c)) with c the same cosine the sampler and PDF use: the irradiance of the cone actually
// sampled is exactly E.
float3 PathTraceSunRadiance(PathTraceSun sun, float3 direction)
{
    if(PathTraceSunIsDelta(sun) || !PathTraceSunHasEnergy(sun) || dot(direction, sun.directionToSun) < sun.cosAngularRadius)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    float sinSquared = (1.0f - sun.cosAngularRadius) * (1.0f + sun.cosAngularRadius);
    return sun.irradiance / (PI * sinSquared);
}

float PathTraceSunPdf(PathTraceSun sun, float3 direction)
{
    if(PathTraceSunIsDelta(sun) || !PathTraceSunHasEnergy(sun) || dot(direction, sun.directionToSun) < sun.cosAngularRadius)
    {
        return 0.0f;
    }

    return 1.0f / PathTraceSunSolidAngle(sun);
}

PathTraceLightSample PathTraceSampleSun(PathTraceSun sun, float2 random)
{
    PathTraceLightSample result;
    result.valid = PathTraceSunHasEnergy(sun);
    result.direction = sun.directionToSun;
    result.distance = PATH_TRACE_DISTANT_LIGHT_DISTANCE;
    result.radiance = sun.irradiance;
    result.pdf = 0.0f;
    result.misDensity = 0.0f;

    if(!result.valid || PathTraceSunIsDelta(sun))
    {
        return result;
    }

    float3 tangent;
    float3 bitangent;
    float signZ = sun.directionToSun.z >= 0.0f ? 1.0f : -1.0f;
    float a = -1.0f / (signZ + sun.directionToSun.z);
    float b = sun.directionToSun.x * sun.directionToSun.y * a;
    tangent = float3(1.0f + signZ * sun.directionToSun.x * sun.directionToSun.x * a, signZ * b,
        -signZ * sun.directionToSun.x);
    bitangent = float3(b, signZ + sun.directionToSun.y * sun.directionToSun.y * a, -sun.directionToSun.y);

    // Uniform in cos(theta) on [cosAngularRadius, 1]: uniform solid angle over the cone.
    float cosTheta = lerp(1.0f, sun.cosAngularRadius, random.x);
    float sinTheta = sqrt(max(1.0f - cosTheta * cosTheta, 0.0f));
    float angle = 2.0f * PI * random.y;
    result.direction = normalize(tangent * (sinTheta * cos(angle)) + bitangent * (sinTheta * sin(angle)) +
        sun.directionToSun * cosTheta);

    // Re-evaluate from the rounded direction exactly as a BSDF-sampled miss does, so a sample that
    // rounds outside the cone edge is a zero event for both strategies.
    result.radiance = PathTraceSunRadiance(sun, result.direction);
    result.pdf = PathTraceSunPdf(sun, result.direction);
    result.valid = result.pdf > 0.0f;
    return result;
}

// Light radius plan (2026-12-02): the random numbers for a point on a sphere light, for callers without one of their own
// (RTXDI passes its sample's uv). A per-thread stream: the kernel sets the seed per pixel and frame
// (PathTraceSetLightSampleSeed); every draw advances the counter, so each light sample gets its own point.
static uint g_pathTraceLightSampleSeed = 0u;
static uint g_pathTraceLightSampleCounter = 0u;

uint PathTraceLightSampleHash(uint value)
{
    // PCG output permutation (as PathTraceHash).
    uint state = value * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

void PathTraceSetLightSampleSeed(uint2 pixel, uint frameSeed)
{
    g_pathTraceLightSampleSeed = PathTraceLightSampleHash(pixel.x ^ PathTraceLightSampleHash(pixel.y ^
        PathTraceLightSampleHash(frameSeed ^ 0x4C525344u)));
    g_pathTraceLightSampleCounter = 0u;
}

float2 PathTraceNextLightSampleUV(float3 position)
{
    ++g_pathTraceLightSampleCounter;
    // The position keeps different vertices of one thread apart even without a seed.
    const uint first = PathTraceLightSampleHash(g_pathTraceLightSampleSeed ^ PathTraceLightSampleHash(
        g_pathTraceLightSampleCounter ^ PathTraceLightSampleHash(asuint(position.x) ^ PathTraceLightSampleHash(
        asuint(position.y) ^ PathTraceLightSampleHash(asuint(position.z))))));
    const uint second = PathTraceLightSampleHash(first ^ 0x9E3779B9u);
    return float2(first >> 8u, second >> 8u) * (1.0f / 16777216.0f);
}

// Emissive mesh lights (2026-12-05). Light sampling of emissive triangles and BSDF-sampled hits on them are combined by MIS
// with weighting functions both sides compute from the path alone, so they sum to one for every path and the estimate stays
// unbiased whatever the weights' quality:
//   w_light = p / (p + q),  w_bsdf = q / (p + q),
// with q the shading vertex's BSDF density PathTracePdf towards the point and p the proxy density below, the solid-angle
// density of uniform sampling over a reference area at the point. Beyond the emission range R of the point's material,
// light sampling never takes the point (its candidate is invalid) and BSDF hits keep weight 1; a mesh light's range in the
// light table covers every point within R of a receiver, so the light lists hold it wherever light sampling may take it.
// The range scale (metres per sqrt(nit)) and the reference area (square metres) are the mesh light buffer header's (words 1
// and 2, MeshLights.h), so MeshLights.cpp builds the records' ranges with exactly the scale the shaders read.

// R for an emission of `emissionNits` (GPUMaterial::emission, before the render scale and any emission texture).
float PathTraceMeshLightRange(float3 emissionNits, float rangeScale)
{
    return rangeScale * sqrt(max(dot(emissionNits, WorkingLuminanceWeights), 0.0f));
}

// p for a point at squared distance distanceSquared whose surface makes |cos| = emitterCosine with the connection.
float PathTraceMeshLightMisDensity(float distanceSquared, float emitterCosine, float referenceArea)
{
    return distanceSquared / max(emitterCosine * referenceArea, 1.0e-12f);
}

#if defined(PATH_TRACE_MESH_LIGHTS)
// PathTraceReference.hlsl: a point of the mesh light at uv (uv.x picks a triangle by area, its remainder and uv.y a uniform
// point in it). radiance = L |cos_l| / (d^2 p_area) towards position, pdf 0, misDensity p (> 0 when valid).
PathTraceLightSample PathTraceSampleMeshLight(GPULight light, float3 position, float2 uv);
#endif

// -----------------------------------------------------------------------------
// Area lights (2026-12-23; AreaLights.hlsli)
// -----------------------------------------------------------------------------

// pbrt-v4's bounds for sampling a spherical rectangle: below the smallest solid angle its float math loses accuracy, above the
// largest it degenerates; the panel is then sampled by area. Both sides of the MIS weight use AreaLightSampleDensity, so the
// choice is consistent.
static const float AREA_LIGHT_MINIMUM_SPHERICAL_SOLID_ANGLE = 3.0e-4f;
static const float AREA_LIGHT_MAXIMUM_SPHERICAL_SOLID_ANGLE = 6.22f;

struct AreaLightSphericalRectangle
{
    float3 x;
    float3 y;
    float3 z;
    float x0;
    float y0;
    float z0;
    float x1;
    float y1;
    float b0;
    float b1;
    float k;
    float solidAngle;
};

float AreaLightAngleBetween(float3 a, float3 b)
{
    return dot(a, b) < 0.0f ? PI - 2.0f * asin(saturate(length(a + b) * 0.5f)) : 2.0f * asin(saturate(length(b - a) * 0.5f));
}

// The spherical rectangle a Rectangle panel subtends from `position` (Urena et al. 2013, as pbrt-v4's SampleSphericalRectangle).
AreaLightSphericalRectangle AreaLightSphericalRectangleAt(AreaLight area, float3 position)
{
    AreaLightSphericalRectangle rectangle;
    const float3 corner = area.centre - area.tangent * area.halfWidth - area.bitangent * area.halfHeight;
    const float widthLength = 2.0f * area.halfWidth;
    const float heightLength = 2.0f * area.halfHeight;
    rectangle.x = area.tangent;
    rectangle.y = area.bitangent;
    rectangle.z = area.normal;
    const float3 offset = corner - position;
    rectangle.z0 = dot(offset, rectangle.z);

    if(rectangle.z0 > 0.0f)
    {
        rectangle.z = -rectangle.z;
        rectangle.z0 = -rectangle.z0;
    }

    rectangle.x0 = dot(offset, rectangle.x);
    rectangle.y0 = dot(offset, rectangle.y);
    rectangle.x1 = rectangle.x0 + widthLength;
    rectangle.y1 = rectangle.y0 + heightLength;
    const float3 v00 = float3(rectangle.x0, rectangle.y0, rectangle.z0);
    const float3 v01 = float3(rectangle.x0, rectangle.y1, rectangle.z0);
    const float3 v10 = float3(rectangle.x1, rectangle.y0, rectangle.z0);
    const float3 v11 = float3(rectangle.x1, rectangle.y1, rectangle.z0);
    const float3 n0 = normalize(cross(v00, v10));
    const float3 n1 = normalize(cross(v10, v11));
    const float3 n2 = normalize(cross(v11, v01));
    const float3 n3 = normalize(cross(v01, v00));
    const float g0 = AreaLightAngleBetween(-n0, n1);
    const float g1 = AreaLightAngleBetween(-n1, n2);
    const float g2 = AreaLightAngleBetween(-n2, n3);
    const float g3 = AreaLightAngleBetween(-n3, n0);
    rectangle.b0 = n0.z;
    rectangle.b1 = n2.z;
    rectangle.k = 2.0f * PI - g2 - g3;
    rectangle.solidAngle = g0 + g1 + g2 + g3 - 2.0f * PI;

    if(!(rectangle.solidAngle > 0.0f) || !isfinite(rectangle.solidAngle) || abs(rectangle.z0) < 1.0e-7f)
    {
        rectangle.solidAngle = 0.0f;
    }

    return rectangle;
}

bool AreaLightSphericalRectangleUsable(AreaLightSphericalRectangle rectangle)
{
    return rectangle.solidAngle >= AREA_LIGHT_MINIMUM_SPHERICAL_SOLID_ANGLE &&
        rectangle.solidAngle <= AREA_LIGHT_MAXIMUM_SPHERICAL_SOLID_ANGLE;
}

// The point of the spherical rectangle at uv, uniform in solid angle.
float3 AreaLightSampleSphericalRectangle(AreaLightSphericalRectangle rectangle, float3 position, float2 uv)
{
    const float b0Squared = rectangle.b0 * rectangle.b0;
    // Urena et al.: au = u S + k with S the solid angle and k = 2 pi - g2 - g3 (pbrt-v4's u0 (g0 + g1 - 2 pi) + (u0 - 1)(g2 + g3)
    // is the same angle modulo 2 pi).
    const float angle = uv.x * rectangle.solidAngle + rectangle.k;
    const float sinAngle = sin(angle);
    const float fu = abs(sinAngle) > 1.0e-7f ? (cos(angle) * rectangle.b0 - rectangle.b1) / sinAngle : 1.0e7f;
    float cu = (fu >= 0.0f ? 1.0f : -1.0f) * rsqrt(max(fu * fu + b0Squared, 1.0e-20f));
    cu = clamp(cu, -0.99999994f, 0.99999994f);
    float xu = -(cu * rectangle.z0) / sqrt(max(1.0f - cu * cu, 1.0e-12f));
    xu = clamp(xu, rectangle.x0, rectangle.x1);
    const float dd = sqrt(xu * xu + rectangle.z0 * rectangle.z0);
    const float h0 = rectangle.y0 / sqrt(dd * dd + rectangle.y0 * rectangle.y0);
    const float h1 = rectangle.y1 / sqrt(dd * dd + rectangle.y1 * rectangle.y1);
    const float hv = h0 + uv.y * (h1 - h0);
    const float hvSquared = hv * hv;
    const float yv = hvSquared < 1.0f - 1.0e-6f ? hv * dd / sqrt(1.0f - hvSquared) : rectangle.y1;
    return position + rectangle.x * xu + rectangle.y * clamp(yv, rectangle.y0, rectangle.y1) + rectangle.z * rectangle.z0;
}

// The solid-angle density with which light sampling takes `pointOnPanel` from `position` (PathTraceSampleAreaLight): 1 / Omega
// for a Rectangle sampled by solid angle, else the area density d^2 / (|cos| A). 0 where light sampling cannot take it.
float AreaLightSampleDensity(AreaLight area, float3 position, float3 pointOnPanel)
{
    if((area.flags & AREA_LIGHT_FLAG_DISK) == 0u)
    {
        const AreaLightSphericalRectangle rectangle = AreaLightSphericalRectangleAt(area, position);

        if(AreaLightSphericalRectangleUsable(rectangle))
        {
            return 1.0f / rectangle.solidAngle;
        }
    }

    const float3 toPoint = pointOnPanel - position;
    const float distanceSquared = dot(toPoint, toPoint);
    const float emitterCosine = abs(dot(toPoint, area.normal)) * rsqrt(max(distanceSquared, 1.0e-20f));
    return distanceSquared / max(emitterCosine * area.faceArea, 1.0e-12f);
}

// A point of an Area Light sampled at uv for `position`, as a sphere or mesh light's: radiance = L_e window / p (the unbiased
// incidence of the panel through this point), pdf 0 and misDensity p (> 0), the solid-angle density that weighs it against
// BSDF-sampled hits of the visible panel (PathTraceWeightMeshLightSample; PathTraceAreaLightHitWeight). Points behind a
// single-sided panel, beyond the range or behind a barn door are invalid.
PathTraceLightSample PathTraceSampleAreaLight(GPULight light, float3 position, float2 uv)
{
    PathTraceLightSample result = (PathTraceLightSample)0;
    result.valid = false;
    result.direction = float3(0.0f, 0.0f, 1.0f);
    result.distance = PATH_TRACE_DISTANT_LIGHT_DISTANCE;
    const AreaLight area = SceneAreaLightForRecord(light);

    if(!area.valid)
    {
        return result;
    }

    const float side = dot(position - area.centre, area.normal);

    if(!(side > 0.0f) && (area.flags & AREA_LIGHT_FLAG_TWO_SIDED) == 0u)
    {
        return result;
    }

    const float window = AreaLightRangeWindow(light.range, length(light.position - position));

    if(!(window > 0.0f))
    {
        return result;
    }

    float3 pointOnPanel;
    float density = 0.0f;

    if((area.flags & AREA_LIGHT_FLAG_DISK) != 0u)
    {
        const float2 disk = AreaLightSquareToDisk(uv) * area.halfWidth;
        pointOnPanel = area.centre + area.tangent * disk.x + area.bitangent * disk.y;
    }
    else
    {
        const AreaLightSphericalRectangle rectangle = AreaLightSphericalRectangleAt(area, position);

        if(AreaLightSphericalRectangleUsable(rectangle))
        {
            pointOnPanel = AreaLightSampleSphericalRectangle(rectangle, position, uv);
            density = 1.0f / rectangle.solidAngle;
        }
        else
        {
            pointOnPanel = area.centre + area.tangent * ((2.0f * uv.x - 1.0f) * area.halfWidth) +
                area.bitangent * ((2.0f * uv.y - 1.0f) * area.halfHeight);
        }
    }

    const float3 toPoint = pointOnPanel - position;
    const float distanceSquared = dot(toPoint, toPoint);
    const float distance = sqrt(distanceSquared);

    if(!(distance > 1.0e-6f))
    {
        return result;
    }

    const float3 direction = toPoint / distance;

    if(!(density > 0.0f))
    {
        const float emitterCosine = abs(dot(direction, area.normal));
        density = distanceSquared / max(emitterCosine * area.faceArea, 1.0e-12f);
    }

    const float2 local = float2(dot(pointOnPanel - area.centre, area.tangent), dot(pointOnPanel - area.centre, area.bitangent));
    const float3 emitted = AreaLightEmittedRadiance(area, local, -direction, 0.0f);
    result.direction = direction;
    result.distance = distance;
    result.radiance = emitted * (window / density);
    result.pdf = 0.0f;
    result.misDensity = density;
    result.valid = any(result.radiance > 0.0f) && all(isfinite(result.radiance)) && density > 0.0f && isfinite(density);
    return result;
}

// The MIS weight of a visible panel hit by a BSDF-sampled ray from `origin` (whose density for the ray is bsdfPdf), against light
// sampling of the same point, w = q / (q + p) with p = AreaLightSampleDensity; 1 where light sampling could not take it (a
// delta or zero-density continuation, a vertex whose light sampling did not run, or beyond the light's range). The panel's
// light is the range window times the emitted radiance (as light sampling's).
float PathTraceAreaLightHitWeight(AreaLight area, float3 origin, float3 hitPosition, float bsdfPdf, bool lightSampled)
{
    if(!lightSampled || !(bsdfPdf > 0.0f) || !isfinite(bsdfPdf))
    {
        return 1.0f;
    }

    const float lightDensity = AreaLightSampleDensity(area, origin, hitPosition);
    return lightDensity > 0.0f && isfinite(lightDensity) ? bsdfPdf / (bsdfPdf + lightDensity) : 1.0f;
}

// Table lights are delta lights; radiance carries the incident irradiance before BRDF and cosine. A Point or Spot light with
// a source radius is a uniformly emitting sphere reached by light sampling only: radiance is its unoccluded incidence
// (EvaluateSceneLightIncidence, L times the subtended solid angle), and the direction and visibility segment go to a point
// sampled uniformly within the subtended cone at uv, so radiance * f * cos is an unbiased estimate of the sphere's light.
// Radius 0 is the point light exactly.
PathTraceLightSample PathTraceSampleTableLightAt(GPULight light, float3 position, float2 uv)
{
    PathTraceLightSample result;

    // Area lights: a point of the panel (PathTraceSampleAreaLight).
    if(light.type == SCENE_LIGHT_AREA)
    {
        return PathTraceSampleAreaLight(light, position, uv);
    }

    if(light.type == SCENE_LIGHT_MESH)
    {
#if defined(PATH_TRACE_MESH_LIGHTS)
        if(g_meshLightSampling)
        {
            return PathTraceSampleMeshLight(light, position, uv);
        }

        result = (PathTraceLightSample)0;
        result.valid = false;
        return result;
#else
        // Mesh lights are the path tracer's alone; any other reader sees no light.
        result = (PathTraceLightSample)0;
        result.valid = false;
        return result;
#endif
    }

    result.pdf = 0.0f;
    result.misDensity = 0.0f;
    result.radiance = EvaluateSceneLightIncidence(light, position, result.direction);
    result.distance = PATH_TRACE_DISTANT_LIGHT_DISTANCE;

    if(light.type != SCENE_LIGHT_DIRECTIONAL)
    {
        result.distance = length(light.position - position);
    }

    result.valid = any(result.radiance > 0.0f) && all(isfinite(result.radiance)) && result.distance > 0.0f;
    const float radius = SceneLightSourceRadius(light);

    if(result.valid && radius > 0.0f)
    {
        const float centreDistance = result.distance;
        const float3 axis = result.direction;
        const float sinMaximumSquared = min(radius * radius / (centreDistance * centreDistance), 1.0f);
        const float cosMaximum = sqrt(1.0f - sinMaximumSquared);
        // 1 - cos theta = uv.x (1 - cos theta_max), with 1 - cos theta_max = sin^2 / (1 + cos) (exact for small cones).
        const float oneMinusCos = uv.x * (sinMaximumSquared / (1.0f + cosMaximum));
        const float cosTheta = 1.0f - oneMinusCos;
        const float sinTheta = sqrt(max(oneMinusCos * (2.0f - oneMinusCos), 0.0f));
        const float phi = 2.0f * PI * uv.y;
        const float signZ = axis.z >= 0.0f ? 1.0f : -1.0f;
        const float a = -1.0f / (signZ + axis.z);
        const float b = axis.x * axis.y * a;
        const float3 tangent = float3(1.0f + signZ * axis.x * axis.x * a, signZ * b, -signZ * axis.x);
        const float3 bitangent = float3(b, signZ + axis.y * axis.y * a, -axis.y);
        result.direction = normalize(tangent * (sinTheta * cos(phi)) + bitangent * (sinTheta * sin(phi)) + axis * cosTheta);
        // The near intersection with the sphere (outside it); inside, the far one.
        const float projection = centreDistance * cosTheta;
        const float discriminant = max(radius * radius - centreDistance * centreDistance * sinTheta * sinTheta, 0.0f);
        const float root = sqrt(discriminant);
        result.distance = centreDistance > radius ? max(projection - root, 1.0e-4f) : max(projection + root, 1.0e-4f);
    }

    return result;
}

PathTraceLightSample PathTraceSampleTableLight(GPULight light, float3 position)
{
    const float2 uv = SceneLightSourceRadius(light) > 0.0f || light.type == SCENE_LIGHT_MESH || light.type == SCENE_LIGHT_AREA ?
        PathTraceNextLightSampleUV(position) : float2(0.0f, 0.0f);
    return PathTraceSampleTableLightAt(light, position, uv);
}

// The walks' cheap proposal weight for a mesh light (no point sampled): its power proxy over the squared distance to its
// bounding sphere (clamped inside it) times the receiver's cosine towards its centre, floored at 0.05 and never rejected at
// the horizon. It is positive for every receiver within the light's range, wherever a point of the light could reach it, so
// the walks keep their support; the sampled point is evaluated in full afterwards.
// bothSides (P-13): the point is a translucent sheet, lit from either side (|cosine|).
float PathTraceMeshLightCheap(GPULight light, float3 position, float3 normal, bool bothSides = false)
{
    const float3 toCentre = light.position - position;
    const float distanceSquared = dot(toCentre, toCentre);

    if(!(distanceSquared < light.range * light.range))
    {
        return 0.0f;
    }

    const float radius = max(light.cosInnerCone, 0.01f);
    float cosine = distanceSquared > 0.0f ? dot(normal, toCentre) * rsqrt(distanceSquared) : 1.0f;
    cosine = bothSides ? abs(cosine) : cosine;
    const float power = dot(max(light.radiance, 0.0f), WorkingLuminanceWeights);
    return power / max(distanceSquared, radius * radius) * max(cosine, 0.05f);
}

// Area lights: the walks' point-free cheap weight (RTXDI and the walks stream the light at a new uv, and its barn doors or
// spread may hide the centre from a point that sees an edge): average radiance times face area over the squared distance to
// the centre plus area / pi, times the receiver's cosine towards the centre floored at 0.05. Zero only where no point of the
// panel can reach: behind a one-sided panel (exact for a plane) or farther than the range from every point of it.
float PathTraceAreaLightCheap(GPULight light, float3 position, float3 normal, bool bothSides = false)
{
    const float3 toCentre = light.position - position;
    const float distanceSquared = dot(toCentre, toCentre);
    const float reach = abs(light.range) + light.padding.y;

    if(!(distanceSquared < reach * reach) || (light.padding.x < 1.5f && !(dot(-toCentre, light.direction) > 0.0f)))
    {
        return 0.0f;
    }

    const float faceArea = max(light.cosInnerCone, 1.0e-6f);
    float cosine = distanceSquared > 0.0f ? dot(normal, toCentre) * rsqrt(distanceSquared) : 1.0f;
    cosine = bothSides ? abs(cosine) : cosine;
    const float power = dot(max(light.radiance, 0.0f), WorkingLuminanceWeights) * faceArea;
    return power / (distanceSquared + faceArea * (1.0f / PI)) * max(cosine, 0.05f);
}

#endif
