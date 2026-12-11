#pragma once

#include "Renderer/GpuTimestampProfiler.h"

#include <cstdint>

struct RendererStatistics
{
    uint64_t frameSerial = 0;

    uint64_t geometryDrawCalls = 0;
    uint64_t submittedTriangles = 0;

    uint64_t renderObjectCount = 0;
    uint64_t tlasInstanceCount = 0;

    // Occlusion culling (2026-11-30). geometryDrawCalls and submittedTriangles count the draws after frustum culling (GPU
    // occlusion culling's candidates included). The occlusion counters are those of frame occlusionStatisticsSerial (two
    // frames back, 0 when none): candidates, and how many of them the first and the second pass drew.
    uint32_t geometryCullingMode = 0;
    bool occlusionCullingActive = false;
    uint64_t frustumCulledSlots = 0;
    uint64_t occlusionStatisticsSerial = 0;
    uint32_t occlusionCandidates = 0;
    uint32_t occlusionFirstPass = 0;
    uint32_t occlusionSecondPass = 0;

    // Close-range displacement (DisplacementPass), read back two frames later like the occlusion counters: displaced draws,
    // patch leaves (up to 64 triangles each), flat leaves (one triangle), triangles drawn (upper bound), the pass's GPU
    // time, and the quality guard's current smallest edge and geometry range in pixels. Dropped: leaves past the buffers
    // (they grow on the next frame).
    uint64_t displacementStatisticsSerial = 0;
    uint32_t displacementDraws = 0;
    uint32_t displacementPatches = 0;
    uint32_t displacementFlats = 0;
    uint32_t displacementDropped = 0;
    uint64_t displacementTriangles = 0;
    double displacementMilliseconds = 0.0;
    double displacementSelectionMilliseconds = 0.0;
    float displacementEdgePixels = 0.0f;
    float displacementRangePixels = 0.0f;

    // The geometry pass of a frame or two back, after all culling: triangles drawn, triangles left after clipping, and pixel
    // shader runs. Only while RendererOptions::triangleDensity is on.
    uint64_t geometryTrianglesDrawn = 0;
    uint64_t geometryTrianglesInFrame = 0;
    uint64_t geometryPixelShaderRuns = 0;
    uint64_t renderPixels = 0;

    GpuTimestampProfiler::Results gpuTimings{};
};
