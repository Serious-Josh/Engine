#include "Renderer/Renderer.h"

#include "Core/Log.h"

#include <chrono>
#include <thread>

// p2b: the Editor's live working color space switch (Renderer.h, SwitchWorkingColorSpace).
namespace
{
    using Clock = std::chrono::steady_clock;

    double SecondsSince(Clock::time_point start)
    {
        return std::chrono::duration<double>(Clock::now() - start).count();
    }

    // Waits until the worker has no job queued or running (untaken results may stay: they are rejected or rebuilt later).
    template<typename Worker>
    bool WaitUntilIdle(const Worker* worker, Clock::time_point deadline)
    {
        if(!worker)
        {
            return true;
        }

        AsyncWorkerActivity activity;

        for(;;)
        {
            worker->GetActivity(activity);

            if(!activity.IsBusy())
            {
                return true;
            }

            if(Clock::now() > deadline)
            {
                return false;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
}

bool Renderer::SwitchWorkingColorSpace(WorkingColorSpace space, WorkingColorSpaceSwitchReport& report)
{
    report = {};
    const Clock::time_point started = Clock::now();

    if(m_shaderLibrary.IsPackaged())
    {
        report.problem = "a packaged game's shaders are cooked for one working color space";
        return false;
    }

    // 1. Nothing may build a pipeline or compile a library while the space changes. Workers only start jobs this thread
    // submits, so once idle they stay idle until this returns.
    const Clock::time_point deadline = started + std::chrono::seconds(120);

    if(!WaitUntilIdle(m_shaderCompileWorker.get(), deadline) || !WaitUntilIdle(m_pipelineWorker.get(), deadline) ||
        !WaitUntilIdle(m_volumetricWorker.get(), deadline) || !WaitUntilIdle(m_restirPtPipelineWorker.get(), deadline))
    {
        report.problem = "a background shader or pipeline job did not finish within 120 s";
        return false;
    }

    // The light-sampling rebuild in flight was built from old-space colors: finished and dropped.
    if(m_scene->lightSamplingRebuild.valid())
    {
        m_scene->lightSamplingRebuild.get();
        m_scene->lightSamplingRebuildTable = {};
        ++m_lightSamplingReport.rebuildsDiscarded;
    }

    // Environment and HDRI sky preparations convert on their worker: cancelled, requested again by the caller.
    CancelEnvironmentPreparation();
    ClearSkyHdri();

    if(!WaitForGPU())
    {
        report.problem = "the GPU did not go idle";
        return false;
    }

    report.drainSeconds = SecondsSince(started);

    // 2. The space, then every shader and DXR library compiled for it.
    const WorkingColorSpace previous = ColorSpace::Working();
    ColorSpace::Relatch(space);
    const Clock::time_point shadersStarted = Clock::now();
    report.shaders = m_shaderLibrary.GetShaderCount();
    report.shaderFailures = m_shaderLibrary.RecompileShaders();

    if(m_volumetricShaders)
    {
        report.shaders += m_volumetricShaders->GetShaderCount();
        report.shaderFailures += m_volumetricShaders->RecompileShaders();
    }

    const auto [libraries, libraryFailures] = m_pathTraceReferencePass.RecompileLibraries(m_shaderLibrary);
    report.libraries = libraries;
    report.libraryFailures = libraryFailures;
    report.shaderSeconds = SecondsSince(shadersStarted);

    // 3. Every live pipeline, in place.
    ID3D12Device5* const rayTracingDevice = m_graphicsDevice.GetRayTracingDevice();
    report.pipelines = PipelineRegistry::RebuildAll(rayTracingDevice, m_shaderLibrary);
    report.pipelineSeconds = report.pipelines.seconds;

    // 4. Everything converted to, or accumulated in, the old space.
    m_scene->frameLightingCache.reset();
    m_scene->lightSamplingCacheRevision = 0;
    ResetSceneHistory();
    InvalidateSceneLighting(SceneLightingInvalidation::Environment);
    m_scene->airField.ResetField();
    m_scene->airField.ClearMist();
    m_editorMistPass.InvalidateFroxelHistory();
    m_hazeVisibilityPass.InvalidateHistory();
    m_legacyLighting.probeVolume.RestartProbes();
    m_fogDitherFrame = 0;
    m_skyAtmosphere.RequestUpdate();
    m_environmentIdentity.clear();
    DiscardSavedMaterialThumbnailRequests();
    InvalidateSavedMaterialThumbnailImages();

    report.totalSeconds = SecondsSince(started);
    const PipelineRegistry::Report& pipelines = report.pipelines;
    Log::Info(std::string("Working color space switched live: ") + ColorSpace::DisplayName(previous) + " -> " +
        ColorSpace::DisplayName(space) + " in " + std::to_string(report.totalSeconds) + " s (drain " +
        std::to_string(report.drainSeconds) + " s, shaders " + std::to_string(report.shaderSeconds) + " s: " +
        std::to_string(report.shaders) + " shaders, " + std::to_string(report.libraries) + " DXR libraries; pipelines " +
        std::to_string(report.pipelineSeconds) + " s: " + std::to_string(pipelines.graphics) + " graphics, " +
        std::to_string(pipelines.compute) + " compute, " + std::to_string(pipelines.rayTracing) + " ray tracing, " +
        std::to_string(pipelines.skipped) + " skipped, " + std::to_string(pipelines.failed) + " failed, " +
        std::to_string(pipelines.rootSignaturesReplaced) + " root signatures replaced" +
        (pipelines.replacedRootSignatures.empty() ? std::string() : ": " + pipelines.replacedRootSignatures) + ").");

    if(report.shaderFailures || report.libraryFailures || pipelines.failed)
    {
        report.problem = std::to_string(report.shaderFailures) + " shaders, " + std::to_string(report.libraryFailures) +
            " DXR libraries and " + std::to_string(pipelines.failed) + " pipelines failed to build" +
            (pipelines.firstProblem.empty() ? std::string() : " (" + pipelines.firstProblem + ")");
        Log::Error("Working color space switch: " + report.problem + "; they keep their previous build.");
    }

    if(pipelines.skipped)
    {
        Log::Warning("Working color space switch: " + std::to_string(pipelines.skipped) +
            " pipelines could not be rebuilt (" + pipelines.firstProblem + ").");
    }

    return true;
}
