#include "SceneDepth.hlsli"
#include "ColorSpace.hlsli"
#include "MaterialLighting.hlsli"
#include "ShadingNormal.hlsli"
#include "MaterialRowChannel.hlsli"
#include "SkyFrame.hlsli"

static const float RT_REFLECTION_ROUGHNESS_FADE_START = 0.30f;
static const float RT_REFLECTION_ROUGHNESS_FADE_END = 0.40f;

struct VSOutput
{
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD;
};

cbuffer GBufferConstants : register(b0)
{
    uint materialIndex;
    uint surfaceIndex;
    uint depthIndex;
    uint materialBufferIndex;
    uint environmentIndex;
    uint environmentCubemapIndex;
    uint diffuseIrradianceIndex;
    uint brdfIntegrationLUTIndex;
    uint ggxAverageAlbedoLUTIndex;
    uint ggxMultiscatterIrradianceIndex;
    uint shadowVisibilityIndex;
    uint reflectionIndex;
    uint giIrradianceIndex;
    uint enableRTGI;
    uint aoVisibilityIndex;
    uint lightingDebugView;
    float rtgiContactAOStrength;
    uint enableShadingNormalCorrection;
}

cbuffer ReconstructionConstants : register(b1)
{
    row_major float4x4 inverseViewProjection;

    float3 cameraPosition;
    uint geometricNormalIndex;
    uint motionIndex;
    // Physical sky S3: the published sky-view map for the background, or 0xFFFFFFFF (the equirect, as before).
    uint skyViewIndex;
    // S4: an HDRI sky's background slot equirect, or 0xFFFFFFFF.
    uint backgroundEquirectIndex;
    // S5: the physical sky's frame information (SkyFrame.hlsli), or 0xFFFFFFFF.
    uint skyFrameInfoIndex;
}

cbuffer DirectionalLightConstants : register(b2)
{
    float3 lightDirection;
    float lightIntensity;

    float3 lightColor;
    // Physical sky S2: cos(angular radius) of the visible sun disk in the background, or 2 for none (HDRI and neutral frames).
    float lightDiskCosine;
}

// Physical sky S5B: the moon's table light through the clouds' moon shadow (SceneLightMoonCloudShadow, defined below).
#define SCENE_LIGHTS_MOON_CLOUD_SHADOW 1
#include "SceneLights.hlsli"

cbuffer SceneLightConstants : register(b3)
{
    uint sceneLightCount;
    uint sceneLightBufferIndex;
    // Ray Tracing mode L2b: the light grid's lists (LightTiles.hlsl) and its tile count across (0: no grid; the constants'
    // zeroed padding on every other frame).
    uint sceneLightTileListIndex;
    uint sceneLightTilesX;
    // L2c: the frame's shadow data (ShadowData.hlsli) and the local atlas, or 0xFFFFFFFF (none this frame).
    uint localShadowDataIndex;
    uint localShadowAtlasIndex;
    // L4: the GI probe volume (ProbeVolume.hlsli), 0xFFFFFFFF for none.
    uint probeVolumeDataIndex;
    // Decal phase P2: the SurfaceExtras target (decal specular weight), or 0xFFFFFFFF.
    uint decalExtrasIndex;
    // Area lights (A3; A6): the Area Light shadow ratio's sums (AreaLightShadow.hlsl: R visible, G unshadowed), or 0xFFFFFFFF
    // (unshadowed).
    uint areaLightShadowIndex;
}

SamplerState sampler0 : register(s0);

#include "ShadowData.hlsli"
#include "ProbeVolume.hlsli"

static const uint SceneLightTileSize = 16u;
static const uint SceneLightTileBytes = 1024u;
static const uint SceneLightTileOverflow = 0xFFFFFFFFu;


// Ray Tracing mode L5 (R-14, D7): direct light on screen through the path tracer's OpenPBR BSDF, from the same G-buffer
// decode as Path Tracing's raster primary (PathTracePrimarySurface.hlsli), with the layer maps and the vertex color
// routes the G-buffer does not hold. The base tier (OPENPBR_LAYERED_LOBES=0, the DeferredLightingBase.hlsl variant) runs
// while no published material uses coat, fuzz, thin film or anisotropy.
cbuffer CompositeMaterialConstants : register(b4)
{
    row_major float4x4 compositeInverseCameraRelativeViewProjection;
    uint compositeLayerMapUVIndex;
    uint compositeVertexColorIndex;
    uint compositeMaterialTableIndex;
    uint compositeMaterialAverageTableIndex;
    uint compositeMaterialTableCosineMapping;
    // 0: the legacy metallic-roughness BRDF (no material tables this frame).
    uint compositeOpenPBRDirect;
    uint2 compositeResolution;
}

// The layer maps' sampler: the path tracer's material sampler (trilinear wrap); sampler0 clamps.
SamplerState compositeMaterialSampler : register(s1);

#define PATH_TRACE_PRIMARY_HAS_LAYER_MAPS 1
void PathTracePrimaryLayerMaps(uint2 pixel, StructuredBuffer<GPUMaterial> materials, uint materialIndex, float3 baseColor,
    inout GPUMaterial material);
#define PATH_TRACE_PRIMARY_HAS_VERTEX_COLOR 1
void PathTracePrimaryVertexColor(uint2 pixel, StructuredBuffer<GPUMaterial> materials, uint materialIndex,
    inout GPUMaterial material);
#include "PathTracePrimarySurface.hlsli"
#include "MaterialVertexColor.hlsli"

void PathTracePrimaryLayerMaps(uint2 pixel, StructuredBuffer<GPUMaterial> materials, uint materialIndex, float3 baseColor,
    inout GPUMaterial material)
{
    float2 uv;
    float logFootprint;

    if(MaterialLoadLayerMapUV(compositeLayerMapUVIndex, pixel, uv, logFootprint))
    {
        MaterialResolveLayerMaps(material, materials, materialIndex, baseColor, compositeMaterialSampler, uv,
            logFootprint);
    }
}

void PathTracePrimaryVertexColor(uint2 pixel, StructuredBuffer<GPUMaterial> materials, uint materialIndex,
    inout GPUMaterial material)
{
    MaterialPrimaryVertexColorLobes(compositeVertexColorIndex, pixel, materials, materialIndex, material);
}

// The pixel's OpenPBR surface (not lifted: only its lighting is evaluated here). false where the decode rejects it.
// Decal phase P2: the decal specular weight multiplier at the pixel (the SurfaceExtras target's x), 1 without the target.
float CompositeDecalSpecular(uint2 pixel)
{
    [branch]
    if(decalExtrasIndex == 0xFFFFFFFFu)
    {
        return 1.0f;
    }

    Texture2D<float4> extras = ResourceDescriptorHeap[decalExtrasIndex];
    return extras.Load(int3(pixel, 0)).x;
}

bool CompositeOpenPBRSurface(uint2 pixel, out PathTraceSurface surface)
{
    surface = (PathTraceSurface)0;

    if(compositeOpenPBRDirect == 0u)
    {
        return false;
    }

    PathTraceGBufferSample gBuffer = PathTraceLoadGBuffer(pixel, ResourceDescriptorHeap[depthIndex],
        ResourceDescriptorHeap[materialIndex], ResourceDescriptorHeap[surfaceIndex],
        ResourceDescriptorHeap[geometricNormalIndex]);
    PathTracePrimaryCamera camera;
    camera.inverseCameraRelativeViewProjection = compositeInverseCameraRelativeViewProjection;
    camera.cameraPosition = cameraPosition;
    camera.resolution = compositeResolution;
    StructuredBuffer<GPUMaterial> materials = ResourceDescriptorHeap[materialBufferIndex];
    PathTracePrimaryVertex vertex;

    if(!PathTraceDecodePrimaryVertex(pixel, gBuffer, camera, materials, compositeMaterialTableIndex,
        compositeMaterialAverageTableIndex, compositeMaterialTableCosineMapping, vertex))
    {
        return false;
    }

    [branch]
    if(MaterialHasLayerMaps(vertex.surface.material.lobeFlags))
    {
        PathTracePrimaryLayerMaps(pixel, materials, vertex.materialIndex, gBuffer.material.rgb, vertex.surface.material);
    }

    [branch]
    if((vertex.surface.material.lobeFlags & GPU_MATERIAL_VERTEX_COLOR_LOBES) != 0u)
    {
        PathTracePrimaryVertexColor(pixel, materials, vertex.materialIndex, vertex.surface.material);
    }

    const float decalSpecular = CompositeDecalSpecular(pixel);
    vertex.surface.material.specularWeight *= decalSpecular;
    vertex.surface.material.dielectricF0 *= decalSpecular;

    surface = vertex.surface;
    return PathTraceFinalizeSurface(surface);
}

#include "AreaLightLtc.hlsli"

// Area lights (A3; A6): the share of the pixel's Area Light irradiance that arrives unoccluded (AreaLightShadow.hlsl: the
// accumulated visible over unshadowed estimates, pooled over every Area Light); 1 without the ratio or where no estimate
// reached the pixel yet.
float AreaLightShadowRatio(GPULight light, uint2 pixel)
{
    if(areaLightShadowIndex == 0xFFFFFFFFu)
    {
        return 1.0f;
    }

    Texture2D<float4> ratios = ResourceDescriptorHeap[areaLightShadowIndex];
    const float2 sums = ratios.Load(int3(pixel, 0)).xy;
    return sums.y > 1.0e-4f ? saturate(sums.x / sums.y) : 1.0f;
}

// Area lights (A3): the front-side lobes of PathTraceEvaluateBSDFLobesPrepared for one direction, apart: the diffuse lobe and
// the base specular (single and multiple scatter), each through the layers above the base, the coat's own lobe (with its layer
// scale) and the fuzz lobe. Their sum is that function's value above the surface.
void AreaLightOpenPBRLobes(PathTraceSurface surface, PathTraceBSDFPrepared prepared, float3 direction, out float3 diffuse,
    out float3 base, out float3 coat, out float3 fuzz)
{
    diffuse = float3(0.0f, 0.0f, 0.0f);
    base = float3(0.0f, 0.0f, 0.0f);
    coat = float3(0.0f, 0.0f, 0.0f);
    fuzz = float3(0.0f, 0.0f, 0.0f);

    if(!PathTraceDirectionAboveSurface(surface, direction))
    {
        return;
    }

    const float normalDotLight = dot(surface.normal, direction);
    const float2 missingBiasLight = PathTracePreparedMissingEnergyAndBias(surface, prepared, normalDotLight);
    base = PathTraceEvaluateBaseSpecularFromTerms(surface, prepared.normalDotView, prepared.alphaSquared, prepared.smithViewRoot,
        direction) + PathTraceMultipleScatterFromTerms(surface, prepared.multipleScatterFresnel, prepared.averageMissing,
        missingBiasLight.x, prepared.missingView);

    if(PathTraceMetalness(surface) < 1.0f)
    {
        const float3 lambert = EvaluateEONDiffusePrepared(prepared.diffuse, surface.normal, direction, surface.view);
        const float3 specularAlbedoLight = PathTraceSpecularAlbedoFromTerms(surface, prepared.dielectricF0,
            prepared.dielectricMultipleScatterFresnel, normalDotLight, missingBiasLight);
        diffuse = PathTraceDiffuseWeightFromTerms(specularAlbedoLight, prepared.transmittedView, prepared.transmittedAverage) *
            lambert;
    }

    if(prepared.coatScale > 0.0f || PathTraceFuzzWeight(surface) > 0.0f)
    {
        const PathTraceLayerTerms layers = PathTracePreparedLayers(surface, prepared);
        const float3 layerFactor = PathTraceBaseLayerFactor(surface, layers, direction);
        diffuse *= layerFactor;
        base *= layerFactor;

        if(layers.coatScale > 0.0f)
        {
            coat = layers.coatScale * PathTraceEvaluateCoatSpecular(surface, layers, direction);
        }

        if(PathTraceFuzzWeight(surface) > 0.0f)
        {
            fuzz = PathTraceEvaluateFuzz(surface, direction);
        }
    }
}

// The frame (rows tangent, bitangent, normal) whose tangent is the view's direction in the surface plane.
float3x3 AreaLightViewFrame(float3 normal, float3 view)
{
    float3 tangent = view - normal * dot(normal, view);
    const float lengthSquared = dot(tangent, tangent);

    if(lengthSquared > 1.0e-12f)
    {
        tangent *= rsqrt(lengthSquared);
    }
    else
    {
        float3 bitangent;
        PathTraceBuildFrame(normal, tangent, bitangent);
    }

    return float3x3(tangent, cross(normal, tangent), normal);
}

// Area lights (A3, AL4): an Area Light's unshadowed reflected radiance at a raster primary, lobe by lobe (AreaLightLtc.hlsli). A
// mirror base (no prepared terms) and a point the panel cannot reach give 0; light through a translucent sheet is the caller's.
// baseSpecularScale: the share of the base specular lobe the LTC still gives; the rest is the traced reflection's, which shows
// the panel itself (RayTracedReflection.hlsl), so glossy and mirror surfaces do not count the panel twice.
float3 CompositeOpenPBRAreaLight(PathTraceSurface surface, PathTraceBSDFPrepared prepared, GPULight light, float3 position,
    float baseSpecularScale)
{
    const AreaLight area = SceneAreaLightForRecord(light);

    if(!area.valid)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const float3 fromCentre = position - area.centre;
    const float side = dot(fromCentre, area.normal);

    if(!(side > 0.0f) && (area.flags & AREA_LIGHT_FLAG_TWO_SIDED) == 0u)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const float window = AreaLightRangeWindow(light.range, length(light.position - position));
    const float centreDistance = length(fromCentre);
    const float profile = (area.flags & AREA_LIGHT_FLAG_SPREAD) != 0u && centreDistance > 0.0f ?
        AreaLightSpreadProfile(area.tanHalfSpread, area.spreadNormalization, abs(side) / centreDistance) : 1.0f;
    const float scale = window * profile;

    if(!(scale > 0.0f))
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const AreaLightPolygon polygon = AreaLightPanelPolygon(area, position);

    if(polygon.count < 3u)
    {
        return float3(0.0f, 0.0f, 0.0f);
    }

    const float3x3 frame = AreaLightViewFrame(surface.normal, surface.view);
    const float3x3 identity = float3x3(1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f);
    float3 result = float3(0.0f, 0.0f, 0.0f);
    float3 diffuse;
    float3 base;
    float3 coat;
    float3 fuzz;

    // Diffuse: the exact clamped-cosine integral, pi times the share, with the texture's average.
    const AreaLightLtcIntegral cosineIntegral = AreaLightLtcIntegrate(polygon, frame, identity);

    if(cosineIntegral.share > 0.0f)
    {
        const float3 direction = mul(cosineIntegral.localDirection, frame);
        AreaLightOpenPBRLobes(surface, prepared, direction, diffuse, base, coat, fuzz);
        result += diffuse * AreaLightLtcTexturedEmission(area, position, direction, -1.0f) *
            (AREA_LIGHT_LTC_PI * cosineIntegral.share);
    }

    // Base specular: the GGX LTC's share and the ratio estimator at the lobe's mean direction.
    const float baseAlpha = sqrt(prepared.alphaSquared);
    const float3x3 baseInverse = AreaLightLtcGgxInverse(prepared.normalDotView, baseAlpha);
    const AreaLightLtcIntegral baseIntegral = AreaLightLtcIntegrate(polygon, frame, baseInverse);

    if(baseIntegral.share > 0.0f && baseSpecularScale > 0.0f)
    {
        const float density = AreaLightLtcDensity(baseInverse, baseIntegral.localDirection);
        const float3 direction = mul(baseIntegral.localDirection, frame);
        AreaLightOpenPBRLobes(surface, prepared, direction, diffuse, base, coat, fuzz);

        if(density > 0.0f)
        {
            result += base * (baseIntegral.localDirection.z / density * baseIntegral.share * baseSpecularScale) *
                AreaLightLtcTexturedEmission(area, position, direction, 2.0f * baseAlpha);
        }
    }

    // Coat: the same with the coat's normal and roughness.
    if(prepared.coatScale > 0.0f)
    {
        const PathTraceLayerTerms layers = PathTracePreparedLayers(surface, prepared);
        const float coatAlpha = PathTraceGGXAlpha(saturate(surface.material.coatRoughness));
        const float3x3 coatFrame = AreaLightViewFrame(layers.coatNormal, surface.view);
        const float3x3 coatInverse = AreaLightLtcGgxInverse(layers.coatNormalDotView, coatAlpha);
        const AreaLightLtcIntegral coatIntegral = AreaLightLtcIntegrate(polygon, coatFrame, coatInverse);

        if(coatIntegral.share > 0.0f)
        {
            const float density = AreaLightLtcDensity(coatInverse, coatIntegral.localDirection);
            const float3 direction = mul(coatIntegral.localDirection, coatFrame);
            AreaLightOpenPBRLobes(surface, prepared, direction, diffuse, base, coat, fuzz);

            if(density > 0.0f)
            {
                result += coat * (coatIntegral.localDirection.z / density * coatIntegral.share) *
                    AreaLightLtcTexturedEmission(area, position, direction, 2.0f * coatAlpha);
            }
        }
    }

    // Fuzz: its own LTC, so tint I L exactly.
    if(PathTraceFuzzWeight(surface) > 0.0f)
    {
        float3 axisX;
        float2 inverseLtc;
        PathTraceFuzzTerms(surface, axisX, inverseLtc);
        const float3x3 fuzzFrame = float3x3(axisX, cross(surface.normal, axisX), surface.normal);
        const float3x3 fuzzInverse = float3x3(inverseLtc.x, 0.0f, inverseLtc.y, 0.0f, inverseLtc.x, 0.0f, 0.0f, 0.0f, 1.0f);
        const AreaLightLtcIntegral fuzzIntegral = AreaLightLtcIntegrate(polygon, fuzzFrame, fuzzInverse);

        if(fuzzIntegral.share > 0.0f)
        {
            const float3 direction = mul(fuzzIntegral.localDirection, fuzzFrame);
            result += PathTraceFuzzTint(surface) * fuzzIntegral.share *
                AreaLightLtcTexturedEmission(area, position, direction, -1.0f);
        }
    }

    result *= scale;
    return all(isfinite(result)) ? max(result, 0.0f) : float3(0.0f, 0.0f, 0.0f);
}

// One light's reflected (and, through a translucent sheet, transmitted) radiance: f(l) |n.l| times its incidence. The
// view-only terms are prepared once per pixel (PathTracePrepareBSDF), as ReSTIR PT's per-light evaluations do; a mirror
// base (no prepared table row) takes the full evaluation.
float3 CompositeOpenPBRLight(PathTraceSurface surface, PathTraceBSDFPrepared prepared, bool preparedValid,
    float3 directionToLight, float3 incidence)
{
    if(!any(incidence > 0.0f))
    {
        return 0.0f;
    }

    float3 diffuseValue;
    const float3 bsdf = preparedValid ?
        PathTraceEvaluateBSDFLobesPrepared(surface, prepared, directionToLight, diffuseValue) :
        PathTraceEvaluateBSDF(surface, directionToLight);
    const float3 value = bsdf * abs(dot(surface.normal, directionToLight)) * incidence;
    return all(isfinite(value)) ? max(value, 0.0f) : 0.0f;
}

float SceneLightMoonCloudShadow(float3 surfacePosition)
{
    return SkyFrameMoonCloudShadow(skyFrameInfoIndex, surfacePosition);
}

// The material's direct BRDF for one light direction, using exactly the sun path's LUT inputs and
// per-model evaluation, so table Lights and the sun shade identically.
float3 EvaluateMaterialDirectBRDF(
    GPUMaterial gpuMaterial,
    float3 baseColor,
    float3 normal,
    float3 directionToLight,
    float3 viewDirection,
    float roughness,
    float NdotV,
    Texture2D<float2> brdfIntegrationLUT,
    Texture2D<float> ggxAverageAlbedoLUT)
{
    float NdotL = saturate(dot(normal, directionToLight));
    float directionalAlbedoLight = 0.0f;
    float directionalAlbedoView = 0.0f;
    float averageAlbedo = 0.0f;

    if(NdotL > 0.0f && NdotV > 0.0f)
    {
        float2 lightData = brdfIntegrationLUT.SampleLevel(sampler0, float2(NdotL, roughness), 0.0f).rg;
        float2 viewData = brdfIntegrationLUT.SampleLevel(sampler0, float2(NdotV, roughness), 0.0f).rg;
        directionalAlbedoLight = lightData.x + lightData.y;
        directionalAlbedoView = viewData.x + viewData.y;
        averageAlbedo = ggxAverageAlbedoLUT.SampleLevel(sampler0, float2(roughness, 0.5f), 0.0f).r;
    }

    // Legacy maps every OpenPBR material onto its metallic-roughness BRDF (MaterialLighting.hlsli).
    return EvaluateMetallicRoughnessDirectBRDF(gpuMaterial, baseColor, normal, directionToLight, viewDirection,
        directionalAlbedoLight, directionalAlbedoView, averageAlbedo);
}

VSOutput VSMain(uint vertexID : SV_VertexID)
{
    VSOutput output;

    float2 positions[3] =
    {
        float2(-1.0f, -1.0f),
        float2(-1.0f,  3.0f),
        float2( 3.0f, -1.0f)
    };

    float2 uvs[3] =
    {
        float2(0.0f,  1.0f),
        float2(0.0f, -1.0f),
        float2(2.0f,  1.0f)
    };

    output.position =
        float4(
            positions[vertexID],
            0.0f,
            1.0f
        );

    output.uv =
        uvs[vertexID];

    return output;
}

float3 ReconstructWorldDirection(float2 uv)
{
    float2 ndc;

    ndc.x =
        uv.x * 2.0f - 1.0f;

    ndc.y =
        1.0f - uv.y * 2.0f;

    float4 clipPosition =
        float4(
            ndc,
            1.0f,
            1.0f
        );

    float4 worldPosition =
        mul(
            inverseViewProjection,
            clipPosition
        );

    worldPosition /=
        worldPosition.w;

    return normalize(
        worldPosition.xyz -
        cameraPosition
    );
}

float4 PSMain(VSOutput input) : SV_Target0
{
    Texture2D<float4> materialTexture =
        ResourceDescriptorHeap[
            materialIndex
        ];

    Texture2D<float4> surfaceTexture =
        ResourceDescriptorHeap[
            surfaceIndex
        ];

    Texture2D<float> depthTexture =
        ResourceDescriptorHeap[
            depthIndex
        ];

    Texture2D<float4> environmentTexture =
        ResourceDescriptorHeap[
            environmentIndex
        ];

    TextureCube<float4> environmentCubemap =
        ResourceDescriptorHeap[
            environmentCubemapIndex
        ];

    TextureCube<float4> diffuseIrradiance =
        ResourceDescriptorHeap[
            diffuseIrradianceIndex
        ];

    Texture2D<float2> brdfIntegrationLUT =
        ResourceDescriptorHeap[
            brdfIntegrationLUTIndex
        ];

    Texture2D<float> ggxAverageAlbedoLUT =
        ResourceDescriptorHeap[
            ggxAverageAlbedoLUTIndex
        ];

    TextureCube<float4> ggxMultiscatterIrradiance =
        ResourceDescriptorHeap[
            ggxMultiscatterIrradianceIndex
        ];

    Texture2D<float> shadowVisibilityTexture =
        ResourceDescriptorHeap[
            shadowVisibilityIndex
        ];

    Texture2D<float4> reflectionTexture =
        ResourceDescriptorHeap[
            reflectionIndex
        ];

    int2 pixel =
        int2(input.position.xy);

    float depth =
        depthTexture.Load(
            int3(
                pixel,
                0
            )
        );

    if(lightingDebugView == 32u && !SceneDepthIsSurface(depth))
    {
        return float4(0.0f, 0.0f, 0.0f, 1.0f);
    }

    if(!SceneDepthIsSurface(depth))
    {
        float3 worldDirection =
            ReconstructWorldDirection(
                input.uv
            );

        float2 environmentUV =
            DirectionToEquirectangularUV(
                worldDirection
            );

        float3 environmentColor;

        if(skyViewIndex != 0xFFFFFFFFu)
        {
            // Custom sky SK-2: the sky-view map leaves the sun's glow out; it is drawn per pixel.
            environmentColor = SampleSkyView(skyViewIndex, worldDirection) +
                SkyFrameSunGlow(skyFrameInfoIndex, -lightDirection, worldDirection);
        }
        else if(backgroundEquirectIndex != 0xFFFFFFFFu)
        {
            Texture2D<float4> background = ResourceDescriptorHeap[backgroundEquirectIndex];
            environmentColor = background.SampleLevel(sampler0, environmentUV, 0.0f).rgb;
        }
        else
        {
            environmentColor = environmentTexture.SampleLevel(sampler0, environmentUV, 0.0f).rgb;
        }

        // Physical sky S5: the stars and the moon's disk, per pixel (the clouds are composited over the frame later). S5B: with the
        // pixel's angular footprint, so stars smaller than a pixel spread over it rather than shimmer.
        uint targetWidth;
        uint targetHeight;
        depthTexture.GetDimensions(targetWidth, targetHeight);
        const float3 centreDirection = normalize(worldDirection);
        const float footprint = max(
            length(normalize(ReconstructWorldDirection(input.uv + float2(1.0f / float(targetWidth), 0.0f))) - centreDirection),
            length(normalize(ReconstructWorldDirection(input.uv + float2(0.0f, 1.0f / float(targetHeight)))) - centreDirection));
        environmentColor += SkyFrameNightBackground(skyFrameInfoIndex, worldDirection, footprint);

        // Physical sky S2: the sun disk (never baked into the sky), E / (pi sin^2 alpha) clamped to the display maximum. Sun disk edge
        // (2026-11-25): limb-darkened and covered over the pixel's footprint (Common.hlsli), so the edge does not alias. Custom sky
        // SK-1: a styled sun (surface texture, limb darkening) through SkyFrameSunDisk.
        if(lightDiskCosine < 1.0f)
        {
            float sinSquared = (1.0f - lightDiskCosine) * (1.0f + lightDiskCosine);
            environmentColor += SkyFrameSunDisk(skyFrameInfoIndex, lightColor * lightIntensity / (PI * max(sinSquared, 1.0e-12f)),
                -lightDirection, worldDirection, lightDiskCosine, footprint);
        }

        return float4(
            environmentColor,
            1.0f
        );
    }

    float shadowVisibility =
        shadowVisibilityTexture.Load(
            int3(
                pixel,
                0
            )
        );

    float2 ndc;

    ndc.x =
        input.uv.x * 2.0f - 1.0f;

    ndc.y =
        1.0f - input.uv.y * 2.0f;

    float4 clipPosition =
        float4(
            ndc,
            depth,
            1.0f
        );

    float4 worldPosition =
        mul(
            inverseViewProjection,
            clipPosition
        );

    worldPosition /=
        worldPosition.w;

    // Physical sky S5: the clouds' shadow on the sun.
    shadowVisibility *= SkyFrameCloudShadow(skyFrameInfoIndex, worldPosition.xyz);

    // Reserved for material AO composition; leave lighting unchanged in this step.
    Texture2D<float4> motionTexture = ResourceDescriptorHeap[motionIndex];
    float materialAO = saturate(motionTexture.Load(int3(pixel, 0)).a);

    float4 materialData =
        materialTexture.Load(
            int3(
                pixel,
                0
            )
        );

    float3 baseColor =
        materialData.rgb;

    float4 surfaceData =
        surfaceTexture.Load(
            int3(
                pixel,
                0
            )
        );

    float3 normal =
        normalize(
            surfaceData.rgb
        );

    uint gpuMaterialIndex =
        MaterialRowDecode(
            surfaceData.a
        );

    StructuredBuffer<GPUMaterial> materialBuffer =
        ResourceDescriptorHeap[
            materialBufferIndex
        ];

    GPUMaterial gpuMaterial =
        materialBuffer[
            gpuMaterialIndex
        ];

    {
        Texture2D<float4> geometricNormalTexture = ResourceDescriptorHeap[geometricNormalIndex];
        gpuMaterial.metallic = saturate(geometricNormalTexture.Load(int3(pixel, 0)).a);
    }

    // The G-buffer holds the effective roughness (the constant times the roughness or ARM texture, Triangle.hlsl), as
    // every other consumer reads it; the BRDF helpers read gpuMaterial.roughness, so it is replaced there.
    gpuMaterial.roughness = saturate(materialData.a);

    float roughness =
        gpuMaterial.roughness;

    float3 lightDirectionToSurface =
        lightDirection;

    float3 directionToLight =
        -lightDirectionToSurface;

    float3 viewDirection =
        normalize(
            cameraPosition -
            worldPosition.xyz
        );

    // Development-only mode 32 is gated by the CPU debug-view plumbing.
    if(lightingDebugView == 32u)
    {
        Texture2D<float4> geometricNormalTexture = ResourceDescriptorHeap[geometricNormalIndex];
        float3 geometricNormal = geometricNormalTexture.Load(int3(pixel, 0)).rgb;
        float geometricNormalLengthSquared = dot(geometricNormal, geometricNormal);
        float shadingNormalLengthSquared = dot(surfaceData.rgb, surfaceData.rgb);

        if(!all(isfinite(geometricNormal)) || !isfinite(geometricNormalLengthSquared) ||
           geometricNormalLengthSquared < 1.0e-8f || !all(isfinite(surfaceData.rgb)) ||
           !isfinite(shadingNormalLengthSquared) || shadingNormalLengthSquared < 1.0e-8f ||
           !all(isfinite(worldPosition)) || !all(isfinite(viewDirection)))
        {
            return float4(1.0f, 1.0f, 0.0f, 1.0f);
        }

        geometricNormal *= rsqrt(geometricNormalLengthSquared);
        float geometricNormalDotView = dot(geometricNormal, viewDirection);
        float shadingNormalDotView = dot(normal, viewDirection);
        bool crossesViewHorizon = geometricNormalDotView > 0.0f && shadingNormalDotView <= 0.0f;

        return float4(crossesViewHorizon ? float3(1.0f, 0.0f, 1.0f) : float3(0.0f, 0.0f, 0.0f), 1.0f);
    }

    if(enableShadingNormalCorrection != 0u)
    {
        Texture2D<float4> referenceNormalTexture = ResourceDescriptorHeap[geometricNormalIndex];
        float3 referenceNormal = referenceNormalTexture.Load(int3(pixel, 0)).rgb;
        float referenceLengthSquared = dot(referenceNormal, referenceNormal);

        if(all(isfinite(referenceNormal)) && isfinite(referenceLengthSquared) && referenceLengthSquared > 1.0e-8f)
        {
            referenceNormal *= rsqrt(referenceLengthSquared);
            normal = CorrectShadingNormalViewHorizon(normal, referenceNormal, viewDirection);
        }
    }

    float NdotL =
        saturate(
            dot(
                normal,
                directionToLight
            )
        );

    float NdotV =
        saturate(
            dot(
                normal,
                viewDirection
            )
        );

    float3 directBRDF =
        float3(
            0.0f,
            0.0f,
            0.0f
        );

    float3 environmentDiffuse =
        float3(
            0.0f,
            0.0f,
            0.0f
        );

    float3 environmentSpecular =
        float3(
            0.0f,
            0.0f,
            0.0f
        );

    float3 rayTracedSpecular =
        float3(
            0.0f,
            0.0f,
            0.0f
        );

    float rtWeight =
        1.0f - smoothstep(
            RT_REFLECTION_ROUGHNESS_FADE_START,
            RT_REFLECTION_ROUGHNESS_FADE_END,
            roughness
        );

    float3 finalSpecular = float3(0.0f, 0.0f, 0.0f);

    float3 reflectionRadiance =
        reflectionTexture.Load(
            int3(
                pixel,
                0
            )
        ).rgb;

    float3 irradiance = float3(0.0f, 0.0f, 0.0f);
    {
        if(enableRTGI != 0)
        {
            Texture2D<float4> giIrradiance = ResourceDescriptorHeap[giIrradianceIndex];
            irradiance = giIrradiance.Load(int3(pixel, 0)).rgb;
            // Ray Tracing mode L3c (R-25): the GI's own rays already carry the occlusion; the AO (now from those rays' hit
            // distances) no longer darkens it a second time (it was applied squared). It still shades the specular below.
        }
        else
        {
            irradiance = diffuseIrradiance.SampleLevel(sampler0, normal, 0.0f).rgb;
            Texture2D<float> aoVisibility = ResourceDescriptorHeap[aoVisibilityIndex];
            irradiance *= saturate(aoVisibility.Load(int3(pixel, 0)));
        }
    }

    Texture2D<float> specularAOTexture =
        ResourceDescriptorHeap[aoVisibilityIndex];

    float specularVisibility =
        specularAOTexture.Load(int3(pixel, 0));

    float specularAO = lerp(
        1.0f,
        isfinite(specularVisibility) ? saturate(specularVisibility) : 1.0f,
        saturate(rtgiContactAOStrength)
    );

    {
        float metallic =
            saturate(
                gpuMaterial.metallic
            );

        float3 F0 = LegacyMaterialF0(gpuMaterial, baseColor, metallic);
        float3 diffuseColor = LegacyMaterialDiffuseColor(gpuMaterial, baseColor, metallic);

        float directDirectionalAlbedoLight =
            0.0f;

        float directDirectionalAlbedoView =
            0.0f;

        float directAverageAlbedo =
            0.0f;

        if(NdotL > 0.0f && NdotV > 0.0f)
        {
            float2 directionalAlbedoLightData =
                brdfIntegrationLUT.SampleLevel(
                    sampler0,
                    float2(
                        NdotL,
                        roughness
                    ),
                    0.0f
                ).rg;

            float2 directionalAlbedoViewData =
                brdfIntegrationLUT.SampleLevel(
                    sampler0,
                    float2(
                        NdotV,
                        roughness
                    ),
                    0.0f
                ).rg;

            directDirectionalAlbedoLight =
                directionalAlbedoLightData.x +
                directionalAlbedoLightData.y;

            directDirectionalAlbedoView =
                directionalAlbedoViewData.x +
                directionalAlbedoViewData.y;

            directAverageAlbedo =
                ggxAverageAlbedoLUT.SampleLevel(
                    sampler0,
                    float2(
                        roughness,
                        0.5f
                    ),
                    0.0f
                ).r;
        }

        directBRDF =
            EvaluateMetallicRoughnessDirectBRDF(
                gpuMaterial,
                baseColor,
                normal,
                directionToLight,
                viewDirection,
                directDirectionalAlbedoLight,
                directDirectionalAlbedoView,
                directAverageAlbedo
            );

        float3 reflectionDirection =
            reflect(
                -viewDirection,
                normal
            );

        float maxEnvironmentMip =
            EnvironmentCubeMaximumMip(environmentCubemap);

        float environmentMip =
            roughness *
            maxEnvironmentMip;

        float3 prefilteredEnvironment =
            environmentCubemap.SampleLevel(
                sampler0,
                reflectionDirection,
                environmentMip
            ).rgb;

        float2 integratedBRDF =
            brdfIntegrationLUT.SampleLevel(
                sampler0,
                float2(
                    NdotV,
                    roughness
                ),
                0.0f
            ).rg;

        environmentSpecular =
            prefilteredEnvironment *
            (
                F0 *
                integratedBRDF.x +
                integratedBRDF.y
            );

        float directionalAlbedoView =
            saturate(
                integratedBRDF.x +
                integratedBRDF.y
            );

        float averageAlbedo =
            ggxAverageAlbedoLUT.SampleLevel(
                sampler0,
                float2(
                    roughness,
                    0.5f
                ),
                0.0f
            ).r;

        float3 averageFresnel =
            AverageSchlickFresnel(F0);

        float3 multipleScatterFresnel =
            EvaluateGGXMultipleScatterFresnel(
                averageAlbedo,
                averageFresnel
            );

        float multiscatterMip =
            roughness * EnvironmentCubeMaximumMip(ggxMultiscatterIrradiance);

        float3 multiscatterIrradiance =
            ggxMultiscatterIrradiance.SampleLevel(
                sampler0,
                normal,
                multiscatterMip
            ).rgb;

        float multiscatterNormalization =
            max(
                1.0f - averageAlbedo,
                1.0e-6f
            );

        float3 environmentMultipleScatter =
            multiscatterIrradiance *
            multipleScatterFresnel *
            (1.0f - directionalAlbedoView) *
            INV_PI /
            multiscatterNormalization;

        environmentSpecular +=
            environmentMultipleScatter;

        rayTracedSpecular =
            reflectionRadiance;

        // Ray Tracing mode L4 (R-24): where the probe volume covers the pixel, the environment specular (the rough surfaces'
        // share, and the glossy ones' outside the traced range) is occluded by the probes' irradiance over the sky's, so
        // interiors no longer reflect the unoccluded sky.
        if(probeVolumeDataIndex != 0xFFFFFFFFu && rtWeight < 1.0f)
        {
            const float4 probes = ProbeVolumeIrradiance(probeVolumeDataIndex, sampler0, worldPosition.xyz, normal,
                -viewDirection);

            if(all(isfinite(probes)) && probes.a > 0.0f)
            {
                const float skyLuminance = dot(diffuseIrradiance.SampleLevel(sampler0, normal, 0.0f).rgb,
                    WorkingLuminanceWeights);
                const float probeLuminance = dot(probes.rgb, WorkingLuminanceWeights);
                environmentSpecular *= lerp(1.0f, saturate(probeLuminance / max(skyLuminance, 1.0e-6f)), probes.a);
            }
        }

        finalSpecular =
            lerp(environmentSpecular * specularAO, rayTracedSpecular, rtWeight);

        float3 environmentFresnel =
            F0 +
            (1.0f - F0) *
            pow(
                1.0f - NdotV,
                5.0f
            );

        float3 environmentDiffuseWeight =
            1.0f -
            environmentFresnel;

        environmentDiffuse =
            environmentDiffuseWeight *
            (diffuseColor / PI) *
            irradiance;
    }

    // Apply receiver material AO once after indirect composition for every model (and the decal specular weight, phase P2).
    environmentDiffuse *= materialAO;
    finalSpecular *= materialAO * CompositeDecalSpecular(pixel);

    PathTraceSurface openPBRSurface;
    const bool openPBRDirect = CompositeOpenPBRSurface(pixel, openPBRSurface);
    PathTraceBSDFPrepared openPBRPrepared = (PathTraceBSDFPrepared)0;
    const bool openPBRPreparedValid = openPBRDirect && !PathTraceBaseIsMirror(openPBRSurface);

    if(openPBRPreparedValid)
    {
        openPBRPrepared = PathTracePrepareBSDF(openPBRSurface);
    }

    float3 directional = openPBRDirect ?
        CompositeOpenPBRLight(openPBRSurface, openPBRPrepared, openPBRPreparedValid, directionToLight,
            lightColor * lightIntensity * shadowVisibility) :
        directBRDF *
        lightColor *
        lightIntensity *
        NdotL *
        shadowVisibility;

    // P-13 thin-walled translucency (design section 8.2, decision D5): the front shades with the reflected albedo (the
    // G-buffer's front color); a translucent sheet also lets direct light through from behind, the Lambertian
    // back-light term (1 - M) base_weight rho_T max(-n.l, 0) / pi per light. The sun's visibility is the far side's when
    // the sun is behind the sheet (RayTracedShadow.hlsl), table Lights stay unshadowed. RT GI and reflections ignore it.
    const bool translucent = MaterialIsTranslucent(gpuMaterial);
    float3 translucencyAlbedo = float3(0.0f, 0.0f, 0.0f);

    // L5: the OpenPBR BSDF already transmits through a translucent sheet (its far-side diffuse lobe).
    if(translucent && !openPBRDirect)
    {
        translucencyAlbedo = (1.0f - saturate(gpuMaterial.metallic)) * saturate(gpuMaterial.baseWeight) *
            MaterialSubsurfaceTransmissionFromFront(gpuMaterial, baseColor) * INV_PI;
        directional += translucencyAlbedo * lightColor * lightIntensity * saturate(-dot(normal, directionToLight)) *
            shadowVisibility;
    }

    // LIGHT.1 table Lights: unshadowed direct light only. They are not RTGI inputs, so nothing
    // here is also counted as indirect light, and material AO stays indirect-only as for the sun.
    float3 sceneLightDirect = float3(0.0f, 0.0f, 0.0f);
    uint boundedLightCount = sceneLightCount;
    // L2b: the pixel's tile list, when the grid was built and the tile did not overflow.
    bool tileList = false;
    uint tileBase = 0u;

    if(sceneLightTilesX != 0u && sceneLightCount != 0u)
    {
        ByteAddressBuffer tileLists = ResourceDescriptorHeap[sceneLightTileListIndex];
        const uint2 tile = uint2(input.position.xy) / SceneLightTileSize;
        tileBase = (tile.x + sceneLightTilesX * tile.y) * SceneLightTileBytes;
        const uint tileCount = tileLists.Load(tileBase);

        if(tileCount != SceneLightTileOverflow)
        {
            tileList = true;
            boundedLightCount = min(tileCount, sceneLightCount);
        }
    }

    [loop]
    for(uint listIndex = 0u; listIndex < boundedLightCount; ++listIndex)
    {
        uint lightIndex = listIndex;

        if(tileList)
        {
            ByteAddressBuffer tileLists = ResourceDescriptorHeap[sceneLightTileListIndex];
            lightIndex = tileLists.Load(tileBase + 4u + listIndex * 4u);
        }

        GPULight sceneLight = SceneLightLoad(sceneLightBufferIndex, lightIndex);

        // Area lights (A3, AL4): the panel's light by LTC, lobe by lobe, times its traced shadow ratio; a mirror base (no
        // prepared terms) and translucency's far side take the point-and-lobe approximation below.
        if(sceneLight.type == SCENE_LIGHT_AREA && openPBRDirect && openPBRPreparedValid)
        {
            // A6: where the traced reflection carries the base specular (rtWeight), it also shows the panel.
            float3 areaLight = CompositeOpenPBRAreaLight(openPBRSurface, openPBRPrepared, sceneLight, worldPosition.xyz,
                1.0f - rtWeight);

            if(any(areaLight > 0.0f))
            {
                areaLight *= AreaLightShadowRatio(sceneLight, uint2(input.position.xy));
            }

            sceneLightDirect += areaLight;

            if(!translucent)
            {
                continue;
            }

            float3 backDirection;
            const float3 backIncidence = EvaluateSceneLightIncidence(sceneLight, worldPosition.xyz, backDirection);

            if(dot(normal, backDirection) < 0.0f)
            {
                sceneLightDirect += CompositeOpenPBRLight(openPBRSurface, openPBRPrepared, openPBRPreparedValid, backDirection,
                    backIncidence);
            }

            continue;
        }

        float3 directionToSceneLight;
        float3 incidentRadiance = EvaluateSceneLightIncidence(sceneLight, worldPosition.xyz, directionToSceneLight);

        // L2c: point and spot Lights with an atlas face this frame are shadowed (the rest stay unshadowed).
        if((sceneLight.type == SCENE_LIGHT_POINT || sceneLight.type == SCENE_LIGHT_SPOT) && any(incidentRadiance > 0.0f))
        {
            incidentRadiance *= ShadowDataLocalVisibility(localShadowDataIndex, sampler0, lightIndex, sceneLight.position,
                worldPosition.xyz, normal, 4u);
        }
        // Area lights (A3): the point-and-lobe approximation (mirror bases, the legacy BRDF) takes the same shadow ratio.
        else if(sceneLight.type == SCENE_LIGHT_AREA && any(incidentRadiance > 0.0f))
        {
            incidentRadiance *= AreaLightShadowRatio(sceneLight, uint2(input.position.xy));
        }

        if(openPBRDirect)
        {
            sceneLightDirect += CompositeOpenPBRLight(openPBRSurface, openPBRPrepared, openPBRPreparedValid,
                directionToSceneLight, incidentRadiance);
            continue;
        }

        float sceneLightNdotL = saturate(dot(normal, directionToSceneLight));

        if(translucent && all(isfinite(incidentRadiance)))
        {
            sceneLightDirect += translucencyAlbedo * max(incidentRadiance, 0.0f) *
                saturate(-dot(normal, directionToSceneLight));
        }

        if(sceneLightNdotL <= 0.0f || all(incidentRadiance <= 0.0f))
        {
            continue;
        }

        float3 sceneLightBRDF = EvaluateMaterialDirectBRDF(gpuMaterial, baseColor, normal, directionToSceneLight,
            viewDirection, roughness, NdotV, brdfIntegrationLUT, ggxAverageAlbedoLUT);
        sceneLightDirect += sceneLightBRDF * incidentRadiance * sceneLightNdotL;
    }

    directional += sceneLightDirect;

    float3 lighting =
        directional +
        environmentDiffuse +
        finalSpecular;

    return float4(
        lighting,
        1.0f
    );
}
