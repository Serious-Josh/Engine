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

    // The geometry pass of a frame or two back, after all culling: triangles drawn, triangles left after clipping, and pixel
    // shader runs. Only while RendererOptions::triangleDensity is on.
    uint64_t geometryTrianglesDrawn = 0;
    uint64_t geometryTrianglesInFrame = 0;
    uint64_t geometryPixelShaderRuns = 0;
    uint64_t renderPixels = 0;

    GpuTimestampProfiler::Results gpuTimings{};
};
