// NVIDIA SHARC v1.8.3 update (training), included after PathTraceReference.hlsl by the SharcNv/ training variants. One
// thread per trainingTile x trainingTile pixel tile traces that tile's chosen pixel from its decoded G-buffer vertex
// through the production path loop, whose PathTraceSharcNv.hlsli hooks deposit into the cache. Nothing is written to the
// image, the accumulation or the path statistics.
//
// R-48: a compute shader (SharcNv/PathTraceSharcNvTraining*Compute.hlsl, cs_6_6, entry PathTraceSharcNvTrainingCS,
// PATH_TRACE_DIRECT_COMPUTE), whose path loop traces inline RayQuery (PathTraceTraceRadianceInline, and PathTraceVisible's
// RayQuery form through PATH_TRACE_SECONDARY_SHADOW_RAY_QUERY). The DXR update libraries it replaced were removed on
// 2026-12-04.

#ifndef PATH_TRACE_DIRECT_COMPUTE
#error SHARC training is a compute shader: compile it with PATH_TRACE_DIRECT_COMPUTE (SharcNv/...Compute.hlsl).
#endif

void PathTraceSharcNvTrainThread(uint thread)
{
    uint2 pixel;

    if(!PathTraceSharcNvTrainingPixel(thread, pixel))
    {
        return;
    }

    PathTraceRasterFirstVertex rasterFirstVertex = PathTraceDecodeRasterFirstVertex(pixel);
    uint rayCount = 0u;

    for(uint sampleOffset = 0u; sampleOffset < samplesPerFrame; ++sampleOffset)
    {
        // A random stream of its own (the top bit of the sample index), so a trained pixel's path is independent of the
        // path the image traces for the same pixel and sample.
        PathTraceRandom random = PathTraceCreateRandom(pixel, (accumulatedSamples + sampleOffset) | 0x80000000u);
        // Sphere and mesh light points (PathTraceSampleTableLight): a stream of their own per frame, as the image's paths.
        PathTraceSetLightSampleSeed(pixel, (accumulatedSamples + sampleOffset) | 0x80000000u);
        PathTraceExtraction extraction = PathTraceEmptyExtraction();
        PathTracePrimaryRadiance(PATH_TRACE_PRIMARY_RASTER, pixel, rasterFirstVertex, random, rayCount, false,
            extraction);
    }

    SharcNvCount(sharcNv, SHARC_NV_STATISTIC_TRAINING_PATHS, true);
}

// One thread per training tile, in groups of PATH_TRACE_SHARC_NV_TRAINING_GROUP_SIZE
// (PathTraceReferencePass::SharcTrainingComputeGroupSize); the pass dispatches ceil(tiles / group size) groups.
static const uint PATH_TRACE_SHARC_NV_TRAINING_GROUP_SIZE = 64u;

[numthreads(PATH_TRACE_SHARC_NV_TRAINING_GROUP_SIZE, 1, 1)]
void PathTraceSharcNvTrainingCS(uint3 thread : SV_DispatchThreadID)
{
    PathTraceSharcNvTrainThread(thread.x);
}
