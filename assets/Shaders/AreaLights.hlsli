#ifndef ENGINE_AREA_LIGHTS
#define ENGINE_AREA_LIGHTS

// Area lights (2026-12-23, decisions AL1-AL8): Rectangle and Disk panels. Included by SceneLights.hlsli after GPULight.
//
// An Area Light's table record (type SCENE_LIGHT_AREA; ShaderData.h GPULightTypeArea) carries the panel centre, normal, range,
// average radiance, tan(spread / 2) (cosOuterCone), face area (cosInnerCone), face count (padding.x) and its area index
// (padding.z). Its exact shape lives in extension records after the uploaded table, AREA_LIGHT_EXTENSION_SLOTS GPULight-sized
// slots per light, located through the directory in the light buffer's last slot (SceneLightBuffer::Record). So every shader
// that binds the light buffer reaches them, and scenes without Area Lights read nothing more than before.
//
// - Emission (all paths): a Lambertian panel of radiance `emission` (times the source texture over its average luminance when
//   textured), front side only unless two-sided, times the spread profile (Blender's softbox grid, normalized to keep the flux)
//   and blocked by the barn doors (four opaque flaps on a Rectangle's edges; front side only).
// - Path tracing samples a Rectangle by solid angle (Urena et al. 2013, spherical rectangles; by area where the rectangle
//   subtends too small or too large a solid angle for it to be accurate, as pbrt-v4 does) and a Disk by area (concentric map),
//   with the density AreaLightSampleDensity both light sampling and the visible panel's MIS weight use.
// - Consumers without the panel (glass, mist, probes, Legacy hit shading; AL7) light with a point at the centre and a cosine lobe
//   (SceneAreaLightApproximateIncidence) that includes the spread, the barn doors (a per-flap penumbra) and the texture average.

static const uint SCENE_LIGHT_AREA = 6u;
static const uint AREA_LIGHT_EXTENSION_SLOTS = 4u;
static const uint AREA_LIGHT_EXTENSION_MAGIC = 0xA7EA0000u;
static const uint AREA_LIGHT_DIRECTORY_MAGIC = 0xA7ED0000u;
static const uint AREA_LIGHT_MAGIC_MASK = 0xFFFF0000u;
static const uint AREA_LIGHT_FLAG_DISK = 1u;
static const uint AREA_LIGHT_FLAG_TWO_SIDED = 2u;
static const uint AREA_LIGHT_FLAG_TEXTURED = 4u;
static const uint AREA_LIGHT_FLAG_BARN_DOORS = 8u;
static const uint AREA_LIGHT_FLAG_SPREAD = 16u;
static const float AREA_LIGHT_PI = 3.14159265358979f;
static const uint AREA_LIGHT_NO_BUFFER = 0xFFFFFFFFu;
// A barn door at this angle or more lies in the panel's plane: no effect.
static const float AREA_LIGHT_BARN_DOOR_OPEN_ANGLE = 1.5706f;

// The scene light buffer the Area Light helpers read extension records from: set by SceneLightLoad (every consumer loads its
// lights through it) and by SceneLightSetBufferIndex for callers whose records come from elsewhere (RTXDI's light data).
static uint g_sceneLightBufferIndex = AREA_LIGHT_NO_BUFFER;

void SceneLightSetBufferIndex(uint lightBufferIndex)
{
    g_sceneLightBufferIndex = lightBufferIndex;
}

// The inverse of a 3x3 matrix (adjugate over determinant); the identity for a singular one.
float3x3 AreaLightInverse3x3(float3x3 m)
{
    const float3 r0 = cross(m[1], m[2]);
    const float3 r1 = cross(m[2], m[0]);
    const float3 r2 = cross(m[0], m[1]);
    const float det = dot(m[0], r0);

    if(!(abs(det) > 1.0e-20f))
    {
        return float3x3(1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f);
    }

    return transpose(float3x3(r0, r1, r2)) / det;
}

struct AreaLightDirectory
{
    uint count;
    uint first;
};

// The frame's Area Lights: their count and the first extension slot. Count 0 when the buffer holds none (any other content of
// the last slot, including a light record or stale data, fails the magic or the bounds check).
AreaLightDirectory SceneAreaLightDirectory(uint lightBufferIndex)
{
    AreaLightDirectory directory;
    directory.count = 0u;
    directory.first = 0u;

    if(lightBufferIndex == AREA_LIGHT_NO_BUFFER)
    {
        return directory;
    }

    StructuredBuffer<GPULight> lights = ResourceDescriptorHeap[lightBufferIndex];
    uint capacity;
    uint stride;
    lights.GetDimensions(capacity, stride);

    if(capacity == 0u)
    {
        return directory;
    }

    const GPULight record = lights[capacity - 1u];

    if((record.type & AREA_LIGHT_MAGIC_MASK) != AREA_LIGHT_DIRECTORY_MAGIC || !(record.position.x >= 0.0f))
    {
        return directory;
    }

    const uint count = record.type & 0xFFFFu;
    const uint first = uint(record.position.x);

    if(first + count * AREA_LIGHT_EXTENSION_SLOTS >= capacity)
    {
        return directory;
    }

    directory.count = count;
    directory.first = first;
    return directory;
}

struct AreaLight
{
    bool valid;
    uint flags;
    float3 centre;
    float3 normal;
    float3 tangent;
    float3 bitangent;
    float halfWidth;  // Disk: radius.
    float halfHeight; // Disk: radius.
    // Render units; over the source texture's average luminance when textured.
    float3 emission;
    uint textureIndex;
    float textureMaximumMip;
    float tanHalfSpread;
    float spreadNormalization;
    float faceArea;
    // Right (+X), left (-X), top (+Y), bottom (-Y).
    float4 barnDoorAngles;
    float4 barnDoorLengths;
    float3 averageRadiance;
    float signedRange;
};

AreaLight AreaLightInvalid()
{
    AreaLight area = (AreaLight)0;
    area.valid = false;
    return area;
}

// The Area Light whose extension starts at slot `first` of the light buffer.
AreaLight SceneAreaLightLoadAt(uint lightBufferIndex, uint first)
{
    StructuredBuffer<GPULight> lights = ResourceDescriptorHeap[lightBufferIndex];
    const GPULight frame = lights[first];

    if((frame.type & AREA_LIGHT_MAGIC_MASK) != AREA_LIGHT_EXTENSION_MAGIC)
    {
        return AreaLightInvalid();
    }

    const GPULight axes = lights[first + 1u];
    const GPULight emission = lights[first + 2u];
    const GPULight shaping = lights[first + 3u];
    AreaLight area;
    area.valid = true;
    area.flags = frame.type & 0xFFFFu;
    area.centre = frame.position;
    area.normal = frame.direction;
    area.tangent = axes.position;
    area.bitangent = axes.direction;
    area.halfWidth = frame.range;
    area.halfHeight = axes.range;
    area.emission = emission.radiance;
    area.textureIndex = emission.cosOuterCone >= 0.0f ? uint(emission.cosOuterCone) : 0xFFFFFFFFu;
    area.textureMaximumMip = emission.cosInnerCone;
    area.tanHalfSpread = emission.padding.x;
    area.spreadNormalization = emission.padding.y;
    area.faceArea = emission.padding.z;
    area.barnDoorAngles = float4(shaping.position, asfloat(shaping.type));
    area.barnDoorLengths = float4(shaping.direction, shaping.range);
    area.averageRadiance = shaping.radiance;
    area.signedRange = shaping.cosOuterCone;

    if((area.flags & AREA_LIGHT_FLAG_TEXTURED) == 0u)
    {
        area.textureIndex = 0xFFFFFFFFu;
    }

    return area;
}

// The Area Light of index `areaIndex` (area order), or an invalid one.
AreaLight SceneAreaLightLoad(uint lightBufferIndex, uint areaIndex)
{
    const AreaLightDirectory directory = SceneAreaLightDirectory(lightBufferIndex);

    if(areaIndex >= directory.count)
    {
        return AreaLightInvalid();
    }

    return SceneAreaLightLoadAt(lightBufferIndex, directory.first + areaIndex * AREA_LIGHT_EXTENSION_SLOTS);
}

// The Area Light a table record describes, through the light buffer last loaded from (g_sceneLightBufferIndex). The record's own
// centre and normal win (a previous frame's RTXDI record describes the previous light), and the tangent is re-orthogonalized
// against that normal.
AreaLight SceneAreaLightForRecord(GPULight light)
{
    if(g_sceneLightBufferIndex == AREA_LIGHT_NO_BUFFER || !(light.padding.z >= 0.0f))
    {
        return AreaLightInvalid();
    }

    AreaLight area = SceneAreaLightLoad(g_sceneLightBufferIndex, uint(light.padding.z));

    if(area.valid)
    {
        area.centre = light.position;
        area.normal = normalize(light.direction);
        const float3 tangent = area.tangent - area.normal * dot(area.tangent, area.normal);
        const float tangentLength = length(tangent);
        area.valid = tangentLength > 1.0e-4f && area.halfWidth > 0.0f && area.halfHeight > 0.0f;
        area.tangent = tangentLength > 1.0e-4f ? tangent / tangentLength : float3(1.0f, 0.0f, 0.0f);
        area.bitangent = cross(area.normal, area.tangent);
    }

    return area;
}

// -----------------------------------------------------------------------------
// Emission profile
// -----------------------------------------------------------------------------

// The spread normalization for tan(spread / 2) (Photometry::AreaSpreadNormalization).
float AreaLightSpreadNormalization(float tanHalfSpread)
{
    const float halfSpread = atan(tanHalfSpread);
    return halfSpread > 0.05f ? 1.0f / max(tanHalfSpread - halfSpread, 1.0e-8f) : 3.0f / max(halfSpread * halfSpread * halfSpread, 1.0e-12f);
}

// The spread profile at `cosine` (> 0) from the emitting face's normal: max(tan(a) - tan(theta), 0) * normalization (1 without
// spread). Normalized so the cosine-weighted integral over the hemisphere is pi, as for the Lambertian panel without it.
float AreaLightSpreadProfile(float tanHalfSpread, float normalization, float cosine)
{
    if(!(tanHalfSpread > 0.0f))
    {
        return 1.0f;
    }

    const float tangent = sqrt(max(1.0f - cosine * cosine, 0.0f)) / max(cosine, 1.0e-6f);
    return max(tanHalfSpread - tangent, 0.0f) * normalization;
}

// Whether a barn door blocks the ray leaving the panel at local point `local` (x along the tangent, y along the bitangent) in
// local direction `direction` (x, y as above, z > 0 along the normal). Each flap hinges on its edge and leans out by its angle
// from the normal (90 degrees: in the panel's plane, no effect), as long as its length; flaps are opaque and black (Unreal's
// barn doors) and wider than their edge by their length, so they meet at the corners.
bool AreaLightBarnDoorsBlock(AreaLight area, float2 local, float3 direction)
{
    [unroll]
    for(uint flap = 0u; flap < 4u; ++flap)
    {
        const float length = area.barnDoorLengths[flap];
        const float angle = area.barnDoorAngles[flap];

        if(!(length > 0.0f) || angle >= 1.5706f)
        {
            continue;
        }

        // The outward side axis and the edge axis in panel coordinates.
        const float2 side = flap == 0u ? float2(1.0f, 0.0f) : flap == 1u ? float2(-1.0f, 0.0f) :
            flap == 2u ? float2(0.0f, 1.0f) : float2(0.0f, -1.0f);
        const float2 edge = float2(-side.y, side.x);
        const float halfExtent = flap < 2u ? area.halfWidth : area.halfHeight;
        const float halfAlong = flap < 2u ? area.halfHeight : area.halfWidth;
        const float cosine = cos(angle);
        const float sine = sin(angle);
        const float sidePosition = dot(local, side);
        const float sideDirection = dot(direction.xy, side);
        const float denominator = sideDirection * cosine - direction.z * sine;

        if(!(denominator > 1.0e-7f))
        {
            continue;
        }

        const float travel = (halfExtent - sidePosition) * cosine / denominator;

        if(!(travel > 0.0f))
        {
            continue;
        }

        const float hingeOffset = sidePosition + travel * sideDirection - halfExtent;
        const float height = travel * direction.z;
        const float along = hingeOffset * sine + height * cosine;
        const float alongEdge = dot(local, edge) + travel * dot(direction.xy, edge);

        if(along >= 0.0f && along <= length && abs(alongEdge) <= halfAlong + length)
        {
            return true;
        }
    }

    return false;
}

// The fraction of the panel each barn door leaves visible along local direction `direction` (z > 0), from the panel's centre
// line: 1 inside the flap's angle, falling linearly in tan(theta) to 0 where the flap hides the whole panel width. The product
// over the flaps; the volumetric and glass approximation's barn doors (AL7).
float AreaLightBarnDoorVisibility(AreaLight area, float3 direction)
{
    float visibility = 1.0f;

    [unroll]
    for(uint flap = 0u; flap < 4u; ++flap)
    {
        const float length = area.barnDoorLengths[flap];
        const float angle = area.barnDoorAngles[flap];

        if(!(length > 0.0f) || angle >= 1.5706f)
        {
            continue;
        }

        const float sideDirection = flap == 0u ? direction.x : flap == 1u ? -direction.x : flap == 2u ? direction.y : -direction.y;

        if(!(sideDirection > 0.0f))
        {
            continue;
        }

        const float halfExtent = flap < 2u ? area.halfWidth : area.halfHeight;
        const float slope = sideDirection / max(direction.z, 1.0e-6f);
        visibility *= saturate((2.0f * halfExtent + length * sin(angle) - slope * length * cos(angle)) /
            max(2.0f * halfExtent, 1.0e-6f));
    }

    return visibility;
}

// Square [0, 1]^2 to the unit disk (Shirley and Chiu's concentric map) and back; a Disk's texture coordinates and area sampling.
float2 AreaLightSquareToDisk(float2 square)
{
    const float2 offset = 2.0f * square - 1.0f;

    if(offset.x == 0.0f && offset.y == 0.0f)
    {
        return float2(0.0f, 0.0f);
    }

    float radius;
    float theta;

    if(abs(offset.x) > abs(offset.y))
    {
        radius = offset.x;
        theta = 0.25f * AREA_LIGHT_PI * (offset.y / offset.x);
    }
    else
    {
        radius = offset.y;
        theta = 0.5f * AREA_LIGHT_PI - 0.25f * AREA_LIGHT_PI * (offset.x / offset.y);
    }

    return radius * float2(cos(theta), sin(theta));
}

float2 AreaLightDiskToSquare(float2 disk)
{
    const float radius = length(disk);

    if(!(radius > 0.0f))
    {
        return float2(0.5f, 0.5f);
    }

    float phi = atan2(disk.y, disk.x);

    if(phi < -0.25f * AREA_LIGHT_PI)
    {
        phi += 2.0f * AREA_LIGHT_PI;
    }

    float a;
    float b;

    if(phi < 0.25f * AREA_LIGHT_PI)
    {
        a = radius;
        b = phi * a / (0.25f * AREA_LIGHT_PI);
    }
    else if(phi < 0.75f * AREA_LIGHT_PI)
    {
        b = radius;
        a = -(phi - 0.5f * AREA_LIGHT_PI) * b / (0.25f * AREA_LIGHT_PI);
    }
    else if(phi < 1.25f * AREA_LIGHT_PI)
    {
        a = -radius;
        b = (phi - AREA_LIGHT_PI) * a / (0.25f * AREA_LIGHT_PI);
    }
    else
    {
        b = -radius;
        a = -(phi - 1.5f * AREA_LIGHT_PI) * b / (0.25f * AREA_LIGHT_PI);
    }

    return saturate(0.5f * (float2(a, b) + 1.0f));
}

// The source texture's coordinates at a local panel point (u along the tangent, v down the bitangent, so the image reads
// upright from the front; a Disk maps the square concentrically).
float2 AreaLightTextureCoordinates(AreaLight area, float2 local)
{
    if((area.flags & AREA_LIGHT_FLAG_DISK) != 0u)
    {
        const float2 square = AreaLightDiskToSquare(local / max(area.halfWidth, 1.0e-6f));
        return float2(square.x, 1.0f - square.y);
    }

    return float2(0.5f + 0.5f * local.x / max(area.halfWidth, 1.0e-6f), 0.5f - 0.5f * local.y / max(area.halfHeight, 1.0e-6f));
}

// The source texture, filtered (bilinear within a level, linear between levels; texel loads, so no sampler is needed) at
// `level` (0: full resolution). White without a texture.
float3 AreaLightTexture(AreaLight area, float2 uv, float level)
{
    if(area.textureIndex == 0xFFFFFFFFu)
    {
        return float3(1.0f, 1.0f, 1.0f);
    }

    Texture2D<float4> texture = ResourceDescriptorHeap[NonUniformResourceIndex(area.textureIndex)];
    const float clampedLevel = clamp(level, 0.0f, area.textureMaximumMip);
    const uint lowerLevel = uint(floor(clampedLevel));
    const uint upperLevel = min(lowerLevel + 1u, uint(area.textureMaximumMip));
    const float levelBlend = clampedLevel - float(lowerLevel);
    float3 result = float3(0.0f, 0.0f, 0.0f);

    [unroll]
    for(uint pass = 0u; pass < 2u; ++pass)
    {
        const uint mip = pass == 0u ? lowerLevel : upperLevel;
        const float weight = pass == 0u ? 1.0f - levelBlend : levelBlend;

        if(weight <= 0.0f)
        {
            continue;
        }

        uint width;
        uint height;
        uint levels;
        texture.GetDimensions(mip, width, height, levels);
        const float2 position = saturate(uv) * float2(width, height) - 0.5f;
        const int2 base = int2(floor(position));
        const float2 blend = position - float2(base);
        const int2 maximum = int2(width, height) - 1;
        const float3 t00 = texture.Load(int3(clamp(base, int2(0, 0), maximum), mip)).rgb;
        const float3 t10 = texture.Load(int3(clamp(base + int2(1, 0), int2(0, 0), maximum), mip)).rgb;
        const float3 t01 = texture.Load(int3(clamp(base + int2(0, 1), int2(0, 0), maximum), mip)).rgb;
        const float3 t11 = texture.Load(int3(clamp(base + int2(1, 1), int2(0, 0), maximum), mip)).rgb;
        result += weight * lerp(lerp(t00, t10, blend.x), lerp(t01, t11, blend.x), blend.y);
    }

    return max(result, 0.0f);
}

// The radiance a point of the panel at local `local` emits towards unit `direction` (away from the panel), before the range
// window: zero behind a single-sided panel, through the barn doors (front only) and the spread profile, times the texture.
float3 AreaLightEmittedRadiance(AreaLight area, float2 local, float3 direction, float textureLevel)
{
    const float cosine = dot(direction, area.normal);
    const bool front = cosine > 0.0f;

    if(!front && (area.flags & AREA_LIGHT_FLAG_TWO_SIDED) == 0u)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const float faceCosine = abs(cosine);
    float profile = (area.flags & AREA_LIGHT_FLAG_SPREAD) != 0u ?
        AreaLightSpreadProfile(area.tanHalfSpread, area.spreadNormalization, faceCosine) : 1.0f;

    if(front && (area.flags & AREA_LIGHT_FLAG_BARN_DOORS) != 0u && profile > 0.0f)
    {
        const float3 localDirection = float3(dot(direction, area.tangent), dot(direction, area.bitangent), cosine);

        if(AreaLightBarnDoorsBlock(area, local, localDirection))
        {
            profile = 0.0f;
        }
    }

    if(!(profile > 0.0f))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    // The back face shows the image mirrored, as a back-lit sheet would.
    const float3 texture = (area.flags & AREA_LIGHT_FLAG_TEXTURED) != 0u ?
        AreaLightTexture(area, AreaLightTextureCoordinates(area, local), textureLevel) : float3(1.0f, 1.0f, 1.0f);
    return area.emission * texture * profile;
}

// The range window of a light at `distance` from its centre (SceneLights.hlsli's convention: positive range fades, negative
// cuts off).
// A table Light's reach from its position (point, spot and Area Lights): its range, plus an Area Light's bounding radius.
float SceneLightReach(GPULight light)
{
    return abs(light.range) + (light.type == SCENE_LIGHT_AREA ? max(light.padding.y, 0.0f) : 0.0f);
}

float AreaLightRangeWindow(float signedRange, float distance)
{
    const float range = abs(signedRange);

    if(!(distance < range))
    {
        return 0.0f;
    }

    if(signedRange > 0.0f)
    {
        const float ratio = distance / range;
        const float ratioSquared = ratio * ratio;
        const float fade = saturate(1.0f - ratioSquared * ratioSquared);
        return fade * fade;
    }

    return 1.0f;
}

// The nearest visible Area Light panel along a ray within tMax (AL2): the hit distance, the light, the local point and the
// radiance it sends back along the ray before any window or MIS weight. The panel is an emitter only: black where it does not
// emit (behind a single-sided panel, behind a barn door), never reflecting, and never found by shadow rays (it does not shadow
// itself or other lights).
struct AreaLightHit
{
    bool hit;
    float distance;
    float3 radiance;
    float3 position;
    AreaLight area;
};

AreaLightHit SceneAreaLightTrace(uint lightBufferIndex, float3 origin, float3 direction, float tMax)
{
    AreaLightHit nearest = (AreaLightHit)0;
    nearest.hit = false;
    nearest.distance = tMax;
    const AreaLightDirectory directory = SceneAreaLightDirectory(lightBufferIndex);

    for(uint index = 0u; index < directory.count; ++index)
    {
        const AreaLight area = SceneAreaLightLoadAt(lightBufferIndex, directory.first + index * AREA_LIGHT_EXTENSION_SLOTS);
        const float facing = dot(direction, area.normal);

        if(!area.valid || abs(facing) < 1.0e-7f)
        {
            continue;
        }

        const float distance = dot(area.centre - origin, area.normal) / facing;

        if(!(distance > 1.0e-4f) || !(distance < nearest.distance))
        {
            continue;
        }

        const float3 position = origin + direction * distance;
        const float2 local = float2(dot(position - area.centre, area.tangent), dot(position - area.centre, area.bitangent));
        const bool inside = (area.flags & AREA_LIGHT_FLAG_DISK) != 0u ? dot(local, local) <= area.halfWidth * area.halfWidth :
            abs(local.x) <= area.halfWidth && abs(local.y) <= area.halfHeight;

        if(!inside)
        {
            continue;
        }

        nearest.hit = true;
        nearest.distance = distance;
        nearest.position = position;
        nearest.area = area;
        nearest.radiance = AreaLightEmittedRadiance(area, local, -direction, 0.0f);
    }

    return nearest;
}

// Area lights (AL2): the visible panel a raster-primary pixel's camera ray meets in front of its surface, for the passes that add
// emission to raster primaries (EmissionComposite.hlsl, RrInputPreparation.hlsl): ndc the pixel centre's normalized device
// coordinates, sceneDepth the depth buffer's value there (any convention: points are unprojected with the jittered
// inverseViewProjection, and a depth that unprojects to no finite point is the sky, infinitely far). True with the radiance the
// panel sends to the camera (render units, unwindowed: the panel itself is seen wherever it is; black behind a single-sided
// panel or through a barn door) where a panel covers the pixel, which then hides the surface behind it.
float3 AreaLightUnproject(float4x4 inverseViewProjection, float2 ndc, float depth, out bool finitePoint)
{
    const float4 world = mul(inverseViewProjection, float4(ndc, depth, 1.0f));
    finitePoint = abs(world.w) > 1.0e-20f && all(isfinite(world));
    return finitePoint ? world.xyz / world.w : float3(0.0f, 0.0f, 0.0f);
}

bool AreaLightCameraPanel(uint lightBufferIndex, float4x4 inverseViewProjection, float3 cameraPosition, float2 ndc,
    float sceneDepth, out float3 radiance)
{
    radiance = float3(0.0f, 0.0f, 0.0f);

    if(lightBufferIndex == AREA_LIGHT_NO_BUFFER)
    {
        return false;
    }

    bool nearFinite;
    bool farFinite;
    const float3 nearPoint = AreaLightUnproject(inverseViewProjection, ndc, 0.25f, nearFinite);
    const float3 farPoint = AreaLightUnproject(inverseViewProjection, ndc, 0.75f, farFinite);

    if(!nearFinite || !farFinite)
    {
        return false;
    }

    float3 direction = farPoint - nearPoint;
    const float directionLength = length(direction);

    if(!(directionLength > 0.0f))
    {
        return false;
    }

    direction /= directionLength;
    direction = dot(direction, nearPoint - cameraPosition) < 0.0f ? -direction : direction;
    bool surfaceFinite;
    const float3 surface = AreaLightUnproject(inverseViewProjection, ndc, sceneDepth, surfaceFinite);
    const float surfaceDistance = surfaceFinite ? max(dot(surface - cameraPosition, direction), 0.0f) : 3.0e38f;
    const AreaLightHit hit = SceneAreaLightTrace(lightBufferIndex, cameraPosition, direction, surfaceDistance);

    if(!hit.hit)
    {
        return false;
    }

    radiance = all(isfinite(hit.radiance)) ? max(hit.radiance, 0.0f) : float3(0.0f, 0.0f, 0.0f);
    return true;
}

// -----------------------------------------------------------------------------
// Point and cosine lobe approximation (AL7)
// -----------------------------------------------------------------------------

// Radiance arriving at surfacePosition from an Area record as a point at its centre with the panel's cosine lobe (times the
// spread profile, the barn doors' penumbra and the texture's average hue), I(theta) = L A cos(theta) profile, over
// d^2 + A / pi: exact on the axis of a Lambertian disk and bounded at the panel. The range window as for Point/Spot.
float3 SceneAreaLightApproximateIncidence(GPULight light, float3 surfacePosition, out float3 directionToLight)
{
    const float3 toLight = light.position - surfacePosition;
    const float distanceSquared = dot(toLight, toLight);
    const float distance = sqrt(distanceSquared);
    directionToLight = distance > 0.0f ? toLight / distance : -light.direction;
    const float window = AreaLightRangeWindow(light.range, distance);

    if(!(window > 0.0f))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const float cosine = distance > 0.0f ? dot(-directionToLight, light.direction) : 1.0f;
    const bool twoSided = light.padding.x > 1.5f;

    if(!(cosine > 0.0f) && !twoSided)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const float faceCosine = abs(cosine);
    const float faceArea = max(light.cosInnerCone, 0.0f);
    const float tanHalfSpread = light.cosOuterCone;
    float lobe = faceCosine * (tanHalfSpread > 0.0f ? AreaLightSpreadProfile(tanHalfSpread,
        AreaLightSpreadNormalization(tanHalfSpread), faceCosine) : 1.0f);
    float3 radiance = light.radiance;
    const AreaLight area = SceneAreaLightForRecord(light);

    if(area.valid)
    {
        radiance = area.averageRadiance;

        if(cosine > 0.0f && (area.flags & AREA_LIGHT_FLAG_BARN_DOORS) != 0u)
        {
            const float3 direction = -directionToLight;
            lobe *= AreaLightBarnDoorVisibility(area, float3(dot(direction, area.tangent), dot(direction, area.bitangent), cosine));
        }
    }

    return radiance * (faceArea * lobe * window / (distanceSquared + faceArea / AREA_LIGHT_PI));
}

#endif
